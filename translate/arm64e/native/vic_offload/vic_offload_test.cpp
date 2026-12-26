// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "translate/arm64e/native/vic_offload/vic_offload_test_harness.h"

namespace {

using namespace switch_vic_test;

struct VicOffload : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

TEST_F(VicOffload, BundleIntegrityArmv80NoIndirectBranchesAndGapReach)
{
    ASSERT_EQ(b.nunits, 2u);
    EXPECT_EQ(verifyStrictArmv80(b, false), "");

    for (uint32_t ui = 0; ui < b.nunits; ++ui) {
        const a64x_splice_unit &u = b.units[ui];
        const char *name = a64x_splice_str(&b, u.name_off);
        EXPECT_GT(u.text_size, 0u) << name;
        for (uint32_t off = 0; off < u.text_size; off += 4) {
            const uint32_t w = readU32(b.code + u.code_off + off);
            if ((w & 0xFE000000u) == 0xD6000000u)
                EXPECT_EQ(w, 0xD65F03C0u) << name << " emitted forbidden indirect branch at +" << off;
        }
        const uint64_t gap = std::strcmp(name, "vimage_vic") == 0 ? 0x247fd2000ULL : 0x187fc1000ULL;
        for (uint32_t j = 0; j < u.nimports; ++j) {
            const a64x_splice_import &im = b.imports[u.first_import + j];
            if (!im.target_va)
                continue;
            const uint64_t dist = im.target_va > gap ? im.target_va - gap : gap - im.target_va;
            if (im.is_call <= A64X_SPLICE_IMP_BL)
                EXPECT_LT(dist, 124ULL << 20) << name;
            else
                EXPECT_LT(dist, (4ULL << 30) - 4096ULL) << name;
        }
    }
}

TEST_F(VicOffload, VImageScaleYuvPermuteAndRgb888)
{
    LoadedUnit unit;
    ASSERT_TRUE(unit.allocDataArena(4096));
    uint8_t *cfInit = unit.data_mem + 0x3c2u;
    uint32_t *taskSelf = reinterpret_cast<uint32_t *>(unit.data_mem + 0x078u);
    *cfInit = 1u;
    *taskSelf = kFakeTaskPort;

    MockMap mocks = {
        {"0x1edd9f3c2", cfInit},
        {"_mach_task_self_+0", taskSelf},
        {"0x2480d5fd0", reinterpret_cast<const void *>(mockIOObjectRelease)},
        {"0x2480d6000", reinterpret_cast<const void *>(mockIOServiceMatching)},
        {"0x2480d8fc0", reinterpret_cast<const void *>(mockIOServiceGetMatchingService)},
        {"0x2480d9890", reinterpret_cast<const void *>(mockIOServiceClose)},
        {"0x2480d98a0", reinterpret_cast<const void *>(mockIOServiceOpen)},
        {"0x2480df1e0", reinterpret_cast<const void *>(mockIOConnectCallMethod)},
        {"_vImageScale_ARGB8888+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageScale_Planar8+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageConvert_420Yp8_CbCr8ToARGB8888+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageConvert_ARGB8888To420Yp8_CbCr8+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImagePermuteChannels_ARGB8888+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageConvert_BGRA8888toRGB888+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageConvert_RGBA8888toRGB888+4", reinterpret_cast<const void *>(mockVImageFallback)},
        {"_vImageConvert_ARGB8888toRGB888+4", reinterpret_cast<const void *>(mockVImageFallback)},
    };
    ASSERT_TRUE(unit.load(b, "vimage_vic", mocks));

    using ScaleFn = long (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, void *, uint32_t);
    using YccToArgbFn = long (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, const SwitchVImageBuffer *,
                                 const SwitchVImageYpCbCrToARGB *, const uint8_t[4], uint8_t, uint32_t);
    using ArgbToYccFn = long (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, const SwitchVImageBuffer *,
                                 const SwitchVImageARGBToYpCbCr *, const uint8_t[4], uint32_t);
    using PermuteFn = long (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, const uint8_t[4], uint32_t);
    using ToRgbFn = long (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, uint32_t);

    auto scaleArgb = unit.entry<ScaleFn>("_vImageScale_ARGB8888");
    auto scalePlanar = unit.entry<ScaleFn>("_vImageScale_Planar8");
    auto yccToArgb = unit.entry<YccToArgbFn>("_vImageConvert_420Yp8_CbCr8ToARGB8888");
    auto argbToYcc = unit.entry<ArgbToYccFn>("_vImageConvert_ARGB8888To420Yp8_CbCr8");
    auto permuteArgb = unit.entry<PermuteFn>("_vImagePermuteChannels_ARGB8888");
    auto bgraToRgb = unit.entry<ToRgbFn>("_vImageConvert_BGRA8888toRGB888");
    auto rgbaToRgb = unit.entry<ToRgbFn>("_vImageConvert_RGBA8888toRGB888");
    auto argbToRgb = unit.entry<ToRgbFn>("_vImageConvert_ARGB8888toRGB888");
    ASSERT_TRUE(scaleArgb && scalePlanar && yccToArgb && argbToYcc && permuteArgb && bgraToRgb && rgbaToRgb &&
                argbToRgb);

    {
        AlignedBuf srcMem(256u * 256u * 4u);
        AlignedBuf dstMem(128u * 128u * 4u);
        for (size_t i = 0; i < 256u * 256u; ++i) {
            srcMem.ptr[i * 4 + 0] = 0x11u;
            srcMem.ptr[i * 4 + 1] = 0x22u;
            srcMem.ptr[i * 4 + 2] = 0x33u;
            srcMem.ptr[i * 4 + 3] = 0xeeu;
        }
        SwitchVImageBuffer src = {srcMem.ptr, 256, 256, 256 * 4};
        SwitchVImageBuffer dst = {dstMem.ptr, 128, 128, 128 * 4};

        gIO = IOKitMockState{};
        EXPECT_EQ(scaleArgb(&src, &dst, nullptr, 0u), 0L);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(gIO.releaseCalls, 1);
        EXPECT_EQ(gIO.closeCalls, 1);
        EXPECT_EQ(gIO.fallbackCalls, 0);
        EXPECT_EQ(dstMem.ptr[0], 0x11u);
        EXPECT_EQ(dstMem.ptr[1], 0x22u);
        EXPECT_EQ(dstMem.ptr[2], 0x33u);
        EXPECT_EQ(dstMem.ptr[3], 0xeeu);

        gIO = IOKitMockState{};
        EXPECT_EQ(scaleArgb(&src, &dst, nullptr, 32u), kFallbackSentinel);
        EXPECT_EQ(scaleArgb(&src, &dst, nullptr, 128u), kFallbackSentinel);
        EXPECT_EQ(gIO.connectCallCount, 0);
        EXPECT_EQ(gIO.fallbackCalls, 2);

        gIO = IOKitMockState{};
        *cfInit = 0u;
        EXPECT_EQ(scaleArgb(&src, &dst, nullptr, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.matchCalls, 0);
        EXPECT_EQ(gIO.fallbackCalls, 1);
        *cfInit = 1u;

        gIO = IOKitMockState{};
        gIO.denyOpen = true;
        EXPECT_EQ(scaleArgb(&src, &dst, nullptr, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.openCalls, 1);
        EXPECT_EQ(gIO.releaseCalls, 1);
        EXPECT_EQ(gIO.closeCalls, 0);
        EXPECT_EQ(gIO.fallbackCalls, 1);

        SwitchVImageBuffer smallSrc = {srcMem.ptr, 32, 32, 256};
        SwitchVImageBuffer smallDst = {dstMem.ptr, 32, 32, 128};
        gIO = IOKitMockState{};
        EXPECT_EQ(scaleArgb(&smallSrc, &smallDst, nullptr, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.matchCalls, 0);
    }

    {
        AlignedBuf srcMem(512u * 256u);
        AlignedBuf dstMem(256u * 128u);
        std::memset(srcMem.ptr, 0x5au, 512u * 256u);
        SwitchVImageBuffer src = {srcMem.ptr, 256, 512, 512};
        SwitchVImageBuffer dst = {dstMem.ptr, 128, 256, 256};
        gIO = IOKitMockState{};
        EXPECT_EQ(scalePlanar(&src, &dst, nullptr, 0u), 0L);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(dstMem.ptr[0], 0x5au);
    }

    {
        AlignedBuf yMem(256u * 256u);
        AlignedBuf uvMem(256u * 128u);
        AlignedBuf dstMem(256u * 256u * 4u);
        std::memset(yMem.ptr, 235u, 256u * 256u);
        std::memset(uvMem.ptr, 128u, 256u * 128u);
        SwitchVImageBuffer yBuf = {yMem.ptr, 256, 256, 256};
        SwitchVImageBuffer uvBuf = {uvMem.ptr, 128, 128, 256};
        SwitchVImageBuffer dst = {dstMem.ptr, 256, 256, 256 * 4};
        const auto info = makeYccToArgbInfo(false, SWITCH_VIC_MATRIX_709);
        const uint8_t bgraMap[4] = {3, 2, 1, 0};

        gIO = IOKitMockState{};
        EXPECT_EQ(yccToArgb(&yBuf, &uvBuf, &dst, &info, bgraMap, 0x99u, 0u), 0L);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(gIO.lastReq.src.fourcc, TEGRA_VIC_FOURCC('4', '2', '0', 'v'));
        EXPECT_EQ(gIO.lastReq.src.colorMatrix, SWITCH_VIC_MATRIX_709);
        EXPECT_EQ(gIO.lastReq.dst.fourcc, TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'));
        EXPECT_GE(dstMem.ptr[0], 250u);
        EXPECT_GE(dstMem.ptr[1], 250u);
        EXPECT_GE(dstMem.ptr[2], 250u);
        EXPECT_EQ(dstMem.ptr[3], 0x99u);

        auto badInfo = info;
        badInfo.coeffs[1] ^= 1u;
        gIO = IOKitMockState{};
        EXPECT_EQ(yccToArgb(&yBuf, &uvBuf, &dst, &badInfo, bgraMap, 0xffu, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.connectCallCount, 0);
        EXPECT_EQ(gIO.fallbackCalls, 1);
    }

    {
        AlignedBuf srcMem(256u * 256u * 4u);
        AlignedBuf yMem(256u * 256u);
        AlignedBuf uvMem(256u * 128u);
        std::memset(srcMem.ptr, 255u, 256u * 256u * 4u);
        SwitchVImageBuffer src = {srcMem.ptr, 256, 256, 256 * 4};
        SwitchVImageBuffer yBuf = {yMem.ptr, 256, 256, 256};
        SwitchVImageBuffer uvBuf = {uvMem.ptr, 128, 128, 256};
        const auto info = makeArgbToYccInfo(true, SWITCH_VIC_MATRIX_601);
        const uint8_t rgbaMap[4] = {3, 0, 1, 2};

        gIO = IOKitMockState{};
        EXPECT_EQ(argbToYcc(&src, &yBuf, &uvBuf, &info, rgbaMap, 0u), 0L);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(gIO.lastReq.src.fourcc, TEGRA_VIC_FOURCC('R', 'G', 'B', 'A'));
        EXPECT_EQ(gIO.lastReq.dst.fourcc, TEGRA_VIC_FOURCC('4', '2', '0', 'f'));
        EXPECT_GE(yMem.ptr[0], 252u);
        EXPECT_NEAR(uvMem.ptr[0], 128, 2);
        EXPECT_NEAR(uvMem.ptr[1], 128, 2);
    }

    {
        AlignedBuf bigSrc(512u * 512u * 4u);
        AlignedBuf bigDst(512u * 512u * 4u);
        for (size_t i = 0; i < 512u * 512u; ++i) {
            bigSrc.ptr[i * 4 + 0] = 0x10u;
            bigSrc.ptr[i * 4 + 1] = 0x20u;
            bigSrc.ptr[i * 4 + 2] = 0x30u;
            bigSrc.ptr[i * 4 + 3] = 0x40u;
        }
        SwitchVImageBuffer src = {bigSrc.ptr, 512, 512, 512 * 4};
        SwitchVImageBuffer dst = {bigDst.ptr, 512, 512, 512 * 4};
        const uint8_t swapRB[4] = {2, 1, 0, 3};
        gIO = IOKitMockState{};
        EXPECT_EQ(permuteArgb(&src, &dst, swapRB, 0u), 0L);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(bigDst.ptr[0], 0x30u);
        EXPECT_EQ(bigDst.ptr[1], 0x20u);
        EXPECT_EQ(bigDst.ptr[2], 0x10u);
        EXPECT_EQ(bigDst.ptr[3], 0x40u);

        gIO = IOKitMockState{};
        gIO.denyOpen = true;
        std::memset(bigDst.ptr, 0, 16);
        EXPECT_EQ(permuteArgb(&src, &dst, swapRB, 0u), 0L);
        EXPECT_EQ(gIO.fallbackCalls, 0);
        EXPECT_EQ(bigDst.ptr[0], 0x30u);
        EXPECT_EQ(bigDst.ptr[1], 0x20u);
        EXPECT_EQ(bigDst.ptr[2], 0x10u);
        EXPECT_EQ(bigDst.ptr[3], 0x40u);

        const uint8_t exotic[4] = {2, 0, 0, 3};
        for (size_t w = 1; w <= 67; ++w) {
            const size_t stride = w * 4u + 12u;
            std::vector<uint8_t> in(stride * 2u);
            std::vector<uint8_t> out(stride * 2u, 0xccu);
            for (size_t i = 0; i < in.size(); ++i)
                in[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xffu);
            SwitchVImageBuffer sb = {in.data(), 2, w, stride};
            SwitchVImageBuffer db = {out.data(), 2, w, stride};
            EXPECT_EQ(permuteArgb(&sb, &db, exotic, 0u), 0L);
            for (size_t y = 0; y < 2; ++y) {
                for (size_t x = 0; x < w; ++x) {
                    const uint8_t *sp = in.data() + y * stride + x * 4u;
                    const uint8_t *dp = out.data() + y * stride + x * 4u;
                    for (int k = 0; k < 4; ++k)
                        EXPECT_EQ(dp[k], sp[exotic[k]]);
                }
            }
            std::vector<uint8_t> inplace = in;
            SwitchVImageBuffer ib = {inplace.data(), 2, w, stride};
            EXPECT_EQ(permuteArgb(&ib, &ib, exotic, 0u), 0L);
            for (size_t y = 0; y < 2; ++y)
                EXPECT_EQ(std::memcmp(inplace.data() + y * stride, out.data() + y * stride, w * 4u), 0);
        }

        const uint8_t badMap[4] = {0, 1, 2, 4};
        gIO = IOKitMockState{};
        EXPECT_EQ(permuteArgb(&src, &dst, badMap, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.fallbackCalls, 1);
    }

    {
        struct Case {
            ToRgbFn fn;
            uint32_t c0, c1, c2;
        };

        const Case cases[3] = {
            {bgraToRgb, 2, 1, 0},
            {rgbaToRgb, 0, 1, 2},
            {argbToRgb, 1, 2, 3},
        };
        for (const auto &tc : cases) {
            for (size_t w = 0; w <= 67; ++w) {
                const size_t sStride = w * 4u + 16u;
                const size_t dStride = w * 3u + 11u;
                std::vector<uint8_t> in(sStride * 3u);
                std::vector<uint8_t> out(dStride * 3u, 0xa5u);
                for (size_t i = 0; i < in.size(); ++i)
                    in[i] = static_cast<uint8_t>((i * 53u + 7u) & 0xffu);
                SwitchVImageBuffer sb = {in.data(), 3, w, sStride};
                SwitchVImageBuffer db = {out.data(), 3, w, dStride};
                gIO = IOKitMockState{};
                EXPECT_EQ(tc.fn(&sb, &db, 0u), 0L);
                EXPECT_EQ(gIO.fallbackCalls, 0);
                for (size_t y = 0; y < 3; ++y) {
                    for (size_t x = 0; x < w; ++x) {
                        const uint8_t *sp = in.data() + y * sStride + x * 4u;
                        const uint8_t *dp = out.data() + y * dStride + x * 3u;
                        EXPECT_EQ(dp[0], sp[tc.c0]);
                        EXPECT_EQ(dp[1], sp[tc.c1]);
                        EXPECT_EQ(dp[2], sp[tc.c2]);
                    }
                }
            }
        }
        std::vector<uint8_t> buf(4096, 0x33u);
        SwitchVImageBuffer a = {buf.data(), 16, 16, 64};
        SwitchVImageBuffer b2 = {buf.data(), 16, 16, 48};
        gIO = IOKitMockState{};
        EXPECT_EQ(bgraToRgb(&a, &b2, 0u), kFallbackSentinel);
        EXPECT_EQ(gIO.fallbackCalls, 1);
    }
}

TEST_F(VicOffload, CoreGraphicsCGBltCopyAndFill)
{
    LoadedUnit unit;
    ASSERT_TRUE(unit.allocDataArena(4096));
    uint8_t *cfInit = unit.data_mem + 0x3c2u;
    uint32_t *taskSelf = reinterpret_cast<uint32_t *>(unit.data_mem + 0x078u);
    *cfInit = 1u;
    *taskSelf = kFakeTaskPort;

    MockMap mocks = {
        {"0x1edd9f3c2", cfInit},
        {"_mach_task_self_+0", taskSelf},
        {"0x188148100", reinterpret_cast<const void *>(mockIOServiceClose)},
        {"0x1881503e0", reinterpret_cast<const void *>(mockIOObjectRelease)},
        {"0x188150450", reinterpret_cast<const void *>(mockIOServiceGetMatchingService)},
        {"0x188150470", reinterpret_cast<const void *>(mockIOServiceMatching)},
        {"0x18815e680", reinterpret_cast<const void *>(mockIOConnectCallMethod)},
        {"0x18815e690", reinterpret_cast<const void *>(mockIOServiceOpen)},
        {"_CGBlt_copyBytes+4", reinterpret_cast<const void *>(mockCGBltFallback)},
        {"_CGBlt_fillBytes+4", reinterpret_cast<const void *>(mockCGBltFallback)},
    };
    ASSERT_TRUE(unit.load(b, "coregraphics_vic", mocks));

    using CopyFn = void (*)(int, int, const void *, void *, int, int);
    using FillFn = void (*)(int, int, uint32_t, void *, int);
    auto copyBytes = unit.entry<CopyFn>("_CGBlt_copyBytes");
    auto fillBytes = unit.entry<FillFn>("_CGBlt_fillBytes");
    ASSERT_TRUE(copyBytes && fillBytes);

    {
        AlignedBuf srcMem(2048u * 256u);
        AlignedBuf dstMem(2048u * 256u);
        std::memset(dstMem.ptr, 0x77u, dstMem.size);
        for (uint32_t y = 0; y < 256; ++y) {
            for (uint32_t x = 0; x < 1024; ++x)
                srcMem.ptr[y * 2048u + x] = static_cast<uint8_t>((x * 3u + y * 5u) & 0xffu);
        }

        gIO = IOKitMockState{};
        copyBytes(1024, 256, srcMem.ptr, dstMem.ptr, 2048, 2048);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(gIO.releaseCalls, 1);
        EXPECT_EQ(gIO.closeCalls, 1);
        EXPECT_EQ(gIO.fallbackCalls, 0);
        for (uint32_t y = 0; y < 256; ++y) {
            EXPECT_EQ(std::memcmp(srcMem.ptr + y * 2048u, dstMem.ptr + y * 2048u, 1024u), 0);
            EXPECT_EQ(dstMem.ptr[y * 2048u + 1024u], 0x77u);
        }

        gIO = IOKitMockState{};
        copyBytes(256, 64, srcMem.ptr, dstMem.ptr, 256, 256);
        copyBytes(1024, 256, srcMem.ptr, dstMem.ptr, -2048, 2048);
        copyBytes(1024, 256, srcMem.ptr + 16, dstMem.ptr, 2048, 2048);
        copyBytes(1024, 256, srcMem.ptr, srcMem.ptr + 256, 2048, 2048);
        EXPECT_EQ(gIO.connectCallCount, 0);
        EXPECT_EQ(gIO.fallbackCalls, 4);
    }

    {
        AlignedBuf dstMem(1024u * 256u);
        gIO = IOKitMockState{};
        fillBytes(1024, 256, 0xaabbccddU, dstMem.ptr, 1024);
        EXPECT_EQ(gIO.connectCallCount, 1);
        EXPECT_EQ(gIO.fallbackCalls, 0);
        for (size_t i = 0; i < 256u * 256u; ++i) {
            uint32_t word = 0;
            std::memcpy(&word, dstMem.ptr + i * 4u, 4u);
            ASSERT_EQ(word, 0xaabbccddU) << "at pixel " << i;
        }

        gIO = IOKitMockState{};
        gIO.denyOpen = true;
        fillBytes(1024, 256, 0x11223344U, dstMem.ptr, 1024);
        EXPECT_EQ(gIO.releaseCalls, 1);
        EXPECT_EQ(gIO.closeCalls, 0);
        EXPECT_EQ(gIO.fallbackCalls, 1);

        gIO = IOKitMockState{};
        *cfInit = 0u;
        fillBytes(1024, 256, 0x11223344U, dstMem.ptr, 1024);
        EXPECT_EQ(gIO.matchCalls, 0);
        EXPECT_EQ(gIO.fallbackCalls, 1);
    }
}

}  // namespace
