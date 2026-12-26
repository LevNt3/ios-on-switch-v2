#include <arm_neon.h>

#define VPCS __attribute__((aarch64_vector_pcs))

extern void arm_math_sincospi(double x, double *out_sin, double *out_cos);
extern void arm_math_sincospif(float x, float *out_sin, float *out_cos);

#define DECL_D1(op) extern float64x2_t VPCS _ZGVnN2v_##op(float64x2_t x)
#define DECL_F1(op) extern float32x4_t VPCS _ZGVnN4v_##op##f(float32x4_t x)
#define DECL_D2(op) extern float64x2_t VPCS _ZGVnN2vv_##op(float64x2_t x, float64x2_t y)
#define DECL_F2(op) extern float32x4_t VPCS _ZGVnN4vv_##op##f(float32x4_t x, float32x4_t y)

DECL_D1(acos);
DECL_F1(acos);
DECL_D1(acosh);
DECL_F1(acosh);
DECL_D1(asin);
DECL_F1(asin);
DECL_D1(asinh);
DECL_F1(asinh);
DECL_D1(atan);
DECL_F1(atan);
DECL_D2(atan2);
DECL_F2(atan2);
DECL_D1(atanh);
DECL_F1(atanh);
DECL_D1(cbrt);
DECL_F1(cbrt);
DECL_D1(cos);
DECL_F1(cos);
DECL_D1(cosh);
DECL_F1(cosh);
DECL_D1(cospi);
DECL_F1(cospi);
DECL_D1(erf);
DECL_F1(erf);
DECL_D1(erfc);
DECL_F1(erfc);
DECL_D1(exp);
DECL_F1(exp);
DECL_D1(exp10);
DECL_F1(exp10);
DECL_D1(exp2);
DECL_F1(exp2);
DECL_D1(expm1);
DECL_F1(expm1);
DECL_D2(hypot);
DECL_F2(hypot);
DECL_D1(log);
DECL_F1(log);
DECL_D1(log10);
DECL_F1(log10);
DECL_D1(log1p);
DECL_F1(log1p);
DECL_D1(log2);
DECL_F1(log2);
DECL_D2(pow);
DECL_F2(pow);
DECL_D1(sin);
DECL_F1(sin);
DECL_D1(sinh);
DECL_F1(sinh);
DECL_D1(sinpi);
DECL_F1(sinpi);
DECL_D1(tan);
DECL_F1(tan);
DECL_D1(tanh);
DECL_F1(tanh);
DECL_D1(tanpi);
DECL_F1(tanpi);

extern void VPCS _ZGVnN2vl8l8_sincos(float64x2_t x, double *out_sin, double *out_cos);
extern void VPCS _ZGVnN4vl4l4_sincosf(float32x4_t x, float *out_sin, float *out_cos);
extern void VPCS _ZGVnN2vl8l8_sincospi(float64x2_t x, double *out_sin, double *out_cos);
extern void VPCS _ZGVnN4vl4l4_sincospif(float32x4_t x, float *out_sin, float *out_cos);

struct switch_double2 {
    double s;
    double c;
};

struct switch_float2 {
    float s;
    float c;
};

double switch_sin(double x)
{
    return vgetq_lane_f64(_ZGVnN2v_sin(vdupq_n_f64(x)), 0);
}

double switch_cos(double x)
{
    return vgetq_lane_f64(_ZGVnN2v_cos(vdupq_n_f64(x)), 0);
}

struct switch_double2 switch_sincos_stret(double x)
{
    double s[2], c[2];
    _ZGVnN2vl8l8_sincos(vdupq_n_f64(x), s, c);
    return (struct switch_double2){s[0], c[0]};
}

void switch_sincos(double x, double *sinp, double *cosp)
{
    double s[2], c[2];
    _ZGVnN2vl8l8_sincos(vdupq_n_f64(x), s, c);
    *sinp = s[0];
    *cosp = c[0];
}

struct switch_double2 switch_sincospi_stret(double x)
{
    struct switch_double2 r;
    arm_math_sincospi(x, &r.s, &r.c);
    return r;
}

