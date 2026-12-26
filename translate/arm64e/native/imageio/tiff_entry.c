#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

/* Verified 24B119 ImageIO libtiff offsets:
 *   TIFF: tif_row @ +0x36c (uint32_t), tif_data @ +0x450 (TIFFPredictorState*),
 *         tif_rawcp @ +0x488 (uint8_t*), tif_rawcc @ +0x490 (ptrdiff_t)
 *   TIFFPredictorState: stride @ +0x08 (ptrdiff_t) */

#ifdef SWITCH_HOST_TEST
extern void switch_tiff_error_ext_r(void *tif, const char *module, const char *fmt, ...);
extern void switch_tiff_warning_ext_r(void *tif, const char *module, const char *fmt, ...);
#else
__attribute__((visibility("hidden"))) extern void switch_tiff_error_ext_r(void *tif, const char *module,
                                                                          const char *fmt, ...);
__attribute__((visibility("hidden"))) extern void switch_tiff_warning_ext_r(void *tif, const char *module,
                                                                            const char *fmt, ...);
#endif

static inline ptrdiff_t tiff_predictor_stride(const void *tif)
{
    const uint8_t *sp;
    __builtin_memcpy(&sp, (const uint8_t *)tif + 0x450, sizeof(sp));
    ptrdiff_t stride;
    __builtin_memcpy(&stride, sp + 0x08, sizeof(stride));
    return stride;
}

void switch_tiff_swab_short(uint16_t *wp, ptrdiff_t n)
{
    if (n < 1)
        return;
    uint8_t *p = (uint8_t *)wp;
    while (n >= 8) {
        vst1q_u8(p, vrev16q_u8(vld1q_u8(p)));
        p += 16;
        n -= 8;
    }
    while (n-- > 0) {
        uint8_t a = p[0];
        p[0] = p[1];
        p[1] = a;
        p += 2;
    }
}

void switch_tiff_swab_triples(uint8_t *tp, ptrdiff_t n)
{
    if (n < 1)
        return;
    while (n >= 16) {
        uint8x16x3_t v = vld3q_u8(tp);
        uint8x16_t tmp = v.val[0];
        v.val[0] = v.val[2];
        v.val[2] = tmp;
        vst3q_u8(tp, v);
        tp += 48;
        n -= 16;
    }
    while (n-- > 0) {
        uint8_t a = tp[0];
        tp[0] = tp[2];
        tp[2] = a;
        tp += 3;
    }
}

void switch_tiff_swab_long(uint32_t *lp, ptrdiff_t n)
{
    if (n < 1)
        return;
    uint8_t *p = (uint8_t *)lp;
    while (n >= 4) {
        vst1q_u8(p, vrev32q_u8(vld1q_u8(p)));
        p += 16;
        n -= 4;
    }
    while (n-- > 0) {
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
        v = __builtin_bswap32(v);
        __builtin_memcpy(p, &v, 4);
        p += 4;
    }
}

void switch_tiff_swab_long8(uint64_t *lp, ptrdiff_t n)
{
    if (n < 1)
        return;
    uint8_t *p = (uint8_t *)lp;
    while (n >= 2) {
        vst1q_u8(p, vrev64q_u8(vld1q_u8(p)));
        p += 16;
        n -= 2;
    }
    while (n-- > 0) {
        uint64_t v;
        __builtin_memcpy(&v, p, 8);
        v = __builtin_bswap64(v);
        __builtin_memcpy(p, &v, 8);
        p += 8;
    }
}

void switch_tiff_reverse_bits(uint8_t *cp, ptrdiff_t n)
{
    if (n < 1)
        return;
    while (n >= 16) {
        vst1q_u8(cp, vrbitq_u8(vld1q_u8(cp)));
        cp += 16;
        n -= 16;
    }
    while (n-- > 0) {
        uint8_t b = *cp;
        b = (uint8_t)(((b & 0xf0u) >> 4) | ((b & 0x0fu) << 4));
        b = (uint8_t)(((b & 0xccu) >> 2) | ((b & 0x33u) << 2));
        b = (uint8_t)(((b & 0xaau) >> 1) | ((b & 0x55u) << 1));
        *cp++ = b;
    }
}

