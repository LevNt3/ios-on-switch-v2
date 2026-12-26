#include <arm_neon.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/arm_routines/arm_routines_24B119.a64xsplice";

struct ArmRoutinesFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

MockMap libmImports()
{
    return {
        {"_expf+0", reinterpret_cast<const void *>(static_cast<float (*)(float)>(expf))},
        {"_frexp+0", reinterpret_cast<const void *>(static_cast<double (*)(double, int *)>(frexp))},
        {"_frexpf+0", reinterpret_cast<const void *>(static_cast<float (*)(float, int *)>(frexpf))},
        {"_ldexp+0", reinterpret_cast<const void *>(static_cast<double (*)(double, int)>(ldexp))},
        {"_ldexpf+0", reinterpret_cast<const void *>(static_cast<float (*)(float, int)>(ldexpf))},
        {"_log+0", reinterpret_cast<const void *>(static_cast<double (*)(double)>(log))},
        {"_logf+0", reinterpret_cast<const void *>(static_cast<float (*)(float)>(logf))},
        {"_tan+0", reinterpret_cast<const void *>(static_cast<double (*)(double)>(tan))},
    };
}

TEST_F(ArmRoutinesFixture, PureArmv80AndCounts)
{
    EXPECT_EQ(b.nunits, 2u);
    EXPECT_EQ(b.nentries, 112u);
    ASSERT_EQ(verifyStrictArmv80(b, false), "");
}

TEST_F(ArmRoutinesFixture, LibcStringDifferential)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "libc_string"));
    auto fn_stpcpy = u.entry<char *(*)(char *, const char *)>("_stpcpy");
    auto fn_strchrnul = u.entry<char *(*)(const char *, int)>("_strchrnul");
    auto fn_strrchr = u.entry<char *(*)(const char *, int)>("_strrchr");
    ASSERT_NE(fn_stpcpy, nullptr);
    ASSERT_NE(fn_strchrnul, nullptr);
    ASSERT_NE(fn_strrchr, nullptr);

    for (size_t len : {0u, 1u, 2u, 7u, 8u, 15u, 16u, 17u, 31u, 32u, 33u, 63u, 64u, 129u, 257u}) {
        for (size_t off : {0u, 1u, 3u, 7u, 15u}) {
            std::vector<char> src(len + 32, 0);
            for (size_t i = 0; i < len; i++)
                src[off + i] = static_cast<char>('a' + (i % 23));
            const char *s = src.data() + off;

            std::vector<char> dst(len + 32, 'Z');
            char *end = fn_stpcpy(dst.data() + off, s);
            EXPECT_EQ(end, dst.data() + off + len);
            EXPECT_EQ(*end, '\0');
            EXPECT_EQ(memcmp(dst.data() + off, s, len + 1), 0);

            EXPECT_EQ(fn_strchrnul(s, '\0'), s + len);
            EXPECT_EQ(fn_strchrnul(s, 'z'), s + len);
            EXPECT_EQ(fn_strrchr(s, '\0'), s + len);
            EXPECT_EQ(fn_strrchr(s, 'z'), nullptr);
            if (len > 0) {
                char ch = s[len / 2];
                const char *first = static_cast<const char *>(memchr(s, ch, len));
                EXPECT_EQ(fn_strchrnul(s, ch), first);
                EXPECT_EQ(fn_strrchr(s, ch), strrchr(s, ch));
                EXPECT_EQ(fn_strrchr(s, s[0]), strrchr(s, s[0]));
                EXPECT_EQ(fn_strrchr(s, s[len - 1]), strrchr(s, s[len - 1]));
            }
        }
    }
}

