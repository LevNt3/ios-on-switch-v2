#include "src/dsp/dsp.h"
#include "src/dsp/yuv.h"
#include "src/utils/rescaler_utils.h"

#include <stddef.h>

_Static_assert(offsetof(WebPRescaler, y_expand) == 0x04, "WebPRescaler.y_expand");
_Static_assert(offsetof(WebPRescaler, num_channels) == 0x08, "WebPRescaler.num_channels");
_Static_assert(offsetof(WebPRescaler, fy_scale) == 0x10, "WebPRescaler.fy_scale");
_Static_assert(offsetof(WebPRescaler, fxy_scale) == 0x14, "WebPRescaler.fxy_scale");
_Static_assert(offsetof(WebPRescaler, y_accum) == 0x18, "WebPRescaler.y_accum");
_Static_assert(offsetof(WebPRescaler, y_sub) == 0x20, "WebPRescaler.y_sub");
_Static_assert(offsetof(WebPRescaler, dst_width) == 0x34, "WebPRescaler.dst_width");
_Static_assert(offsetof(WebPRescaler, dst_height) == 0x38, "WebPRescaler.dst_height");
_Static_assert(offsetof(WebPRescaler, dst_y) == 0x40, "WebPRescaler.dst_y");
_Static_assert(offsetof(WebPRescaler, dst) == 0x48, "WebPRescaler.dst");
_Static_assert(offsetof(WebPRescaler, irow) == 0x58, "WebPRescaler.irow");
_Static_assert(offsetof(WebPRescaler, frow) == 0x60, "WebPRescaler.frow");

static void switch_convert_argb_to_uv_c(const uint32_t *argb, uint8_t *u, uint8_t *v, int src_width, int do_store)
{
    int uv_width = src_width >> 1;
    for (int i = 0; i < uv_width; i++) {
        uint32_t v0 = argb[2 * i];
        uint32_t v1 = argb[2 * i + 1];
        int r = (int)(((v0 >> 15) & 0x1feu) + ((v1 >> 15) & 0x1feu));
        int g = (int)(((v0 >> 7) & 0x1feu) + ((v1 >> 7) & 0x1feu));
        int b = (int)(((v0 << 1) & 0x1feu) + ((v1 << 1) & 0x1feu));
        int tmp_u = VP8RGBToU(r, g, b, YUV_HALF << 2);
        int tmp_v = VP8RGBToV(r, g, b, YUV_HALF << 2);
        if (do_store) {
            u[i] = (uint8_t)tmp_u;
            v[i] = (uint8_t)tmp_v;
        } else {
            u[i] = (uint8_t)((u[i] + tmp_u + 1) >> 1);
            v[i] = (uint8_t)((v[i] + tmp_v + 1) >> 1);
        }
    }
    if (src_width & 1) {
        uint32_t v0 = argb[2 * uv_width];
        int r = (int)((v0 >> 14) & 0x3fcu);
        int g = (int)((v0 >> 6) & 0x3fcu);
        int b = (int)((v0 << 2) & 0x3fcu);
        int tmp_u = VP8RGBToU(r, g, b, YUV_HALF << 2);
        int tmp_v = VP8RGBToV(r, g, b, YUV_HALF << 2);
        if (do_store) {
            u[uv_width] = (uint8_t)tmp_u;
            v[uv_width] = (uint8_t)tmp_v;
        } else {
            u[uv_width] = (uint8_t)((u[uv_width] + tmp_u + 1) >> 1);
            v[uv_width] = (uint8_t)((v[uv_width] + tmp_v + 1) >> 1);
        }
    }
}

#define WebPConvertARGBToUV_C switch_convert_argb_to_uv_c

#include "alpha_processing_neon_clean.c"
#include "filters_neon_clean.c"
#include "rescaler_neon_clean.c"
#include "upsampling_neon_clean.c"
#include "yuv_neon_clean.c"

void switch_webp_apply_alpha_mul(uint8_t *rgba, int alpha_first, int w, int h, int stride)
{
    ApplyAlphaMultiply_NEON(rgba, alpha_first, w, h, stride);
}

int switch_webp_dispatch_alpha(const uint8_t *alpha, int alpha_stride, int w, int h, uint8_t *dst, int dst_stride)
{
    return DispatchAlpha_NEON(alpha, alpha_stride, w, h, dst, dst_stride);
}

void switch_webp_dispatch_alpha_to_green(const uint8_t *alpha, int alpha_stride, int w, int h, uint32_t *dst,
                                         int dst_stride)
{
    DispatchAlphaToGreen_NEON(alpha, alpha_stride, w, h, dst, dst_stride);
}

int switch_webp_extract_alpha(const uint8_t *argb, int argb_stride, int w, int h, uint8_t *alpha, int alpha_stride)
{
    return ExtractAlpha_NEON(argb, argb_stride, w, h, alpha, alpha_stride);
}

void switch_webp_extract_green(const uint32_t *argb, uint8_t *alpha, int size)
{
    ExtractGreen_NEON(argb, alpha, size);
}

