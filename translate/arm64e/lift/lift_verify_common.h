// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64LIFT_VERIFY_COMMON_H
#define SWITCH_A64LIFT_VERIFY_COMMON_H

#include <arm_neon.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "translate/arm64e/lift/lift_jit.h"

namespace a64lift_test {

constexpr const char *kBundlePath = "translate/arm64e/lift/lifted_24B119.a64xsplice";
constexpr int kDiffIters = 10000;

struct ColorMatrix40 {
    uint16_t m[20];
};

static_assert(sizeof(ColorMatrix40) == 40, "ColorMatrix40 must be 40 bytes (x8 sret)");

struct Cmyk4 {
    _Float16 c, m, y, k;
};

static_assert(sizeof(Cmyk4) == 8, "Cmyk4 must be 8-byte HFA");

struct Cmyk5 {
    uint64_t lo;
    uint64_t hi;
};

static_assert(sizeof(Cmyk5) == 16, "Cmyk5 returns in x0,x1");

struct Cmyk4F {
    float c, m, y, k;
};

static_assert(sizeof(Cmyk4F) == 16, "Cmyk4F must be 16-byte HFA");

struct VImageBuf {
    void *data;
    uint64_t height;
    uint64_t width;
    uint64_t rowBytes;
};

struct BenchRow {
    std::string name;
    uint32_t orig_w, fp16_ops, a64x_stubs, a64x_w, opt_w, lift_w;
    double a64x_ns, opt_ns, lift_ns;
    int64_t max_ulp;
    double max_abs;
};

struct LiftFixture : ::testing::Test {
    static inline LoadedBundle *bundle = nullptr;
    static inline std::vector<BenchRow> rows;
    static inline std::set<uint64_t> covered_vas;

    static void SetUpTestSuite()
    {
        rows.clear();
        covered_vas.clear();
        bundle = new LoadedBundle();
        ASSERT_TRUE(bundle->open(kBundlePath)) << kBundlePath;
    }

