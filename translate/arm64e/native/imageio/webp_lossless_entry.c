#include "src/dsp/dsp.h"
#include "src/dsp/lossless.h"
#include "src/dsp/lossless_common.h"

static inline uint32_t switch_avg2(uint32_t a0, uint32_t a1)
{
    return (((a0 ^ a1) & 0xfefefefeu) >> 1) + (a0 & a1);
}

static inline uint32_t switch_avg3(uint32_t a0, uint32_t a1, uint32_t a2)
{
    return switch_avg2(switch_avg2(a0, a2), a1);
}

static inline uint32_t switch_avg4(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    return switch_avg2(switch_avg2(a0, a1), switch_avg2(a2, a3));
}

static inline int switch_clamp255(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline uint32_t switch_clamped_add_sub_full(uint32_t c0, uint32_t c1, uint32_t c2)
{
    int a = switch_clamp255((int)(c0 >> 24) + (int)(c1 >> 24) - (int)(c2 >> 24));
    int r = switch_clamp255((int)((c0 >> 16) & 0xff) + (int)((c1 >> 16) & 0xff) - (int)((c2 >> 16) & 0xff));
    int g = switch_clamp255((int)((c0 >> 8) & 0xff) + (int)((c1 >> 8) & 0xff) - (int)((c2 >> 8) & 0xff));
    int b = switch_clamp255((int)(c0 & 0xff) + (int)(c1 & 0xff) - (int)(c2 & 0xff));
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t switch_clamped_add_sub_half(uint32_t c0, uint32_t c1, uint32_t c2)
{
    uint32_t ave = switch_avg2(c0, c1);
    int a = switch_clamp255((int)(ave >> 24) + ((int)(ave >> 24) - (int)(c2 >> 24)) / 2);
    int r = switch_clamp255((int)((ave >> 16) & 0xff) + ((int)((ave >> 16) & 0xff) - (int)((c2 >> 16) & 0xff)) / 2);
    int g = switch_clamp255((int)((ave >> 8) & 0xff) + ((int)((ave >> 8) & 0xff) - (int)((c2 >> 8) & 0xff)) / 2);
    int b = switch_clamp255((int)(ave & 0xff) + ((int)(ave & 0xff) - (int)(c2 & 0xff)) / 2);
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline int switch_iabs(int x)
{
    return x < 0 ? -x : x;
}

static inline uint32_t switch_select(uint32_t a, uint32_t b, uint32_t c)
{
    int pa_minus_pb = (switch_iabs((int)(b >> 24) - (int)(c >> 24)) - switch_iabs((int)(a >> 24) - (int)(c >> 24))) +
                      (switch_iabs((int)((b >> 16) & 0xff) - (int)((c >> 16) & 0xff)) -
                       switch_iabs((int)((a >> 16) & 0xff) - (int)((c >> 16) & 0xff))) +
                      (switch_iabs((int)((b >> 8) & 0xff) - (int)((c >> 8) & 0xff)) -
                       switch_iabs((int)((a >> 8) & 0xff) - (int)((c >> 8) & 0xff))) +
                      (switch_iabs((int)(b & 0xff) - (int)(c & 0xff)) - switch_iabs((int)(a & 0xff) - (int)(c & 0xff)));
    return (pa_minus_pb <= 0) ? a : b;
}

static void switch_vp8l_pred_add_c(int mode, const uint32_t *in, const uint32_t *upper, int num_pixels, uint32_t *out)
{
    if (num_pixels <= 0)
        return;
    if (mode == 0) {
        for (int i = 0; i < num_pixels; i++)
            out[i] = VP8LAddPixels(in[i], ARGB_BLACK);
        return;
    }
    uint32_t left = out[-1];
    for (int i = 0; i < num_pixels; i++) {
        uint32_t pred;
        switch (mode) {
        case 1:
            pred = left;
            break;
        case 2:
            pred = upper[i];
            break;
        case 3:
            pred = upper[i + 1];
            break;
        case 4:
            pred = upper[i - 1];
            break;
        case 5:
            pred = switch_avg3(left, upper[i], upper[i + 1]);
            break;
        case 6:
            pred = switch_avg2(left, upper[i - 1]);
            break;
        case 7:
            pred = switch_avg2(left, upper[i]);
            break;
        case 8:
            pred = switch_avg2(upper[i - 1], upper[i]);
            break;
        case 9:
            pred = switch_avg2(upper[i], upper[i + 1]);
            break;
        case 10:
            pred = switch_avg4(left, upper[i - 1], upper[i], upper[i + 1]);
            break;
        case 11:
            pred = switch_select(upper[i], left, upper[i - 1]);
            break;
        case 12:
            pred = switch_clamped_add_sub_full(left, upper[i], upper[i - 1]);
            break;
        default:
            pred = switch_clamped_add_sub_half(left, upper[i], upper[i - 1]);
            break;
        }
        left = VP8LAddPixels(in[i], pred);
        out[i] = left;
    }
}

static void switch_bgra_to_rgba_c(const uint32_t *src, int n, uint8_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint32_t argb = src[i];
        dst[0] = (uint8_t)(argb >> 16);
        dst[1] = (uint8_t)(argb >> 8);
        dst[2] = (uint8_t)argb;
        dst[3] = (uint8_t)(argb >> 24);
        dst += 4;
    }
}

static void switch_bgra_to_bgr_c(const uint32_t *src, int n, uint8_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint32_t argb = src[i];
        dst[0] = (uint8_t)argb;
        dst[1] = (uint8_t)(argb >> 8);
        dst[2] = (uint8_t)(argb >> 16);
        dst += 3;
    }
}

static void switch_bgra_to_rgb_c(const uint32_t *src, int n, uint8_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint32_t argb = src[i];
        dst[0] = (uint8_t)(argb >> 16);
        dst[1] = (uint8_t)(argb >> 8);
        dst[2] = (uint8_t)argb;
        dst += 3;
    }
}

