// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_VIC_OFFLOAD_COMMON_H
#define SWITCH_VIC_OFFLOAD_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "SwitchVICUserABI.h"
#include "TegraVICRequest.h"

typedef struct {
    void *data;
    unsigned long height;
    unsigned long width;
    size_t rowBytes;
} SwitchVImageBuffer;

typedef struct {
    uint32_t magic;
    int32_t range[8];
    uint32_t coeffs[5];
    uint8_t opaque[80];
} SwitchVImageYpCbCrToARGB;

typedef struct {
    uint32_t magic;
    int32_t range[8];
    uint32_t coeffs[8];
    uint8_t opaque[68];
} SwitchVImageARGBToYpCbCr;

enum {
    SWITCH_VIMAGE_NO_ERROR = 0,
    SWITCH_VIMAGE_FLAG_EDGE_EXTEND = 8u,
    SWITCH_VIMAGE_FLAG_DO_NOT_TILE = 16u,
    SWITCH_VIMAGE_YCC_TO_ARGB_MAGIC = 0xabacadabu,
    SWITCH_VIMAGE_ARGB_TO_YCC_MAGIC = 0xbabedeedu,
};

enum {
    SWITCH_VIC_SCALE_ARGB_MIN_PIXELS = 65536u,
    SWITCH_VIC_SCALE_PLANAR8_MIN_PIXELS = 131072u,
    SWITCH_VIC_YUV_MIN_PIXELS = 65536u,
    SWITCH_VIC_PERMUTE_MIN_PIXELS = 262144u,
    SWITCH_VIC_CGBLT_MIN_BYTES = 262144u,
};

static inline void switch_vic_zero(void *ptr, size_t bytes)
{
    uint64_t *p = (uint64_t *)ptr;
    size_t words = bytes / sizeof(uint64_t);
    for (size_t i = 0; i < words; ++i)
        p[i] = 0u;
}

static inline bool switch_vic_pages_overlap(uintptr_t a, uint64_t aBytes, uintptr_t b, uint64_t bBytes)
{
    if (!aBytes || !bBytes)
        return false;
    const uint64_t aLo = (uint64_t)a & ~0xfffULL;
    const uint64_t aHi = ((uint64_t)a + aBytes + 0xfffULL) & ~0xfffULL;
    const uint64_t bLo = (uint64_t)b & ~0xfffULL;
    const uint64_t bHi = ((uint64_t)b + bBytes + 0xfffULL) & ~0xfffULL;
    if (aHi < aLo || bHi < bLo)
        return true;
    return aLo < bHi && bLo < aHi;
}

static inline bool switch_vic_bytes_overlap(uintptr_t a, uint64_t aBytes, uintptr_t b, uint64_t bBytes)
{
    if (!aBytes || !bBytes)
        return false;
    const uint64_t aLo = (uint64_t)a;
    const uint64_t bLo = (uint64_t)b;
    if (aLo > UINT64_MAX - aBytes || bLo > UINT64_MAX - bBytes)
        return true;
    return aLo < bLo + bBytes && bLo < aLo + aBytes;
}

static inline bool switch_vic_plane_geom_ok(const void *data, size_t rowBytes, uint32_t w, uint32_t h, uint32_t bpe,
                                            bool source, uint64_t *spanOut)
{
    if (!data || w < TEGRA_VIC_MIN_DIM || h < TEGRA_VIC_MIN_DIM || w > TEGRA_VIC_MAX_DIM || h > TEGRA_VIC_MAX_DIM)
        return false;
    const uintptr_t addr = (uintptr_t)data;
    if (addr & 255u)
        return false;
    const uint32_t pitchAlign = source ? 256u : 64u;
    if (!rowBytes || rowBytes > UINT32_MAX || (rowBytes & (pitchAlign - 1u)) || (rowBytes % bpe))
        return false;
    const uint64_t activeRow = (uint64_t)w * bpe;
    if (rowBytes < activeRow || rowBytes / bpe > 16384u)
        return false;
    const uint64_t span = (uint64_t)rowBytes * (h - 1u) + activeRow;
    if (!span || span > SWITCH_VIC_USER_MAX_PLANE_BYTES || (uint64_t)addr > UINT64_MAX - span)
        return false;
    *spanOut = span;
    return true;
}

