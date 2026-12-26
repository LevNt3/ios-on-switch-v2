#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <set>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/imageio/imageio_24B119.a64xsplice";

TEST(ImageIOSpliceTest, BundleArmv80AndUniqueEntries)
{
    BundleData bundle;
    std::string err;
    ASSERT_TRUE(bundle.open(kBundlePath, &err)) << err;
    const a64x_splice_bundle &b = bundle.b;
    EXPECT_EQ(b.nunits, 5u);
    EXPECT_EQ(b.nentries, 144u);
    EXPECT_EQ(verifyStrictArmv80(b, false), "");

    std::set<uint64_t> vas;
    for (uint32_t u = 0; u < b.nunits; u++) {
        const auto &unit = b.units[u];
        EXPECT_EQ(unit.text_size % 4u, 0u);
        for (uint32_t i = 0; i < unit.nentries; i++) {
            const auto &e = b.entries[unit.first_entry + i];
            EXPECT_TRUE(vas.insert(e.target_va).second) << "duplicate VA 0x" << std::hex << e.target_va;
        }
    }
}

struct PngRowInfo {
    uint32_t width;
    size_t rowbytes;
    uint8_t color_type;
    uint8_t bit_depth;
    uint8_t channels;
    uint8_t pixel_depth;
    uint8_t apple_out_of_place;
};

using PngFilterFn = void (*)(const PngRowInfo *, uint8_t *, uint8_t *, const uint8_t *, const uint8_t *);

uint8_t refPaeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc)
        return static_cast<uint8_t>(a);
    return static_cast<uint8_t>(pb <= pc ? b : c);
}