TEST_F(ArmRoutinesFixture, LibmScalarExtraAccuracy)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "libm_extra", libmImports()));

    struct D2 {
        double s, c;
    };

    struct F2 {
        float s, c;
    };

    auto chkD1 = [&](const char *sym, double (*ref)(double), const std::vector<double> &xs, int64_t max_ulp) {
        auto fn = u.entry<double (*)(double)>(sym);
        ASSERT_NE(fn, nullptr) << sym;
        for (double x : xs)
            EXPECT_LE(ulpDiffD(fn(x), ref(x)), max_ulp) << sym << "(" << x << ")";
    };
    auto chkF1 = [&](const char *sym, float (*ref)(float), const std::vector<float> &xs, int64_t max_ulp) {
        auto fn = u.entry<float (*)(float)>(sym);
        ASSERT_NE(fn, nullptr) << sym;
        for (float x : xs)
            EXPECT_LE(ulpDiffF(fn(x), ref(x)), max_ulp) << sym << "(" << x << ")";
    };

    const std::vector<double> unit_d = {-1.0, -0.75, -0.5, -0.1, -0.0, 0.0, 1e-12, 0.1, 0.5, 0.75, 1.0, 2.0, NAN};
    const std::vector<float> unit_f = {-1.0f, -0.75f, -0.5f, -0.1f, -0.0f, 0.0f, 1e-7f,
                                       0.1f,  0.5f,   0.75f, 1.0f,  2.0f,  NAN};
    const std::vector<double> gen_d = {-50.0, -3.5, -1.0, -0.25, -1e-9,    -0.0,      0.0, 1e-9,
                                       0.25,  1.0,  3.5,  50.0,  INFINITY, -INFINITY, NAN};
    const std::vector<float> gen_f = {-20.0f, -3.5f, -1.0f, -0.25f, -1e-6f,   -0.0f,     0.0f, 1e-6f,
                                      0.25f,  1.0f,  3.5f,  20.0f,  INFINITY, -INFINITY, NAN};
    const std::vector<double> ge1_d = {1.0, 1.0001, 1.5, 2.0, 10.0, 1e6, 0.5, INFINITY, NAN};
    const std::vector<float> ge1_f = {1.0f, 1.0001f, 1.5f, 2.0f, 10.0f, 1e6f, 0.5f, INFINITY, NAN};
    const std::vector<double> gt0_d = {1e-200, 1e-6, 0.5, 1.0, 2.71828, 100.0, 1e100, 0.0, -1.0, INFINITY, NAN};
    const std::vector<double> gt_m1_d = {-0.999, -0.5, -1e-9, 0.0, 1e-9, 0.5, 10.0, 1e20, -1.0, -2.0, INFINITY, NAN};
    const std::vector<float> gt_m1_f = {-0.999f, -0.5f, -1e-6f, 0.0f,  1e-6f,    0.5f,
                                        10.0f,   1e10f, -1.0f,  -2.0f, INFINITY, NAN};

    chkD1("_acos", acos, unit_d, 3);
    chkF1("_acosf", acosf, unit_f, 3);
    chkD1("_acosh", acosh, ge1_d, 4);
    chkF1("_acoshf", acoshf, ge1_f, 4);
    chkD1("_asin", asin, unit_d, 4);
    chkF1("_asinf", asinf, unit_f, 4);
    chkD1("_asinh", asinh, gen_d, 4);
    chkF1("_asinhf", asinhf, gen_f, 4);
    chkD1("_atan", atan, gen_d, 4);
    chkF1("_atanf", atanf, gen_f, 4);
    chkD1("_atanh", atanh, unit_d, 4);
    chkF1("_atanhf", atanhf, unit_f, 4);
    chkD1("_cbrt", cbrt, gen_d, 3);
    chkF1("_cbrtf", cbrtf, gen_f, 3);
    chkD1("_cos", cos, gen_d, 4);
    chkD1("_sin", sin, gen_d, 4);
    chkD1("_cosh", cosh, gen_d, 4);
    chkF1("_coshf", coshf, gen_f, 4);
    chkD1("_sinh", sinh, gen_d, 4);
    chkF1("_sinhf", sinhf, gen_f, 4);
    chkD1("_tanh", tanh, gen_d, 4);
    chkF1("_tanhf", tanhf, gen_f, 4);
    chkF1("_tanf", tanf, gen_f, 4);
    chkD1("_erfc", erfc, gen_d, 4);
    chkF1("_erfcf", erfcf, gen_f, 4);
    chkD1("_expm1", expm1, gen_d, 4);
    chkF1("_expm1f", expm1f, gen_f, 4);
    chkF1("___exp10f", __exp10f, {-30.0f, -1.0f, 0.0f, 1.0f, 10.0f, 38.0f, 40.0f, INFINITY, -INFINITY, NAN}, 4);
    chkD1("_log10", log10, gt0_d, 3);
    chkD1("_log1p", log1p, gt_m1_d, 3);
    chkF1("_log1pf", log1pf, gt_m1_f, 3);
    chkD1("___cospi", __cospi, gen_d, 4);
    chkF1("___cospif", __cospif, gen_f, 4);
    chkD1("___sinpi", __sinpi, gen_d, 4);
    chkF1("___sinpif", __sinpif, gen_f, 4);
    chkD1("___tanpi", __tanpi, {-2.3, -0.75, -0.25, -0.0, 0.0, 0.25, 0.75, 2.3, 10.125, NAN}, 4);
    chkF1("___tanpif", __tanpif, {-2.3f, -0.75f, -0.25f, -0.0f, 0.0f, 0.25f, 0.75f, 2.3f, 10.125f, NAN}, 4);

    auto f_atan2 = u.entry<double (*)(double, double)>("_atan2");
    auto f_atan2f = u.entry<float (*)(float, float)>("_atan2f");
    auto f_hypot = u.entry<double (*)(double, double)>("_hypot");
    auto f_hypotf = u.entry<float (*)(float, float)>("_hypotf");
    ASSERT_NE(f_atan2, nullptr);
    ASSERT_NE(f_atan2f, nullptr);
    ASSERT_NE(f_hypot, nullptr);
    ASSERT_NE(f_hypotf, nullptr);
    const double dinf = static_cast<double>(INFINITY), dnan = static_cast<double>(NAN);
    for (double y : {-3.0, -0.0, 0.0, 1.5, 100.0, dinf, dnan}) {
        for (double x : {-2.0, -0.0, 0.0, 0.5, 100.0, dinf, dnan}) {
            EXPECT_LE(ulpDiffD(f_atan2(y, x), atan2(y, x)), 4);
            EXPECT_LE(ulpDiffF(f_atan2f(static_cast<float>(y), static_cast<float>(x)),
                               atan2f(static_cast<float>(y), static_cast<float>(x))),
                      4);
            EXPECT_LE(ulpDiffD(f_hypot(y, x), hypot(y, x)), 4);
            EXPECT_LE(ulpDiffF(f_hypotf(static_cast<float>(y), static_cast<float>(x)),
                               hypotf(static_cast<float>(y), static_cast<float>(x))),
                      4);
        }
    }

    auto f_sincos = u.entry<void (*)(double, double *, double *)>("___sincos");
    auto f_sincos_st = u.entry<D2 (*)(double)>("___sincos_stret");
    auto f_sincospi = u.entry<void (*)(double, double *, double *)>("___sincospi");
    auto f_sincospi_st = u.entry<D2 (*)(double)>("___sincospi_stret");
    auto f_sincospif = u.entry<void (*)(float, float *, float *)>("___sincospif");
    auto f_sincospif_st = u.entry<F2 (*)(float)>("___sincospif_stret");
    for (double x : gen_d) {
        double s = 0, c = 0;
        f_sincos(x, &s, &c);
        EXPECT_LE(ulpDiffD(s, sin(x)), 4);
        EXPECT_LE(ulpDiffD(c, cos(x)), 4);
        D2 r = f_sincos_st(x);
        EXPECT_LE(ulpDiffD(r.s, sin(x)), 4);
        EXPECT_LE(ulpDiffD(r.c, cos(x)), 4);
        f_sincospi(x, &s, &c);
        EXPECT_LE(ulpDiffD(s, __sinpi(x)), 4);
        EXPECT_LE(ulpDiffD(c, __cospi(x)), 4);
        r = f_sincospi_st(x);
        EXPECT_LE(ulpDiffD(r.s, __sinpi(x)), 4);
        EXPECT_LE(ulpDiffD(r.c, __cospi(x)), 4);
    }
    for (float x : gen_f) {
        float s = 0, c = 0;
        f_sincospif(x, &s, &c);
        EXPECT_LE(ulpDiffF(s, __sinpif(x)), 4);
        EXPECT_LE(ulpDiffF(c, __cospif(x)), 4);
        F2 r = f_sincospif_st(x);
        EXPECT_LE(ulpDiffF(r.s, __sinpif(x)), 4);
        EXPECT_LE(ulpDiffF(r.c, __cospif(x)), 4);
    }
}