static inline bool switch_vic_decode_yuv_range(const int32_t r[8], uint32_t *fourccOut)
{
    if (r[0] == 16 && r[1] == 128 && r[2] == 219 && r[3] == 224 && r[4] == 235 && r[5] == 16 && r[6] == 240 &&
        r[7] == 16) {
        *fourccOut = TEGRA_VIC_FOURCC('4', '2', '0', 'v');
        return true;
    }
    if (r[0] == 0 && r[1] == 128 && r[2] == 255 && r[3] == 255 && r[4] == 255 && r[5] == 0 && r[6] == 255 &&
        r[7] == 0) {
        *fourccOut = TEGRA_VIC_FOURCC('4', '2', '0', 'f');
        return true;
    }
    return false;
}

static inline bool switch_vic_decode_ycc_to_argb(const SwitchVImageYpCbCrToARGB *info, uint32_t *fourccOut,
                                                 uint32_t *matrixOut)
{
    if (!info || info->magic != SWITCH_VIMAGE_YCC_TO_ARGB_MAGIC)
        return false;
    if (!switch_vic_decode_yuv_range(info->range, fourccOut))
        return false;
    const uint32_t *c = info->coeffs;
    if (c[0] != 0x3f800000u)
        return false;
    if (c[1] == 0x3fb374bcu && c[2] == 0xbf36d1a3u && c[3] == 0xbeb032a2u && c[4] == 0x3fe2d0e5u) {
        *matrixOut = SWITCH_VIC_MATRIX_601;
        return true;
    }
    if (c[1] == 0x3fc9930cu && c[2] == 0xbeefadfcu && c[3] == 0xbe3fd1efu && c[4] == 0x3fed844du) {
        *matrixOut = SWITCH_VIC_MATRIX_709;
        return true;
    }
    if (c[1] == 0x3fbcbfb1u && c[2] == 0xbf124433u && c[3] == 0xbe28809du && c[4] == 0x3ff0d1b7u) {
        *matrixOut = SWITCH_VIC_MATRIX_2020;
        return true;
    }
    return false;
}

static inline bool switch_vic_decode_argb_to_ycc(const SwitchVImageARGBToYpCbCr *info, uint32_t *fourccOut,
                                                 uint32_t *matrixOut)
{
    if (!info || info->magic != SWITCH_VIMAGE_ARGB_TO_YCC_MAGIC)
        return false;
    if (!switch_vic_decode_yuv_range(info->range, fourccOut))
        return false;
    const uint32_t *c = info->coeffs;
    if (c[5] != 0x3f000000u)
        return false;
    if (c[0] == 0x3e991687u && c[1] == 0x3f1645a2u && c[2] == 0x3de978d5u && c[3] == 0xbe2cc91au &&
        c[4] == 0xbea99b73u && c[6] == 0xbed65e38u && c[7] == 0xbda6871fu) {
        *matrixOut = SWITCH_VIC_MATRIX_601;
        return true;
    }
    if (c[0] == 0x3e59b3d0u && c[1] == 0x3f371759u && c[2] == 0x3d93dd98u && c[3] == 0xbdeaa4c8u &&
        c[4] == 0xbec556ceu && c[6] == 0xbee886bbu && c[7] == 0xbd3bca29u) {
        *matrixOut = SWITCH_VIC_MATRIX_709;
        return true;
    }
    if (c[0] == 0x3e86809du && c[1] == 0x3f2d9168u && c[2] == 0x3d72e48fu && c[3] == 0xbe0efb2fu &&
        c[4] == 0xbeb88269u && c[6] == 0xbeeb6908u && c[7] == 0xbd24b7bfu) {
        *matrixOut = SWITCH_VIC_MATRIX_2020;
        return true;
    }
    return false;
}

