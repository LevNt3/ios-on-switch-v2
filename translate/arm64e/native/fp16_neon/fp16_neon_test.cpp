#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "translate/arm64e/native/fp16_neon/cg_rgbaf16_ops.h"
#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/fp16_neon/fp16_neon_24B119.a64xsplice";

struct Fp16BundleFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

uint16_t f32ToF16(float x)
{
    __fp16 h = static_cast<__fp16>(x);
    uint16_t u;
    memcpy(&u, &h, sizeof(u));
    return u;
}

float f16ToF32(uint16_t u)
{
    __fp16 h;
    memcpy(&h, &u, sizeof(h));
    return static_cast<float>(h);
}

int f16UlpDiff(uint16_t a, uint16_t b)
{
    float fa = f16ToF32(a), fb = f16ToF32(b);
    if (std::isnan(fa) && std::isnan(fb))
        return 0;
    if (std::isnan(fa) || std::isnan(fb))
        return 9999;
    if (fa == 0.0f && fb == 0.0f)
        return 0;
    auto ordered = [](uint16_t u) -> int32_t {
        return (u & 0x8000u) ? -static_cast<int32_t>(u & 0x7FFFu) : static_cast<int32_t>(u & 0x7FFFu);
    };
    int32_t d = ordered(a) - ordered(b);
    return d < 0 ? -d : d;
}

TEST_F(Fp16BundleFixture, AllCodeAndInplaceWordsAreStrictArmv80)
{
    EXPECT_EQ(b.nunits, 2u);
    EXPECT_EQ(b.nentries, 15u);
    EXPECT_EQ(b.ninplace, 10u);
    EXPECT_EQ(verifyStrictArmv80(b), "");
}

struct VImageBuf {
    void *data;
    size_t height;
    size_t width;
    size_t rowBytes;
};