TEST(ImageIOSpliceTest, PngAll16FiltersBitExact)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_png"));

    auto fn_sub4_a = unit.entryByVa<PngFilterFn>(0x1878778bc);
    auto fn_avg4_a = unit.entryByVa<PngFilterFn>(0x187877a84);
    auto fn_paeth4_a = unit.entryByVa<PngFilterFn>(0x187877da4);
    auto fn_up_4bpp = unit.entryByVa<PngFilterFn>(0x18787833c);
    auto fn_up_vec = unit.entryByVa<PngFilterFn>(0x187878970);
    auto fn_paeth3 = unit.entryByVa<PngFilterFn>(0x187878d44);
    auto fn_paeth_multi = unit.entryByVa<PngFilterFn>(0x18787f3bc);
    auto fn_avg_gen = unit.entryByVa<PngFilterFn>(0x18787f544);
    auto fn_sub_apple = unit.entryByVa<PngFilterFn>(0x18787f604);
    auto fn_paeth1 = unit.entryByVa<PngFilterFn>(0x1878c5260);
    auto fn_sub4_b = unit.entryByVa<PngFilterFn>(0x187a2c174);
    auto fn_avg4_b = unit.entryByVa<PngFilterFn>(0x187a2c278);
    auto fn_sub_gen = unit.entryByVa<PngFilterFn>(0x187ac5f38);
    auto fn_up_gen = unit.entryByVa<PngFilterFn>(0x187ac5f9c);
    auto fn_paeth4_b = unit.entryByVa<PngFilterFn>(0x187ad0dd8);
    auto fn_avg3 = unit.entryByVa<PngFilterFn>(0x187ad1248);
    ASSERT_TRUE(fn_sub4_a && fn_avg4_a && fn_paeth4_a && fn_up_4bpp && fn_up_vec && fn_paeth3 && fn_paeth_multi &&
                fn_avg_gen && fn_sub_apple && fn_paeth1 && fn_sub4_b && fn_avg4_b && fn_sub_gen && fn_up_gen &&
                fn_paeth4_b && fn_avg3);

    std::mt19937 rng(0x504e4731);
    const size_t widths[] = {0, 1, 2, 3, 4, 5, 7, 11, 12, 15, 16, 17, 27, 28, 29, 31, 32, 33, 48, 63, 64, 129, 255};
    for (size_t pixels : widths) {
        for (size_t bpp : {size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{6}}) {
            const size_t n = pixels * bpp;
            std::vector<uint8_t> orig(n + 8, 0xA5), prev(n + 8, 0x5A);
            for (size_t i = 0; i < n; i++) {
                orig[i] = static_cast<uint8_t>(rng());
                prev[i] = static_cast<uint8_t>(rng());
            }
            PngRowInfo ri{};
            ri.width = static_cast<uint32_t>(pixels);
            ri.rowbytes = n;
            ri.pixel_depth = static_cast<uint8_t>(bpp * 8);

            auto check = [&](PngFilterFn fn, const std::vector<uint8_t> &want, bool oop = false) {
                std::vector<uint8_t> row = orig;
                std::vector<uint8_t> out(n + 8, 0xCC);
                ri.apple_out_of_place = oop ? 1 : 0;
                if (oop) {
                    fn(&ri, row.data(), row.data() + n, out.data(), out.data() + n);
                    for (size_t i = 0; i < n; i++)
                        ASSERT_EQ(out[i], want[i]) << "oop bpp=" << bpp << " n=" << n << " i=" << i;
                    for (size_t i = n; i < n + 8; i++)
                        ASSERT_EQ(out[i], 0xCCu);
                } else {
                    fn(&ri, row.data(), row.data() + n, prev.data(), prev.data() + n);
                    for (size_t i = 0; i < n; i++)
                        ASSERT_EQ(row[i], want[i]) << "bpp=" << bpp << " n=" << n << " i=" << i;
                    for (size_t i = n; i < n + 8; i++)
                        ASSERT_EQ(row[i], 0xA5u);
                }
            };

            std::vector<uint8_t> want_up = orig, want_sub = orig, want_avg = orig, want_paeth = orig;
            for (size_t i = 0; i < n; i++)
                want_up[i] = static_cast<uint8_t>(orig[i] + prev[i]);
            for (size_t i = bpp; i < n; i++)
                want_sub[i] = static_cast<uint8_t>(orig[i] + want_sub[i - bpp]);
            for (size_t i = 0; i < n; i++) {
                int a = (i >= bpp) ? want_avg[i - bpp] : 0;
                want_avg[i] = static_cast<uint8_t>(orig[i] + ((a + prev[i]) >> 1));
            }
            for (size_t i = 0; i < n; i++) {
                int a = (i >= bpp) ? want_paeth[i - bpp] : 0;
                int c = (i >= bpp) ? prev[i - bpp] : 0;
                want_paeth[i] = static_cast<uint8_t>(orig[i] + refPaeth(a, prev[i], c));
            }

            check(fn_up_4bpp, want_up);
            check(fn_up_vec, want_up);
            check(fn_up_gen, want_up);
            check(fn_sub_gen, want_sub);
            check(fn_sub_apple, want_sub, false);
            if (!(bpp == 3 && n >= 32))
                check(fn_sub_apple, want_sub, true);
            check(fn_avg_gen, want_avg);
            check(fn_paeth_multi, want_paeth);
            if (bpp == 1)
                check(fn_paeth1, want_paeth);
            if (bpp == 3) {
                check(fn_avg3, want_avg);
                check(fn_paeth3, want_paeth);
            }
            if (bpp == 4) {
                check(fn_sub4_a, want_sub);
                check(fn_sub4_b, want_sub);
                check(fn_avg4_a, want_avg);
                check(fn_avg4_b, want_avg);
                check(fn_paeth4_a, want_paeth);
                check(fn_paeth4_b, want_paeth);
            }
        }
    }
}

