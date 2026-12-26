// SPDX-License-Identifier: MIT
#include "device_harness.h"

#include <gtest/gtest.h>
#include <vector>

#include "../../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../../../kits/SwitchGM20BEmit/test/method_checks.h"
#include "../glass_scale.h"

namespace {

using namespace gm20b;

struct DecodedMethod {
    uint32_t subc;
    uint32_t method;
    uint32_t value;
};

std::vector<DecodedMethod> decodePushWords(const uint32_t *words, size_t count)
{
    std::vector<DecodedMethod> out;
    uint32_t op = 0, subc = 0, m = 0, left = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t w = words[i];
        if (left) {
            out.push_back({subc, m, w});
            --left;
            if (op == 1 || op == 5)
                m += 4;
            if (op == 5)
                op = 3;
            continue;
        }
        if (!w)
            continue;
        op = w >> 29;
        subc = (w >> 13) & 7u;
        m = (w & 0xfffu) << 2;
        if (op == 4)
            out.push_back({subc, m, (w >> 16) & 0x1fffu});
        else
            left = (w >> 16) & 0x1fffu;
    }
    return out;
}

Texture makeLinearOrTiled(uint64_t va, uint32_t w, uint32_t h, uint32_t fmt, bool blockLinear = true)
{
    Texture t;
    t.va = va;
    t.width = w;
    t.height = h;
    t.format = fmt;
    t.bpp = fmt == 115 ? 8 : 4;
    t.pitch = ((w * t.bpp + 63u) & ~63u);
    t.blockLinear = blockLinear;
    t.blockHeight = blockLinear ? 4 : 0;
    t.type = fx::kTexTwoD;
    t.samples = 1;
    t.depth = 1;
    return t;
}

TEST(GlassScale, FormatMappingAndSrgbRejection)
{
    setGlassHalfResEnabledForTest(true);
    EXPECT_EQ(glassScaleTwodFormat(80), NV902D_SET_DST_FORMAT_V_A8R8G8B8);
    EXPECT_EQ(glassScaleTwodFormat(70), NV902D_SET_DST_FORMAT_V_A8B8G8R8);
    EXPECT_EQ(glassScaleTwodFormat(115), NV902D_SET_DST_FORMAT_V_RF16_GF16_BF16_AF16);
    EXPECT_EQ(glassScaleTwodFormat(81), 0u);   // BGRA8Unorm_sRGB
    EXPECT_EQ(glassScaleTwodFormat(71), 0u);   // RGBA8Unorm_sRGB
    EXPECT_EQ(glassScaleTwodFormat(550), 0u);  // BGR10_XR

    // sRGB surfaces must explicitly report SrgbFormat fallback (0x902D bilinear filters in raw byte space).
    const Texture srcSrgb = makeLinearOrTiled(0x10000000ull, 720, 1280, 81);
    const Texture dstSrgb = makeLinearOrTiled(0x20000000ull, 360, 640, 81);
    const GlassScaleDecision dSrgb = planGlassDownsample({&srcSrgb, &dstSrgb});
    EXPECT_FALSE(dSrgb.eligible);
    EXPECT_EQ(dSrgb.fallback, GlassScaleFallback::SrgbFormat);

    // Mismatched linear formats must fail with UnsupportedFormat.
    const Texture srcBgra = makeLinearOrTiled(0x10000000ull, 720, 1280, 80);
    const Texture dstRgba = makeLinearOrTiled(0x20000000ull, 360, 640, 70);
    const GlassScaleDecision dMismatch = planGlassDownsample({&srcBgra, &dstRgba});
    EXPECT_FALSE(dMismatch.eligible);
    EXPECT_EQ(dMismatch.fallback, GlassScaleFallback::UnsupportedFormat);

    // Unsupported XR format fails cleanly.
    const Texture srcXr = makeLinearOrTiled(0x10000000ull, 720, 1280, 550);
    const Texture dstXr = makeLinearOrTiled(0x20000000ull, 360, 640, 550);
    const GlassScaleDecision dXr = planGlassDownsample({&srcXr, &dstXr});
    EXPECT_FALSE(dXr.eligible);
    EXPECT_EQ(dXr.fallback, GlassScaleFallback::UnsupportedFormat);
}

