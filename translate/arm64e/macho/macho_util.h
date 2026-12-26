// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64X_MACHO_UTIL_H
#define A64X_MACHO_UTIL_H

#include "../a64x/a64x.h"
#include "macho.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint16_t a64x_rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static inline uint32_t a64x_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint64_t a64x_rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static inline void a64x_wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static inline uint32_t a64x_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline uint64_t a64x_be64(const uint8_t *p)
{
    return ((uint64_t)a64x_be32(p) << 32) | a64x_be32(p + 4);
}

static inline bool a64x_bit_get(const uint8_t *b, uint64_t k)
{
    return (b[k >> 3] & (1u << (k & 7))) != 0;
}

static inline void a64x_bit_set(uint8_t *b, uint64_t k)
{
    b[k >> 3] |= (uint8_t)(1u << (k & 7));
}

static inline void a64x_bit_clr(uint8_t *b, uint64_t k)
{
    b[k >> 3] &= (uint8_t)~(1u << (k & 7));
}

static inline uint32_t a64x_dead_check_len(uint32_t head_word)
{
    return (head_word == 0xD50323FFu || head_word == 0xD50323BFu) ? 4u : 6u;
}

int a64x_fail(char *err, size_t errlen, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
uint64_t a64x_read_dwarf_enc(const uint8_t **pp, const uint8_t *end, uint8_t enc, bool *ok);
bool a64x_lsda_walk_lpads(const uint8_t *lsda_base, const uint8_t *end, uint64_t fstart, uint64_t lsda_va,
                          void (*on_lpad)(void *ctx, uint64_t va), void *ctx);

static inline bool a64x_read_uleb128(const uint8_t *buf, uint32_t size, uint32_t *pos, uint64_t *val_out)
{
    uint64_t v = 0;
    int sh = 0;
    uint32_t q = *pos;
    while (q < size) {
        uint8_t b = buf[q++];
        if (sh == 63 && b > 1u)
            return false;
        v |= (uint64_t)(b & 0x7Fu) << sh;
        if (!(b & 0x80u)) {
            *pos = q;
            *val_out = v;
            return true;
        }
        if (sh >= 63)
            return false;
        sh += 7;
    }
    return false;
}

static inline bool a64x_macho_find_sect(const uint8_t *mh, uint32_t ncmds, const char *seg, const char *sect,
                                        uint64_t *va_out, uint64_t *size_out, uint32_t *off_out)
{
    const uint8_t *p = mh + 32;
    for (uint32_t i = 0; i < ncmds; i++, p += a64x_rd32(p + 4)) {
        if (a64x_rd32(p) != A64X_LC_SEGMENT_64 || strncmp((const char *)(p + 8), seg, 16) != 0)
            continue;
        uint32_t nsects = a64x_rd32(p + 64);
        for (uint32_t s = 0; s < nsects; s++) {
            const uint8_t *sc = p + 72 + 80 * s;
            if (strncmp((const char *)sc, sect, 16) == 0) {
                if (va_out)
                    *va_out = a64x_rd64(sc + 32);
                if (size_out)
                    *size_out = a64x_rd64(sc + 40);
                if (off_out)
                    *off_out = a64x_rd32(sc + 48);
                return true;
            }
        }
        return false;
    }
    return false;
}

static inline bool a64x_unwind_lsda_range(const uint8_t *u, uint64_t ui_size, uint32_t *l0_out, uint32_t *l1_out)
{
    if (!u || ui_size < 28 || a64x_rd32(u) != 1)
        return false;
    uint32_t idx = a64x_rd32(u + 20), nidx = a64x_rd32(u + 24);
    if (!nidx || idx > ui_size || 12ull * nidx > ui_size - idx)
        return false;
    uint32_t l0 = a64x_rd32(u + idx + 8), l1 = a64x_rd32(u + idx + 12 * (nidx - 1) + 8);
    if (l1 < l0 || l1 > ui_size)
        return false;
    *l0_out = l0;
    *l1_out = l1;
    return true;
}

static inline uint64_t a64x_abs_diff_u64(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

static inline int a64x_cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static inline uint32_t a64x_enc_bl(uint64_t from, uint64_t to)
{
    int64_t d = (int64_t)(to - from);
    if (d < -(1ll << 27) || d >= (1ll << 27))
        return 0;
    return 0x94000000u | (uint32_t)((d >> 2) & 0x3FFFFFFu);
}

/* PC-relative branch: 1 = B / B.AL, 3 = BL, 2 = conditional (also falls through), 0 = none. */
static inline int a64x_decode_branch(uint32_t w, uint64_t pc, uint64_t *t)
{
    if ((w & 0x7C000000u) == 0x14000000u) {
        *t = pc + (uint64_t)((int64_t)((int32_t)(w << 6) >> 6) * 4);
        return (w & 0x80000000u) ? 3 : 1;
    }
    if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {
        *t = pc + (uint64_t)((int64_t)((int32_t)(w << 8) >> 13) * 4);
        return (w & 0xFF00000Fu) == 0x5400000Eu ? 1 : 2;
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        *t = pc + (uint64_t)((int64_t)((int32_t)(w << 13) >> 18) * 4);
        return 2;
    }
    return 0;
}

static inline bool a64x_has_backward_branch(uint32_t w)
{
    if ((w & 0xFC000000u) == 0x14000000u)
        return (int32_t)(w << 6) < 0;
    if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u)
        return (int32_t)(((w >> 5) & 0x7FFFFu) << 13) < 0;
    if ((w & 0x7E000000u) == 0x36000000u)
        return (int32_t)(((w >> 5) & 0x3FFFu) << 18) < 0;
    return false;
}

static inline bool a64x_follow_freed_stub(uint64_t site, uint32_t w,
                                          bool (*read_freed)(const void *ctx, uint64_t addr, uint32_t *out),
                                          const void *ctx)
{
    uint64_t start, work[64], seen[1024];
    int kind = a64x_decode_branch(w, site, &start), nw = 0, ns = 0;
    if (kind != 1 && kind != 3)
        return false;
    bool bl = kind == 3;
    work[nw++] = start;
    while (nw) {
        uint64_t pc = work[--nw];
        for (;;) {
            bool dup = false;
            for (int i = 0; i < ns && !dup; i++)
                dup = seen[i] == pc;
            if (dup)
                break;
            if (ns == 1024)
                return false;
            seen[ns++] = pc;
            uint32_t x;
            if (!read_freed(ctx, pc, &x))
                return false;
            if (a64x_class_is_baseline(a64x_classify(x)))
                return false;
            if (bl && x == 0xD65F03C0u)
                break;
            if ((x & 0xFE000000u) == 0xD6000000u)
                return false;
            uint64_t t;
            int k = a64x_decode_branch(x, pc, &t);
            if (k == 3)
                return false;
            if (k == 0) {
                pc += 4;
                continue;
            }
            if (!bl && t == site + 4) {
                if (k == 1)
                    break;
                pc += 4;
                continue;
            }
            if (k == 2) {
                if (nw == 64)
                    return false;
                work[nw++] = pc + 4;
            }
            pc = t;
        }
    }
    return true;
}

static inline uint32_t a64x_shared_dead_mask(uint8_t variant)
{
    if (variant & 1)
        return (1u << 16) | (1u << 17);
    if (variant & 4)
        return 1u << 16;
    if (variant & 8)
        return 1u << 17;
    return 0;
}

static inline uint8_t a64x_shared_gvar_ex(uint32_t w, uint32_t dead, uint32_t stub_flags)
{
    if ((dead & ((1u << 16) | (1u << 17))) == ((1u << 16) | (1u << 17)))
        return 1;
    uint32_t st[A64X_STUB_MAX];
    int n0 = a64x_stub_ex(w, 0x100000, 0x200000, 0, 0, stub_flags, st, A64X_STUB_MAX);
    if (n0 <= 0 || !a64x_stub_spills(st, n0))
        return 0;
    if (dead & (1u << 16)) {
        int n1 = a64x_stub_ex(w, 0x100000, 0x200000, 1u << 16, 0, stub_flags, st, A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1))
            return 4;
    }
    if (dead & (1u << 17)) {
        int n1 = a64x_stub_ex(w, 0x100000, 0x200000, 1u << 17, 0, stub_flags, st, A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1))
            return 8;
    }
    return 0;
}