int switch_tiff_hor_acc8(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % stride) != 0) {
        switch_tiff_error_ext_r(tif, "horAcc8", "%s", "(cc % stride) != 0");
        return 0;
    }
    if (cc <= stride)
        return 1;
    if (stride == 4) {
        uint8x8_t zero = vdup_n_u8(0);
        uint8x8_t carry = zero;
        ptrdiff_t i = 0;
        for (; i + 16 <= cc; i += 16) {
            uint32x2x4_t raw = vld4_u32((const uint32_t *)(void *)(cp0 + i));
            uint8x8_t p0 = vadd_u8(carry, vreinterpret_u8_u32(raw.val[0]));
            uint8x8_t p1 = vadd_u8(p0, vreinterpret_u8_u32(raw.val[1]));
            uint8x8_t p2 = vadd_u8(p1, vreinterpret_u8_u32(raw.val[2]));
            uint8x8_t p3 = vadd_u8(p2, vreinterpret_u8_u32(raw.val[3]));
            carry = p3;
            uint32x2x4_t out = {
                {vreinterpret_u32_u8(p0), vreinterpret_u32_u8(p1), vreinterpret_u32_u8(p2), vreinterpret_u32_u8(p3)}};
            vst4_lane_u32((uint32_t *)(void *)(cp0 + i), out, 0);
        }
        for (i = (i < 4 ? 4 : i); i < cc; i++)
            cp0[i] = (uint8_t)(cp0[i] + cp0[i - 4]);
        return 1;
    }
    if (stride == 3) {
        uint32_t cr = cp0[0], cg = cp0[1], cb = cp0[2];
        for (ptrdiff_t i = 3; i < cc; i += 3) {
            cr += cp0[i];
            cg += cp0[i + 1];
            cb += cp0[i + 2];
            cp0[i] = (uint8_t)cr;
            cp0[i + 1] = (uint8_t)cg;
            cp0[i + 2] = (uint8_t)cb;
        }
        return 1;
    }
    for (ptrdiff_t i = stride; i < cc; i++)
        cp0[i] = (uint8_t)(cp0[i] + cp0[i - stride]);
    return 1;
}

