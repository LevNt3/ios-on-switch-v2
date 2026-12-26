// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_VIC_OFFLOAD_NEON_H
#define SWITCH_VIC_OFFLOAD_NEON_H

#include <arm_neon.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vic_offload_common.h"

static inline void switch_vic_neon_permute_argb8888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                                    const uint8_t p[4])
{
    const uint8_t p0 = p[0], p1 = p[1], p2 = p[2], p3 = p[3];
    const uint8_t idxBytes[16] = {
        p0,
        p1,
        p2,
        p3,
        (uint8_t)(p0 + 4u),
        (uint8_t)(p1 + 4u),
        (uint8_t)(p2 + 4u),
        (uint8_t)(p3 + 4u),
        (uint8_t)(p0 + 8u),
        (uint8_t)(p1 + 8u),
        (uint8_t)(p2 + 8u),
        (uint8_t)(p3 + 8u),
        (uint8_t)(p0 + 12u),
        (uint8_t)(p1 + 12u),
        (uint8_t)(p2 + 12u),
        (uint8_t)(p3 + 12u),
    };
    const uint8x16_t tbl = vld1q_u8(idxBytes);
    const size_t w = (size_t)dest->width;
    const size_t h = (size_t)dest->height;
    const uint8_t *srcRow = (const uint8_t *)src->data;
    uint8_t *dstRow = (uint8_t *)dest->data;

    for (size_t y = 0; y < h; ++y) {
        size_t x = 0;
        while (x + 16u <= w) {
            const uint8_t *sp = srcRow + x * 4u;
            uint8_t *dp = dstRow + x * 4u;
            const uint8x16_t v0 = vld1q_u8(sp);
            const uint8x16_t v1 = vld1q_u8(sp + 16u);
            const uint8x16_t v2 = vld1q_u8(sp + 32u);
            const uint8x16_t v3 = vld1q_u8(sp + 48u);
            vst1q_u8(dp, vqtbl1q_u8(v0, tbl));
            vst1q_u8(dp + 16u, vqtbl1q_u8(v1, tbl));
            vst1q_u8(dp + 32u, vqtbl1q_u8(v2, tbl));
            vst1q_u8(dp + 48u, vqtbl1q_u8(v3, tbl));
            x += 16u;
        }
        while (x + 4u <= w) {
            const uint8x16_t v = vld1q_u8(srcRow + x * 4u);
            vst1q_u8(dstRow + x * 4u, vqtbl1q_u8(v, tbl));
            x += 4u;
        }
        for (; x < w; ++x) {
            const uint8_t *sp = srcRow + x * 4u;
            uint8_t *dp = dstRow + x * 4u;
            const uint8_t b0 = sp[p0];
            const uint8_t b1 = sp[p1];
            const uint8_t b2 = sp[p2];
            const uint8_t b3 = sp[p3];
            dp[0] = b0;
            dp[1] = b1;
            dp[2] = b2;
            dp[3] = b3;
        }
        srcRow += src->rowBytes;
        dstRow += dest->rowBytes;
    }
}

static inline bool switch_vic_neon_8888_to_rgb888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                                  uint32_t flags, uint32_t c0, uint32_t c1, uint32_t c2)
{
    if (!src || !dest || (flags & ~SWITCH_VIMAGE_FLAG_DO_NOT_TILE))
        return false;
    if (src->width < dest->width || src->height < dest->height)
        return false;
    const size_t w = (size_t)dest->width;
    const size_t h = (size_t)dest->height;
    if (!w || !h)
        return true;
    if (!src->data || !dest->data)
        return false;
    if (w > SIZE_MAX / 4u || src->rowBytes < w * 4u || dest->rowBytes < w * 3u)
        return false;
    if (h > 1u && (src->rowBytes > UINT64_MAX / (h - 1u) || dest->rowBytes > UINT64_MAX / (h - 1u)))
        return false;
    const uint64_t srcSpan = (uint64_t)src->rowBytes * (h - 1u) + (uint64_t)w * 4u;
    const uint64_t dstSpan = (uint64_t)dest->rowBytes * (h - 1u) + (uint64_t)w * 3u;
    if (switch_vic_bytes_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)dest->data, dstSpan))
        return false;

    const uint8_t *srcRow = (const uint8_t *)src->data;
    uint8_t *dstRow = (uint8_t *)dest->data;
    for (size_t y = 0; y < h; ++y) {
        size_t x = 0;
        while (x + 16u <= w) {
            const uint8x16x4_t in = vld4q_u8(srcRow + x * 4u);
            uint8x16x3_t out;
            out.val[0] = in.val[c0];
            out.val[1] = in.val[c1];
            out.val[2] = in.val[c2];
            vst3q_u8(dstRow + x * 3u, out);
            x += 16u;
        }
        for (; x < w; ++x) {
            const uint8_t *sp = srcRow + x * 4u;
            uint8_t *dp = dstRow + x * 3u;
            dp[0] = sp[c0];
            dp[1] = sp[c1];
            dp[2] = sp[c2];
        }
        srcRow += src->rowBytes;
        dstRow += dest->rowBytes;
    }
    return true;
}

#endif