TEST(ImageIOSpliceTest, JpegAll18Routines)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_jpeg"));

    using IdctFn = void (*)(void *, void *, int16_t *, uint8_t **, uint32_t);
    using FdctFn = void (*)(int32_t *, uint8_t **, uint32_t);
    using DecColorFn = void (*)(void *, uint8_t ***, uint32_t, uint8_t **, int);
    using EncColorFn = void (*)(void *, uint8_t **, uint8_t ***, uint32_t, int);
    using UpFn = void (*)(void *, void *, uint8_t **, uint8_t ***);
    using MergedUpFn = void (*)(void *, uint8_t ***, uint32_t, uint8_t **);
    using DownFn = void (*)(void *, void *, uint8_t **, uint8_t **);

    auto idct_islow = unit.entryByVa<IdctFn>(0x1879632c4);
    auto idct_ifast = unit.entryByVa<IdctFn>(0x1879fe014);
    auto idct_4x4 = unit.entryByVa<IdctFn>(0x187963f50);
    auto idct_2x2 = unit.entryByVa<IdctFn>(0x187964268);
    auto fdct_islow = unit.entryByVa<FdctFn>(0x1879d86f8);
    auto fdct_ifast = unit.entryByVa<FdctFn>(0x1879e08f0);
    auto ycc_rgb = unit.entryByVa<DecColorFn>(0x1879c3838);
    auto gray_rgb = unit.entryByVa<DecColorFn>(0x1879c37e0);
    auto dec_rgb_gray = unit.entryByVa<DecColorFn>(0x1879c36a4);
    auto ycck_cmyk = unit.entryByVa<DecColorFn>(0x1879c3aec);
    auto rgb_ycc = unit.entryByVa<EncColorFn>(0x1879628b4);
    auto enc_rgb_gray = unit.entryByVa<EncColorFn>(0x187962734);
    auto h2v1_up = unit.entryByVa<UpFn>(0x1879e2810);
    auto h2v2_up = unit.entryByVa<UpFn>(0x1879e2864);
    auto h2v1_merged = unit.entryByVa<MergedUpFn>(0x1879bf4e8);
    auto h2v2_merged = unit.entryByVa<MergedUpFn>(0x1879bf2f0);
    auto h2v1_down = unit.entryByVa<DownFn>(0x187a0a13c);
    auto h2v2_down = unit.entryByVa<DownFn>(0x187a0a4ac);
    ASSERT_TRUE(idct_islow && idct_ifast && idct_4x4 && idct_2x2 && fdct_islow && fdct_ifast && ycc_rgb && gray_rgb &&
                dec_rgb_gray && ycck_cmyk && rgb_ycc && enc_rgb_gray && h2v1_up && h2v2_up && h2v1_merged &&
                h2v2_merged && h2v1_down && h2v2_down);

    uint8_t cinfo[0x300]{}, comp[0x80]{};
    int32_t qtbl_unit[64];
    for (int i = 0; i < 64; i++)
        qtbl_unit[i] = 1;
    void *qtbl_ptr = qtbl_unit;
    memcpy(comp + 0x58, &qtbl_ptr, sizeof(qtbl_ptr));

    uint8_t src_blk[8][16]{}, dst_blk[8][16]{};
    uint8_t *src_rows[8], *dst_rows[8];
    for (int r = 0; r < 8; r++) {
        src_rows[r] = src_blk[r];
        dst_rows[r] = dst_blk[r];
        for (int c = 0; c < 8; c++)
            src_blk[r][c + 3] = static_cast<uint8_t>(20 + r * 20 + c * 9);
    }
    int32_t fdct_out[64]{};
    fdct_islow(fdct_out, src_rows, 3);
    int16_t coefs[64];
    for (int i = 0; i < 64; i++)
        coefs[i] = static_cast<int16_t>((fdct_out[i] + (fdct_out[i] >= 0 ? 4 : -4)) / 8);
    idct_islow(cinfo, comp, coefs, dst_rows, 5);
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++)
            EXPECT_LE(abs(int(dst_blk[r][c + 5]) - int(src_blk[r][c + 3])), 2);
    }

    int32_t qtbl_fast[64]{};
    qtbl_fast[0] = 4;
    qtbl_ptr = qtbl_fast;
    memcpy(comp + 0x58, &qtbl_ptr, sizeof(qtbl_ptr));
    int16_t dc_coefs[64]{};
    dc_coefs[0] = 400;  // 400 / 8 = +50 -> 128 + 50 = 178
    idct_ifast(cinfo, comp, dc_coefs, dst_rows, 0);
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            EXPECT_EQ(dst_blk[r][c], 178);

    uint8_t const_blk[8][8];
    memset(const_blk, 200, sizeof(const_blk));
    uint8_t *const_rows[8];
    for (int r = 0; r < 8; r++)
        const_rows[r] = const_blk[r];
    fdct_ifast(fdct_out, const_rows, 0);
    EXPECT_EQ(fdct_out[0], 4608);
    for (int i = 1; i < 64; i++)
        EXPECT_EQ(fdct_out[i], 0);

    qtbl_ptr = qtbl_unit;
    memcpy(comp + 0x58, &qtbl_ptr, sizeof(qtbl_ptr));
    idct_4x4(cinfo, comp, dc_coefs, dst_rows, 0);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            EXPECT_EQ(dst_blk[r][c], 178);
    idct_2x2(cinfo, comp, dc_coefs, dst_rows, 0);
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 2; c++)
            EXPECT_EQ(dst_blk[r][c], 178);

    std::mt19937 rng(0x4a504547);
    for (uint32_t w : {1u, 3u, 7u, 8u, 15u, 16u, 17u, 33u, 65u}) {
        memcpy(cinfo + 0x30, &w, 4);
        memcpy(cinfo + 0x88, &w, 4);
        std::vector<uint8_t> rgb_in(w * 3), rgb_out(w * 3), gray_out(w), y_p(w), cb_p(w), cr_p(w), k_p(w),
            cmyk_out(w * 4);
        for (auto &v : rgb_in)
            v = static_cast<uint8_t>(rng());
        for (auto &v : k_p)
            v = static_cast<uint8_t>(rng());

        uint8_t *in_arr[1] = {rgb_in.data()};
        uint8_t *y_arr[1] = {y_p.data()}, *cb_arr[1] = {cb_p.data()}, *cr_arr[1] = {cr_p.data()},
                *k_arr[1] = {k_p.data()};
        uint8_t **ycc_img[4] = {y_arr, cb_arr, cr_arr, k_arr};
        rgb_ycc(cinfo, in_arr, ycc_img, 0, 1);

        uint8_t *out_arr[1] = {rgb_out.data()};
        ycc_rgb(cinfo, ycc_img, 0, out_arr, 1);
        for (size_t i = 0; i < w * 3; i++)
            EXPECT_LE(abs(int(rgb_out[i]) - int(rgb_in[i])), 3);

        uint8_t *gray_arr[1] = {gray_out.data()};
        uint8_t **gray_img[1] = {gray_arr};
        enc_rgb_gray(cinfo, in_arr, gray_img, 0, 1);
        for (uint32_t i = 0; i < w; i++) {
            uint8_t want = static_cast<uint8_t>(
                (rgb_in[i * 3] * 19595u + rgb_in[i * 3 + 1] * 38470u + rgb_in[i * 3 + 2] * 7471u + 32768u) >> 16);
            EXPECT_LE(abs(int(gray_out[i]) - int(want)), 1);
        }

        std::vector<uint8_t> r_p(w), g_p(w), b_p(w), dec_g(w);
        for (uint32_t i = 0; i < w; i++) {
            r_p[i] = rgb_in[i * 3];
            g_p[i] = rgb_in[i * 3 + 1];
            b_p[i] = rgb_in[i * 3 + 2];
        }
        uint8_t *rp_a[1] = {r_p.data()}, *gp_a[1] = {g_p.data()}, *bp_a[1] = {b_p.data()};
        uint8_t **rgb_img[3] = {rp_a, gp_a, bp_a};
        uint8_t *dg_a[1] = {dec_g.data()};
        dec_rgb_gray(cinfo, rgb_img, 0, dg_a, 1);
        for (uint32_t i = 0; i < w; i++) {
            uint8_t want = static_cast<uint8_t>((r_p[i] * 19595u + g_p[i] * 38470u + b_p[i] * 7471u + 32768u) >> 16);
            EXPECT_EQ(dec_g[i], want);
        }

        gray_rgb(cinfo, gray_img, 0, out_arr, 1);
        for (uint32_t i = 0; i < w; i++) {
            EXPECT_EQ(rgb_out[i * 3], gray_out[i]);
            EXPECT_EQ(rgb_out[i * 3 + 1], gray_out[i]);
            EXPECT_EQ(rgb_out[i * 3 + 2], gray_out[i]);
        }

        uint8_t *cmyk_arr[1] = {cmyk_out.data()};
        ycck_cmyk(cinfo, ycc_img, 0, cmyk_arr, 1);
        for (uint32_t i = 0; i < w; i++) {
            EXPECT_EQ(cmyk_out[i * 4 + 3], k_p[i]);
            EXPECT_LE(abs(int(cmyk_out[i * 4 + 0]) - int(255 - rgb_in[i * 3 + 0])), 3);
            EXPECT_LE(abs(int(cmyk_out[i * 4 + 1]) - int(255 - rgb_in[i * 3 + 1])), 3);
            EXPECT_LE(abs(int(cmyk_out[i * 4 + 2]) - int(255 - rgb_in[i * 3 + 2])), 3);
        }
    }

    {
        uint32_t w = 37;
        int32_t max_v = 2;
        uint32_t w_blks = 3;  // 3 * 8 = 24 chroma cols -> 48 luma cols, pad = 11 < 16
        uint32_t dct_h = 8;
        memcpy(cinfo + 0x30, &w, 4);
        memcpy(cinfo + 0x88, &w, 4);
        memcpy(cinfo + 0x164, &max_v, 4);
        memcpy(cinfo + 0x1a4, &max_v, 4);
        memcpy(comp + 0x1c, &w_blks, 4);
        memcpy(comp + 0x24, &dct_h, 4);

        std::vector<uint8_t> in0(48), in1(48), ds0(24), ds1(24), up0(48), up1(48);
        for (size_t i = 0; i < 48; i++) {
            in0[i] = static_cast<uint8_t>((i * 7 + 13) & 0xff);
            in1[i] = static_cast<uint8_t>((i * 11 + 29) & 0xff);
        }
        uint8_t *in_rows[2] = {in0.data(), in1.data()};
        uint8_t *ds_rows[2] = {ds0.data(), ds1.data()};
        h2v1_down(cinfo, comp, in_rows, ds_rows);
        for (uint32_t c = 0; c < 18; c++) {
            int want = (in0[2 * c] + in0[2 * c + 1] + (c & 1)) >> 1;
            EXPECT_EQ(ds0[c], want);
        }
        h2v2_down(cinfo, comp, in_rows, ds_rows);
        for (uint32_t c = 0; c < 18; c++) {
            int want = (in0[2 * c] + in0[2 * c + 1] + in1[2 * c] + in1[2 * c + 1] + ((c & 1) ? 2 : 1)) >> 2;
            EXPECT_EQ(ds0[c], want);
        }

        uint8_t *up_rows[2] = {up0.data(), up1.data()};
        uint8_t **up_ptr = up_rows;
        h2v1_up(cinfo, comp, ds_rows, &up_ptr);
        for (uint32_t c = 0; c < w; c++)
            EXPECT_EQ(up0[c], ds0[c / 2]);
        h2v2_up(cinfo, comp, ds_rows, &up_ptr);
        for (uint32_t c = 0; c < w; c++) {
            EXPECT_EQ(up0[c], ds0[c / 2]);
            EXPECT_EQ(up1[c], ds0[c / 2]);
        }

        std::vector<uint8_t> y0(48, 140), y1(48, 90), cb(24, 128), cr(24, 128);
        std::vector<uint8_t> m0(w * 3), m1(w * 3);
        uint8_t *my[2] = {y0.data(), y1.data()}, *mcb[1] = {cb.data()}, *mcr[1] = {cr.data()};
        uint8_t **mimg[3] = {my, mcb, mcr};
        uint8_t *mout[2] = {m0.data(), m1.data()};
        h2v1_merged(cinfo, mimg, 0, mout);
        for (uint32_t c = 0; c < w * 3; c++)
            EXPECT_EQ(m0[c], 140);
        h2v2_merged(cinfo, mimg, 0, mout);
        for (uint32_t c = 0; c < w * 3; c++) {
            EXPECT_EQ(m0[c], 140);
            EXPECT_EQ(m1[c], 90);
        }
    }
}