    static void TearDownTestSuite()
    {
        printf("\n%-36s %4s %4s %5s %5s %5s %5s | %7s %7s %7s | %6s %6s | %5s %7s\n", "function", "orig", "fp16",
               "stubs", "a64x", "opt", "lift", "a64x_ns", "opt_ns", "lift_ns", "x_a64x", "x_opt", "ulp", "max_abs");
        printf(
            "---------------------------------------------------------------------------------------------------------"
            "---------------\n");
        for (const auto &r : rows) {
            printf("%-36s %4u %4u %5u %5u %5u %5u | %7.2f %7.2f %7.2f | %5.2fx %5.2fx | %5lld %7.4f\n", r.name.c_str(),
                   r.orig_w, r.fp16_ops, r.a64x_stubs, r.a64x_w, r.opt_w, r.lift_w, r.a64x_ns, r.opt_ns, r.lift_ns,
                   r.a64x_ns / r.lift_ns, r.opt_ns / r.lift_ns, static_cast<long long>(r.max_ulp), r.max_abs);
        }
        fflush(stdout);
        EXPECT_EQ(covered_vas.size(), bundle->b.nentries) << "every splice bundle entry must be verified";
        delete bundle;
        bundle = nullptr;
    }
};

inline void recordRow(const char *name, const a64lift_spec &sp, const VariantSet &v, const BenchTriple &t,
                      int64_t max_ulp, double max_abs = 0.0)
{
    LiftFixture::covered_vas.insert(sp.va);
    LiftFixture::rows.push_back({name, v.orig_words, v.fp16_ops, v.a64x_stubs, v.a64x_words, v.opt_words, v.lift_words,
                                 t.a64x_ns, t.opt_ns, t.lift_ns, max_ulp, max_abs});
    double x_a64x = t.a64x_ns / t.lift_ns;
    double x_opt = t.opt_ns / t.lift_ns;
    bool size_win = v.lift_words * 100u <= v.opt_words * 80u;
    EXPECT_LT(v.lift_words, v.opt_words) << name << " must emit fewer words than a64opt";
    EXPECT_GE(x_a64x, 1.30) << name << " must beat baseline a64x by >= 1.30x";
    EXPECT_GE(x_opt, 1.20) << name << " must beat a64opt by >= 1.20x";
    EXPECT_TRUE(size_win || x_opt >= 1.25) << name << " must achieve >= 20% size cut or >= 1.25x runtime win vs a64opt";
}

inline void loadSpecAndVariants(const char *short_name, const LoadedBundle &bundle, a64lift_spec &sp, VariantSet &v)
{
    std::string path = std::string("translate/arm64e/lift/specs_24b119/") + short_name + ".lift";
    char err[256] = {};
    ASSERT_TRUE(a64lift_parse_spec(path.c_str(), &sp, err, sizeof(err))) << path << ": " << err;
    ASSERT_TRUE(v.build(sp, bundle)) << short_name;
}

template <typename Fn> struct LoadedFn {
    const char *name = nullptr;
    a64lift_spec sp{};
    VariantSet v;
    Fn nat = nullptr;
    Fn a64x = nullptr;
    Fn opt = nullptr;
    Fn lift = nullptr;

    void load(const char *short_name, const LoadedBundle &bundle)
    {
        name = short_name;
        loadSpecAndVariants(short_name, bundle, sp, v);
        nat = reinterpret_cast<Fn>(v.native_fn);
        a64x = reinterpret_cast<Fn>(v.a64x_fn);
        opt = reinterpret_cast<Fn>(v.opt_fn);
        lift = reinterpret_cast<Fn>(v.lifted_fn);
    }

    template <typename Call> BenchTriple bench(Call &&call, int iters) const
    {
        return bench3NsPerCall(
            [&] {
                call(a64x);
            },
            [&] {
                call(opt);
            },
            [&] {
                call(lift);
            },
            iters);
    }

    void record(const BenchTriple &t, int64_t max_ulp, double max_abs = 0.0) const
    {
        recordRow(name, sp, v, t, max_ulp, max_abs);
    }
};

inline double f16AbsDiff(uint16_t a, uint16_t b)
{
    return std::abs(static_cast<double>(f16ToF32(a)) - static_cast<double>(f16ToF32(b)));
}

inline int64_t sdfPixelMaxDiff(uint32_t a, uint32_t b)
{
    int16_t a0 = static_cast<int16_t>(a & 0xFFFFu), b0 = static_cast<int16_t>(b & 0xFFFFu);
    int8_t a1 = static_cast<int8_t>((a >> 16) & 0xFFu), b1 = static_cast<int8_t>((b >> 16) & 0xFFu);
    int8_t a2 = static_cast<int8_t>((a >> 24) & 0xFFu), b2 = static_cast<int8_t>((b >> 24) & 0xFFu);
    return std::max({std::abs(a0 - b0), std::abs(a1 - b1), std::abs(a2 - b2)});
}

inline uint16_t f32ToF16Bits(float f)
{
    _Float16 h = static_cast<_Float16>(f);
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

inline uint16_t randUnitHalf(uint64_t &rng, float lo, float hi)
{
    return f32ToF16Bits(randFloat(rng, lo, hi));
}

inline float16x4_t makeHalf4(uint64_t &rng, float lo, float hi)
{
    uint16_t raw[4];
    for (int i = 0; i < 4; i++) {
        raw[i] = randUnitHalf(rng, lo, hi);
    }
    float16x4_t out;
    memcpy(&out, raw, sizeof(out));
    return out;
}

inline void fillMatrix(ColorMatrix40 &cm, uint64_t &rng, int mode)
{
    if (mode == 0) {
        memset(&cm, 0, sizeof(cm));
        cm.m[0] = cm.m[5] = cm.m[10] = cm.m[15] = 0x3C00;
        return;
    }
    if (mode == 1) {
        memset(&cm, 0, sizeof(cm));
        cm.m[3] = 0x32CE;
        cm.m[7] = 0x39B9;
        cm.m[11] = 0x2C9F;
        return;
    }
    if (mode == 2) {
        memset(&cm, 0, sizeof(cm));
        cm.m[0] = randHalf(rng, false);
        cm.m[5] = randHalf(rng, false);
        cm.m[10] = randHalf(rng, false);
        cm.m[15] = randHalf(rng, false);
        return;
    }
    for (int i = 0; i < 20; i++) {
        if (mode == 3 && (rng & 3u)) {
            cm.m[i] = (rng & 4u) ? 0x8000u : 0x0000u;
        } else if (mode == 5) {
            cm.m[i] = randUnitHalf(rng, -2.0f, 2.0f);
        } else {
            cm.m[i] = randHalf(rng, mode == 4);
        }
    }
}

inline uint32_t makeUnitSdfPixel(uint64_t &rng)
{
    float ang = randFloat(rng, -3.14159265f, 3.14159265f);
    float r = randFloat(rng, 0.25f, 0.98f);
    int8_t nx = static_cast<int8_t>(std::trunc(r * 126.0f * std::cos(ang)));
    int8_t ny = static_cast<int8_t>(std::trunc(r * 126.0f * std::sin(ang)));
    int16_t d = static_cast<int16_t>(randFloat(rng, -16000.0f, 16000.0f));
    return static_cast<uint32_t>(static_cast<uint16_t>(d)) | (static_cast<uint32_t>(static_cast<uint8_t>(nx)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(ny)) << 24);
}

}  // namespace a64lift_test

#endif /* SWITCH_A64LIFT_VERIFY_COMMON_H */