static inline uint32_t switch_vic_permute_ycc_to_argb_fourcc(const uint8_t permuteMap[4])
{
    if (!permuteMap || (permuteMap[0] == 0u && permuteMap[1] == 1u && permuteMap[2] == 2u && permuteMap[3] == 3u))
        return TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
    if (permuteMap[0] == 3u && permuteMap[1] == 2u && permuteMap[2] == 1u && permuteMap[3] == 0u)
        return TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    if (permuteMap[0] == 1u && permuteMap[1] == 2u && permuteMap[2] == 3u && permuteMap[3] == 0u)
        return TEGRA_VIC_FOURCC('R', 'G', 'B', 'A');
    if (permuteMap[0] == 0u && permuteMap[1] == 3u && permuteMap[2] == 2u && permuteMap[3] == 1u)
        return TEGRA_VIC_FOURCC('A', 'B', 'G', 'R');
    return 0u;
}

static inline uint32_t switch_vic_permute_argb_to_ycc_fourcc(const uint8_t permuteMap[4])
{
    if (!permuteMap || (permuteMap[0] == 0u && permuteMap[1] == 1u && permuteMap[2] == 2u && permuteMap[3] == 3u))
        return TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
    if (permuteMap[0] == 3u && permuteMap[1] == 2u && permuteMap[2] == 1u && permuteMap[3] == 0u)
        return TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    if (permuteMap[0] == 3u && permuteMap[1] == 0u && permuteMap[2] == 1u && permuteMap[3] == 2u)
        return TEGRA_VIC_FOURCC('R', 'G', 'B', 'A');
    if (permuteMap[0] == 0u && permuteMap[1] == 3u && permuteMap[2] == 2u && permuteMap[3] == 1u)
        return TEGRA_VIC_FOURCC('A', 'B', 'G', 'R');
    return 0u;
}

static inline bool switch_vic_permute_pair_fourcc(const uint8_t p[4], uint32_t *srcFourcc, uint32_t *dstFourcc)
{
    if (p[0] == 0u && p[1] == 1u && p[2] == 2u && p[3] == 3u) {
        *srcFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        *dstFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        return true;
    }
    if (p[0] == 3u && p[1] == 2u && p[2] == 1u && p[3] == 0u) {
        *srcFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        *dstFourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
        return true;
    }
    if (p[0] == 1u && p[1] == 2u && p[2] == 3u && p[3] == 0u) {
        *srcFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        *dstFourcc = TEGRA_VIC_FOURCC('R', 'G', 'B', 'A');
        return true;
    }
    if (p[0] == 3u && p[1] == 0u && p[2] == 1u && p[3] == 2u) {
        *srcFourcc = TEGRA_VIC_FOURCC('R', 'G', 'B', 'A');
        *dstFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        return true;
    }
    if (p[0] == 2u && p[1] == 1u && p[2] == 0u && p[3] == 3u) {
        *srcFourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
        *dstFourcc = TEGRA_VIC_FOURCC('R', 'G', 'B', 'A');
        return true;
    }
    if (p[0] == 0u && p[1] == 3u && p[2] == 2u && p[3] == 1u) {
        *srcFourcc = TEGRA_VIC_FOURCC('A', 'R', 'G', 'B');
        *dstFourcc = TEGRA_VIC_FOURCC('A', 'B', 'G', 'R');
        return true;
    }
    return false;
}