TEST_F(Fp16BundleFixture, VImagePremultiplyAndUnpremultiplyDifferential)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "vimage_fp16"));
    auto f_pre = u.entryVa<long (*)(const VImageBuf *, const VImageBuf *, uint32_t)>(0x247809808);
    auto f_unpre = u.entryVa<long (*)(const VImageBuf *, const VImageBuf *, uint32_t)>(0x247809a84);
    ASSERT_NE(f_pre, nullptr);
    ASSERT_NE(f_unpre, nullptr);
    // Verify all 6 entries are present
    EXPECT_NE(u.entryVa<void *>(0x24779536c), nullptr);
    EXPECT_NE(u.entryVa<void *>(0x2475d7fac), nullptr);
    EXPECT_NE(u.entryVa<void *>(0x247796e60), nullptr);
    EXPECT_NE(u.entryVa<void *>(0x2475d8040), nullptr);

    // Special values: zero, -0, subnormal, fractional, 1.0, extended Display P3 (>1, <0), NaN
    const uint16_t special[] = {
        0x0000,          0x8000,          0x0001,         0x0007,           0x03FF,
        0x8001,          f32ToF16(0.25f), f32ToF16(0.5f), f32ToF16(0.999f), f32ToF16(1.0f),
        f32ToF16(1.75f), f32ToF16(-0.5f), f32ToF16(3.5f), 0x7E05,
    };
    std::mt19937 rng(0x5A1716Fu);
    std::uniform_real_distribution<float> dist(-1.5f, 2.5f);

    for (size_t width : {1u, 2u, 3u, 4u, 5u, 7u, 15u, 16u, 17u, 63u, 131u}) {
        const size_t height = 3;
        const size_t stride_u16 = width * 4 + 6;  // intentionally unaligned padding between rows
        std::vector<uint16_t> src(height * stride_u16), dst(height * stride_u16), inplace(height * stride_u16);
        for (size_t y = 0; y < height; y++) {
            for (size_t x = 0; x < width; x++) {
                uint16_t *p = &src[y * stride_u16 + x * 4];
                if (y == 0 && x < std::size(special)) {
                    p[0] = special[(x * 3) % std::size(special)];
                    p[1] = special[(x * 3 + 1) % std::size(special)];
                    p[2] = special[(x * 3 + 2) % std::size(special)];
                    p[3] = special[x];
                } else {
                    p[0] = f32ToF16(dist(rng));
                    p[1] = f32ToF16(dist(rng));
                    p[2] = f32ToF16(dist(rng));
                    p[3] = (x % 9 == 0) ? 0x0000u : (x % 9 == 1 ? 0x8000u : f32ToF16(std::abs(dist(rng)) * 0.5f));
                }
            }
        }
        VImageBuf sb{src.data(), height, width, stride_u16 * 2};
        VImageBuf db{dst.data(), height, width, stride_u16 * 2};
        ASSERT_EQ(f_pre(&sb, &db, 0), 0);

        for (size_t y = 0; y < height; y++) {
            for (size_t x = 0; x < width; x++) {
                const uint16_t *s = &src[y * stride_u16 + x * 4];
                const uint16_t *d = &dst[y * stride_u16 + x * 4];
                EXPECT_EQ(d[3], s[3]) << "alpha bit pattern must be preserved verbatim";
                float a = f16ToF32(s[3]);
                for (int c = 0; c < 3; c++) {
                    uint16_t ref = f32ToF16(f16ToF32(s[c]) * a);
                    EXPECT_LE(f16UlpDiff(d[c], ref), 1) << "pre width=" << width << " c=" << c;
                }
            }
        }

        // In-place Unpremultiply test (src == dest)
        inplace = src;
        VImageBuf ib{inplace.data(), height, width, stride_u16 * 2};
        ASSERT_EQ(f_unpre(&ib, &ib, 0), 0);
        for (size_t y = 0; y < height; y++) {
            for (size_t x = 0; x < width; x++) {
                const uint16_t *s = &src[y * stride_u16 + x * 4];
                const uint16_t *d = &inplace[y * stride_u16 + x * 4];
                EXPECT_EQ(d[3], s[3]);
                float a = f16ToF32(s[3]);
                for (int c = 0; c < 3; c++) {
                    uint16_t ref = (a == 0.0f) ? 0u : f32ToF16(f16ToF32(s[c]) / a);
                    EXPECT_LE(f16UlpDiff(d[c], ref), 1) << "unpre width=" << width << " c=" << c;
                }
            }
        }
    }
}

struct CgSlowMocks {
    int constmask = 0, pixelmask = 0, mark_inner = 0;
};

CgSlowMocks g_cg;

extern "C" {
void mockCgConstmaskSlow(const cg_blt_op_t *op, uint32_t mode)
{
    (void)op;
    (void)mode;
    g_cg.constmask++;
}

void mockCgPixelmaskSlow(const cg_blt_depth_t *d, const cg_blt_op_t *op, uint32_t mode)
{
    (void)d;
    (void)op;
    (void)mode;
    g_cg.pixelmask++;
}

int mockCgMarkInnerSlow(const cg_blt_depth_t *const *dp, const cg_blt_op_t *op)
{
    (void)dp;
    (void)op;
    g_cg.mark_inner++;
    return 77;
}
}  // extern "C"