int switch_tiff_hor_acc16(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (2 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horAcc16", "%s", "(cc % (2 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 2;
    if (wc <= stride)
        return 1;
    uint16_t *wp = (uint16_t *)(void *)cp0;
    for (ptrdiff_t i = stride; i < wc; i++)
        wp[i] = (uint16_t)(wp[i] + wp[i - stride]);
    return 1;
}

int switch_tiff_hor_acc32(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (4 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horAcc32", "%s", "(cc % (4 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 4;
    if (wc <= stride)
        return 1;
    uint32_t *wp = (uint32_t *)(void *)cp0;
    for (ptrdiff_t i = stride; i < wc; i++)
        wp[i] += wp[i - stride];
    return 1;
}

int switch_tiff_hor_acc64(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (8 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horAcc64", "%s", "(cc % (8 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 8;
    if (wc <= stride)
        return 1;
    uint64_t *wp = (uint64_t *)(void *)cp0;
    for (ptrdiff_t i = stride; i < wc; i++)
        wp[i] += wp[i - stride];
    return 1;
}

int switch_tiff_swab_hor_acc16(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    switch_tiff_swab_short((uint16_t *)(void *)cp0, cc / 2);
    return switch_tiff_hor_acc16(tif, cp0, cc);
}

int switch_tiff_swab_hor_acc32(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    switch_tiff_swab_long((uint32_t *)(void *)cp0, cc / 4);
    return switch_tiff_hor_acc32(tif, cp0, cc);
}

int switch_tiff_swab_hor_acc64(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    switch_tiff_swab_long8((uint64_t *)(void *)cp0, cc / 8);
    return switch_tiff_hor_acc64(tif, cp0, cc);
}

int switch_tiff_hor_diff8(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % stride) != 0) {
        switch_tiff_error_ext_r(tif, "horDiff8", "%s", "(cc % stride) != 0");
        return 0;
    }
    if (cc <= stride)
        return 1;
    ptrdiff_t i = cc;
    if (stride >= 4) {
        while (i - 16 >= stride) {
            i -= 16;
            uint8x16_t cur = vld1q_u8(cp0 + i);
            uint8x16_t prv = vld1q_u8(cp0 + i - stride);
            vst1q_u8(cp0 + i, vsubq_u8(cur, prv));
        }
    }
    while (i > stride) {
        i--;
        cp0[i] = (uint8_t)(cp0[i] - cp0[i - stride]);
    }
    return 1;
}

int switch_tiff_hor_diff16(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (2 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horDiff16", "%s", "(cc % (2 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 2;
    if (wc <= stride)
        return 1;
    uint16_t *wp = (uint16_t *)(void *)cp0;
    ptrdiff_t i = wc;
    if (stride >= 4) {
        while (i - 8 >= stride) {
            i -= 8;
            vst1q_u16(wp + i, vsubq_u16(vld1q_u16(wp + i), vld1q_u16(wp + i - stride)));
        }
    }
    while (i > stride) {
        i--;
        wp[i] = (uint16_t)(wp[i] - wp[i - stride]);
    }
    return 1;
}

int switch_tiff_hor_diff32(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (4 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horDiff32", "%s", "(cc % (4 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 4;
    if (wc <= stride)
        return 1;
    uint32_t *wp = (uint32_t *)(void *)cp0;
    ptrdiff_t i = wc;
    if (stride >= 4) {
        while (i - 4 >= stride) {
            i -= 4;
            vst1q_u32(wp + i, vsubq_u32(vld1q_u32(wp + i), vld1q_u32(wp + i - stride)));
        }
    }
    while (i > stride) {
        i--;
        wp[i] -= wp[i - stride];
    }
    return 1;
}

int switch_tiff_hor_diff64(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    ptrdiff_t stride = tiff_predictor_stride(tif);
    if (stride <= 0 || (cc % (8 * stride)) != 0) {
        switch_tiff_error_ext_r(tif, "horDiff64", "%s", "(cc % (8 * stride)) != 0");
        return 0;
    }
    ptrdiff_t wc = cc / 8;
    if (wc <= stride)
        return 1;
    uint64_t *wp = (uint64_t *)(void *)cp0;
    for (ptrdiff_t i = wc - 1; i >= stride; i--)
        wp[i] -= wp[i - stride];
    return 1;
}

int switch_tiff_swab_hor_diff16(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    if (!switch_tiff_hor_diff16(tif, cp0, cc))
        return 0;
    switch_tiff_swab_short((uint16_t *)(void *)cp0, cc / 2);
    return 1;
}

int switch_tiff_swab_hor_diff32(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    if (!switch_tiff_hor_diff32(tif, cp0, cc))
        return 0;
    switch_tiff_swab_long((uint32_t *)(void *)cp0, cc / 4);
    return 1;
}

int switch_tiff_swab_hor_diff64(void *tif, uint8_t *cp0, ptrdiff_t cc)
{
    if (!switch_tiff_hor_diff64(tif, cp0, cc))
        return 0;
    switch_tiff_swab_long8((uint64_t *)(void *)cp0, cc / 8);
    return 1;
}

static inline void fill_bytes(uint8_t *dst, uint8_t b, ptrdiff_t n)
{
    uint8x16_t v = vdupq_n_u8(b);
    while (n >= 16) {
        vst1q_u8(dst, v);
        dst += 16;
        n -= 16;
    }
    while (n-- > 0)
        *dst++ = b;
}

static inline void copy_bytes(uint8_t *dst, const uint8_t *src, ptrdiff_t n)
{
    while (n >= 16) {
        vst1q_u8(dst, vld1q_u8(src));
        dst += 16;
        src += 16;
        n -= 16;
    }
    while (n-- > 0)
        *dst++ = *src++;
}

int switch_tiff_packbits_decode(void *tif, uint8_t *op, ptrdiff_t occ, uint16_t s)
{
    (void)s;
    uint8_t *bp;
    ptrdiff_t cc;
    __builtin_memcpy(&bp, (const uint8_t *)tif + 0x488, sizeof(bp));
    __builtin_memcpy(&cc, (const uint8_t *)tif + 0x490, sizeof(cc));

    while (cc > 0 && occ > 0) {
        ptrdiff_t n = (ptrdiff_t)(int8_t)(*bp++);
        cc--;
        if (n == -128)
            continue;
        if (n < 0) {
            ptrdiff_t run = 1 - n;
            if (occ < run) {
                switch_tiff_warning_ext_r(tif, "PackBitsDecode", "Discarding %lld bytes to avoid buffer overrun",
                                          (long long)(run - occ));
                run = occ;
            }
            if (cc == 0) {
                switch_tiff_warning_ext_r(tif, "PackBitsDecode", "Terminating PackBitsDecode due to lack of data.");
                break;
            }
            uint8_t b = *bp++;
            cc--;
            fill_bytes(op, b, run);
            op += run;
            occ -= run;
        } else {
            ptrdiff_t lit = n + 1;
            if (occ < lit) {
                switch_tiff_warning_ext_r(tif, "PackBitsDecode", "Discarding %lld bytes to avoid buffer overrun",
                                          (long long)(lit - occ));
                lit = occ;
            }
            if (cc < lit) {
                switch_tiff_warning_ext_r(tif, "PackBitsDecode", "Terminating PackBitsDecode due to lack of data.");
                break;
            }
            copy_bytes(op, bp, lit);
            op += lit;
            bp += lit;
            occ -= lit;
            cc -= lit;
        }
    }

    __builtin_memcpy((uint8_t *)tif + 0x488, &bp, sizeof(bp));
    __builtin_memcpy((uint8_t *)tif + 0x490, &cc, sizeof(cc));
    if (occ > 0) {
        fill_bytes(op, 0, occ);
        uint32_t row;
        __builtin_memcpy(&row, (const uint8_t *)tif + 0x36c, sizeof(row));
        switch_tiff_error_ext_r(tif, "PackBitsDecode", "Not enough data for scanline %u", row);
        return 0;
    }
    return 1;
}