static inline bool switch_vic_prep_scale(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, uint32_t flags,
                                         uint32_t fourcc, uint32_t bpe, uint64_t minPixels,
                                         SwitchVICUserTransformRequest *req)
{
    if (!src || !dest || (flags & ~(SWITCH_VIMAGE_FLAG_DO_NOT_TILE | SWITCH_VIMAGE_FLAG_EDGE_EXTEND)))
        return false;
    if (src->width > TEGRA_VIC_MAX_DIM || src->height > TEGRA_VIC_MAX_DIM || dest->width > TEGRA_VIC_MAX_DIM ||
        dest->height > TEGRA_VIC_MAX_DIM)
        return false;
    const uint32_t sw = (uint32_t)src->width;
    const uint32_t sh = (uint32_t)src->height;
    const uint32_t dw = (uint32_t)dest->width;
    const uint32_t dh = (uint32_t)dest->height;
    uint64_t srcSpan = 0;
    uint64_t dstSpan = 0;
    if (!switch_vic_plane_geom_ok(src->data, src->rowBytes, sw, sh, bpe, true, &srcSpan) ||
        !switch_vic_plane_geom_ok(dest->data, dest->rowBytes, dw, dh, bpe, false, &dstSpan))
        return false;
    if ((uint64_t)sw * sh + (uint64_t)dw * dh < minPixels)
        return false;
    if ((uint64_t)dw > (uint64_t)sw * TEGRA_VIC_MAX_UPSCALE || (uint64_t)dh > (uint64_t)sh * TEGRA_VIC_MAX_UPSCALE ||
        (uint64_t)sw > (uint64_t)dw * TEGRA_VIC_MAX_DOWNSCALE || (uint64_t)sh > (uint64_t)dh * TEGRA_VIC_MAX_DOWNSCALE)
        return false;
    if (switch_vic_pages_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)dest->data, dstSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->flags = (sw == dw && sh == dh) ? SWITCH_VIC_USER_NEAREST : 0u;
    req->src.fourcc = fourcc;
    req->src.width = sw;
    req->src.height = sh;
    req->src.planeAddr[0] = (uint64_t)(uintptr_t)src->data;
    req->src.planePitch[0] = (uint32_t)src->rowBytes;
    req->src.planeRows[0] = sh;
    req->dst.fourcc = fourcc;
    req->dst.width = dw;
    req->dst.height = dh;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)dest->data;
    req->dst.planePitch[0] = (uint32_t)dest->rowBytes;
    req->dst.planeRows[0] = dh;
    return true;
}

