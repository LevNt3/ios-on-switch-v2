// SPDX-License-Identifier: MIT
// A resolve into a multisampled texture as the device submits it (resolve_twod.cpp): the one-sample
// resolve written into each of its samples by the 2D engine's point-sampled scale onto its sample grid.
#include "device_harness.h"
#include "../push.h"
#include "kits/SwitchGM20B/SwitchGM20B2D.h"
#include <map>
#include <vector>

namespace {

// The 2D subchannel's methods from job `first` on, the last value each took
std::map<uint32_t, uint32_t> twodMethods(size_t first)
{
    std::map<uint32_t, uint32_t> out;
    kernel_model::forEachJobMethod(first, [&](uint32_t subc, uint32_t m, uint32_t v) {
        if (subc == gm20b::SUBC_2D)
            out[m] = v;
    });
    return out;
}

using DeviceResolveTwod = harness::DeviceTest;

// Each pixel's two samples sit side by side in the grid: the scale covers 2w x h of it at half a source texel a step,
// point sampled, so both read their pixel's texel
TEST_F(DeviceResolveTwod, AResolveIntoAMultisampledTextureFillsEverySample)
{
    gm20b::Texture ms, one;
    ASSERT_TRUE(dev.createStoredMultisample(16, 8, 70, 2, ms));
    ASSERT_TRUE(dev.createTexture(16, 8, 70, one, false, true));
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    const size_t first = kernel_model::model.jobs.size();
    ASSERT_TRUE(cb->spreadSamples(one, ms, 12, 8));
    uint32_t seq = 0;
    ASSERT_TRUE(cb->commit(seq));
    const auto m = twodMethods(first);
    EXPECT_EQ(m.at(NV902D_SET_DST_FORMAT), uint32_t(NV902D_SET_DST_FORMAT_V_A8B8G8R8)) << "RGBA8Unorm's own";
    EXPECT_EQ(m.at(NV902D_SET_DST_WIDTH), 32u) << "the sample grid: two columns a pixel";
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DST_WIDTH), 24u) << "the render area's 12 pixels, two samples each";
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DST_HEIGHT), 8u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DU_DX_FRAC), 0x80000000u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DU_DX_INT), 0u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DV_DY_INT), 1u) << "one sample row a pixel at 2x";
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_SAMPLE_MODE) >> 4 & 1,
              uint32_t(NV902D_SET_PIXELS_FROM_MEMORY_SAMPLE_MODE_FILTER_POINT));
    EXPECT_EQ(uint64_t(m.at(NV902D_SET_DST_OFFSET_UPPER)) << 32 | m.at(NV902D_SET_DST_OFFSET_LOWER), ms.va);
    EXPECT_EQ(uint64_t(m.at(NV902D_SET_SRC_OFFSET_UPPER)) << 32 | m.at(NV902D_SET_SRC_OFFSET_LOWER), one.va);
}

TEST_F(DeviceResolveTwod, APartialResolveScalesOnlyTheResolvedArea)
{
    gm20b::Texture ms, one;
    ASSERT_TRUE(dev.createStoredMultisample(32, 24, 70, 4, ms));
    ASSERT_TRUE(dev.createTexture(24, 16, 70, one, false, true));
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    const size_t first = kernel_model::model.jobs.size();
    ASSERT_TRUE(cb->resolveTwod(ms, one, false, false, 12, 8));
    EXPECT_FALSE(cb->resolveTwod(ms, one, false, false, 0, 8));
    EXPECT_FALSE(cb->resolveTwod(ms, one, false, false, 12, 0));
    uint32_t seq = 0;
    ASSERT_TRUE(cb->commit(seq));
    const auto m = twodMethods(first);
    EXPECT_EQ(m.at(NV902D_SET_DST_WIDTH), 24u);
    EXPECT_EQ(m.at(NV902D_SET_DST_HEIGHT), 16u);
    EXPECT_EQ(m.at(NV902D_SET_SRC_WIDTH), 64u);
    EXPECT_EQ(m.at(NV902D_SET_SRC_HEIGHT), 48u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DST_WIDTH), 12u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DST_HEIGHT), 8u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DU_DX_INT), 2u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_DV_DY_INT), 2u);
    EXPECT_EQ(m.at(NV902D_SET_PIXELS_FROM_MEMORY_SRC_X0_INT), 1u);
    EXPECT_EQ(m.at(NV902D_PIXELS_FROM_MEMORY_SRC_Y0_INT), 1u);
    EXPECT_EQ(uint64_t(m.at(NV902D_SET_DST_OFFSET_UPPER)) << 32 | m.at(NV902D_SET_DST_OFFSET_LOWER), one.va);
    EXPECT_EQ(uint64_t(m.at(NV902D_SET_SRC_OFFSET_UPPER)) << 32 | m.at(NV902D_SET_SRC_OFFSET_LOWER), ms.va);

    gm20b::CommandBuffer *cb2 = dev.begin();
    ASSERT_NE(cb2, nullptr);
    const size_t second = kernel_model::model.jobs.size();
    ASSERT_TRUE(cb2->resolveTwod(ms, one, true, true, 12, 8));
    ASSERT_TRUE(cb2->commit(seq));
    const auto m2 = twodMethods(second);
    EXPECT_EQ(m2.at(NV902D_RENDER_SOLID_PRIM_POINT_SET_X(1)), 24u);
    EXPECT_EQ(m2.at(NV902D_RENDER_SOLID_PRIM_POINT_Y(1)), 16u);
}

// A one-sample image of another format, or a multisampled texture of none the engine holds, is not spread
TEST_F(DeviceResolveTwod, ASpreadOfAnotherFormatRecordsNothing)
{
    gm20b::Texture ms, one;
    ASSERT_TRUE(dev.createStoredMultisample(16, 8, 70, 4, ms));
    ASSERT_TRUE(dev.createTexture(16, 8, 80, one, false, true));
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    EXPECT_FALSE(cb->spreadSamples(one, ms, 16, 8));
    cb->abandon();
}

}  // namespace
