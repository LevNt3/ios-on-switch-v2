// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "vic_offload_common.h"
#include "vic_offload_neon.h"

extern long dsc_vimage_scale_argb8888_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                           void *tempBuffer, uint32_t flags);
extern long dsc_vimage_scale_planar8_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                          void *tempBuffer, uint32_t flags);
extern long dsc_vimage_420_to_argb8888_orig(const SwitchVImageBuffer *srcYp, const SwitchVImageBuffer *srcCbCr,
                                            const SwitchVImageBuffer *dest, const SwitchVImageYpCbCrToARGB *info,
                                            const uint8_t permuteMap[4], uint8_t alpha, uint32_t flags);
extern long dsc_vimage_argb8888_to_420_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *destYp,
                                            const SwitchVImageBuffer *destCbCr, const SwitchVImageARGBToYpCbCr *info,
                                            const uint8_t permuteMap[4], uint32_t flags);
extern long dsc_vimage_permute_argb8888_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                             const uint8_t permuteMap[4], uint32_t flags);
extern long dsc_vimage_bgra8888_to_rgb888_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                               uint32_t flags);
extern long dsc_vimage_rgba8888_to_rgb888_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                               uint32_t flags);
extern long dsc_vimage_argb8888_to_rgb888_orig(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                               uint32_t flags);

long switch_vimage_scale_argb8888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, void *tempBuffer,
                                  uint32_t flags)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_scale(src, dest, flags, TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 4u,
                              SWITCH_VIC_SCALE_ARGB_MIN_PIXELS, &req) &&
        vic_submit_transform(&req) == 0)
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_scale_argb8888_orig(src, dest, tempBuffer, flags);
}

long switch_vimage_scale_planar8(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, void *tempBuffer,
                                 uint32_t flags)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_scale(src, dest, flags, TEGRA_VIC_FOURCC('L', '0', '0', '8'), 1u,
                              SWITCH_VIC_SCALE_PLANAR8_MIN_PIXELS, &req) &&
        vic_submit_transform(&req) == 0)
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_scale_planar8_orig(src, dest, tempBuffer, flags);
}

long switch_vimage_420_to_argb8888(const SwitchVImageBuffer *srcYp, const SwitchVImageBuffer *srcCbCr,
                                   const SwitchVImageBuffer *dest, const SwitchVImageYpCbCrToARGB *info,
                                   const uint8_t permuteMap[4], uint8_t alpha, uint32_t flags)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_420_to_argb(srcYp, srcCbCr, dest, info, permuteMap, alpha, flags, &req) &&
        vic_submit_transform(&req) == 0)
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_420_to_argb8888_orig(srcYp, srcCbCr, dest, info, permuteMap, alpha, flags);
}

long switch_vimage_argb8888_to_420(const SwitchVImageBuffer *src, const SwitchVImageBuffer *destYp,
                                   const SwitchVImageBuffer *destCbCr, const SwitchVImageARGBToYpCbCr *info,
                                   const uint8_t permuteMap[4], uint32_t flags)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_argb_to_420(src, destYp, destCbCr, info, permuteMap, flags, &req) &&
        vic_submit_transform(&req) == 0)
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_argb8888_to_420_orig(src, destYp, destCbCr, info, permuteMap, flags);
}

long switch_vimage_permute_argb8888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                    const uint8_t permuteMap[4], uint32_t flags)
{
    if (!src || !dest || !permuteMap || (flags & ~SWITCH_VIMAGE_FLAG_DO_NOT_TILE))
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);
    if (permuteMap[0] > 3u || permuteMap[1] > 3u || permuteMap[2] > 3u || permuteMap[3] > 3u)
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);
    if (src->width < dest->width || src->height < dest->height)
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);
    const size_t w = (size_t)dest->width;
    const size_t h = (size_t)dest->height;
    if (!w || !h)
        return SWITCH_VIMAGE_NO_ERROR;
    if (!src->data || !dest->data || w > SIZE_MAX / 4u || src->rowBytes < w * 4u || dest->rowBytes < w * 4u)
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);
    if (h > 1u && (src->rowBytes > UINT64_MAX / (h - 1u) || dest->rowBytes > UINT64_MAX / (h - 1u)))
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);

    const uint64_t srcSpan = (uint64_t)src->rowBytes * (h - 1u) + (uint64_t)w * 4u;
    const uint64_t dstSpan = (uint64_t)dest->rowBytes * (h - 1u) + (uint64_t)w * 4u;
    const bool sameInPlace = src->data == dest->data && src->rowBytes == dest->rowBytes;
    if (!sameInPlace && switch_vic_bytes_overlap((uintptr_t)src->data, srcSpan, (uintptr_t)dest->data, dstSpan))
        return dsc_vimage_permute_argb8888_orig(src, dest, permuteMap, flags);

    SwitchVICUserTransformRequest req;
    if (!sameInPlace && switch_vic_prep_permute(src, dest, permuteMap, &req) && vic_submit_transform(&req) == 0)
        return SWITCH_VIMAGE_NO_ERROR;

    switch_vic_neon_permute_argb8888(src, dest, permuteMap);
    return SWITCH_VIMAGE_NO_ERROR;
}

long switch_vimage_bgra8888_to_rgb888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, uint32_t flags)
{
    if (switch_vic_neon_8888_to_rgb888(src, dest, flags, 2u, 1u, 0u))
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_bgra8888_to_rgb888_orig(src, dest, flags);
}

long switch_vimage_rgba8888_to_rgb888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, uint32_t flags)
{
    if (switch_vic_neon_8888_to_rgb888(src, dest, flags, 0u, 1u, 2u))
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_rgba8888_to_rgb888_orig(src, dest, flags);
}

long switch_vimage_argb8888_to_rgb888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, uint32_t flags)
{
    if (switch_vic_neon_8888_to_rgb888(src, dest, flags, 1u, 2u, 3u))
        return SWITCH_VIMAGE_NO_ERROR;
    return dsc_vimage_argb8888_to_rgb888_orig(src, dest, flags);
}