static inline bool switch_vic_prep_420_to_argb(const SwitchVImageBuffer *srcYp, const SwitchVImageBuffer *srcCbCr,
                                               const SwitchVImageBuffer *dest, const SwitchVImageYpCbCrToARGB *info,
                                               const uint8_t permuteMap[4], uint8_t alpha, uint32_t flags,
                                               SwitchVICUserTransformRequest *req)
{
    if (!srcYp || !srcCbCr || !dest || !info || (flags & ~SWITCH_VIMAGE_FLAG_DO_NOT_TILE))
        return false;
    uint32_t yuvFourcc = 0;
    uint32_t matrix = 0;
    if (!switch_vic_decode_ycc_to_argb(info, &yuvFourcc, &matrix))
        return false;
    const uint32_t rgbFourcc = switch_vic_permute_ycc_to_argb_fourcc(permuteMap);
    if (!rgbFourcc)
        return false;
    if (dest->width > TEGRA_VIC_MAX_DIM || dest->height > TEGRA_VIC_MAX_DIM)
        return false;
    const uint32_t w = (uint32_t)dest->width;
    const uint32_t h = (uint32_t)dest->height;
    if ((w & 1u) || (h & 1u) || (uint64_t)w * h < SWITCH_VIC_YUV_MIN_PIXELS)
        return false;
    if (srcYp->width < w || srcYp->height < h || srcCbCr->width < (w >> 1) || srcCbCr->height < (h >> 1))
        return false;

    uint64_t ySpan = 0;
    uint64_t uvSpan = 0;
    uint64_t dstSpan = 0;
    if (!switch_vic_plane_geom_ok(srcYp->data, srcYp->rowBytes, w, h, 1u, true, &ySpan) ||
        !switch_vic_plane_geom_ok(srcCbCr->data, srcCbCr->rowBytes, w >> 1, h >> 1, 2u, true, &uvSpan) ||
        !switch_vic_plane_geom_ok(dest->data, dest->rowBytes, w, h, 4u, false, &dstSpan))
        return false;
    if (switch_vic_pages_overlap((uintptr_t)srcYp->data, ySpan, (uintptr_t)dest->data, dstSpan) ||
        switch_vic_pages_overlap((uintptr_t)srcCbCr->data, uvSpan, (uintptr_t)dest->data, dstSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->flags = SWITCH_VIC_USER_NEAREST | SWITCH_VIC_USER_ALPHA_OVERRIDE;
    req->alphaOverride8 = alpha;
    req->src.fourcc = yuvFourcc;
    req->src.width = w;
    req->src.height = h;
    req->src.colorMatrix = matrix;
    req->src.chromaSite = 2u;
    req->src.planeAddr[0] = (uint64_t)(uintptr_t)srcYp->data;
    req->src.planePitch[0] = (uint32_t)srcYp->rowBytes;
    req->src.planeRows[0] = h;
    req->src.planeAddr[1] = (uint64_t)(uintptr_t)srcCbCr->data;
    req->src.planePitch[1] = (uint32_t)srcCbCr->rowBytes;
    req->src.planeRows[1] = h >> 1;
    req->dst.fourcc = rgbFourcc;
    req->dst.width = w;
    req->dst.height = h;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)dest->data;
    req->dst.planePitch[0] = (uint32_t)dest->rowBytes;
    req->dst.planeRows[0] = h;
    return true;
}

static inline bool switch_vic_prep_argb_to_420(const SwitchVImageBuffer *src, const SwitchVImageBuffer *destYp,
                                               const SwitchVImageBuffer *destCbCr, const SwitchVImageARGBToYpCbCr *info,
                                               const uint8_t permuteMap[4], uint32_t flags,
                                               SwitchVICUserTransformRequest *req)
{
    if (!src || !destYp || !destCbCr || !info || (flags & ~SWITCH_VIMAGE_FLAG_DO_NOT_TILE))
        return false;
    uint32_t yuvFourcc = 0;
    uint32_t matrix = 0;
    if (!switch_vic_decode_argb_to_ycc(info, &yuvFourcc, &matrix))
        return false;
    const uint32_t rgbFourcc = switch_vic_permute_argb_to_ycc_fourcc(permuteMap);
    if (!rgbFourcc)
        return false;
    if (destYp->width > TEGRA_VIC_MAX_DIM || destYp->height > TEGRA_VIC_MAX_DIM)
        return false;
    const uint32_t w = (uint32_t)destYp->width;
    const uint32_t h = (uint32_t)destYp->height;
    if ((w & 1u) || (h & 1u) || (uint64_t)w * h < SWITCH_VIC_YUV_MIN_PIXELS)
        return false;
    if (src->width < w || src->height < h || destCbCr->width < (w >> 1) || destCbCr->height < (h >> 1))
        return false;

    uint64_t srcSpan = 0;
    uint64_t ySpan = 0;
    uint64_t uvSpan = 0;
    if (!switch_vic_plane_geom_ok(src->data, src->rowBytes, w, h, 4u, true, &srcSpan) ||
        !switch_vic_plane_geom_ok(destYp->data, destYp->rowBytes, w, h, 1u, false, &ySpan) ||
        !switch_vic_plane_geom_ok(destCbCr->data, destCbCr->rowBytes, w >> 1, h >> 1, 2u, false, &uvSpan))
        return false;
    if (switch_vic_bytes_overlap((uintptr_t)destYp->data, ySpan, (uintptr_t)destCbCr->data, uvSpan) ||
        switch_vic_pages_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)destYp->data, ySpan) ||
        switch_vic_pages_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)destCbCr->data, uvSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->src.fourcc = rgbFourcc;
    req->src.width = w;
    req->src.height = h;
    req->src.planeAddr[0] = (uint64_t)(uintptr_t)src->data;
    req->src.planePitch[0] = (uint32_t)src->rowBytes;
    req->src.planeRows[0] = h;
    req->dst.fourcc = yuvFourcc;
    req->dst.width = w;
    req->dst.height = h;
    req->dst.colorMatrix = matrix;
    req->dst.chromaSite = 2u;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)destYp->data;
    req->dst.planePitch[0] = (uint32_t)destYp->rowBytes;
    req->dst.planeRows[0] = h;
    req->dst.planeAddr[1] = (uint64_t)(uintptr_t)destCbCr->data;
    req->dst.planePitch[1] = (uint32_t)destCbCr->rowBytes;
    req->dst.planeRows[1] = h >> 1;
    return true;
}

