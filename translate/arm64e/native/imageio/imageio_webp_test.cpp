#include <gtest/gtest.h>

#include <random>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/imageio/imageio_24B119.a64xsplice";

struct WebpMultipliers {
    uint8_t green_to_red;
    uint8_t green_to_blue;
    uint8_t red_to_blue;
};

struct WebpRescaler {
    int x_expand;
    int y_expand;
    int num_channels;
    uint32_t fx_scale;
    uint32_t fy_scale;
    uint32_t fxy_scale;
    int y_accum;
    int y_add, y_sub;
    int x_add, x_sub;
    int src_width, src_height;
    int dst_width, dst_height;
    int src_y, dst_y;
    uint8_t *dst;
    int dst_stride;
    uint32_t *irow, *frow;
};

TEST(ImageIOSpliceTest, WebpAlphaUpsampleYuvRescalerFilters)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_webp"));

    auto applyAlpha = unit.entryByVa<void (*)(uint8_t *, int, int, int, int)>(0x187cbb264);
    auto dispatchAlpha = unit.entryByVa<int (*)(const uint8_t *, int, int, int, uint8_t *, int)>(0x187cbb3dc);
    auto dispatchGreen = unit.entryByVa<void (*)(const uint8_t *, int, int, int, uint32_t *, int)>(0x187cbb4c4);
    auto extractAlpha = unit.entryByVa<int (*)(const uint8_t *, int, int, int, uint8_t *, int)>(0x187cbb568);
    auto extractGreen = unit.entryByVa<void (*)(const uint32_t *, uint8_t *, int)>(0x187cbb64c);
    ASSERT_TRUE(applyAlpha && dispatchAlpha && dispatchGreen && extractAlpha && extractGreen);

    std::vector<uint8_t> alpha(20), alpha_out(20), rgba(80, 0x80);
    for (int i = 0; i < 20; i++)
        alpha[i] = static_cast<uint8_t>(i * 12);
    EXPECT_EQ(dispatchAlpha(alpha.data(), 20, 20, 1, rgba.data(), 80), 1);
    EXPECT_EQ(extractAlpha(rgba.data(), 80, 20, 1, alpha_out.data(), 20), 0);
    EXPECT_EQ(alpha_out, alpha);
    std::vector<uint8_t> opaque_rgba(80, 0xff);
    EXPECT_EQ(extractAlpha(opaque_rgba.data(), 80, 20, 1, alpha_out.data(), 20), 1);

    std::vector<uint32_t> argb(20, 0);
    dispatchGreen(alpha.data(), 20, 20, 1, argb.data(), 20);
    std::fill(alpha_out.begin(), alpha_out.end(), 0);
    extractGreen(argb.data(), alpha_out.data(), 20);
    EXPECT_EQ(alpha_out, alpha);

    uint8_t premul[16 * 4];
    for (int i = 0; i < 16; i++) {
        premul[i * 4 + 0] = 128;
        premul[i * 4 + 1] = 200;
        premul[i * 4 + 2] = 100;
        premul[i * 4 + 3] = 50;
    }
    applyAlpha(premul, 1, 16, 1, 64);
    for (int i = 0; i < 16; i++) {
        EXPECT_EQ(premul[i * 4 + 0], 128);
        EXPECT_LE(abs(int(premul[i * 4 + 1]) - 100), 1);
        EXPECT_LE(abs(int(premul[i * 4 + 2]) - 50), 1);
        EXPECT_LE(abs(int(premul[i * 4 + 3]) - 25), 1);
    }

    using UpPairFn = void (*)(const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *,
                              const uint8_t *, uint8_t *, uint8_t *, int);
    const uint64_t up_vas[7] = {0x187cbed54, 0x187cbf558, 0x187cbfd5c, 0x187cc0548,
                                0x187cc0d34, 0x187cc1538, 0x187cc1d98};
    const int up_bpp[7] = {4, 4, 3, 3, 4, 2, 2};
    std::vector<uint8_t> ytop(37, 128), ybot(37, 200), u(20, 128), v(20, 128);
    for (int k = 0; k < 7; k++) {
        auto fn = unit.entryByVa<UpPairFn>(up_vas[k]);
        ASSERT_NE(fn, nullptr);
        std::vector<uint8_t> tdst(37 * 4, 0), bdst(37 * 4, 0);
        fn(ytop.data(), ybot.data(), u.data(), v.data(), u.data(), v.data(), tdst.data(), bdst.data(), 37);
        bool any_nonzero = false;
        for (int i = 0; i < 37 * up_bpp[k]; i++)
            any_nonzero |= (tdst[i] != 0);
        EXPECT_TRUE(any_nonzero) << "upsampler " << k;
        if (k < 5) {
            int off = (k == 4) ? 1 : 0;  // ARGB has R at byte 1
            EXPECT_LE(abs(int(tdst[off]) - 130), 2);
            EXPECT_LE(abs(int(bdst[off]) - 214), 2);
        }
    }

    auto rgbToY = unit.entryByVa<void (*)(const uint8_t *, uint8_t *, int, int)>(0x187cccfc8);
    auto bgrToY = unit.entryByVa<void (*)(const uint8_t *, uint8_t *, int, int)>(0x187ccd13c);
    auto argbToY = unit.entryByVa<void (*)(const uint32_t *, uint8_t *, int)>(0x187ccd2b0);
    auto argbToUV = unit.entryByVa<void (*)(const uint32_t *, uint8_t *, uint8_t *, int, int)>(0x187ccd390);
    auto rgba32ToUV = unit.entryByVa<void (*)(const uint16_t *, uint8_t *, uint8_t *, int)>(0x187ccd480);
    ASSERT_TRUE(rgbToY && bgrToY && argbToY && argbToUV && rgba32ToUV);

    for (int step : {3, 4, 5}) {
        const int w = 21;
        std::vector<uint8_t> pix(w * step, 0), y_r(w), y_b(w);
        for (int i = 0; i < w; i++) {
            pix[i * step + 0] = 200;
            pix[i * step + 1] = 100;
            pix[i * step + 2] = 50;
        }
        rgbToY(pix.data(), y_r.data(), w, step);
        bgrToY(pix.data(), y_b.data(), w, step);
        uint8_t want_r = static_cast<uint8_t>(((16839u * 200 + 33059u * 100 + 6420u * 50 + 32768u) >> 16) + 16);
        uint8_t want_b = static_cast<uint8_t>(((16839u * 50 + 33059u * 100 + 6420u * 200 + 32768u) >> 16) + 16);
        for (int i = 0; i < w; i++) {
            EXPECT_EQ(y_r[i], want_r);
            EXPECT_EQ(y_b[i], want_b);
        }
    }
    std::vector<uint32_t> argb2(23, 0xffc86432u);
    std::vector<uint8_t> yy(23), uu(12), vv(12);
    argbToY(argb2.data(), yy.data(), 23);
    argbToUV(argb2.data(), uu.data(), vv.data(), 23, 1);
    argbToUV(argb2.data(), uu.data(), vv.data(), 23, 0);
    uint8_t want_y = static_cast<uint8_t>(((16839u * 200 + 33059u * 100 + 6420u * 50 + 32768u) >> 16) + 16);
    for (int i = 0; i < 23; i++)
        EXPECT_EQ(yy[i], want_y);
    std::vector<uint16_t> rgba16(12 * 4);
    for (int i = 0; i < 12; i++) {
        rgba16[i * 4 + 0] = 400;
        rgba16[i * 4 + 1] = 400;
        rgba16[i * 4 + 2] = 400;
        rgba16[i * 4 + 3] = 0;
    }
    rgba32ToUV(rgba16.data(), uu.data(), vv.data(), 12);
    for (int i = 0; i < 12; i++) {
        EXPECT_EQ(uu[i], 128);
        EXPECT_EQ(vv[i], 128);
    }

    auto rescExpand = unit.entryByVa<void (*)(WebpRescaler *)>(0x187cc6de4);
    auto rescShrink = unit.entryByVa<void (*)(WebpRescaler *)>(0x187cc6fb4);
    ASSERT_TRUE(rescExpand && rescShrink);
    {
        std::vector<uint8_t> dst(19, 0);
        std::vector<uint32_t> irow(19, 100u << 16), frow(19, 200u << 16);
        WebpRescaler wrk{};
        wrk.y_expand = 1;
        wrk.num_channels = 1;
        wrk.fy_scale = 1u << 16;
        wrk.fx_scale = 1u << 16;
        wrk.fxy_scale = 1u << 16;
        wrk.y_accum = 0;
        wrk.y_sub = 1;
        wrk.dst_width = 19;
        wrk.dst_height = 2;
        wrk.dst_y = 0;
        wrk.dst = dst.data();
        wrk.dst_stride = 19;
        wrk.irow = irow.data();
        wrk.frow = frow.data();
        rescExpand(&wrk);
        for (uint8_t v : dst)
            EXPECT_EQ(v, 200);
        wrk.y_expand = 0;
        wrk.y_accum = 0;
        wrk.dst_y = 0;
        std::fill(dst.begin(), dst.end(), 0);
        rescShrink(&wrk);
        for (uint8_t v : dst)
            EXPECT_EQ(v, 100);
    }

    auto hUnfilt = unit.entryByVa<void (*)(const uint8_t *, const uint8_t *, uint8_t *, int)>(0x187ccdf7c);
    auto vUnfilt = unit.entryByVa<void (*)(const uint8_t *, const uint8_t *, uint8_t *, int)>(0x187cce048);
    auto hFilt = unit.entryByVa<void (*)(const uint8_t *, int, int, int, uint8_t *)>(0x187cce0dc);
    auto vFilt = unit.entryByVa<void (*)(const uint8_t *, int, int, int, uint8_t *)>(0x187cce1d0);
    auto gFilt = unit.entryByVa<void (*)(const uint8_t *, int, int, int, uint8_t *)>(0x187cce2ac);
    ASSERT_TRUE(hUnfilt && vUnfilt && hFilt && vFilt && gFilt);
    {
        const int w = 37, h = 5;
        std::vector<uint8_t> img(w * h), filt(w * h), unfilt(w * h);
        for (int i = 0; i < w * h; i++)
            img[i] = static_cast<uint8_t>((i * 29 + 7) & 0xff);
        hFilt(img.data(), w, h, w, filt.data());
        for (int r = 0; r < h; r++)
            hUnfilt(r ? unfilt.data() + (r - 1) * w : nullptr, filt.data() + r * w, unfilt.data() + r * w, w);
        EXPECT_EQ(unfilt, img);

        vFilt(img.data(), w, h, w, filt.data());
        for (int r = 0; r < h; r++)
            vUnfilt(r ? unfilt.data() + (r - 1) * w : nullptr, filt.data() + r * w, unfilt.data() + r * w, w);
        EXPECT_EQ(unfilt, img);

        gFilt(img.data(), w, h, w, filt.data());
        EXPECT_EQ(filt[0], img[0]);
        for (int r = 1; r < h; r++) {
            for (int c = 1; c < w; c++) {
                int p = int(img[r * w + c - 1]) + int(img[(r - 1) * w + c]) - int(img[(r - 1) * w + c - 1]);
                p = p < 0 ? 0 : (p > 255 ? 255 : p);
                EXPECT_EQ(filt[r * w + c], static_cast<uint8_t>(img[r * w + c] - p));
            }
        }
    }
}