void switch_webp_upsample_rgba(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u,
                               const uint8_t *top_v, const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst,
                               uint8_t *bottom_dst, int len)
{
    UpsampleRgbaLinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_bgra(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u,
                               const uint8_t *top_v, const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst,
                               uint8_t *bottom_dst, int len)
{
    UpsampleBgraLinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_rgb(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u, const uint8_t *top_v,
                              const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst, uint8_t *bottom_dst,
                              int len)
{
    UpsampleRgbLinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_bgr(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u, const uint8_t *top_v,
                              const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst, uint8_t *bottom_dst,
                              int len)
{
    UpsampleBgrLinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_argb(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u,
                               const uint8_t *top_v, const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst,
                               uint8_t *bottom_dst, int len)
{
    UpsampleArgbLinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_rgb565(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u,
                                 const uint8_t *top_v, const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst,
                                 uint8_t *bottom_dst, int len)
{
    UpsampleRgb565LinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_upsample_rgba4444(const uint8_t *top_y, const uint8_t *bottom_y, const uint8_t *top_u,
                                   const uint8_t *top_v, const uint8_t *cur_u, const uint8_t *cur_v, uint8_t *top_dst,
                                   uint8_t *bottom_dst, int len)
{
    UpsampleRgba4444LinePair_NEON(top_y, bottom_y, top_u, top_v, cur_u, cur_v, top_dst, bottom_dst, len);
}

void switch_webp_rescaler_expand(WebPRescaler *wrk)
{
    RescalerExportRowExpand_NEON(wrk);
}

void switch_webp_rescaler_shrink(WebPRescaler *wrk)
{
    RescalerExportRowShrink_NEON(wrk);
}

/* ImageIO's ConvertRGBToY_NEON / ConvertBGRToY_NEON take a 4th 'step' argument
 * (3 for RGB24/BGR24, 4 for RGBX/BGRX, or arbitrary byte stride). */
void switch_webp_convert_rgb_to_y(const uint8_t *rgb, uint8_t *y, int width, int step)
{
    int i = 0;
    if (step == 3) {
        for (; i + 8 <= width; i += 8, rgb += 24) {
            uint8x8x3_t p = vld3_u8(rgb);
            vst1_u8(y + i, ConvertRGBToY_NEON(p.val[0], p.val[1], p.val[2]));
        }
    } else if (step == 4) {
        for (; i + 8 <= width; i += 8, rgb += 32) {
            uint8x8x4_t p = vld4_u8(rgb);
            vst1_u8(y + i, ConvertRGBToY_NEON(p.val[0], p.val[1], p.val[2]));
        }
    }
    for (; i < width; i++, rgb += step) {
        y[i] = (uint8_t)VP8RGBToY(rgb[0], rgb[1], rgb[2], YUV_HALF);
    }
}

void switch_webp_convert_bgr_to_y(const uint8_t *bgr, uint8_t *y, int width, int step)
{
    int i = 0;
    if (step == 3) {
        for (; i + 8 <= width; i += 8, bgr += 24) {
            uint8x8x3_t p = vld3_u8(bgr);
            vst1_u8(y + i, ConvertRGBToY_NEON(p.val[2], p.val[1], p.val[0]));
        }
    } else if (step == 4) {
        for (; i + 8 <= width; i += 8, bgr += 32) {
            uint8x8x4_t p = vld4_u8(bgr);
            vst1_u8(y + i, ConvertRGBToY_NEON(p.val[2], p.val[1], p.val[0]));
        }
    }
    for (; i < width; i++, bgr += step) {
        y[i] = (uint8_t)VP8RGBToY(bgr[2], bgr[1], bgr[0], YUV_HALF);
    }
}

void switch_webp_convert_argb_to_y(const uint32_t *argb, uint8_t *y, int width)
{
    ConvertARGBToY_NEON(argb, y, width);
}

void switch_webp_convert_argb_to_uv(const uint32_t *argb, uint8_t *u, uint8_t *v, int src_width, int do_store)
{
    ConvertARGBToUV_NEON(argb, u, v, src_width, do_store);
}

void switch_webp_convert_rgba32_to_uv(const uint16_t *rgb, uint8_t *u, uint8_t *v, int width)
{
    ConvertRGBA32ToUV_NEON(rgb, u, v, width);
}

void switch_webp_horiz_unfilter(const uint8_t *prev, const uint8_t *in, uint8_t *out, int width)
{
    HorizontalUnfilter_NEON(prev, in, out, width);
}

void switch_webp_vert_unfilter(const uint8_t *prev, const uint8_t *in, uint8_t *out, int width)
{
    VerticalUnfilter_NEON(prev, in, out, width);
}

void switch_webp_horiz_filter(const uint8_t *data, int width, int height, int stride, uint8_t *out)
{
    HorizontalFilter_NEON(data, width, height, stride, out);
}

void switch_webp_vert_filter(const uint8_t *data, int width, int height, int stride, uint8_t *out)
{
    VerticalFilter_NEON(data, width, height, stride, out);
}

void switch_webp_grad_filter(const uint8_t *data, int width, int height, int stride, uint8_t *out)
{
    GradientFilter_NEON(data, width, height, stride, out);
}
