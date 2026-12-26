// SPDX-License-Identifier: GPL-2.0-only
#include "translate/arm64e/lift/lift_verify_common.h"

#include <algorithm>

namespace {

using namespace a64lift_test;

TEST_F(LiftFixture, BundleIntegrityAndStrictlyArmv80)
{
    ASSERT_GT(bundle->b.nunits, 0u);
    ASSERT_GT(bundle->b.nentries, 0u);
    std::set<uint64_t> seen_vas;
    for (uint32_t ui = 0; ui < bundle->b.nunits; ui++) {
        const a64x_splice_unit &u = bundle->b.units[ui];
        EXPECT_EQ(u.nimports, 0u);
        uint64_t lo = UINT64_MAX, hi = 0;
        for (uint32_t ei = 0; ei < u.nentries; ei++) {
            const a64x_splice_entry &e = bundle->b.entries[u.first_entry + ei];
            EXPECT_TRUE(seen_vas.insert(e.target_va).second) << "duplicate VA 0x" << std::hex << e.target_va;
            lo = std::min(lo, e.target_va);
            hi = std::max(hi, e.target_va);
        }
        EXPECT_LT(hi - lo, 64ull * 1024 * 1024) << "unit VA span exceeds 64 MiB branch window";
        for (uint32_t off = 0; off < u.text_size; off += 4) {
            uint32_t w = readU32(bundle->b.code + u.code_off + off);
            EXPECT_EQ(a64x_classify(w), A64X_OK) << "non-ARMv8.0 word 0x" << std::hex << w;
        }
    }
}

void initMeshPatch(uint8_t *pb, uint8_t *pt, uint8_t *vec, uint64_t &rng, uint32_t vcnt, uint8_t flags, uint8_t mode,
                   bool narrow_bounds)
{
    memset(pb, 0, 128);
    memset(pt, 0, 256);
    memset(vec, 0, 256);
    memcpy(vec + 0x88, &vcnt, 4);
    pb[0x08] = flags;
    pb[0x38] = mode;
    float bounds[4] = {narrow_bounds ? 50.f : -100.f, -100.f, narrow_bounds ? 60.f : 100.f, 100.f};
    memcpy(pb + 0x10, bounds, 16);
    void *vp = vec;
    memcpy(pb + 0x40, &vp, 8);
    for (int off = 0; off < 0x20; off += 4) {
        float fv = randFloat(rng, -4.f, 4.f);
        memcpy(pt + off, &fv, 4);
    }
    for (int off = 0x20; off < 0x40; off += 2) {
        uint16_t h = randUnitHalf(rng, -1.0f, 1.0f);
        memcpy(pt + off, &h, 2);
    }
    for (int off = 0x50; off < 0xD0; off += 2) {
        uint16_t h = randUnitHalf(rng, 0.0f, 1.0f);
        memcpy(pt + off, &h, 2);
    }
}

TEST_F(LiftFixture, RenderBoxColorMatrixMath)
{
    uint64_t rng = 0x123456789ABCDEF1ull;

    {
        LoadedFn<ColorMatrix40 (*)(const ColorMatrix40 *, const ColorMatrix40 *)> fn;
        fn.load("rb_color_matrix_mul", *bundle);
        int64_t max_ulp_fp64 = 0;
        double max_abs_nat = 0.0;
        for (int i = 0; i < kDiffIters; i++) {
            ColorMatrix40 a{}, b{};
            fillMatrix(a, rng, (i < 10) ? (i % 3) : 5);
            fillMatrix(b, rng, (i < 10) ? ((i + 1) % 3) : 5);
            ColorMatrix40 r_nat = fn.nat(&a, &b), r_lift = fn.lift(&a, &b);
            for (int col = 0; col < 5; col++) {
                for (int row = 0; row < 4; row++) {
                    double acc = (col == 4) ? static_cast<double>(f16ToF32(a.m[16 + row])) : 0.0;
                    for (int k = 0; k < 4; k++) {
                        acc += static_cast<double>(f16ToF32(a.m[4 * k + row])) *
                               static_cast<double>(f16ToF32(b.m[4 * col + k]));
                    }
                    uint16_t ref64 = f32ToF16Bits(static_cast<float>(acc));
                    int k = 4 * col + row;
                    int64_t d64 = ulpDiffF16(ref64, r_lift.m[k]);
                    double abs64 = f16AbsDiff(ref64, r_lift.m[k]);
                    max_ulp_fp64 = std::max(max_ulp_fp64, d64);
                    ASSERT_TRUE(d64 <= 1 || abs64 <= 2e-4)
                        << "fp64 iter=" << i << " k=" << k << " d64=" << d64 << " abs64=" << abs64;
                    double diff = f16AbsDiff(r_nat.m[k], r_lift.m[k]);
                    max_abs_nat = std::max(max_abs_nat, diff);
                    ASSERT_LE(diff, 0.025) << "nat iter=" << i << " k=" << k;
                }
            }
        }
        ColorMatrix40 ba{}, bb{}, out{};
        fillMatrix(ba, rng, 5);
        fillMatrix(bb, rng, 5);
        auto t = fn.bench(
            [&](auto f) {
                out = f(&ba, &bb);
            },
            100000);
        (void)out;
        fn.record(t, max_ulp_fp64, max_abs_nat);
    }

    {
        LoadedFn<void (*)(uint16_t *)> fn;
        fn.load("rb_color_convert_from_oklab", *bundle);
        double max_abs = 0.0;
        for (int i = 0; i < kDiffIters; i++) {
            uint16_t a[4] = {randUnitHalf(rng, 0.0f, 1.0f), randUnitHalf(rng, -0.4f, 0.4f),
                             randUnitHalf(rng, -0.4f, 0.4f), 0x3C00};
            if (i < 4) {
                a[0] = (i & 1) ? 0x0000 : 0x3C00;
                a[1] = a[2] = 0x0000;
            }
            uint16_t b[4];
            memcpy(b, a, sizeof(a));
            fn.nat(a);
            fn.lift(b);
            for (int k = 0; k < 4; k++) {
                double diff = f16AbsDiff(a[k], b[k]);
                max_abs = std::max(max_abs, diff);
                ASSERT_LE(diff, 0.025) << "iter=" << i << " k=" << k;
            }
        }
        uint16_t c0[4] = {0x3800, 0x3400, 0x3600, 0x3C00}, c1[4];
        auto t = fn.bench(
            [&](auto f) {
                memcpy(c1, c0, 8);
                f(c1);
            },
            100000);
        fn.record(t, 0, max_abs);
    }

    {
        LoadedFn<void (*)(uint16_t *, int, float16x4_t, float16x4_t, float16x4_t, float16x4_t)> fn;
        fn.load("rb_cubic_iterator_half4_ctor", *bundle);
        int64_t max_ulp_fp64 = 0;
        double max_abs = 0.0;
        for (int i = 0; i < kDiffIters; i++) {
            float16x4_t p0 = makeHalf4(rng, -2.0f, 2.0f), p1 = makeHalf4(rng, -2.0f, 2.0f);
            float16x4_t p2 = makeHalf4(rng, -2.0f, 2.0f), p3 = makeHalf4(rng, -2.0f, 2.0f);
            uint16_t r0[4], r1[4], r2[4], r3[4];
            memcpy(r0, &p0, 8);
            memcpy(r1, &p1, 8);
            memcpy(r2, &p2, 8);
            memcpy(r3, &p3, 8);
            int steps = 1 + static_cast<int>(rng % 64u);
            uint16_t o_nat[16] = {}, o_lift[16] = {};
            fn.nat(o_nat, steps, p0, p1, p2, p3);
            fn.lift(o_lift, steps, p0, p1, p2, p3);
            double dt = 1.0 / static_cast<double>(steps), dt2 = dt * dt, dt3 = dt * dt2;
            for (int lane = 0; lane < 4; lane++) {
                double d0 = f16ToF32(r0[lane]), d1 = f16ToF32(r1[lane]);
                double d2 = f16ToF32(r2[lane]), d3 = f16ToF32(r3[lane]);
                double c1 = 3.0 * (d1 - d0), c2 = 3.0 * (d2 - d1) - c1, c3 = d3 - (d0 + c1 + c2);
                double exp64[4] = {d0, c1 * dt + c2 * dt2 + c3 * dt3, 2.0 * c2 * dt2 + 6.0 * c3 * dt3, 6.0 * c3 * dt3};
                for (int row = 0; row < 4; row++) {
                    int k = 4 * row + lane;
                    uint16_t ref64 = f32ToF16Bits(static_cast<float>(exp64[row]));
                    int64_t du = ulpDiffF16(ref64, o_lift[k]);
                    double abs64 = f16AbsDiff(ref64, o_lift[k]);
                    max_ulp_fp64 = std::max(max_ulp_fp64, du);
                    ASSERT_TRUE(du <= 1 || abs64 <= 2e-4)
                        << "fp64 iter=" << i << " k=" << k << " du=" << du << " abs64=" << abs64;
                    double fa = f16ToF32(o_nat[k]), diff = f16AbsDiff(o_nat[k], o_lift[k]);
                    max_abs = std::max(max_abs, diff);
                    ASSERT_LE(diff, std::max(0.1, 0.02 * std::abs(fa))) << "nat iter=" << i << " k=" << k;
                }
            }
        }
        float16x4_t p0 = makeHalf4(rng, 0.0f, 1.0f), p1 = makeHalf4(rng, 0.0f, 1.0f);
        float16x4_t p2 = makeHalf4(rng, 0.0f, 1.0f), p3 = makeHalf4(rng, 0.0f, 1.0f);
        uint16_t out[16] = {};
        auto t = fn.bench(
            [&](auto f) {
                f(out, 16, p0, p1, p2, p3);
            },
            100000);
        fn.record(t, max_ulp_fp64, max_abs);
    }

    {
        LoadedFn<void (*)(uint16_t *, const ColorMatrix40 *)> fn;
        fn.load("rb_color_mul_assign_matrix", *bundle);
        int64_t max_ulp_fp64 = 0;
        double max_abs_nat = 0.0;
        for (int i = 0; i < kDiffIters; i++) {
            uint16_t c1[8] = {}, c2[8] = {}, orig[8] = {};
            for (int k = 0; k < 4; k++) {
                orig[k] = randUnitHalf(rng, -2.0f, 2.0f);
            }
            orig[6] = static_cast<uint16_t>(i & 1);
            memcpy(c1, orig, sizeof(orig));
            memcpy(c2, orig, sizeof(orig));
            ColorMatrix40 cm{};
            fillMatrix(cm, rng, 5);
            fn.nat(c1, &cm);
            fn.lift(c2, &cm);
            for (int row = 0; row < 4; row++) {
                double acc = static_cast<double>(f16ToF32(cm.m[16 + row]));
                for (int k = 0; k < 4; k++) {
                    acc += static_cast<double>(f16ToF32(cm.m[4 * k + row])) * static_cast<double>(f16ToF32(orig[k]));
                }
                uint16_t ref64 = f32ToF16Bits(static_cast<float>(acc));
                int64_t d64 = ulpDiffF16(ref64, c2[row]);
                max_ulp_fp64 = std::max(max_ulp_fp64, d64);
                ASSERT_LE(d64, 1) << "fp64 iter=" << i << " row=" << row;
                double diff = f16AbsDiff(c1[row], c2[row]);
                max_abs_nat = std::max(max_abs_nat, diff);
                ASSERT_LE(diff, 0.025) << "nat iter=" << i << " row=" << row;
            }
            ASSERT_EQ(memcmp(c1 + 4, c2 + 4, 8), 0);
        }
        uint16_t c0[8] = {0x3800, 0x3900, 0x3A00, 0x3C00, 0, 0, 1, 0}, cw[8];
        ColorMatrix40 cm{};
        fillMatrix(cm, rng, 5);
        auto t = fn.bench(
            [&](auto f) {
                memcpy(cw, c0, 16);
                f(cw, &cm);
            },
            100000);
        fn.record(t, max_ulp_fp64, max_abs_nat);
    }
}

TEST_F(LiftFixture, RenderBoxPredicatesAndMeshGradient)
{
    uint64_t rng = 0xCAFEBABE12345679ull;
    for (const char *nm : {"rb_color_matrix_is_identity", "rb_color_matrix_is_lum_to_alpha"}) {
        LoadedFn<int (*)(const ColorMatrix40 *)> fn;
        fn.load(nm, *bundle);
        for (int i = 0; i < kDiffIters; i++) {
            ColorMatrix40 cm{};
            fillMatrix(cm, rng, i % 6);
            ASSERT_EQ(fn.nat(&cm), fn.lift(&cm)) << nm << " iter=" << i;
        }
        ColorMatrix40 cm{};
        fillMatrix(cm, rng, strcmp(nm, "rb_color_matrix_is_lum_to_alpha") == 0 ? 1 : 0);
        volatile int sink = 0;
        auto t = fn.bench(
            [&](auto f) {
                sink ^= f(&cm);
            },
            100000);
        (void)sink;
        fn.record(t, 0);
    }

    {
        LoadedFn<int (*)(const ColorMatrix40 *, int)> fn;
        fn.load("rb_color_matrix_is_alpha_multiply", *bundle);
        for (int i = 0; i < kDiffIters; i++) {
            ColorMatrix40 cm{};
            fillMatrix(cm, rng, i % 6);
            if (i % 3 == 0) {
                memset(&cm, 0, 24);
            }
            ASSERT_EQ(fn.nat(&cm, i & 1), fn.lift(&cm, i & 1)) << "iter=" << i;
        }
        ColorMatrix40 cm{};
        memset(&cm, 0, sizeof(cm));
        cm.m[15] = 0x3C00;
        volatile int sink = 0;
        auto t = fn.bench(
            [&](auto f) {
                sink ^= f(&cm, 0);
            },
            100000);
        (void)sink;
        fn.record(t, 0);
    }

    {
        LoadedFn<void (*)(uint8_t *, uint8_t *)> fn;
        fn.load("rb_mesh_gradient_commit_patch", *bundle);
        double max_abs = 0.0;
        for (int i = 0; i < kDiffIters; i++) {
            alignas(16) uint8_t pb1[128], pb2[128], pt1[256], pt2[256], vec1[256], vec2[256];
            initMeshPatch(pb1, pt1, vec1, rng, 1u + static_cast<uint32_t>(rng % 4u), static_cast<uint8_t>(rng & 7u),
                          static_cast<uint8_t>(i & 1), i % 10 == 0);
            memcpy(vec2, vec1, sizeof(vec1));
            memcpy(pb2, pb1, sizeof(pb1));
            void *vp2 = vec2;
            memcpy(pb2 + 0x40, &vp2, 8);
            memcpy(pt2, pt1, sizeof(pt1));
            fn.nat(pb1, pt1);
            fn.lift(pb2, pt2);
            ASSERT_EQ(memcmp(pb1, pb2, 0x38), 0) << "pb mismatch iter=" << i;
            ASSERT_EQ(memcmp(vec1, vec2, sizeof(vec1)), 0) << "vec mismatch iter=" << i;
            ASSERT_EQ(memcmp(pt1 + 0x40, pt2 + 0x40, 16), 0) << "bounds mismatch iter=" << i;
            for (int off = 0x50; off < 0xD0; off += 2) {
                uint16_t ha, hb;
                memcpy(&ha, pt1 + off, 2);
                memcpy(&hb, pt2 + off, 2);
                double diff = f16AbsDiff(ha, hb);
                max_abs = std::max(max_abs, diff);
                ASSERT_LE(diff, 0.025) << "iter=" << i << " off=0x" << std::hex << off;
            }
        }
        alignas(16) uint8_t pb0[128], pt0[256], pbw[128], ptw[256], vec0[256];
        initMeshPatch(pb0, pt0, vec0, rng, 1, 7, 1, false);
        auto t = fn.bench(
            [&](auto f) {
                memcpy(pbw, pb0, 128);
                memcpy(ptw, pt0, 256);
                f(pbw, ptw);
            },
            50000);
        fn.record(t, 0, max_abs);
    }
}

TEST_F(LiftFixture, QuartzCoreSdfShaders)
{
    uint64_t rng = 0xFEEDFACECAFE1111ull;

    for (const char *nm : {"ca_sdf_union_blend", "ca_sdf_subtraction_blend"}) {
        LoadedFn<void (*)(uint32_t *, const uint32_t *, const uint32_t *, size_t, const float *)> fn;
        fn.load(nm, *bundle);
        int64_t max_diff = 0;
        for (int i = 0; i < 2000; i++) {
            constexpr size_t kN = 8;
            uint32_t s1[kN], s2[kN], d_nat[kN] = {}, d_lift[kN] = {};
            for (size_t k = 0; k < kN; k++) {
                s1[k] = makeUnitSdfPixel(rng);
                s2[k] = makeUnitSdfPixel(rng);
            }
            float param = 0.05f + randFloat(rng, 0.0f, 1.0f);
            fn.nat(d_nat, s1, s2, kN, &param);
            fn.lift(d_lift, s1, s2, kN, &param);
            for (size_t k = 0; k < kN; k++) {
                int64_t dd = sdfPixelMaxDiff(d_nat[k], d_lift[k]);
                max_diff = std::max(max_diff, dd);
                ASSERT_LE(dd, 24) << nm << " iter=" << i << " k=" << k;
            }
        }
        uint32_t s1[32], s2[32], dst[32];
        for (int k = 0; k < 32; k++) {
            s1[k] = makeUnitSdfPixel(rng);
            s2[k] = makeUnitSdfPixel(rng);
        }
        float param = 0.25f;
        auto t = fn.bench(
            [&](auto f) {
                f(dst, s1, s2, 32, &param);
            },
            20000);
        fn.record(t, max_diff, static_cast<double>(max_diff) / 32768.0);
    }

    for (const char *nm : {"ca_rect_sdf_sampler", "ca_supercircle_sdf_sampler"}) {
        LoadedFn<void (*)(const uint8_t *, uint32_t, uint32_t *, uint32_t)> fn;
        fn.load(nm, *bundle);
        alignas(16) uint8_t sampler[128] = {};
        alignas(16) float pos_arr[16] = {}, step_arr[16] = {}, shape_arr[24] = {};
        void *p_pos = pos_arr, *p_step = step_arr, *p_shape = shape_arr;
        memcpy(sampler + 0x10, &p_pos, 8);
        memcpy(sampler + 0x18, &p_step, 8);
        memcpy(sampler + 0x68, &p_shape, 8);
        int64_t max_diff = 0;
        for (int i = 0; i < 1500; i++) {
            uint32_t idx = 0;
            memcpy(sampler + 0x08, &idx, 4);
            sampler[0x30] = (i & 1) ? 5 : 0;
            float bounds[4] = {-2.f, -2.f, 2.f, 2.f};
            memcpy(sampler + 0x54, bounds, 16);
            pos_arr[8] = randFloat(rng, -1.5f, 1.5f);
            pos_arr[9] = randFloat(rng, -1.5f, 1.5f);
            step_arr[8] = 0.05f;
            step_arr[9] = 0.02f;
            shape_arr[0] = 0.5f + randFloat(rng, 0.1f, 2.0f);
            shape_arr[1] = 0.5f + randFloat(rng, 0.1f, 2.0f);
            shape_arr[3] = randFloat(rng, 0.1f, 1.0f);
            shape_arr[4] = 1.0f;
            shape_arr[5] = 0.0f;
            shape_arr[6] = 0.0f;
            shape_arr[7] = 1.0f;
            shape_arr[8] = randFloat(rng, 0.2f, 1.0f);
            shape_arr[9] = randFloat(rng, 0.2f, 1.0f);
            shape_arr[10] = randFloat(rng, 0.1f, 0.8f);
            uint32_t d_nat[8] = {}, d_lift[8] = {};
            fn.nat(sampler, 8, d_nat, 0);
            fn.lift(sampler, 8, d_lift, 0);
            for (int k = 0; k < 8; k++) {
                int64_t dd = sdfPixelMaxDiff(d_nat[k], d_lift[k]);
                max_diff = std::max(max_diff, dd);
                ASSERT_LE(dd, 4) << nm << " iter=" << i << " k=" << k;
            }
        }
        uint32_t dst[32];
        auto t = fn.bench(
            [&](auto f) {
                f(sampler, 32, dst, 0);
            },
            20000);
        fn.record(t, max_diff, static_cast<double>(max_diff) / 32768.0);
    }
}

}  // namespace