TEST(GlassScale, DimensionCropAndSamplingFixedPoint)
{
    setGlassHalfResEnabledForTest(true);
    // Below 256x256 threshold -> TooSmall.
    const Texture smallSrc = makeLinearOrTiled(0x10000000ull, 255, 512, 80);
    const Texture smallDst = makeLinearOrTiled(0x20000000ull, 128, 256, 80);
    const GlassScaleDecision dSmall = planGlassDownsample({&smallSrc, &smallDst});
    EXPECT_FALSE(dSmall.eligible);
    EXPECT_EQ(dSmall.fallback, GlassScaleFallback::TooSmall);

    // Exact 2:1 full-screen 720x1280 -> 360x640 BGRA8.
    const Texture src = makeLinearOrTiled(0x10000000ull, 720, 1280, 80);
    const Texture dst = makeLinearOrTiled(0x20000000ull, 360, 640, 80);
    const GlassScaleDecision d = planGlassDownsample({&src, &dst}, {kGlassMinDimension, true});
    ASSERT_TRUE(d.eligible);
    EXPECT_EQ(d.fallback, GlassScaleFallback::None);
    EXPECT_EQ(d.twodFormat, NV902D_SET_DST_FORMAT_V_A8R8G8B8);
    EXPECT_EQ(d.du, 2ull << 32);
    EXPECT_EQ(d.dv, 2ull << 32);
    // Corner origin + du/2 = 1.0 texel center between source texels 0 and 1.
    EXPECT_EQ(d.srcX, 1ull << 32);
    EXPECT_EQ(d.srcY, 1ull << 32);

    // Sub-crop 512x512 at (64, 128) -> 256x256.
    const Texture cropDst = makeLinearOrTiled(0x20000000ull, 256, 256, 80);
    const GlassScaleDecision dCrop = planGlassDownsample({&src, &cropDst, {64, 128, 512, 512}, {0, 0, 256, 256}});
    ASSERT_TRUE(dCrop.eligible);
    EXPECT_EQ(dCrop.du, 2ull << 32);
    EXPECT_EQ(dCrop.dv, 2ull << 32);
    EXPECT_EQ(dCrop.srcX, (64ull << 32) + (1ull << 32));
    EXPECT_EQ(dCrop.srcY, (128ull << 32) + (1ull << 32));

    // Odd source dimensions (513x385 -> 257x193) accepted.
    const Texture oddSrc = makeLinearOrTiled(0x10000000ull, 513, 385, 115);
    const Texture oddDst = makeLinearOrTiled(0x20000000ull, 257, 193, 115);
    const GlassScaleDecision dOdd = planGlassDownsample({&oddSrc, &oddDst}, {kGlassMinDimension, true});
    ASSERT_TRUE(dOdd.eligible);
    EXPECT_EQ(dOdd.twodFormat, NV902D_SET_DST_FORMAT_V_RF16_GF16_BF16_AF16);

    // Out-of-bounds crop rejected.
    const GlassScaleDecision dOob = planGlassDownsample({&src, &cropDst, {500, 0, 512, 512}, {0, 0, 256, 256}});
    EXPECT_FALSE(dOob.eligible);
    EXPECT_EQ(dOob.fallback, GlassScaleFallback::InvalidCrop);

    // Non-half ratio rejected when requireHalfRatio is set.
    const GlassScaleDecision dNonHalf =
        planGlassDownsample({&src, &dst, {0, 0, 720, 1280}, {0, 0, 180, 320}}, {kGlassMinDimension, true});
    EXPECT_FALSE(dNonHalf.eligible);
    EXPECT_EQ(dNonHalf.fallback, GlassScaleFallback::InvalidCrop);
}