static inline uint8_t a64x_shared_gvar(uint32_t w, uint32_t dead)
{
    return a64x_shared_gvar_ex(w, dead, A64X_STUB_SHARED);
}

static inline uint32_t a64x_vtemps_of_ex(uint32_t w, uint32_t stub_flags)
{
    uint32_t st[A64X_STUB_MAX], m = 0, r, wr;
    int n = a64x_stub_ex(w, 0x100000, 0x200000, (1u << 16) | (1u << 17), 0xFFFF0000u, stub_flags, st, A64X_STUB_MAX);
    for (int k = 0; k < n && k < A64X_STUB_MAX; k++) {
        a64x_vregs_public(st[k], &r, &wr);
        m |= r | wr;
    }
    uint32_t ops = (1u << (w & 31)) | (1u << ((w >> 5) & 31)) | (1u << ((w >> 16) & 31)) | (1u << ((w >> 16) & 15)) |
                   (1u << ((w >> 10) & 31));
    return m & 0xFFFF0000u & ~ops;
}

static inline uint32_t a64x_vtemps_of(uint32_t w)
{
    return a64x_vtemps_of_ex(w, A64X_STUB_SHARED);
}

static inline const uint8_t *a64x_macho_at_vm(const struct a64x_macho *m, uint64_t va, uint64_t len)
{
    for (uint32_t s = 0; s < m->nsegs; s++) {
        uint64_t rel = va - m->seg_vmaddr[s];
        if (va >= m->seg_vmaddr[s] && rel + len <= m->seg_filesize[s] && m->seg_fileoff[s] + rel + len <= m->size)
            return m->base + m->seg_fileoff[s] + rel;
    }
    return NULL;
}

static inline void a64x_macho_mark_code_va(const struct a64x_macho *m, const uint8_t *data, uint8_t *bits, uint64_t va)
{
    if (va < m->exec_vmaddr || va - m->exec_vmaddr >= m->exec_filesize || (va & 3))
        return;
    uint64_t k = (va - m->exec_vmaddr) / 4;
    if (a64x_image_is_code(m, data, m->exec_fileoff + 4 * k))
        a64x_bit_set(bits, k);
}

struct a64x_pt_mark_ctx {
    const struct a64x_macho *m;
    const uint8_t *data;
    uint8_t *bits;
};

static inline const char *a64x_pt_mark_rebase(void *ctx, uint64_t loc, uint32_t format, uint64_t raw,
                                              const struct a64x_fixup *f)
{
    (void)loc;
    (void)format;
    (void)raw;
    struct a64x_pt_mark_ctx *e = ctx;
    if (!f->bind) {
        a64x_macho_mark_code_va(e->m, e->data, e->bits, f->target);
        a64x_macho_mark_code_va(e->m, e->data, e->bits, e->m->text_vmaddr + f->target);
    }
    return NULL;
}

#endif
