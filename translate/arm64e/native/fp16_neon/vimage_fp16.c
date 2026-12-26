#include <arm_neon.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *data;
    size_t height;
    size_t width;
    size_t rowBytes;
} vimage_buf_t;

static inline __attribute__((always_inline)) float32x4_t alpha_scale_pixel(float32x4_t f, bool unpremul)
{
    if (!unpremul)
        return vmulq_laneq_f32(f, f, 3);
    float32x4_t a = vdupq_laneq_f32(f, 3);
    return vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(vdivq_f32(f, a)), vceqzq_f32(a)));
}

static inline __attribute__((always_inline)) long vimage_rgba16f_alpha_op(const vimage_buf_t *src,
                                                                          const vimage_buf_t *dest, bool unpremul)
{
    size_t height = dest->height;
    size_t width = dest->width;
    if (height == 0 || width == 0)
        return 0;

    const uint8_t *src_row = (const uint8_t *)src->data;
    uint8_t *dst_row = (uint8_t *)dest->data;
    size_t src_rb = src->rowBytes;
    size_t dst_rb = dest->rowBytes;
    const uint16x8_t rgb_mask = {0xFFFF, 0xFFFF, 0xFFFF, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0};
    const uint16x4_t rgb_mask4 = {0xFFFF, 0xFFFF, 0xFFFF, 0};

    for (size_t y = 0; y < height; y++) {
        const uint16_t *sp = (const uint16_t *)src_row;
        uint16_t *dp = (uint16_t *)dst_row;
        size_t x = 0;
        for (; x + 4 <= width; x += 4) {
            uint16x8_t raw01 = vld1q_u16(sp);
            uint16x8_t raw23 = vld1q_u16(sp + 8);
            sp += 16;
            float32x4_t f0 = alpha_scale_pixel(vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw01))), unpremul);
            float32x4_t f1 = alpha_scale_pixel(vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw01))), unpremul);
            float32x4_t f2 = alpha_scale_pixel(vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(raw23))), unpremul);
            float32x4_t f3 = alpha_scale_pixel(vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(raw23))), unpremul);
            uint16x8_t out01 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f0)), vreinterpret_u16_f16(vcvt_f16_f32(f1)));
            uint16x8_t out23 =
                vcombine_u16(vreinterpret_u16_f16(vcvt_f16_f32(f2)), vreinterpret_u16_f16(vcvt_f16_f32(f3)));
            // Preserve raw 16-bit alpha lane verbatim (including -0.0 and NaN payloads).
            vst1q_u16(dp, vbslq_u16(rgb_mask, out01, raw01));
            vst1q_u16(dp + 8, vbslq_u16(rgb_mask, out23, raw23));
            dp += 16;
        }
        for (; x < width; x++) {
            uint16x4_t raw = vld1_u16(sp);
            sp += 4;
            float32x4_t f = alpha_scale_pixel(vcvt_f32_f16(vreinterpret_f16_u16(raw)), unpremul);
            vst1_u16(dp, vbsl_u16(rgb_mask4, vreinterpret_u16_f16(vcvt_f16_f32(f)), raw));
            dp += 4;
        }
        src_row += src_rb;
        dst_row += dst_rb;
    }
    return 0;
}

__attribute__((visibility("default"))) long switch_vimage_premultiply_rgba16f(const vimage_buf_t *src,
                                                                              const vimage_buf_t *dest, uint32_t flags)
{
    (void)flags;
    return vimage_rgba16f_alpha_op(src, dest, false);
}

__attribute__((visibility("default"))) long
switch_vimage_unpremultiply_rgba16f(const vimage_buf_t *src, const vimage_buf_t *dest, uint32_t flags)
{
    (void)flags;
    return vimage_rgba16f_alpha_op(src, dest, true);
}