TEST(GlassScale, LayoutShaderFlagsAndDisableToggle)
{
    setGlassHalfResEnabledForTest(true);
    const Texture goodSrc = makeLinearOrTiled(0x10000000ull, 720, 1280, 80);
    const Texture goodDst = makeLinearOrTiled(0x20000000ull, 360, 640, 80);

    // MSAA, rotated, 3D, non-identity swizzle, overlapping storage, and misaligned VA all fall back cleanly.
    Texture bad = goodSrc;
    bad.samples = 4;
    EXPECT_EQ(planGlassDownsample({&bad, &goodDst}).fallback, GlassScaleFallback::UnsupportedLayout);

    bad = goodSrc;
    bad.rotation = 1;
    EXPECT_EQ(planGlassDownsample({&bad, &goodDst}).fallback, GlassScaleFallback::UnsupportedLayout);

    bad = goodSrc;
    bad.type = 7;
    EXPECT_EQ(planGlassDownsample({&bad, &goodDst}).fallback, GlassScaleFallback::UnsupportedLayout);

    bad = goodSrc;
    bad.swizzle[0] = 3;
    EXPECT_EQ(planGlassDownsample({&bad, &goodDst}).fallback, GlassScaleFallback::UnsupportedLayout);

    bad = goodSrc;
    bad.va += 16;
    EXPECT_EQ(planGlassDownsample({&bad, &goodDst}).fallback, GlassScaleFallback::UnsupportedLayout);

    EXPECT_EQ(planGlassDownsample({&goodSrc, &goodSrc}).fallback, GlassScaleFallback::UnsupportedLayout);

    // Extra shader side effects must fall back cleanly.
    GlassScaleRequest req = {&goodSrc, &goodDst};
    req.hasEdgeClear = true;
    EXPECT_EQ(planGlassDownsample(req).fallback, GlassScaleFallback::UnsupportedShader);
    req.hasEdgeClear = false;
    req.hasDebugMagenta = true;
    EXPECT_EQ(planGlassDownsample(req).fallback, GlassScaleFallback::UnsupportedShader);
    req.hasDebugMagenta = false;
    req.hasAuxiliaryWrites = true;
    EXPECT_EQ(planGlassDownsample(req).fallback, GlassScaleFallback::UnsupportedShader);
    req.hasAuxiliaryWrites = false;
    req.passKind = BackdropPassKind::GlassMaterial;
    EXPECT_EQ(planGlassDownsample(req).fallback, GlassScaleFallback::UnsupportedShader);

    // Env opt-out toggle.
    setGlassHalfResEnabledForTest(false);
    EXPECT_EQ(planGlassDownsample({&goodSrc, &goodDst}).fallback, GlassScaleFallback::Disabled);
    setGlassHalfResEnabledForTest(true);
    resetGlassHalfResEnabledForTest();
}