int g_tiff_errors = 0;
int g_tiff_warnings = 0;

void mockTiffError(void *, const char *, const char *, ...)
{
    g_tiff_errors++;
}

void mockTiffWarning(void *, const char *, const char *, ...)
{
    g_tiff_warnings++;
}

TEST(ImageIOSpliceTest, TiffAll20Routines)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_tiff",
                          {{"0x187a2dc40+0", reinterpret_cast<const void *>(mockTiffError)},
                           {"0x187a540f8+0", reinterpret_cast<const void *>(mockTiffWarning)}}));

    using PredFn = int (*)(void *, uint8_t *, ptrdiff_t);
    using Swab16Fn = void (*)(uint16_t *, ptrdiff_t);
    using Swab8Fn = void (*)(uint8_t *, ptrdiff_t);
    using Swab32Fn = void (*)(uint32_t *, ptrdiff_t);
    using Swab64Fn = void (*)(uint64_t *, ptrdiff_t);
    using PackBitsFn = int (*)(void *, uint8_t *, ptrdiff_t, uint16_t);

    auto horAcc8 = unit.entryByVa<PredFn>(0x187a3d90c);
    auto horAcc16 = unit.entryByVa<PredFn>(0x187a3db48);
    auto horAcc32 = unit.entryByVa<PredFn>(0x187a3dc8c);
    auto horAcc64 = unit.entryByVa<PredFn>(0x187a3ddd8);
    auto swabHorAcc16 = unit.entryByVa<PredFn>(0x187a3e09c);
    auto swabHorAcc32 = unit.entryByVa<PredFn>(0x187a3e0f8);
    auto swabHorAcc64 = unit.entryByVa<PredFn>(0x187a3e15c);
    auto horDiff8 = unit.entryByVa<PredFn>(0x187a3e490);
    auto horDiff16 = unit.entryByVa<PredFn>(0x187a3e638);
    auto horDiff32 = unit.entryByVa<PredFn>(0x187a3e788);
    auto horDiff64 = unit.entryByVa<PredFn>(0x187a3e8e0);
    auto swabHorDiff16 = unit.entryByVa<PredFn>(0x187a3eca8);
    auto swabHorDiff32 = unit.entryByVa<PredFn>(0x187a3ece8);
    auto swabHorDiff64 = unit.entryByVa<PredFn>(0x187a3ed30);
    auto swabShort = unit.entryByVa<Swab16Fn>(0x187a9b168);
    auto swabTriples = unit.entryByVa<Swab8Fn>(0x187a9b194);
    auto swabLong = unit.entryByVa<Swab32Fn>(0x187a9b1c0);
    auto swabLong8 = unit.entryByVa<Swab64Fn>(0x187a9b1f0);
    auto reverseBits = unit.entryByVa<Swab8Fn>(0x187a9b234);
    auto packbits = unit.entryByVa<PackBitsFn>(0x187a55374);
    ASSERT_TRUE(horAcc8 && horAcc16 && horAcc32 && horAcc64 && swabHorAcc16 && swabHorAcc32 && swabHorAcc64 &&
                horDiff8 && horDiff16 && horDiff32 && horDiff64 && swabHorDiff16 && swabHorDiff32 && swabHorDiff64 &&
                swabShort && swabTriples && swabLong && swabLong8 && reverseBits && packbits);

    uint8_t tif[0x500]{}, sp[0x20]{};
    void *sp_ptr = sp;
    memcpy(tif + 0x450, &sp_ptr, sizeof(sp_ptr));
    std::mt19937 rng(0x54494646);

    for (ptrdiff_t stride : {ptrdiff_t{1}, ptrdiff_t{2}, ptrdiff_t{3}, ptrdiff_t{4}, ptrdiff_t{5}}) {
        memcpy(sp + 0x08, &stride, sizeof(stride));
        auto roundTrip = [&](PredFn diff, PredFn acc, size_t elem) {
            const size_t nbytes = static_cast<size_t>(stride) * elem * 23;
            std::vector<uint8_t> orig(nbytes), buf(nbytes);
            for (auto &v : orig)
                v = static_cast<uint8_t>(rng());
            buf = orig;
            ASSERT_EQ(diff(tif, buf.data(), static_cast<ptrdiff_t>(nbytes)), 1);
            ASSERT_EQ(acc(tif, buf.data(), static_cast<ptrdiff_t>(nbytes)), 1);
            EXPECT_EQ(buf, orig);
        };
        roundTrip(horDiff8, horAcc8, 1);
        roundTrip(horDiff16, horAcc16, 2);
        roundTrip(horDiff32, horAcc32, 4);
        roundTrip(horDiff64, horAcc64, 8);
        roundTrip(swabHorDiff16, swabHorAcc16, 2);
        roundTrip(swabHorDiff32, swabHorAcc32, 4);
        roundTrip(swabHorDiff64, swabHorAcc64, 8);
    }

    ptrdiff_t s4 = 4;
    memcpy(sp + 0x08, &s4, sizeof(s4));
    g_tiff_errors = 0;
    uint8_t tiny[7]{};
    EXPECT_EQ(horAcc8(tif, tiny, 7), 0);
    EXPECT_EQ(g_tiff_errors, 1);

    std::vector<uint16_t> u16(37);
    for (size_t i = 0; i < u16.size(); i++)
        u16[i] = static_cast<uint16_t>(0x1200 + i);
    auto u16_orig = u16;
    swabShort(u16.data(), static_cast<ptrdiff_t>(u16.size()));
    for (size_t i = 0; i < u16.size(); i++)
        EXPECT_EQ(u16[i], __builtin_bswap16(u16_orig[i]));

    std::vector<uint8_t> trip(35 * 3);
    for (size_t i = 0; i < trip.size(); i++)
        trip[i] = static_cast<uint8_t>(i);
    auto trip_orig = trip;
    swabTriples(trip.data(), 35);
    for (size_t i = 0; i < 35; i++) {
        EXPECT_EQ(trip[i * 3 + 0], trip_orig[i * 3 + 2]);
        EXPECT_EQ(trip[i * 3 + 1], trip_orig[i * 3 + 1]);
        EXPECT_EQ(trip[i * 3 + 2], trip_orig[i * 3 + 0]);
    }

    std::vector<uint32_t> u32(19);
    for (size_t i = 0; i < u32.size(); i++)
        u32[i] = 0x11223300u + static_cast<uint32_t>(i);
    auto u32_orig = u32;
    swabLong(u32.data(), static_cast<ptrdiff_t>(u32.size()));
    for (size_t i = 0; i < u32.size(); i++)
        EXPECT_EQ(u32[i], __builtin_bswap32(u32_orig[i]));

    std::vector<uint64_t> u64(11);
    for (size_t i = 0; i < u64.size(); i++)
        u64[i] = 0x0102030405060700ull + i;
    auto u64_orig = u64;
    swabLong8(u64.data(), static_cast<ptrdiff_t>(u64.size()));
    for (size_t i = 0; i < u64.size(); i++)
        EXPECT_EQ(u64[i], __builtin_bswap64(u64_orig[i]));

    std::vector<uint8_t> bits(256);
    for (size_t i = 0; i < 256; i++)
        bits[i] = static_cast<uint8_t>(i);
    reverseBits(bits.data(), 256);
    for (size_t i = 0; i < 256; i++) {
        uint8_t want = 0;
        for (int k = 0; k < 8; k++)
            if (i & (1u << k))
                want |= static_cast<uint8_t>(1u << (7 - k));
        EXPECT_EQ(bits[i], want);
    }

    uint8_t encoded[] = {2, 'A', 'B', 'C', 0x80, static_cast<uint8_t>(-19), 'X', 0, 'Z'};
    uint8_t *bp = encoded;
    ptrdiff_t cc = sizeof(encoded);
    memcpy(tif + 0x488, &bp, sizeof(bp));
    memcpy(tif + 0x490, &cc, sizeof(cc));
    uint8_t out[24]{};
    ASSERT_EQ(packbits(tif, out, 24, 0), 1);
    EXPECT_EQ(memcmp(out, "ABCXXXXXXXXXXXXXXXXXXXXZ", 24), 0);
}