static inline bool switch_vic_prep_permute(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                           const uint8_t permuteMap[4], SwitchVICUserTransformRequest *req)
{
    uint32_t srcFourcc = 0;
    uint32_t dstFourcc = 0;
    if (!switch_vic_permute_pair_fourcc(permuteMap, &srcFourcc, &dstFourcc))
        return false;
    if (dest->width > TEGRA_VIC_MAX_DIM || dest->height > TEGRA_VIC_MAX_DIM)
        return false;
    const uint32_t w = (uint32_t)dest->width;
    const uint32_t h = (uint32_t)dest->height;
    if ((uint64_t)w * h < SWITCH_VIC_PERMUTE_MIN_PIXELS)
        return false;
    uint64_t srcSpan = 0;
    uint64_t dstSpan = 0;
    if (!switch_vic_plane_geom_ok(src->data, src->rowBytes, w, h, 4u, true, &srcSpan) ||
        !switch_vic_plane_geom_ok(dest->data, dest->rowBytes, w, h, 4u, false, &dstSpan))
        return false;
    if (switch_vic_pages_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)dest->data, dstSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->flags = SWITCH_VIC_USER_NEAREST;
    req->src.fourcc = srcFourcc;
    req->src.width = w;
    req->src.height = h;
    req->src.planeAddr[0] = (uint64_t)(uintptr_t)src->data;
    req->src.planePitch[0] = (uint32_t)src->rowBytes;
    req->src.planeRows[0] = h;
    req->dst.fourcc = dstFourcc;
    req->dst.width = w;
    req->dst.height = h;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)dest->data;
    req->dst.planePitch[0] = (uint32_t)dest->rowBytes;
    req->dst.planeRows[0] = h;
    return true;
}

