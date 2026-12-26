#include <arm_neon.h>
#include <stdint.h>

typedef struct {
    uint32_t offset;
    uint32_t count;
    float weights[];
} cg_resample_filter_t;

enum cg_alpha_layout {
    CG_ALPHA_PLANAR = 0,
    CG_ALPHA_FIRST = 1,
    CG_ALPHA_LAST = 2,
};

static inline float clamp01_cg(float v)
{
    float out = (v < 0.0f) ? 0.0f : v;
    if (v > 1.0f)
        out = 1.0f;
    return out;
}

static inline float32x4_t resample_v4(const float *weights, uint32_t count, const uint16_t *const *src, uint32_t idx)
{
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (uint32_t t = 0; t < count; t++) {
        float w = (float)(__fp16)weights[t];
        float16x4_t s16 = vreinterpret_f16_u16(vld1_u16(src[t] + idx));
        acc = vfmaq_n_f32(acc, vcvt_f32_f16(s16), w);
    }
    return acc;
}

static inline float resample_v1(const float *weights, uint32_t count, const uint16_t *const *src, uint32_t idx)
{
    float acc = 0.0f;
    for (uint32_t t = 0; t < count; t++) {
        float w = (float)(__fp16)weights[t];
        float s = (float)(*(const __fp16 *)(src[t] + idx));
        acc += s * w;
    }
    return acc;
}

static inline uint16_t f32_to_u16(float v)
{
    __fp16 h = (__fp16)v;
    uint16_t bits;
    __builtin_memcpy(&bits, &h, sizeof(bits));
    return bits;
}

static inline __attribute__((always_inline)) void resample_3cpp(const cg_resample_filter_t *filter, uint8_t spp,
                                                                int32_t width, uint16_t **dst,
                                                                const uint16_t *const *src, enum cg_alpha_layout layout)
{
    int32_t total = width * (int32_t)spp;
    if (total < 4)
        return;
    uint32_t limit = (uint32_t)total & ~3u;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];
    uint16_t *alpha_dst = (layout == CG_ALPHA_PLANAR) ? dst[1] : (uint16_t *)0;

    for (uint32_t i = 0; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float c0 = vgetq_lane_f32(v, 0);
        float c1 = vgetq_lane_f32(v, 1);
        float c2 = vgetq_lane_f32(v, 2);
        float c3 = vgetq_lane_f32(v, 3);
        float ma = (layout == CG_ALPHA_FIRST) ? c0 : c3;
        float a = (layout == CG_ALPHA_FIRST) ? c3 : c0;
        if (a > ma)
            ma = a;
        if (c1 > ma)
            ma = c1;
        if (c2 > ma)
            ma = c2;
        if (layout == CG_ALPHA_PLANAR) {
            uint16x4_t h = vreinterpret_u16_f16(vcvt_f16_f32(v));
            out[0] = vget_lane_u16(h, 0);
            out[1] = vget_lane_u16(h, 1);
            out[2] = vget_lane_u16(h, 2);
            out += 3;
            *alpha_dst++ = f32_to_u16(clamp01_cg(ma));
        } else {
            float ca = clamp01_cg(ma);
            v = (layout == CG_ALPHA_FIRST) ? vsetq_lane_f32(ca, v, 0) : vsetq_lane_f32(ca, v, 3);
            vst1_u16(out, vreinterpret_u16_f16(vcvt_f16_f32(v)));
            out += 4;
        }
    }
}

static inline __attribute__((always_inline)) void resample_ncpp(const cg_resample_filter_t *filter, uint8_t spp,
                                                                int32_t width, uint16_t **dst,
                                                                const uint16_t *const *src, enum cg_alpha_layout layout)
{
    uint32_t step = spp;
    int32_t total = width * (int32_t)step;
    if (total <= 0)
        return;
    uint32_t count = filter->count;
    const float *weights = filter->weights;
    uint16_t *out = dst[0];
    uint16_t *alpha_dst = (layout == CG_ALPHA_PLANAR) ? dst[1] : (uint16_t *)0;
    float running_max = 0.0f;
    uint32_t next_end = step;
    uint32_t i = 0;
    uint32_t limit = (uint32_t)total & ~3u;

#define EMIT_SAMPLE(idx_val, fval, hval)                         \
    do {                                                         \
        if (running_max < (fval))                                \
            running_max = (fval);                                \
        if (layout == CG_ALPHA_FIRST)                            \
            out[(idx_val)] = (hval);                             \
        if ((idx_val) + 1 == next_end) {                         \
            uint16_t amax = f32_to_u16(clamp01_cg(running_max)); \
            if (layout == CG_ALPHA_PLANAR)                       \
                *alpha_dst++ = amax;                             \
            else if (layout == CG_ALPHA_FIRST)                   \
                out[(idx_val) + 1 - step] = amax;                \
            else                                                 \
                out[(idx_val)] = amax;                           \
            next_end += step;                                    \
            running_max = 0.0f;                                  \
        } else if (layout == CG_ALPHA_PLANAR) {                  \
            *out++ = (hval);                                     \
        } else if (layout == CG_ALPHA_LAST) {                    \
            out[(idx_val)] = (hval);                             \
        }                                                        \
    } while (0)

    for (; i < limit; i += 4) {
        float32x4_t v = resample_v4(weights, count, src, i);
        float lanes[4];
        vst1q_f32(lanes, v);
        uint16_t h16[4];
        vst1_u16(h16, vreinterpret_u16_f16(vcvt_f16_f32(v)));
        for (uint32_t k = 0; k < 4; k++)
            EMIT_SAMPLE(i + k, lanes[k], h16[k]);
    }
    for (; i < (uint32_t)total; i++) {
        float val = resample_v1(weights, count, src, i);
        EMIT_SAMPLE(i, val, f32_to_u16(val));
    }
#undef EMIT_SAMPLE
}

#define DEFINE_RESAMPLE_FN(name, impl, layout)                                                                      \
    __attribute__((visibility("default"))) void name(const cg_resample_filter_t *filter, void *unused, uint8_t spp, \
                                                     int32_t width, uint16_t **dst, const uint16_t *const *src)     \
    {                                                                                                               \
        (void)unused;                                                                                               \
        impl(filter, spp, width, dst, src, (layout));                                                               \
    }

DEFINE_RESAMPLE_FN(switch_resample_float16_v_3cpp_ap, resample_3cpp, CG_ALPHA_PLANAR)
DEFINE_RESAMPLE_FN(switch_resample_float16_v_3cpp_af, resample_3cpp, CG_ALPHA_FIRST)
DEFINE_RESAMPLE_FN(switch_resample_float16_v_3cpp_al, resample_3cpp, CG_ALPHA_LAST)
DEFINE_RESAMPLE_FN(switch_resample_float16_v_Ncpp_ap, resample_ncpp, CG_ALPHA_PLANAR)
DEFINE_RESAMPLE_FN(switch_resample_float16_v_Ncpp_af, resample_ncpp, CG_ALPHA_FIRST)
DEFINE_RESAMPLE_FN(switch_resample_float16_v_Ncpp_al, resample_ncpp, CG_ALPHA_LAST)