TEST_F(Fp16BundleFixture, CoreGraphicsVerticalResamplersDifferential)
{
    g_cg = {};
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "cg_rgbaf16",
                       {
                           {"0x183bee724", {reinterpret_cast<const void *>(mockCgConstmaskSlow), true}},
                           {"0x183fb9eb0", {reinterpret_cast<const void *>(mockCgPixelmaskSlow), true}},
                           {"0x183b6a78c", {reinterpret_cast<const void *>(mockCgMarkInnerSlow), true}},
                       }));

    struct Filter5 {
        uint32_t offset;
        uint32_t count;
        float weights[5];
    };

    Filter5 f{0, 5, {-0.08f, 0.28f, 0.60f, 0.28f, -0.08f}};  // Lanczos-like negative lobes

    using ResampleFn = void (*)(const Filter5 *, void *, uint8_t, int32_t, uint16_t **, const uint16_t *const *);
    auto r_3ap = u.entryVa<ResampleFn>(0x183f857d4);
    auto r_3af = u.entryVa<ResampleFn>(0x183f85f44);
    auto r_3al = u.entryVa<ResampleFn>(0x183f86258);
    auto r_Nap = u.entryVa<ResampleFn>(0x183f858a8);
    auto r_Naf = u.entryVa<ResampleFn>(0x183f8601c);
    auto r_Nal = u.entryVa<ResampleFn>(0x183f8632c);
    ASSERT_NE(r_3ap, nullptr);
    ASSERT_NE(r_3af, nullptr);
    ASSERT_NE(r_3al, nullptr);
    ASSERT_NE(r_Nap, nullptr);
    ASSERT_NE(r_Naf, nullptr);
    ASSERT_NE(r_Nal, nullptr);

    std::mt19937 rng(0xC06E16F);
    std::uniform_real_distribution<float> dist(-0.5f, 1.5f);
    auto clamp01 = [](float v) {
        float o = (v < 0.0f) ? 0.0f : v;
        return (v > 1.0f) ? 1.0f : o;
    };

    // 3cpp (spp=4) ap / af / al across odd & even widths
    for (int32_t w : {1, 3, 7, 17, 64}) {
        std::vector<uint16_t> rows[5];
        const uint16_t *ptrs[5];
        for (int t = 0; t < 5; t++) {
            rows[t].resize(static_cast<size_t>(w) * 4);
            for (auto &v : rows[t])
                v = f32ToF16(dist(rng));
            ptrs[t] = rows[t].data();
        }
        std::vector<uint16_t> c_ap(w * 3), a_ap(w), o_af(w * 4), o_al(w * 4);
        uint16_t *dst_ap[2] = {c_ap.data(), a_ap.data()};
        uint16_t *dst_af[1] = {o_af.data()};
        uint16_t *dst_al[1] = {o_al.data()};
        r_3ap(&f, nullptr, 4, w, dst_ap, ptrs);
        r_3af(&f, nullptr, 4, w, dst_af, ptrs);
        r_3al(&f, nullptr, 4, w, dst_al, ptrs);

        for (int32_t px = 0; px < w; px++) {
            float ref[4] = {};
            for (int c = 0; c < 4; c++) {
                double acc = 0.0;
                for (int t = 0; t < 5; t++)
                    acc += static_cast<double>(f16ToF32(rows[t][px * 4 + c])) *
                           static_cast<double>(f16ToF32(f32ToF16(f.weights[t])));
                ref[c] = static_cast<float>(acc);
            }
            float m_al = std::max({ref[0], ref[1], ref[2], ref[3]});
            for (int c = 0; c < 3; c++) {
                EXPECT_LE(f16UlpDiff(c_ap[px * 3 + c], f32ToF16(ref[c])), 1);
                EXPECT_LE(f16UlpDiff(o_al[px * 4 + c], f32ToF16(ref[c])), 1);
                EXPECT_LE(f16UlpDiff(o_af[px * 4 + 1 + c], f32ToF16(ref[1 + c])), 1);
            }
            EXPECT_LE(f16UlpDiff(a_ap[px], f32ToF16(clamp01(m_al))), 1);
            EXPECT_LE(f16UlpDiff(o_al[px * 4 + 3], f32ToF16(clamp01(m_al))), 1);
            EXPECT_LE(f16UlpDiff(o_af[px * 4 + 0], f32ToF16(clamp01(m_al))), 1);
        }
    }

    // Ncpp (spp=3 and spp=5, odd widths hitting scalar tail!)
    for (uint8_t spp : {uint8_t{3}, uint8_t{5}}) {
        int32_t w = 7;  // total = 21 or 35 (not divisible by 4!)
        std::vector<uint16_t> rows[5];
        const uint16_t *ptrs[5];
        for (int t = 0; t < 5; t++) {
            rows[t].resize(static_cast<size_t>(w) * spp);
            for (auto &v : rows[t])
                v = f32ToF16(dist(rng));
            ptrs[t] = rows[t].data();
        }
        std::vector<uint16_t> c_ap(w * (spp - 1)), a_ap(w), o_af(w * spp), o_al(w * spp);
        uint16_t *dst_ap[2] = {c_ap.data(), a_ap.data()};
        uint16_t *dst_af[1] = {o_af.data()};
        uint16_t *dst_al[1] = {o_al.data()};
        r_Nap(&f, nullptr, spp, w, dst_ap, ptrs);
        r_Naf(&f, nullptr, spp, w, dst_af, ptrs);
        r_Nal(&f, nullptr, spp, w, dst_al, ptrs);

        for (int32_t px = 0; px < w; px++) {
            float mx = 0.0f;
            for (uint8_t c = 0; c < spp; c++) {
                double acc = 0.0;
                for (int t = 0; t < 5; t++)
                    acc += static_cast<double>(f16ToF32(rows[t][px * spp + c])) *
                           static_cast<double>(f16ToF32(f32ToF16(f.weights[t])));
                float rf = static_cast<float>(acc);
                if (mx < rf)
                    mx = rf;
                if (c < spp - 1) {
                    EXPECT_LE(f16UlpDiff(c_ap[px * (spp - 1) + c], f32ToF16(rf)), 1);
                    EXPECT_LE(f16UlpDiff(o_al[px * spp + c], f32ToF16(rf)), 1);
                }
                if (c > 0)
                    EXPECT_LE(f16UlpDiff(o_af[px * spp + c], f32ToF16(rf)), 1);
            }
            uint16_t ref_a = f32ToF16(clamp01(mx));
            EXPECT_LE(f16UlpDiff(a_ap[px], ref_a), 1);
            EXPECT_LE(f16UlpDiff(o_af[px * spp + 0], ref_a), 1);
            EXPECT_LE(f16UlpDiff(o_al[px * spp + spp - 1], ref_a), 1);
        }
    }
}