static inline bool switch_vic_prep_cgblt_copy(int widthBytes, int height, const void *src, void *dst, int srcRowBytes,
                                              int dstRowBytes, SwitchVICUserTransformRequest *req)
{
    if (widthBytes < 8 || (widthBytes & 3) || height < (int)TEGRA_VIC_MIN_DIM || height > (int)TEGRA_VIC_MAX_DIM)
        return false;
    if (srcRowBytes < widthBytes || dstRowBytes < widthBytes || !src || !dst || src == dst)
        return false;
    const uint32_t w = (uint32_t)widthBytes >> 2;
    const uint32_t h = (uint32_t)height;
    if (w < TEGRA_VIC_MIN_DIM || w > TEGRA_VIC_MAX_DIM || (uint64_t)widthBytes * h < SWITCH_VIC_CGBLT_MIN_BYTES)
        return false;
    uint64_t srcSpan = 0;
    uint64_t dstSpan = 0;
    if (!switch_vic_plane_geom_ok(src, (size_t)srcRowBytes, w, h, 4u, true, &srcSpan) ||
        !switch_vic_plane_geom_ok(dst, (size_t)dstRowBytes, w, h, 4u, false, &dstSpan))
        return false;
    if (switch_vic_pages_overlap((uintptr_t)src, srcSpan, (uintptr_t)dst, dstSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->flags = SWITCH_VIC_USER_NEAREST;
    req->src.fourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    req->src.width = w;
    req->src.height = h;
    req->src.planeAddr[0] = (uint64_t)(uintptr_t)src;
    req->src.planePitch[0] = (uint32_t)srcRowBytes;
    req->src.planeRows[0] = h;
    req->dst.fourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    req->dst.width = w;
    req->dst.height = h;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)dst;
    req->dst.planePitch[0] = (uint32_t)dstRowBytes;
    req->dst.planeRows[0] = h;
    return true;
}

static inline bool switch_vic_prep_cgblt_fill(int widthBytes, int height, uint32_t value, void *dst, int dstRowBytes,
                                              SwitchVICUserTransformRequest *req)
{
    if (widthBytes < 8 || (widthBytes & 3) || height < (int)TEGRA_VIC_MIN_DIM || height > (int)TEGRA_VIC_MAX_DIM)
        return false;
    if (dstRowBytes < widthBytes || !dst)
        return false;
    const uint32_t w = (uint32_t)widthBytes >> 2;
    const uint32_t h = (uint32_t)height;
    if (w < TEGRA_VIC_MIN_DIM || w > TEGRA_VIC_MAX_DIM || (uint64_t)widthBytes * h < SWITCH_VIC_CGBLT_MIN_BYTES)
        return false;
    uint64_t dstSpan = 0;
    if (!switch_vic_plane_geom_ok(dst, (size_t)dstRowBytes, w, h, 4u, false, &dstSpan))
        return false;

    switch_vic_zero(req, sizeof(*req));
    req->magic = SWITCH_VIC_USER_ABI_MAGIC;
    req->version = SWITCH_VIC_USER_ABI_VERSION;
    req->flags = SWITCH_VIC_USER_FILL;
    req->fillArgb8 = value;
    req->dst.fourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    req->dst.width = w;
    req->dst.height = h;
    req->dst.planeAddr[0] = (uint64_t)(uintptr_t)dst;
    req->dst.planePitch[0] = (uint32_t)dstRowBytes;
    req->dst.planeRows[0] = h;
    return true;
}

#if defined(__aarch64__) && !defined(__cplusplus)

extern void *dsc_io_service_matching(const char *name);
extern uint32_t dsc_io_service_get_matching_service(uint32_t mainPort, void *matching);
extern int32_t dsc_io_service_open(uint32_t service, uint32_t owningTask, uint32_t type, uint32_t *connect);
extern int32_t dsc_io_object_release(uint32_t object);
extern int32_t dsc_io_service_close(uint32_t connect);
extern int32_t dsc_io_connect_call_method(uint32_t connection, uint32_t selector, const uint64_t *input,
                                          uint32_t inputCnt, const void *inputStruct, size_t inputStructCnt,
                                          uint64_t *output, uint32_t *outputCnt, void *outputStruct,
                                          size_t *outputStructCnt);

static inline uint8_t vic_read_cf_initialized(void)
{
    uint64_t tmp;
    uint32_t val;
    __asm__ volatile("adrp %0, _dsc_cf_initialized@PAGE\n\t"
                     "ldrb %w1, [%0, _dsc_cf_initialized@PAGEOFF]"
                     : "=&r"(tmp), "=r"(val));
    return (uint8_t)val;
}

static inline uint32_t vic_read_mach_task_self(void)
{
    uint64_t tmp;
    uint32_t val;
    __asm__ volatile("adrp %0, _dsc_mach_task_self@PAGE\n\t"
                     "ldr %w1, [%0, _dsc_mach_task_self@PAGEOFF]"
                     : "=&r"(tmp), "=r"(val));
    return val;
}

static inline int vic_submit_transform(const SwitchVICUserTransformRequest *req)
{
    if (!vic_read_cf_initialized())
        return -1;
    void *match = dsc_io_service_matching("AppleM2ScalerCSCDriver");
    if (!match)
        return -1;
    // IOServiceGetMatchingService consumes one reference to `match` even when it returns 0.
    const uint32_t svc = dsc_io_service_get_matching_service(0u, match);
    if (!svc)
        return -1;
    uint32_t conn = 0;
    int32_t kr = dsc_io_service_open(svc, vic_read_mach_task_self(), 0u, &conn);
    dsc_io_object_release(svc);
    if (kr != 0 || !conn)
        return -1;
    kr = dsc_io_connect_call_method(conn, SWITCH_VIC_SEL_USER_TRANSFORM, NULL, 0u, req, sizeof(*req), NULL, NULL, NULL,
                                    NULL);
    dsc_io_service_close(conn);
    return kr == 0 ? 0 : -1;
}

#endif

#endif