TEST_F(ArmRoutinesFixture, LibmSimdVectorAccuracy)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "libm_extra", libmImports()));

    auto chkV1 = [&](const char *base, double (*refD)(double), float (*refF)(float), double x0, double x1) {
        std::string sd = std::string("__simd_") + base + "_d2";
        std::string sf = std::string("__simd_") + base + "_f4";
        auto fd = u.entry<float64x2_t (*)(float64x2_t)>(sd.c_str());
        auto ff = u.entry<float32x4_t (*)(float32x4_t)>(sf.c_str());
        ASSERT_NE(fd, nullptr) << sd;
        ASSERT_NE(ff, nullptr) << sf;
        float64x2_t vd = {x0, x1};
        float64x2_t rd = fd(vd);
        EXPECT_LE(ulpDiffD(vgetq_lane_f64(rd, 0), refD(x0)), 4) << sd << "[0]";
        EXPECT_LE(ulpDiffD(vgetq_lane_f64(rd, 1), refD(x1)), 4) << sd << "[1]";
        float f0 = static_cast<float>(x0), f1 = static_cast<float>(x1);
        float32x4_t vf = {f0, f1, f0, f1};
        float32x4_t rf = ff(vf);
        EXPECT_LE(ulpDiffF(vgetq_lane_f32(rf, 0), refF(f0)), 4) << sf << "[0]";
        EXPECT_LE(ulpDiffF(vgetq_lane_f32(rf, 1), refF(f1)), 4) << sf << "[1]";
    };

    chkV1("acos", acos, acosf, -0.5, 0.75);
    chkV1("acosh", acosh, acoshf, 1.25, 10.0);
    chkV1("asin", asin, asinf, -0.5, 0.75);
    chkV1("asinh", asinh, asinhf, -2.5, 4.0);
    chkV1("atan", atan, atanf, -1.5, 3.0);
    chkV1("atanh", atanh, atanhf, -0.6, 0.8);
    chkV1("cbrt", cbrt, cbrtf, -27.0, 8.5);
    chkV1("cos", cos, cosf, -1.2, 2.5);
    chkV1("cosh", cosh, coshf, -2.0, 3.5);
    chkV1("cospi", __cospi, __cospif, -0.3, 1.7);
    chkV1("erf", erf, erff, -1.5, 2.0);
    chkV1("erfc", erfc, erfcf, -0.5, 2.5);
    chkV1("exp", exp, expf, -3.0, 4.5);
    chkV1("exp10", __exp10, __exp10f, -2.0, 3.5);
    chkV1("exp2", exp2, exp2f, -4.0, 5.5);
    chkV1("expm1", expm1, expm1f, -1e-4, 2.0);
    chkV1("log", log, logf, 0.25, 12.5);
    chkV1("log10", log10, log10f, 0.1, 1000.5);
    chkV1("log1p", log1p, log1pf, -0.25, 5.0);
    chkV1("log2", log2, log2f, 0.5, 32.5);
    chkV1("sin", sin, sinf, -1.2, 2.5);
    chkV1("sinh", sinh, sinhf, -2.0, 3.5);
    chkV1("sinpi", __sinpi, __sinpif, -0.3, 1.7);
    chkV1("tan", tan, tanf, -0.8, 1.1);
    chkV1("tanh", tanh, tanhf, -1.5, 2.0);
    chkV1("tanpi", __tanpi, __tanpif, -0.2, 0.35);

    auto chkV2 = [&](const char *base, double (*refD)(double, double), float (*refF)(float, float)) {
        std::string sd = std::string("__simd_") + base + "_d2";
        std::string sf = std::string("__simd_") + base + "_f4";
        auto fd = u.entry<float64x2_t (*)(float64x2_t, float64x2_t)>(sd.c_str());
        auto ff = u.entry<float32x4_t (*)(float32x4_t, float32x4_t)>(sf.c_str());
        ASSERT_NE(fd, nullptr) << sd;
        ASSERT_NE(ff, nullptr) << sf;
        float64x2_t a = {1.5, 3.25}, c = {2.5, -1.5};
        float64x2_t rd = fd(a, c);
        EXPECT_LE(ulpDiffD(vgetq_lane_f64(rd, 0), refD(1.5, 2.5)), 4) << sd;
        EXPECT_LE(ulpDiffD(vgetq_lane_f64(rd, 1), refD(3.25, -1.5)), 4) << sd;
        float32x4_t af = {1.5f, 3.25f, 0.5f, 2.0f}, cf = {2.5f, -1.5f, 0.75f, 3.0f};
        float32x4_t rf = ff(af, cf);
        for (int i = 0; i < 4; i++)
            EXPECT_LE(ulpDiffF(rf[i], refF(af[i], cf[i])), 4) << sf << "[" << i << "]";
    };
    chkV2("atan2", atan2, atan2f);
    chkV2("hypot", hypot, hypotf);
    chkV2("pow", pow, powf);

    auto sc_d2 = u.entry<void (*)(float64x2_t, double *, double *)>("__simd_sincos_d2");
    auto sc_f4 = u.entry<void (*)(float32x4_t, float *, float *)>("__simd_sincos_f4");
    auto scp_d2 = u.entry<void (*)(float64x2_t, double *, double *)>("__simd_sincospi_d2");
    auto scp_f4 = u.entry<void (*)(float32x4_t, float *, float *)>("__simd_sincospi_f4");
    ASSERT_NE(sc_d2, nullptr);
    ASSERT_NE(sc_f4, nullptr);
    ASSERT_NE(scp_d2, nullptr);
    ASSERT_NE(scp_f4, nullptr);
    double sd[2], cd[2];
    float sf[4], cf[4];
    float64x2_t xd = {-0.7, 2.3};
    float32x4_t xf = {-0.7f, 2.3f, 0.1f, -3.1f};
    sc_d2(xd, sd, cd);
    EXPECT_LE(ulpDiffD(sd[0], sin(-0.7)), 4);
    EXPECT_LE(ulpDiffD(cd[1], cos(2.3)), 4);
    sc_f4(xf, sf, cf);
    for (int i = 0; i < 4; i++) {
        EXPECT_LE(ulpDiffF(sf[i], sinf(xf[i])), 4);
        EXPECT_LE(ulpDiffF(cf[i], cosf(xf[i])), 4);
    }
    scp_d2(xd, sd, cd);
    EXPECT_LE(ulpDiffD(sd[0], __sinpi(-0.7)), 4);
    EXPECT_LE(ulpDiffD(cd[1], __cospi(2.3)), 4);
    scp_f4(xf, sf, cf);
    for (int i = 0; i < 4; i++) {
        EXPECT_LE(ulpDiffF(sf[i], __sinpif(xf[i])), 4);
        EXPECT_LE(ulpDiffF(cf[i], __cospif(xf[i])), 4);
    }
}

}  // namespace