TEST(GlassScale, EmitGlassDownsampleProducesValidTwodPushbuffer)
{
    setGlassHalfResEnabledForTest(true);
    const Texture src = makeLinearOrTiled(0x10000000ull, 720, 1280, 80);
    Texture dst = makeLinearOrTiled(0x20000000ull, 360, 640, 80);
    const GlassScaleDecision d = planGlassDownsample({&src, &dst});
    ASSERT_TRUE(d.eligible);

    uint32_t storage[128] = {};
    Push push = {storage, storage + 128};
    const uint64_t genBefore = dst.readWriteGeneration();
    ASSERT_TRUE(emitGlassDownsample(push, src, dst, d, true));
    EXPECT_EQ(dst.readWriteGeneration(), genBefore + 1u);

    const uint32_t count = static_cast<uint32_t>(push.at - storage);
    ASSERT_GT(count, 16u);
    ASSERT_LE(count, kGlassScalePushWords);

    EXPECT_TRUE(switch_gm20b_test::expectSegmentMethods(storage, &count, 1));

    const auto methods = decodePushWords(storage, count);
    bool sawPreWfi = false, sawDstFmt = false, sawSrcFmt = false, sawSampleMode = false;
    bool sawTwodInval = false, sawTwodWfi = false, sawPostTexInval = false;
    uint32_t duInt = 0, dvInt = 0, sxInt = 0, syInt = 0;

    for (const DecodedMethod &m : methods) {
        if (m.subc == SUBC_3D && m.method == NVB197_WAIT_FOR_IDLE && !sawDstFmt)
            sawPreWfi = true;
        if (m.subc == SUBC_2D && m.method == NV902D_SET_DST_FORMAT) {
            sawDstFmt = true;
            EXPECT_EQ(m.value, NV902D_SET_DST_FORMAT_V_A8R8G8B8);
        }
        if (m.subc == SUBC_2D && m.method == NV902D_SET_SRC_FORMAT) {
            sawSrcFmt = true;
            EXPECT_EQ(m.value, NV902D_SET_DST_FORMAT_V_A8R8G8B8);
        }
        if (m.subc == SUBC_2D && m.method == NV902D_TWOD_INVALIDATE_TEXTURE_DATA_CACHE)
            sawTwodInval = true;
        if (m.subc == SUBC_2D && m.method == NV902D_SET_PIXELS_FROM_MEMORY_SAMPLE_MODE) {
            sawSampleMode = true;
            const uint32_t wantMode = NVDEF(NV902D, SET_PIXELS_FROM_MEMORY_SAMPLE_MODE, ORIGIN, CORNER) |
                                      NVDEF(NV902D, SET_PIXELS_FROM_MEMORY_SAMPLE_MODE, FILTER, BILINEAR);
            EXPECT_EQ(m.value, wantMode);
        }
        if (m.subc == SUBC_2D && m.method == NV902D_SET_PIXELS_FROM_MEMORY_DU_DX_INT)
            duInt = m.value;
        if (m.subc == SUBC_2D && m.method == NV902D_SET_PIXELS_FROM_MEMORY_DV_DY_INT)
            dvInt = m.value;
        if (m.subc == SUBC_2D && m.method == NV902D_SET_PIXELS_FROM_MEMORY_SRC_X0_INT)
            sxInt = m.value;
        if (m.subc == SUBC_2D && m.method == NV902D_PIXELS_FROM_MEMORY_SRC_Y0_INT)
            syInt = m.value;
        if (m.subc == SUBC_2D && m.method == NV902D_WAIT_FOR_IDLE)
            sawTwodWfi = true;
        if (m.subc == SUBC_3D && m.method == NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI)
            sawPostTexInval = true;
    }

    EXPECT_TRUE(sawPreWfi);
    EXPECT_TRUE(sawDstFmt);
    EXPECT_TRUE(sawSrcFmt);
    EXPECT_TRUE(sawTwodInval);
    EXPECT_TRUE(sawSampleMode);
    EXPECT_EQ(duInt, 2u);
    EXPECT_EQ(dvInt, 2u);
    EXPECT_EQ(sxInt, 1u);
    EXPECT_EQ(syInt, 1u);
    EXPECT_TRUE(sawTwodWfi);
    EXPECT_TRUE(sawPostTexInval);
}

class GlassScaleDeviceTest : public harness::DeviceTest {};