struct switch_float2 switch_sincospif_stret(float x)
{
    struct switch_float2 r;
    arm_math_sincospif(x, &r.s, &r.c);
    return r;
}

float switch_exp10f(float x)
{
    return vgetq_lane_f32(_ZGVnN4v_exp10f(vdupq_n_f32(x)), 0);
}

double switch_hypot(double x, double y)
{
    return vgetq_lane_f64(_ZGVnN2vv_hypot(vdupq_n_f64(x), vdupq_n_f64(y)), 0);
}

float switch_hypotf(float x, float y)
{
    return vgetq_lane_f32(_ZGVnN4vv_hypotf(vdupq_n_f32(x), vdupq_n_f32(y)), 0);
}

/* Apple __simd_*_d2 / _f4 use standard AAPCS64 rather than aarch64_vector_pcs. */
#define WRAP_D1(op)                                  \
    float64x2_t switch_simd_##op##_d2(float64x2_t x) \
    {                                                \
        return _ZGVnN2v_##op(x);                     \
    }

#define WRAP_F1(op)                                  \
    float32x4_t switch_simd_##op##_f4(float32x4_t x) \
    {                                                \
        return _ZGVnN4v_##op##f(x);                  \
    }

#define WRAP_D2(op)                                                 \
    float64x2_t switch_simd_##op##_d2(float64x2_t x, float64x2_t y) \
    {                                                               \
        return _ZGVnN2vv_##op(x, y);                                \
    }

#define WRAP_F2(op)                                                 \
    float32x4_t switch_simd_##op##_f4(float32x4_t x, float32x4_t y) \
    {                                                               \
        return _ZGVnN4vv_##op##f(x, y);                             \
    }

WRAP_D1(acos)
WRAP_F1(acos)
WRAP_D1(acosh)
WRAP_F1(acosh)
WRAP_D1(asin)
WRAP_F1(asin)
WRAP_D1(asinh)
WRAP_F1(asinh)
WRAP_D1(atan)
WRAP_F1(atan)
WRAP_D2(atan2)
WRAP_F2(atan2)
WRAP_D1(atanh)
WRAP_F1(atanh)
WRAP_D1(cbrt)
WRAP_F1(cbrt)
WRAP_D1(cos)
WRAP_F1(cos)
WRAP_D1(cosh)
WRAP_F1(cosh)
WRAP_D1(cospi)
WRAP_F1(cospi)
WRAP_D1(erf)
WRAP_F1(erf)
WRAP_D1(erfc)
WRAP_F1(erfc)
WRAP_D1(exp)
WRAP_F1(exp)
WRAP_D1(exp10)
WRAP_F1(exp10)
WRAP_D1(exp2)
WRAP_F1(exp2)
WRAP_D1(expm1)
WRAP_F1(expm1)
WRAP_D2(hypot)
WRAP_F2(hypot)
WRAP_D1(log)
WRAP_F1(log)
WRAP_D1(log10)
WRAP_F1(log10)
WRAP_D1(log1p)
WRAP_F1(log1p)
WRAP_D1(log2)
WRAP_F1(log2)
WRAP_D2(pow)
WRAP_F2(pow)
WRAP_D1(sin)
WRAP_F1(sin)
WRAP_D1(sinh)
WRAP_F1(sinh)
WRAP_D1(sinpi)
WRAP_F1(sinpi)
WRAP_D1(tan)
WRAP_F1(tan)
WRAP_D1(tanh)
WRAP_F1(tanh)
WRAP_D1(tanpi)
WRAP_F1(tanpi)

void switch_simd_sincos_d2(float64x2_t x, double *sinp, double *cosp)
{
    _ZGVnN2vl8l8_sincos(x, sinp, cosp);
}

void switch_simd_sincos_f4(float32x4_t x, float *sinp, float *cosp)
{
    _ZGVnN4vl4l4_sincosf(x, sinp, cosp);
}

void switch_simd_sincospi_d2(float64x2_t x, double *sinp, double *cosp)
{
    _ZGVnN2vl8l8_sincospi(x, sinp, cosp);
}

void switch_simd_sincospi_f4(float32x4_t x, float *sinp, float *cosp)
{
    _ZGVnN4vl4l4_sincospif(x, sinp, cosp);
}
