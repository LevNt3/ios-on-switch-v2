// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "vic_offload_common.h"

extern void dsc_cgblt_copy_bytes_orig(int widthBytes, int height, const void *src, void *dst, int srcRowBytes,
                                      int dstRowBytes);
extern void dsc_cgblt_fill_bytes_orig(int widthBytes, int height, uint32_t value, void *dst, int dstRowBytes);

void switch_cgblt_copy_bytes(int widthBytes, int height, const void *src, void *dst, int srcRowBytes, int dstRowBytes)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_cgblt_copy(widthBytes, height, src, dst, srcRowBytes, dstRowBytes, &req) &&
        vic_submit_transform(&req) == 0)
        return;
    dsc_cgblt_copy_bytes_orig(widthBytes, height, src, dst, srcRowBytes, dstRowBytes);
}

void switch_cgblt_fill_bytes(int widthBytes, int height, uint32_t value, void *dst, int dstRowBytes)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_cgblt_fill(widthBytes, height, value, dst, dstRowBytes, &req) &&
        vic_submit_transform(&req) == 0)
        return;
    dsc_cgblt_fill_bytes_orig(widthBytes, height, value, dst, dstRowBytes);
}