void refBlendPixel(const float s[4], const float d[4], float m, uint32_t mode, bool dst_has_alpha, float out[4])
{
    float one_m = 1.0f - m;
    float da = dst_has_alpha ? d[3] : 1.0f;
    for (int i = 0; i < 4; i++)
        out[i] = d[i];
    if (m == 0.0f)
        return;
    switch (mode) {
    case 0:
        for (int i = 0; i < 4; i++)
            out[i] = d[i] * one_m;
        break;
    case 1:
        for (int i = 0; i < 4; i++)
            out[i] = s[i] * m + d[i] * one_m;
        break;
    case 2: {
        float sm[4] = {s[0] * m, s[1] * m, s[2] * m, s[3] * m};
        if (!(sm[3] > 0.0f))
            return;
        float sa = std::min(1.0f, sm[3]);
        for (int i = 0; i < 4; i++)
            out[i] = sm[i] + d[i] * (1.0f - sa);
        break;
    }
    case 3:
        for (int i = 0; i < 4; i++)
            out[i] = s[i] * (m * da) + d[i] * one_m;
        break;
    case 4:
        for (int i = 0; i < 4; i++)
            out[i] = s[i] * (m * (1.0f - da)) + d[i] * one_m;
        break;
    case 5: {
        float sa = s[3] * m;
        for (int i = 0; i < 4; i++)
            out[i] = (s[i] * m) * da + d[i] * (1.0f - sa);
        break;
    }
    case 6: {
        float inv_da = 1.0f - da;
        if (!(inv_da > 0.0f))
            return;
        inv_da = std::min(1.0f, inv_da);
        for (int i = 0; i < 4; i++)
            out[i] = d[i] + (s[i] * m) * inv_da;
        break;
    }
    case 7:
        for (int i = 0; i < 4; i++)
            out[i] = d[i] * (m * s[3] + one_m);
        break;
    case 8:
        for (int i = 0; i < 4; i++)
            out[i] = d[i] * (1.0f - m * s[3]);
        break;
    case 9: {
        float sa = s[3] * m;
        for (int i = 0; i < 4; i++)
            out[i] = d[i] * (one_m + sa) + (s[i] * m) * (1.0f - da);
        break;
    }
    case 10: {
        float sa = s[3] * m;
        for (int i = 0; i < 4; i++)
            out[i] = d[i] * (1.0f - sa) + (s[i] * m) * (1.0f - da);
        break;
    }
    case 11: {
        float sm[4] = {s[0] * m, s[1] * m, s[2] * m, s[3] * m};
        float oa = std::min(1.0f, da + sm[3]);
        for (int i = 0; i < 3; i++)
            out[i] = oa - ((sm[3] - sm[i]) + (da - d[i]));
        out[3] = oa;
        break;
    }
    case 12:
        for (int i = 0; i < 3; i++)
            out[i] = d[i] + s[i] * m;
        out[3] = std::min(1.0f, d[3] + s[3] * m);
        break;
    }
}