TEST(ImageIOSpliceTest, WebpLosslessAndLossyDsp)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_webp"));

    using Pred1Fn = uint32_t (*)(const uint32_t *, const uint32_t *);
    using PredAddFn = void (*)(const uint32_t *, const uint32_t *, int, uint32_t *);
    for (uint64_t va : {0x187cc2784ull, 0x187cc27a0ull, 0x187cc27b8ull, 0x187cc27ccull}) {
        auto fn = unit.entryByVa<Pred1Fn>(va);
        ASSERT_NE(fn, nullptr);
        uint32_t left = 0xff204060u;
        uint32_t top[3] = {0xff102030u, 0xff305070u, 0xff406080u};
        uint32_t p = fn(&left, top + 1);
        EXPECT_NE(p, 0u);
    }
    const uint64_t padd_vas[14] = {0x187cc2800, 0x187cc2864, 0x187cc28e4, 0x187cc2948, 0x187cc29b0,
                                   0x187cc2a18, 0x187cc2ad4, 0x187cc2b7c, 0x187cc2c20, 0x187cc2c90,
                                   0x187cc2d00, 0x187cc2dc8, 0x187cc2ec4, 0x187cc2fa0};
    std::vector<uint32_t> in_p(25, 0x01020304u), upper_p(27, 0xff102030u), out_p(26, 0xff050607u);
    for (int m = 0; m < 14; m++) {
        auto fn = unit.entryByVa<PredAddFn>(padd_vas[m]);
        ASSERT_NE(fn, nullptr);
        out_p[0] = 0xff050607u;
        fn(in_p.data(), upper_p.data() + 1, 21, out_p.data() + 1);
        if (m == 0)
            EXPECT_EQ(out_p[1], 0x00020304u);  // ARGB_BLACK (0xff000000) + 0x01020304 bytewise
    }

    auto bgraToRgba = unit.entryByVa<void (*)(const uint32_t *, int, uint8_t *)>(0x187cc30c4);
    auto bgraToBgr = unit.entryByVa<void (*)(const uint32_t *, int, uint8_t *)>(0x187cc30fc);
    auto bgraToRgb = unit.entryByVa<void (*)(const uint32_t *, int, uint8_t *)>(0x187cc3124);
    auto addGreen = unit.entryByVa<void (*)(const uint32_t *, int, uint32_t *)>(0x187cc3158);
    auto colorInv = unit.entryByVa<void (*)(const WebpMultipliers *, const uint32_t *, int, uint32_t *)>(0x187cc31a4);
    ASSERT_TRUE(bgraToRgba && bgraToBgr && bgraToRgb && addGreen && colorInv);

    std::vector<uint32_t> bgra(23, 0xaa112233u), xform(23);
    std::vector<uint8_t> d4(23 * 4), d3(23 * 3);
    bgraToRgba(bgra.data(), 23, d4.data());
    EXPECT_EQ(d4[0], 0x11);
    EXPECT_EQ(d4[1], 0x22);
    EXPECT_EQ(d4[2], 0x33);
    EXPECT_EQ(d4[3], 0xaa);
    bgraToBgr(bgra.data(), 23, d3.data());
    EXPECT_EQ(d3[0], 0x33);
    EXPECT_EQ(d3[1], 0x22);
    EXPECT_EQ(d3[2], 0x11);
    bgraToRgb(bgra.data(), 23, d3.data());
    EXPECT_EQ(d3[0], 0x11);
    EXPECT_EQ(d3[1], 0x22);
    EXPECT_EQ(d3[2], 0x33);
    addGreen(bgra.data(), 23, xform.data());
    EXPECT_EQ(xform[22], 0xaa332255u);
    WebpMultipliers mult{32, 0, 0};
    colorInv(&mult, bgra.data(), 23, xform.data());
    EXPECT_EQ(xform[22], 0xaa332233u);

    auto xOne = unit.entryByVa<void (*)(const int16_t *, uint8_t *)>(0x187cc67b8);
    auto xTwo = unit.entryByVa<void (*)(const int16_t *, uint8_t *, int)>(0x187cc49e0);
    auto xAc3 = unit.entryByVa<void (*)(const int16_t *, uint8_t *)>(0x187cc4a40);
    auto xDc = unit.entryByVa<void (*)(const int16_t *, uint8_t *)>(0x187cc4b00);
    auto xWht = unit.entryByVa<void (*)(const int16_t *, int16_t *)>(0x187cc4b50);
    ASSERT_TRUE(xOne && xTwo && xAc3 && xDc && xWht);

    int16_t in32[32]{}, wht_out[16 * 16]{};
    in32[0] = 80;    // DC +10
    in32[16] = 160;  // DC +20
    uint8_t blk[32 * 8];
    memset(blk, 100, sizeof(blk));
    xDc(in32, blk);
    EXPECT_EQ(blk[0], 110);
    memset(blk, 100, sizeof(blk));
    xOne(in32, blk);
    EXPECT_EQ(blk[0], 110);
    memset(blk, 100, sizeof(blk));
    xTwo(in32, blk, 1);
    EXPECT_EQ(blk[0], 110);
    EXPECT_EQ(blk[4], 120);
    memset(blk, 100, sizeof(blk));
    xAc3(in32, blk);
    EXPECT_EQ(blk[0], 110);
    int16_t wht_in[16]{};
    wht_in[0] = 80;
    xWht(wht_in, wht_out);
    for (int i = 0; i < 16; i++)
        EXPECT_EQ(wht_out[i * 16], 10);

    std::vector<uint8_t> yplane(64 * 32, 100), uplane(64 * 32, 100), vplane(64 * 32, 100);
    for (int r = 0; r < 32; r++)
        for (int c = 16; c < 32; c++)
            yplane[r * 64 + c] = 104;
    for (uint64_t va : {0x187cc4c44ull, 0x187cc4d4cull, 0x187cc4eacull, 0x187cc5284ull}) {
        auto fn = unit.entryByVa<void (*)(uint8_t *, int, int, int, int)>(va);
        ASSERT_NE(fn, nullptr);
        fn(yplane.data() + 8 * 64 + 16, 64, 40, 20, 10);
    }
    for (uint64_t va : {0x187cc55d8ull, 0x187cc577cull, 0x187cc5930ull, 0x187cc5bb0ull}) {
        auto fn = unit.entryByVa<void (*)(uint8_t *, uint8_t *, int, int, int, int)>(va);
        ASSERT_NE(fn, nullptr);
        fn(uplane.data() + 8 * 64 + 16, vplane.data() + 8 * 64 + 16, 64, 40, 20, 10);
    }
    for (uint64_t va : {0x187cc5e1cull, 0x187cc5eb8ull, 0x187cc6080ull, 0x187cc6134ull}) {
        auto fn = unit.entryByVa<void (*)(uint8_t *, int, int)>(va);
        ASSERT_NE(fn, nullptr);
        fn(yplane.data() + 8 * 64 + 16, 64, 40);
    }

    const uint64_t pred_vas[19] = {0x187cc6184, 0x187cc61cc, 0x187cc6230, 0x187cc6264, 0x187cc62d4,
                                   0x187cc6310, 0x187cc63e0, 0x187cc6480, 0x187cc64a4, 0x187cc64c0,
                                   0x187cc6584, 0x187cc65b4, 0x187cc65d8, 0x187cc6648, 0x187cc66c0,
                                   0x187cc66e4, 0x187cc6700, 0x187cc6764, 0x187cc6794};
    std::vector<uint8_t> canvas(32 * 24, 120);
    for (uint64_t va : pred_vas) {
        auto fn = unit.entryByVa<void (*)(uint8_t *)>(va);
        ASSERT_NE(fn, nullptr);
        std::fill(canvas.begin(), canvas.end(), 120);
        uint8_t *dst = canvas.data() + 32 + 1;
        dst[0] = 0;
        fn(dst);
        const uint8_t want = (va == 0x187cc65b4 || va == 0x187cc6794) ? 128 : 120;
        EXPECT_EQ(dst[0], want) << "predictor 0x" << std::hex << va;
    }
}

}  // namespace