TEST_F(GlassScaleDeviceTest, CommandBufferSubmitsTwodDownsampleWithZeroComputeLaunches)
{
    setGlassHalfResEnabledForTest(true);
    Texture src, dst;
    ASSERT_TRUE(dev.createTexture(720, 1280, 80, src));
    ASSERT_TRUE(dev.createTexture(360, 640, 80, dst));

    const GlassScaleDecision decision = planGlassDownsample({&src, &dst}, {kGlassMinDimension, true});
    ASSERT_TRUE(decision.eligible);

    const size_t firstJob = kernel_model::model.jobs.size();
    const uint64_t dstGenBefore = dst.readWriteGeneration();

    CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    ASSERT_TRUE(cb->downsampleGlassBackdrop(src, dst, decision));
    uint32_t seqno = 0;
    ASSERT_TRUE(cb->commit(seqno));
    EXPECT_GT(seqno, 0u);

    EXPECT_GT(dst.readWriteGeneration(), dstGenBefore);
    ASSERT_GT(kernel_model::model.jobs.size(), firstJob);

    bool sawTwodFormat = false;
    bool sawComputeLaunch = false;
    for (size_t j = firstJob; j < kernel_model::model.jobs.size(); ++j) {
        const auto &words = kernel_model::model.jobs[j].words;
        for (const DecodedMethod &m : decodePushWords(words.data(), words.size())) {
            if (m.subc == SUBC_2D && m.method == NV902D_SET_DST_FORMAT)
                sawTwodFormat = true;
            if (m.subc == SUBC_COMPUTE && m.method == NVB1C0_LAUNCH_DMA)
                sawComputeLaunch = true;
        }
    }
    EXPECT_TRUE(sawTwodFormat);
    EXPECT_FALSE(sawComputeLaunch);

    dev.destroyTexture(dst);
    dev.destroyTexture(src);
}