static void switch_add_green_c(const uint32_t *src, int n, uint32_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint32_t argb = src[i];
        uint32_t green = (argb >> 8) & 0xffu;
        uint32_t rb = (argb & 0x00ff00ffu) + ((green << 16) | green);
        dst[i] = (argb & 0xff00ff00u) | (rb & 0x00ff00ffu);
    }
}

static void switch_transform_color_inv_c(const VP8LMultipliers *m, const uint32_t *src, int n, uint32_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint32_t argb = src[i];
        int8_t green = (int8_t)(argb >> 8);
        int r = (int)((argb >> 16) & 0xffu);
        int b = (int)(argb & 0xffu);
        r = (r + (((int)(int8_t)m->green_to_red_ * (int)green) >> 5)) & 0xff;
        b += (((int)(int8_t)m->green_to_blue_ * (int)green) >> 5);
        b += (((int)(int8_t)m->red_to_blue_ * (int)(int8_t)r) >> 5);
        b &= 0xff;
        dst[i] = (argb & 0xff00ff00u) | ((uint32_t)r << 16) | (uint32_t)b;
    }
}

#define VP8LConvertBGRAToRGBA_C     switch_bgra_to_rgba_c
#define VP8LConvertBGRAToBGR_C      switch_bgra_to_bgr_c
#define VP8LConvertBGRAToRGB_C      switch_bgra_to_rgb_c
#define VP8LAddGreenToBlueAndRed_C  switch_add_green_c
#define VP8LTransformColorInverse_C switch_transform_color_inv_c

#include "lossless_neon_clean.c"

uint32_t switch_webp_pred5(const uint32_t *left, const uint32_t *top)
{
    return Predictor5_NEON(left, top);
}

uint32_t switch_webp_pred6(const uint32_t *left, const uint32_t *top)
{
    return Predictor6_NEON(left, top);
}

uint32_t switch_webp_pred7(const uint32_t *left, const uint32_t *top)
{
    return Predictor7_NEON(left, top);
}

uint32_t switch_webp_pred13(const uint32_t *left, const uint32_t *top)
{
    return Predictor13_NEON(left, top);
}

void switch_webp_pred_add0(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd0_NEON(in, upper, n, out);
}

void switch_webp_pred_add1(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd1_NEON(in, upper, n, out);
}

void switch_webp_pred_add2(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd2_NEON(in, upper, n, out);
}

void switch_webp_pred_add3(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd3_NEON(in, upper, n, out);
}

void switch_webp_pred_add4(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd4_NEON(in, upper, n, out);
}

void switch_webp_pred_add5(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd5_NEON(in, upper, n, out);
}

void switch_webp_pred_add6(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd6_NEON(in, upper, n, out);
}

void switch_webp_pred_add7(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd7_NEON(in, upper, n, out);
}

void switch_webp_pred_add8(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd8_NEON(in, upper, n, out);
}

void switch_webp_pred_add9(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd9_NEON(in, upper, n, out);
}

void switch_webp_pred_add10(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd10_NEON(in, upper, n, out);
}

void switch_webp_pred_add11(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd11_NEON(in, upper, n, out);
}

void switch_webp_pred_add12(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd12_NEON(in, upper, n, out);
}

void switch_webp_pred_add13(const uint32_t *in, const uint32_t *upper, int n, uint32_t *out)
{
    PredictorAdd13_NEON(in, upper, n, out);
}

void switch_webp_bgra_to_rgba(const uint32_t *src, int n, uint8_t *dst)
{
    ConvertBGRAToRGBA_NEON(src, n, dst);
}

void switch_webp_bgra_to_bgr(const uint32_t *src, int n, uint8_t *dst)
{
    ConvertBGRAToBGR_NEON(src, n, dst);
}

void switch_webp_bgra_to_rgb(const uint32_t *src, int n, uint8_t *dst)
{
    ConvertBGRAToRGB_NEON(src, n, dst);
}

void switch_webp_add_green(const uint32_t *src, int n, uint32_t *dst)
{
    AddGreenToBlueAndRed_NEON(src, n, dst);
}

void switch_webp_transform_color_inv(const VP8LMultipliers *m, const uint32_t *src, int n, uint32_t *dst)
{
    TransformColorInverse_NEON(m, src, n, dst);
}