TEST_F(Fp16BundleFixture, CoreGraphicsCompositingDifferentialAndBenchmark)
{
    g_cg = {};
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "cg_rgbaf16",
                       {
                           {"0x183bee724", {reinterpret_cast<const void *>(mockCgConstmaskSlow), true}},
                           {"0x183fb9eb0", {reinterpret_cast<const void *>(mockCgPixelmaskSlow), true}},
                           {"0x183b6a78c", {reinterpret_cast<const void *>(mockCgMarkInnerSlow), true}},
                       }));

    auto f_constmask = u.entryVa<void (*)(const cg_blt_op_t *, uint32_t)>(0x183bee720);
    auto f_pixelmask = u.entryVa<void (*)(const cg_blt_depth_t *, const cg_blt_op_t *, uint32_t)>(0x183fb9eac);
    auto f_mark_inner = u.entryVa<int (*)(const cg_blt_depth_t *const *, const cg_blt_op_t *)>(0x183b6a788);
    ASSERT_NE(f_constmask, nullptr);
    ASSERT_NE(f_pixelmask, nullptr);
    ASSERT_NE(f_mark_inner, nullptr);

    std::mt19937 rng(0xB1716F00u);
    std::uniform_real_distribution<float> cdist(-0.4f, 1.8f);  // Extended Display P3 range
    std::uniform_real_distribution<float> adist(0.0f, 1.0f);

    int32_t mode_table[128] = {};
    for (int m = 0; m < 32; m++)
        for (int k = 0; k < 4; k++)
            mode_table[m * 4 + k] = m;
    cg_blt_depth_t depth{};
    depth.flags = 0x10;  // little-endian
    depth.mode_table = mode_table;
    const cg_blt_depth_t *depth_ptr = &depth;

    // Differential test across modes 0..12, odd widths, alpha=0/1/fractional, mask=0/255/partial
    const int32_t w = 37, h = 3;
    std::vector<uint16_t> dst_init(w * h * 4), src_img(w * h * 4), dst_buf(w * h * 4);
    std::vector<uint8_t> mask_buf(w * h);
    for (int i = 0; i < w * h; i++) {
        dst_init[i * 4 + 0] = f32ToF16(cdist(rng));
        dst_init[i * 4 + 1] = f32ToF16(cdist(rng));
        dst_init[i * 4 + 2] = f32ToF16(cdist(rng));
        dst_init[i * 4 + 3] = (i % 7 == 0) ? f32ToF16(0.0f) : (i % 7 == 1 ? f32ToF16(1.0f) : f32ToF16(adist(rng)));
        src_img[i * 4 + 0] = f32ToF16(cdist(rng));
        src_img[i * 4 + 1] = f32ToF16(cdist(rng));
        src_img[i * 4 + 2] = f32ToF16(cdist(rng));
        src_img[i * 4 + 3] = (i % 5 == 0) ? f32ToF16(0.0f) : (i % 5 == 1 ? f32ToF16(1.0f) : f32ToF16(adist(rng)));
        mask_buf[i] = (i % 6 == 0) ? 0u : (i % 6 == 1 ? 255u : static_cast<uint8_t>((i * 53 + 17) & 0xFF));
    }
    uint16_t const_color[4] = {f32ToF16(0.85f), f32ToF16(-0.15f), f32ToF16(1.35f), f32ToF16(0.65f)};

    for (uint32_t mode = 0; mode <= 12; mode++) {
        // 1. constmask
        dst_buf = dst_init;
        cg_blt_op_t op{};
        op.flags = mode | 0x400u;
        op.width = w;
        op.height = h;
        op.dst_rb = w * 8;
        op.dst_base = dst_buf.data();
        op.dst_alpha = 1;
        op.src = const_color;
        op.src_alpha = 1;
        op.mask_rb = w;
        op.mask_bpp = 8;
        op.mask = mask_buf.data();
        f_constmask(&op, mode);
        float cs[4] = {f16ToF32(const_color[0]), f16ToF32(const_color[1]), f16ToF32(const_color[2]),
                       f16ToF32(const_color[3])};
        for (int i = 0; i < w * h; i++) {
            float df[4] = {f16ToF32(dst_init[i * 4 + 0]), f16ToF32(dst_init[i * 4 + 1]), f16ToF32(dst_init[i * 4 + 2]),
                           f16ToF32(dst_init[i * 4 + 3])};
            float ref[4];
            refBlendPixel(cs, df, static_cast<float>(mask_buf[i]) * CG_INV_255, mode, true, ref);
            for (int c = 0; c < 4; c++)
                EXPECT_LE(f16UlpDiff(dst_buf[i * 4 + c], f32ToF16(ref[c])), 1)
                    << "constmask mode=" << mode << " px=" << i << " c=" << c;
        }

        // 2. pixelmask
        dst_buf = dst_init;
        op.flags = mode | 0x100u;
        op.src = src_img.data();
        op.src_rb = w * 8;
        f_pixelmask(&depth, &op, mode);
        for (int i = 0; i < w * h; i++) {
            float sf[4] = {f16ToF32(src_img[i * 4 + 0]), f16ToF32(src_img[i * 4 + 1]), f16ToF32(src_img[i * 4 + 2]),
                           f16ToF32(src_img[i * 4 + 3])};
            float df[4] = {f16ToF32(dst_init[i * 4 + 0]), f16ToF32(dst_init[i * 4 + 1]), f16ToF32(dst_init[i * 4 + 2]),
                           f16ToF32(dst_init[i * 4 + 3])};
            float ref[4];
            refBlendPixel(sf, df, static_cast<float>(mask_buf[i]) * CG_INV_255, mode, true, ref);
            for (int c = 0; c < 4; c++)
                EXPECT_LE(f16UlpDiff(dst_buf[i * 4 + c], f32ToF16(ref[c])), 1)
                    << "pixelmask mode=" << mode << " px=" << i << " c=" << c;
        }

        // 3. mark_inner (no-mask image blit)
        dst_buf = dst_init;
        op.mask = nullptr;
        EXPECT_EQ(f_mark_inner(&depth_ptr, &op), 1);
        for (int i = 0; i < w * h; i++) {
            float sf[4] = {f16ToF32(src_img[i * 4 + 0]), f16ToF32(src_img[i * 4 + 1]), f16ToF32(src_img[i * 4 + 2]),
                           f16ToF32(src_img[i * 4 + 3])};
            float df[4] = {f16ToF32(dst_init[i * 4 + 0]), f16ToF32(dst_init[i * 4 + 1]), f16ToF32(dst_init[i * 4 + 2]),
                           f16ToF32(dst_init[i * 4 + 3])};
            float ref[4];
            refBlendPixel(sf, df, 1.0f, mode, true, ref);
            for (int c = 0; c < 4; c++)
                EXPECT_LE(f16UlpDiff(dst_buf[i * 4 + c], f32ToF16(ref[c])), 1)
                    << "mark_inner img mode=" << mode << " px=" << i << " c=" << c;
        }
    }

    // Verify slow-path fallback triggers cleanly for unsupported modes / big-endian / overlap
    cg_blt_op_t slow_op{};
    slow_op.flags = 15 | 0x100u;
    slow_op.width = 4;
    slow_op.height = 1;
    slow_op.dst_rb = 32;
    slow_op.src_rb = 32;
    slow_op.mask_rb = 4;
    slow_op.dst_base = dst_buf.data();
    slow_op.src = src_img.data();
    slow_op.mask = mask_buf.data();
    f_constmask(&slow_op, 15);
    EXPECT_EQ(g_cg.constmask, 1);
    f_pixelmask(&depth, &slow_op, 15);
    EXPECT_EQ(g_cg.pixelmask, 1);
    depth.flags = 0;  // big-endian -> slow
    f_pixelmask(&depth, &slow_op, 2);
    EXPECT_EQ(g_cg.pixelmask, 2);
    depth.flags = 0x10;
    EXPECT_EQ(f_mark_inner(&depth_ptr, &slow_op), 77);
    EXPECT_EQ(g_cg.mark_inner, 1);
    slow_op.flags = 28 | 0x100u;
    EXPECT_EQ(f_mark_inner(&depth_ptr, &slow_op), -1);

    // Apple Silicon timing benchmark: 256x256 RGBA16F tile x 100 iterations (~6.55M pixels)
    LoadedUnit uv;
    ASSERT_TRUE(uv.load(b, "vimage_fp16"));
    auto f_pre = uv.entryVa<long (*)(const VImageBuf *, const VImageBuf *, uint32_t)>(0x247809808);
    auto f_unpre = uv.entryVa<long (*)(const VImageBuf *, const VImageBuf *, uint32_t)>(0x247809a84);
    const int32_t bw = 256, bh = 256, iters = 100;
    std::vector<uint16_t> bsrc(bw * bh * 4, f32ToF16(0.5f)), bdst(bw * bh * 4, f32ToF16(0.25f));
    std::vector<uint8_t> bmask(bw * bh, 180u);
    VImageBuf vsb{bsrc.data(), bh, bw, bw * 8}, vdb{bdst.data(), bh, bw, bw * 8};
    cg_blt_op_t bop{};
    bop.flags = 2 | 0x100u;
    bop.width = bw;
    bop.height = bh;
    bop.dst_rb = bw * 8;
    bop.src_rb = bw * 8;
    bop.mask_rb = bw;
    bop.dst_base = bdst.data();
    bop.dst_alpha = 1;
    bop.src = bsrc.data();
    bop.src_alpha = 1;
    bop.mask = bmask.data();

    auto bench = [&](const char *label, auto &&fn) {
        fn();  // warm-up
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iters; i++)
            fn();
        double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        double mpix_s = (static_cast<double>(bw) * bh * iters) / (ns * 1e-3);
        fprintf(stderr, "[BENCH] %-34s %6.2f ns/px  (%7.1f MPix/s)\n", label, ns / (bw * bh * iters), mpix_s);
    };

    bench("NEON vImage Premultiply RGBA16F", [&]() {
        f_pre(&vsb, &vdb, 0);
    });
    bench("NEON vImage Unpremultiply RGBA16F", [&]() {
        f_unpre(&vsb, &vdb, 0);
    });
    bench("NEON CG pixelmask Normal RGBA16F", [&]() {
        f_pixelmask(&depth, &bop, 2);
    });
    bop.src = const_color;
    bench("NEON CG constmask Normal RGBA16F", [&]() {
        f_constmask(&bop, 2);
    });
    bench("Scalar ref pixelmask Normal", [&]() {
        for (int i = 0; i < bw * bh; i++) {
            float sf[4] = {f16ToF32(bsrc[i * 4]), f16ToF32(bsrc[i * 4 + 1]), f16ToF32(bsrc[i * 4 + 2]),
                           f16ToF32(bsrc[i * 4 + 3])};
            float df[4] = {f16ToF32(bdst[i * 4]), f16ToF32(bdst[i * 4 + 1]), f16ToF32(bdst[i * 4 + 2]),
                           f16ToF32(bdst[i * 4 + 3])};
            float out[4];
            refBlendPixel(sf, df, static_cast<float>(bmask[i]) * CG_INV_255, 2, true, out);
            for (int c = 0; c < 4; c++)
                bdst[i * 4 + c] = f32ToF16(out[c]);
        }
    });
}

}  // namespace