TEST(GlassScale, BlurCopyShaderAndCaptureConstantGuards)
{
    EXPECT_TRUE(isBlurCopyDownsampleShader("blur_copy_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("variable_blur_copy_base_mip_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("variable_blur_downsample_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("variable_blur_downsample_compute_agx2"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("downsample_blur_2_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("downsample_blur_4_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("downsample_4_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader("narrow_blur_15_compute"));
    EXPECT_FALSE(isBlurCopyDownsampleShader(nullptr));

    const std::string valid24B119 =
        "fc_backdrop_downsample:53:01 fc_backdrop_edge_clear:53:00 fc_blend_function:49:3f "
        "fc_clamp_color:53:00 fc_color_opcodes0:52:00000000 fc_color_opcodes1:52:00000000 "
        "fc_color_opcodes_ext0:50:0000 fc_color_opcodes_ext1:50:0000 fc_debug_backdrop_magenta:53:00 "
        "fc_has_color_cube0:53:00 fc_has_color_params:53:00 fc_has_color_trc0:53:00 fc_has_edr_factor:53:00 "
        "fc_has_gamma_luts:53:00 fc_has_hdr_scale:53:00 fc_has_lut_tex:53:00 fc_has_noise_tex:53:00 "
        "fc_has_premultiply:53:00 fc_has_ycbcr_matrix:53:00 fc_single_quad_backdrop:53:01";
    EXPECT_TRUE(isSimpleBackdropCaptureConstants(valid24B119));
    EXPECT_TRUE(isSimpleBackdropCaptureConstants("fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_backdrop_edge_clear:53:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_has_edr_factor:53:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_has_premultiply:53:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_has_color_params:53:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_blend_function:49:01"));
    EXPECT_FALSE(isSimpleBackdropCaptureConstants(
        "fc_backdrop_downsample:53:01 fc_single_quad_backdrop:53:01 fc_color_opcodes0:52:01000000"));
}

TEST(GlassScale, PlanBlurCopyDownsampleValidatesUniformsAndExactCrop)
{
    setGlassHalfResEnabledForTest(true);
    const Texture src = makeLinearOrTiled(0x10000000ull, 720, 1280, 80);
    const Texture dst = makeLinearOrTiled(0x20000000ull, 360, 640, 80);
    const uint32_t grid[3] = {384, 640, 1};
    const uint32_t threads[3] = {32, 32, 1};
    const GlassScalePolicy halfPolicy{kGlassMinDimension, true};

    ComputeBlurUniforms u = {};
    u.tgBounds[0] = 0;
    u.tgBounds[1] = 0;
    u.tgBounds[2] = 360;
    u.tgBounds[3] = 640;
    u.groupSize[0] = 32;
    u.groupSize[1] = 32;
    u.edrScale = 0x3c00u;
    u.dstVertexToTexScale[0] = 2.0f;
    u.dstVertexToTexScale[1] = 2.0f;
    u.texMat[0] = 1.0f;
    u.texMat[1] = 1.0f;
    u.srcSize[0] = 1.0f / 720.0f;
    u.srcSize[1] = 1.0f / 1280.0f;

    const GlassScaleDecision d = planBlurCopyDownsample(src, dst, &u, sizeof(u), grid, threads, halfPolicy);
    ASSERT_TRUE(d.eligible);
    EXPECT_EQ(d.du, 2ull << 32);
    EXPECT_EQ(d.dv, 2ull << 32);
    EXPECT_EQ(d.srcX, 1ull << 32);
    EXPECT_EQ(d.srcY, 1ull << 32);

    const Texture cropDst = makeLinearOrTiled(0x20000000ull, 256, 256, 80);
    ComputeBlurUniforms uCrop = u;
    uCrop.tgBounds[2] = 256;
    uCrop.tgBounds[3] = 256;
    uCrop.dstVertexToTexOffset[0] = 64.0f;
    uCrop.dstVertexToTexOffset[1] = 128.0f;
    const uint32_t cropGrid[3] = {256, 256, 1};
    const GlassScaleDecision dCrop =
        planBlurCopyDownsample(src, cropDst, &uCrop, sizeof(uCrop), cropGrid, threads, halfPolicy);
    ASSERT_TRUE(dCrop.eligible);
    EXPECT_EQ(dCrop.srcCrop.x, 64u);
    EXPECT_EQ(dCrop.srcCrop.y, 128u);
    EXPECT_EQ(dCrop.srcCrop.width, 512u);
    EXPECT_EQ(dCrop.srcCrop.height, 512u);
    EXPECT_EQ(dCrop.srcX, (64ull << 32) + (1ull << 32));
    EXPECT_EQ(dCrop.srcY, (128ull << 32) + (1ull << 32));

    ComputeBlurUniforms bad = u;
    bad.edrScale = 0x4000u;
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &bad, sizeof(bad), grid, threads, halfPolicy).eligible);

    bad = u;
    bad.tgOffsetX = 1;
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &bad, sizeof(bad), grid, threads, halfPolicy).eligible);

    bad = u;
    bad.tgBounds[2] = 359;
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &bad, sizeof(bad), grid, threads, halfPolicy).eligible);

    bad = u;
    bad.texMat[0] = -1.0f;
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &bad, sizeof(bad), grid, threads, halfPolicy).eligible);

    bad = u;
    bad.groupSize[0] = 16;
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &bad, sizeof(bad), grid, threads, halfPolicy).eligible);

    const uint32_t shortGrid[3] = {320, 640, 1};
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &u, sizeof(u), shortGrid, threads, halfPolicy).eligible);
    EXPECT_FALSE(planBlurCopyDownsample(src, dst, &u, sizeof(u) - 1, grid, threads, halfPolicy).eligible);

    const Texture srcSrgb = makeLinearOrTiled(0x10000000ull, 720, 1280, 81);
    const Texture dstSrgb = makeLinearOrTiled(0x20000000ull, 360, 640, 81);
    const GlassScaleDecision dSrgb = planBlurCopyDownsample(srcSrgb, dstSrgb, &u, sizeof(u), grid, threads, halfPolicy);
    EXPECT_FALSE(dSrgb.eligible);
    EXPECT_EQ(dSrgb.fallback, GlassScaleFallback::SrgbFormat);

    resetGlassHalfResEnabledForTest();
}

}  // namespace
