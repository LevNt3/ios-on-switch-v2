// SPDX-License-Identifier: GPL-2.0-only
#include "translate/arm64e/lift/lift_verify_common.h"

#include <algorithm>

namespace {

using namespace a64lift_test;

TEST_F(LiftFixture, CoreGraphicsCmykBlendModes)
{
    uint64_t rng = 0x55AA33CC11EE7799ull;
    const char *pda_f16_fns[] = {
        "cg_pda_screen_cmykf16",
        "cg_pda_overlay_cmykf16",
        "cg_pda_hardlight_cmykf16",
    };

    for (const char *nm : pda_f16_fns) {
        LoadedFn<Cmyk5 (*)(Cmyk4, float, Cmyk4, float)> fn;
        fn.load(nm, *bundle);

        for (int i = 0; i < kDiffIters; i++) {
            bool special = (i % 16 == 0);
            uint16_t raw_d[4], raw_s[4];
            for (int k = 0; k < 4; k++) {
                raw_d[k] = special ? randHalf(rng, true) : randUnitHalf(rng, 0.0f, 1.0f);
                raw_s[k] = special ? randHalf(rng, true) : randUnitHalf(rng, 0.0f, 1.0f);
            }
            Cmyk4 d{}, s{};
            memcpy(&d, raw_d, sizeof(d));
            memcpy(&s, raw_s, sizeof(s));
            float ad = (i % 8 == 0) ? 1.0f : ((i % 8 == 1) ? 0.0f : randFloat(rng, 0.0f, 1.0f));
            float as = (i % 8 == 2) ? 1.0f : ((i % 8 == 3) ? 0.0f : randFloat(rng, 0.0f, 1.0f));
            Cmyk5 r_nat = fn.nat(d, ad, s, as);
            Cmyk5 r_lift = fn.lift(d, ad, s, as);
            uint16_t n5[5], l5[5];
            memcpy(n5, &r_nat.lo, 8);
            n5[4] = static_cast<uint16_t>(r_nat.hi & 0xFFFFu);
            memcpy(l5, &r_lift.lo, 8);
            l5[4] = static_cast<uint16_t>(r_lift.hi & 0xFFFFu);
            for (int k = 0; k < 5; k++) {
                ASSERT_EQ(ulpDiffF16(n5[k], l5[k]), 0)
                    << nm << " iter=" << i << " k=" << k << " nat=0x" << std::hex << n5[k] << " lift=0x" << l5[k];
            }
        }

        Cmyk4 bd{0.25f16, 0.5f16, 0.75f16, 0.125f16}, bs{0.6f16, 0.3f16, 0.2f16, 0.4f16};
        volatile uint64_t sink = 0;
        auto t = fn.bench(
            [&](auto f) {
                Cmyk5 r = f(bd, 0.8f, bs, 0.6f);
                sink ^= r.lo ^ r.hi;
            },
            100000);
        (void)sink;
        fn.record(t, 0);
    }

    for (const char *nm : {"cg_pda_overlay_cmykf", "cg_pda_hardlight_cmykf"}) {
        LoadedFn<void (*)(float *, Cmyk4F, float, Cmyk4F, float)> fn;
        fn.load(nm, *bundle);

        for (int i = 0; i < kDiffIters; i++) {
            Cmyk4F d{randFloat(rng, 0.0f, 1.0f), randFloat(rng, 0.0f, 1.0f), randFloat(rng, 0.0f, 1.0f),
                     randFloat(rng, 0.0f, 1.0f)};
            Cmyk4F s{randFloat(rng, 0.0f, 1.0f), randFloat(rng, 0.0f, 1.0f), randFloat(rng, 0.0f, 1.0f),
                     randFloat(rng, 0.0f, 1.0f)};
            if (i % 16 == 0) {
                d.c = (i & 32) ? 0.0f : 1.0f;
                s.k = (i & 64) ? -0.0f : 0.5f;
            }
            float ad = (i % 8 == 0) ? 1.0f : ((i % 8 == 1) ? 0.0f : randFloat(rng, 0.0f, 1.0f));
            float as = (i % 8 == 2) ? 1.0f : ((i % 8 == 3) ? 0.0f : randFloat(rng, 0.0f, 1.0f));
            float o_nat[5] = {}, o_lift[5] = {};
            fn.nat(o_nat, d, ad, s, as);
            fn.lift(o_lift, d, ad, s, as);
            for (int k = 0; k < 5; k++) {
                uint32_t ua = 0, ub = 0;
                memcpy(&ua, &o_nat[k], 4);
                memcpy(&ub, &o_lift[k], 4);
                if (std::isnan(o_nat[k]) && std::isnan(o_lift[k])) {
                    continue;
                }
                ASSERT_EQ(ua, ub) << nm << " iter=" << i << " k=" << k;
            }
        }

        Cmyk4F bd{0.25f, 0.5f, 0.75f, 0.125f}, bs{0.6f, 0.3f, 0.2f, 0.4f};
        alignas(16) float out[8] = {};
        auto t = fn.bench(
            [&](auto f) {
                f(out, bd, 0.8f, bs, 0.6f);
            },
            100000);
        fn.record(t, 0);
    }
}

TEST_F(LiftFixture, RenderBoxApplyColorMatrixTileLoop)
{
    uint64_t rng = 0x9876543210FEDCBAull;

    struct TileInner {
        VImageBuf *buf;
        const ColorMatrix40 *mat;
    };

    struct TileCtx {
        TileInner *inner;
        uint64_t width;
        uint64_t height;
        uint64_t tiles_per_row;
    };

    LoadedFn<void (*)(const TileCtx *, uint64_t)> fn;
    fn.load("rb_apply_color_matrix_tile", *bundle);
    int64_t max_ulp_fp64 = 0;
    double max_abs_nat = 0.0;
    for (int i = 0; i < 400; i++) {
        uint16_t pix_orig[8 * 8 * 4], pix_nat[8 * 8 * 4], pix_lift[8 * 8 * 4];
        for (int k = 0; k < 256; k++) {
            pix_orig[k] = randUnitHalf(rng, -2.0f, 2.0f);
        }
        memcpy(pix_nat, pix_orig, sizeof(pix_orig));
        memcpy(pix_lift, pix_orig, sizeof(pix_orig));
        ColorMatrix40 cm{};
        fillMatrix(cm, rng, 5);
        VImageBuf vb_nat{pix_nat, 8, 8, 8 * 8}, vb_lift{pix_lift, 8, 8, 8 * 8};
        TileInner in_nat{&vb_nat, &cm}, in_lift{&vb_lift, &cm};
        TileCtx ctx_nat{&in_nat, 8, 8, 1}, ctx_lift{&in_lift, 8, 8, 1};
        fn.nat(&ctx_nat, 0);
        fn.lift(&ctx_lift, 0);
        for (int p = 0; p < 64; p++) {
            for (int row = 0; row < 4; row++) {
                double acc = static_cast<double>(f16ToF32(cm.m[16 + row]));
                for (int k = 0; k < 4; k++) {
                    acc += static_cast<double>(f16ToF32(cm.m[4 * k + row])) *
                           static_cast<double>(f16ToF32(pix_orig[4 * p + k]));
                }
                uint16_t ref64 = f32ToF16Bits(static_cast<float>(acc));
                int idx = 4 * p + row;
                int64_t d64 = ulpDiffF16(ref64, pix_lift[idx]);
                double abs64 = f16AbsDiff(ref64, pix_lift[idx]);
                max_ulp_fp64 = std::max(max_ulp_fp64, d64);
                ASSERT_TRUE(d64 <= 1 || abs64 <= 2e-4) << "fp64 iter=" << i << " p=" << p << " row=" << row;
                double diff = f16AbsDiff(pix_nat[idx], pix_lift[idx]);
                max_abs_nat = std::max(max_abs_nat, diff);
                ASSERT_LE(diff, 0.025) << "nat iter=" << i << " p=" << p << " row=" << row;
            }
        }
    }
    uint16_t pix0[16 * 16 * 4], pixw[16 * 16 * 4];
    for (int k = 0; k < 16 * 16 * 4; k++) {
        pix0[k] = randUnitHalf(rng, 0.0f, 1.0f);
    }
    ColorMatrix40 cm{};
    fillMatrix(cm, rng, 5);
    VImageBuf vb{pixw, 16, 16, 16 * 8};
    TileInner in{&vb, &cm};
    TileCtx ctx{&in, 16, 16, 1};
    auto t = fn.bench(
        [&](auto f) {
            memcpy(pixw, pix0, sizeof(pix0));
            f(&ctx, 0);
        },
        20000);
    fn.record(t, max_ulp_fp64, max_abs_nat);
}

}  // namespace
