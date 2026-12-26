#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_FP16_NEON_CG_RGBAF16_OPS_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_FP16_NEON_CG_RGBAF16_OPS_H

#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

#define CG_INV_255 0.003921568859368563f

typedef struct {
    uint32_t flags;       // +0x00
    int32_t width;        // +0x04
    int32_t height;       // +0x08
    int32_t dst_x;        // +0x0c
    int32_t dst_y;        // +0x10
    uint32_t pad_14[2];   // +0x14..0x1b
    int32_t dst_rb;       // +0x1c
    uint32_t pad_20[2];   // +0x20..0x27
    uint16_t *dst_base;   // +0x28
    uint64_t dst_alpha;   // +0x30
    int32_t src_x;        // +0x38
    int32_t src_y;        // +0x3c
    uint32_t pad_40[3];   // +0x40..0x4b
    int32_t src_rb;       // +0x4c
    uint32_t pad_50[2];   // +0x50..0x57
    const uint16_t *src;  // +0x58
    uint64_t src_alpha;   // +0x60
    int32_t mask_x;       // +0x68
    int32_t mask_y;       // +0x6c
    uint32_t pad_70[3];   // +0x70..0x7b
    int32_t mask_rb;      // +0x7c
    uint32_t mask_bpp;    // +0x80
    uint32_t mask_flags;  // +0x84
    const uint8_t *mask;  // +0x88
} cg_blt_op_t;

typedef struct {
    uint8_t flags;              // +0x00 (bits 4..5 non-zero => little-endian)
    uint8_t pad_01[0x37];       // +0x01..0x37
    const int32_t *mode_table;  // +0x38: indexed as [flags & 0xff][src_alpha == 0][dst_alpha == 0]
} cg_blt_depth_t;

static inline float32x4_t load_rgba16f(const uint16_t *p)
{
    return vcvt_f32_f16(vreinterpret_f16_u16(vld1_u16(p)));
}

static inline void store_rgba16f(uint16_t *p, float32x4_t v)
{
    vst1_u16(p, vreinterpret_u16_f16(vcvt_f16_f32(v)));
}

static inline float32x4_t cg_normal_f32(float32x4_t s, float32x4_t d)
{
    float sa = vgetq_lane_f32(s, 3);
    if (!(sa > 0.0f))
        return d;
    if (sa >= 1.0f)
        return s;
    return vfmaq_n_f32(s, d, 1.0f - sa);
}

static inline float32x4_t cg_blend_masked_f32(float32x4_t src, float32x4_t d, float m, uint32_t mode, int has_dst_alpha)
{
    float one_m = 1.0f - m;
    switch (mode) {
    case 0:  // Clear
        return vmulq_n_f32(d, one_m);
    case 1:  // Copy
        return vfmaq_n_f32(vmulq_n_f32(src, m), d, one_m);
    case 2: {  // Normal (SourceOver)
        float32x4_t sm = vmulq_n_f32(src, m);
        float sa = vgetq_lane_f32(sm, 3);
        if (!(sa > 0.0f))
            return d;
        float sa_c = (sa > 1.0f) ? 1.0f : sa;
        return vfmaq_n_f32(sm, d, 1.0f - sa_c);
    }
    case 3: {  // SourceIn
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        return vfmaq_n_f32(vmulq_n_f32(src, m * da), d, one_m);
    }
    case 4: {  // SourceOut
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        return vfmaq_n_f32(vmulq_n_f32(src, m * (1.0f - da)), d, one_m);
    }
    case 5: {  // SourceAtop
        float32x4_t sm = vmulq_n_f32(src, m);
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(sm, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, 1.0f - sa), sm, da);
    }
    case 6: {  // DestOver
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float inv_da = 1.0f - da;
        if (!(inv_da > 0.0f))
            return d;
        if (inv_da > 1.0f)
            inv_da = 1.0f;
        return vfmaq_n_f32(d, vmulq_n_f32(src, m), inv_da);
    }
    case 7: {  // DestIn
        float sa = vgetq_lane_f32(src, 3);
        return vmulq_n_f32(d, m * sa + one_m);
    }
    case 8: {  // DestOut
        float sa = vgetq_lane_f32(src, 3);
        return vmulq_n_f32(d, 1.0f - m * sa);
    }
    case 9: {  // DestAtop
        float32x4_t sm = vmulq_n_f32(src, m);
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(sm, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, one_m + sa), sm, 1.0f - da);
    }
    case 10: {  // XOR
        float32x4_t sm = vmulq_n_f32(src, m);
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(sm, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, 1.0f - sa), sm, 1.0f - da);
    }
    case 11: {  // PlusDarker
        float32x4_t sm = vmulq_n_f32(src, m);
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(sm, 3);
        float out_a = da + sa;
        if (out_a > 1.0f)
            out_a = 1.0f;
        float32x4_t inv_s = vsubq_f32(vdupq_n_f32(sa), sm);
        float32x4_t inv_d = vsubq_f32(vdupq_n_f32(da), d);
        float32x4_t out = vsubq_f32(vdupq_n_f32(out_a), vaddq_f32(inv_s, inv_d));
        return vsetq_lane_f32(out_a, out, 3);
    }
    case 12: {  // PlusLighter
        float32x4_t sm = vmulq_n_f32(src, m);
        float32x4_t out = vaddq_f32(d, sm);
        float out_a = vgetq_lane_f32(out, 3);
        if (out_a > 1.0f)
            out_a = 1.0f;
        return vsetq_lane_f32(out_a, out, 3);
    }
    default:
        return d;
    }
}

static inline float32x4_t cg_blend_unmasked_f32(float32x4_t s, float32x4_t d, uint32_t mode, int has_dst_alpha)
{
    switch (mode) {
    case 0:
        return vdupq_n_f32(0.0f);
    case 1:
        return s;
    case 2:
        return cg_normal_f32(s, d);
    case 3: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        return vmulq_n_f32(s, da);
    }
    case 4: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        return vmulq_n_f32(s, 1.0f - da);
    }
    case 5: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(s, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, 1.0f - sa), s, da);
    }
    case 6: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float inv_da = 1.0f - da;
        if (!(inv_da > 0.0f))
            return d;
        if (inv_da > 1.0f)
            inv_da = 1.0f;
        return vfmaq_n_f32(d, s, inv_da);
    }
    case 7:
        return vmulq_n_f32(d, vgetq_lane_f32(s, 3));
    case 8:
        return vmulq_n_f32(d, 1.0f - vgetq_lane_f32(s, 3));
    case 9: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(s, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, sa), s, 1.0f - da);
    }
    case 10: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(s, 3);
        return vfmaq_n_f32(vmulq_n_f32(d, 1.0f - sa), s, 1.0f - da);
    }
    case 11: {
        float da = has_dst_alpha ? vgetq_lane_f32(d, 3) : 1.0f;
        float sa = vgetq_lane_f32(s, 3);
        float out_a = da + sa;
        if (out_a > 1.0f)
            out_a = 1.0f;
        float32x4_t inv_s = vsubq_f32(vdupq_n_f32(sa), s);
        float32x4_t inv_d = vsubq_f32(vdupq_n_f32(da), d);
        float32x4_t out = vsubq_f32(vdupq_n_f32(out_a), vaddq_f32(inv_s, inv_d));
        return vsetq_lane_f32(out_a, out, 3);
    }
    case 12: {
        float32x4_t out = vaddq_f32(d, s);
        float out_a = vgetq_lane_f32(out, 3);
        if (out_a > 1.0f)
            out_a = 1.0f;
        return vsetq_lane_f32(out_a, out, 3);
    }
    default:
        return d;
    }
}

#endif