struct GifStream {
    std::vector<uint8_t> data;
    size_t pos = 0;
};

GifStream *g_gif_stream = nullptr;

int mockGifRead(void *, uint8_t *buf, int len)
{
    size_t avail = g_gif_stream->data.size() - g_gif_stream->pos;
    size_t n = std::min(static_cast<size_t>(len), avail);
    memcpy(buf, g_gif_stream->data.data() + g_gif_stream->pos, n);
    g_gif_stream->pos += n;
    return static_cast<int>(n);
}

int mockGifBufferedOutput(void *, uint8_t *buf, int c)
{
    if (c == 4096) {
        if (buf[0] != 0) {
            g_gif_stream->data.push_back(buf[0]);
            g_gif_stream->data.insert(g_gif_stream->data.end(), buf + 1, buf + 1 + buf[0]);
            buf[0] = 0;
        }
        g_gif_stream->data.push_back(0);
        return 1;
    }
    if (buf[0] == 255) {
        g_gif_stream->data.push_back(255);
        g_gif_stream->data.insert(g_gif_stream->data.end(), buf + 1, buf + 256);
        buf[0] = 0;
    }
    buf[++buf[0]] = static_cast<uint8_t>(c);
    return 1;
}

TEST(ImageIOSpliceTest, GifLzwRoundTripAll7Routines)
{
    auto raw = slurp(kBundlePath);
    a64x_splice_bundle b{};
    ASSERT_EQ(openBundle(raw, &b), 0);
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "imageio_gif",
                          {{"0x187938000+0", reinterpret_cast<const void *>(mockGifRead)},
                           {"0x187937408+0", reinterpret_cast<const void *>(mockGifBufferedOutput)}}));

    using DecompLineFn = int (*)(void *, uint8_t *, int);
    using CompLineFn = int (*)(void *, const uint8_t *, int);
    using CompOutFn = int (*)(void *, int);
    using ClearHtFn = void (*)(void *);
    using InsertHtFn = void (*)(void *, uint32_t, int);
    using ExistsHtFn = int (*)(void *, uint32_t);

    auto decompLine = unit.entryByVa<DecompLineFn>(0x187938288);
    auto compLine = unit.entryByVa<CompLineFn>(0x187936e54);
    auto compOut = unit.entryByVa<CompOutFn>(0x1879372c8);
    auto clearHt = unit.entryByVa<ClearHtFn>(0x187938a90);
    auto insertHt = unit.entryByVa<InsertHtFn>(0x187938acc);
    auto existsHt = unit.entryByVa<ExistsHtFn>(0x187938b14);
    ASSERT_TRUE(decompLine && compLine && compOut && clearHt && insertHt && existsHt);

    std::vector<uint32_t> ht(8192);
    clearHt(ht.data());
    insertHt(ht.data(), 0x12345u, 777);
    EXPECT_EQ(existsHt(ht.data(), 0x12345u), 777);
    EXPECT_EQ(existsHt(ht.data(), 0x12346u), -1);

    for (int bpp : {2, 4, 8}) {
        const size_t total = 24000;
        const uint8_t mask = static_cast<uint8_t>((1u << bpp) - 1u);
        std::vector<uint8_t> pixels(total);
        for (size_t i = 0; i < total; i++) {
            if (i < 6000)
                pixels[i] = static_cast<uint8_t>(((i / 17) ^ (i % 7)) & mask);
            else if (i < 12000)
                pixels[i] = static_cast<uint8_t>((i / 3) & mask);  // long runs -> KwKwK
            else
                pixels[i] = static_cast<uint8_t>(((i * 73 + 19) ^ (i >> 3)) & mask);
        }

        GifStream stream;
        g_gif_stream = &stream;

        std::vector<uint8_t> gif(0x80, 0), priv(0x4168, 0);
        void *priv_ptr = priv.data();
        void *ht_ptr = ht.data();
        memcpy(gif.data() + 0x70, &priv_ptr, sizeof(priv_ptr));
        memcpy(priv.data() + 0x4158, &ht_ptr, sizeof(ht_ptr));

        int clear_code = 1 << bpp;
        int eof_code = clear_code + 1;
        int running_code = eof_code + 1;
        int running_bits = bpp + 1;
        int max_code1 = 1 << running_bits;
        int crnt_code = 4097;  // FIRST_CODE
        unsigned long pixel_count = total;
        memcpy(priv.data() + 0x08, &bpp, 4);
        memcpy(priv.data() + 0x0c, &clear_code, 4);
        memcpy(priv.data() + 0x10, &eof_code, 4);
        memcpy(priv.data() + 0x14, &running_code, 4);
        memcpy(priv.data() + 0x18, &running_bits, 4);
        memcpy(priv.data() + 0x1c, &max_code1, 4);
        memcpy(priv.data() + 0x24, &crnt_code, 4);
        memcpy(priv.data() + 0x38, &pixel_count, 8);
        clearHt(ht.data());
        ASSERT_EQ(compOut(gif.data(), clear_code), 1);

        const int line_len = 240;
        for (size_t off = 0; off < total; off += line_len) {
            pixel_count -= line_len;
            memcpy(priv.data() + 0x38, &pixel_count, 8);
            ASSERT_EQ(compLine(gif.data(), pixels.data() + off, line_len), 1);
        }
        ASSERT_FALSE(stream.data.empty());

        std::fill(priv.begin(), priv.end(), 0);
        memset(priv.data() + 0x2158, 0x10, 0x2000);
        int last_code = 0x1010;
        running_code = eof_code + 1;
        running_bits = bpp + 1;
        max_code1 = 1 << running_bits;
        memcpy(priv.data() + 0x08, &bpp, 4);
        memcpy(priv.data() + 0x0c, &clear_code, 4);
        memcpy(priv.data() + 0x10, &eof_code, 4);
        memcpy(priv.data() + 0x14, &running_code, 4);
        memcpy(priv.data() + 0x18, &running_bits, 4);
        memcpy(priv.data() + 0x1c, &max_code1, 4);
        memcpy(priv.data() + 0x20, &last_code, 4);

        std::vector<uint8_t> decoded(total, 0);
        size_t off = 0;
        while (off < total) {
            int chunk = static_cast<int>(std::min(size_t{137}, total - off));
            ASSERT_EQ(decompLine(gif.data(), decoded.data() + off, chunk), 1) << "bpp=" << bpp << " off=" << off;
            off += static_cast<size_t>(chunk);
        }
        EXPECT_EQ(decoded, pixels) << "bpp=" << bpp;
    }
}

}  // namespace
