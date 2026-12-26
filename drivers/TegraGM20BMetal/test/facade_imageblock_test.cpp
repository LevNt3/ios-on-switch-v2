// SPDX-License-Identifier: MIT
// A compute encoder's imageblock size (setImageblockWidth:height:) on the facade over the kernel model
// (facade_compute.h). A kernel with an explicit imageblock is compiled for one size (compute_key.h's ib field), so the
// size the encoder holds is part of which kernel a dispatch runs: Core Animation's compute blur sets 32 by 32 before
// each of its dispatches (24B119 CA::OGL::MetalContext::compute_blur_surface) and its variable blur 16 by 32.
#include "facade_compute.h"
#include "model_gpu.h"
#include "../../../kits/SwitchGM20B/SwitchGM20BCompute.h"
#include "../gm20b_cache.h"

#include <gtest/gtest.h>
#include <array>
#include <string>
#include <vector>

namespace {

using namespace harness;

const uint32_t kThreads[3] = {32, 32, 1};
const uint32_t kBlock[2] = {32, 32}, kOtherBlock[2] = {16, 32}, kNoBlock[2] = {0, 0};
constexpr uint32_t kRasterWidth = 12, kRasterHeightDepth = 13, kQmdRootLo = 29, kRootPush = 0x700;
constexpr int8_t kMaskedRegionWord = 8;

id<MTLDevice> gDevice;
id<MTLComputePipelineState> gState, gMaskedState;

std::string keyAt(uint32_t maxThreads, const uint32_t block[2], uint8_t regionMode = gm20b::kComputeRegionNone,
                  uint32_t kernelIndex = 0)
{
    gm20b::AirHash air;
    air.fill(uint8_t(kKernelSeed + kernelIndex));
    return gm20b::computeKey(air, "", maxThreads, false, kThreads, "", "", "", regionMode,
                             gm20b::computeImageblock(block));
}

// Kernel 0's record at 32 by 32 threads, made for a 32 by 32 imageblock
gm20b::PackKernel blockRecord(uint32_t maxThreads)
{
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(keyAt(maxThreads, kBlock));
    k.regionWord = -1;
    k.qmd[kThreadsWord] = kThreads[0] << 16;
    k.qmd[kThreadsWord + 1] = kThreads[1] | kThreads[2] << 16;
    return k;
}

gm20b::PackKernel maskedRecord(uint32_t maxThreads)
{
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(keyAt(maxThreads, kBlock, gm20b::kComputeRegionMasked, 1));
    k.regionWord = kMaskedRegionWord;
    k.qmd[kThreadsWord] = kThreads[0] << 16;
    k.qmd[kThreadsWord + 1] = kThreads[1] | kThreads[2] << 16;
    k.qmd[SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CONSTANT_BUFFER_VALID(0))] |= 1;
    return k;
}

id<MTLTexture> blurTexture(MTLTextureUsage usage)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:96
                                                                                height:64
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return [gDevice newTextureWithDescriptor:d];
}

struct Ran {
    MTLCommandBufferStatus status;
    std::string path;
    uint32_t launched;
};

template <typename Encode> Ran ran(Encode encode)
{
    const size_t jobs = kernel_model::model.jobs.size();
    id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:gState];
    encode(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    NSString *path = [(id)cb valueForKey:@"switchMetalPath"];
    return {cb.status, path.UTF8String ?: "", computeLaunches(jobs)};
}

void dispatchOne(id<MTLComputeCommandEncoder> e)
{
    [e dispatchThreadgroups:MTLSizeMake(3, 2, 1)
        threadsPerThreadgroup:MTLSizeMake(kThreads[0], kThreads[1], kThreads[2])];
}

class FacadeImageblock : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        const uint32_t maxThreads = defaultMaxThreads();
        std::vector<gm20b::PackKernel> kernels = {blockRecord(maxThreads), blurRecord(maxThreads, kThreads, kBlock),
                                                  maskedRecord(maxThreads)};
        gm20b::PackComputeFacts maskedFacts = kernelFacts(1, maxThreads);
        maskedFacts.flags = gm20b::kComputeFactsMaskGrid;
        std::vector<gm20b::PackComputeFacts> facts = {kernelFacts(0, maxThreads), maskedFacts};
        gDevice = open(writePack(packKey(MTLPixelFormatBGRA8Unorm), kernels, facts));
        ASSERT_TRUE(gDevice != nil);
        // the same kernel at no imageblock size and at another one: what the compiler answers for a kernel with an
        // explicit imageblock made at the wrong size
        gm20b::RecordCache cache;
        ASSERT_TRUE(cache.attach(dir(), 0, 1 << 20));
        for (const uint32_t *block : {kNoBlock, kOtherBlock}) {
            gm20b::CacheKey refused;
            refused.key = "kernel | " + keyAt(maxThreads, block);
            ASSERT_TRUE(cache.storeKernel(refused, nullptr, "plan: InvalidImageblockSize"));
        }
        id<MTLComputePipelineState> states[2] = {};
        openKernelStates(gDevice, states, 2);
        gState = states[0];
        gMaskedState = states[1];
    }
};

TEST_F(FacadeImageblock, ADispatchRunsTheKernelMadeForTheEncodersImageblockSize)
{
    const Ran r = ran([](id<MTLComputeCommandEncoder> e) {
        [e setImageblockWidth:kBlock[0] height:kBlock[1]];
        dispatchOne(e);
        dispatchOne(e);
    });
    EXPECT_EQ(r.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(r.path, "gm20b");
    EXPECT_EQ(r.launched, 2u);
}

// As Core Animation's compute blur records a pass: the source and the destination, the size, the grid. The
// destination is one its kernels may write: made with ShaderWrite (the variable blur's pyramid) or with the block
// writes bit alone (the blur chain's surfaces)
TEST_F(FacadeImageblock, ADispatchOverTheTexturesItsKernelReadsAndWritesIsKeyedByThemAndTheSize)
{
    id<MTLTexture> from = blurTexture(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    for (const MTLTextureUsage writes : {MTLTextureUsage(MTLTextureUsageShaderWrite), kBlockWritesUsage}) {
        SCOPED_TRACE(writes);
        id<MTLTexture> to = blurTexture(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | writes);
        ASSERT_TRUE(to != nil);
        const Ran r = ran([&](id<MTLComputeCommandEncoder> e) {
            [e setTexture:from atIndex:0];
            [e setTexture:to atIndex:1];
            [e setImageblockWidth:kBlock[0] height:kBlock[1]];
            dispatchOne(e);
        });
        EXPECT_EQ(r.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(r.path, "gm20b");
        EXPECT_EQ(r.launched, 1u);
    }
}

// The size is the encoder's state as its bindings are: a later call replaces it for the dispatches after it, and an
// encoder that never sets one has none
TEST_F(FacadeImageblock, TheSizeIsTheEncodersStateFromTheCallOn)
{
    const Ran unset = ran([](id<MTLComputeCommandEncoder> e) {
        dispatchOne(e);
    });
    EXPECT_EQ(unset.status, MTLCommandBufferStatusError);
    EXPECT_EQ(unset.path, "error:compute.nokernel");
    EXPECT_EQ(unset.launched, 0u);

    const Ran replaced = ran([](id<MTLComputeCommandEncoder> e) {
        [e setImageblockWidth:kBlock[0] height:kBlock[1]];
        [e setImageblockWidth:kOtherBlock[0] height:kOtherBlock[1]];
        dispatchOne(e);
    });
    EXPECT_EQ(replaced.status, MTLCommandBufferStatusError);
    EXPECT_EQ(replaced.path, "error:compute.nokernel");

    const Ran restored = ran([](id<MTLComputeCommandEncoder> e) {
        [e setImageblockWidth:kOtherBlock[0] height:kOtherBlock[1]];
        [e setImageblockWidth:kBlock[0] height:kBlock[1]];
        dispatchOne(e);
    });
    EXPECT_EQ(restored.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(restored.launched, 1u);
}

TEST_F(FacadeImageblock, MaskedEdgeDispatchRunsArbitraryGridSizesWithOnePackedKernel)
{
    struct Case {
        std::array<uint32_t, 3> grid;
        std::array<uint32_t, 3> groups;
    };

    const std::array<Case, 3> cases = {{
        {{50, 40, 1}, {2, 2, 1}},
        {{307, 195, 1}, {10, 7, 1}},
        {{33, 17, 1}, {2, 1, 1}},
    }};
    for (const Case &c : cases) {
        std::vector<std::array<uint32_t, 3>> launched;
        std::vector<std::array<uint32_t, 3>> locals;
        std::vector<std::array<uint32_t, 8>> regions;
        model_gpu::Gpu gpu([&](uint32_t *qmd, predication_model::Gpu &g) {
            launched.push_back({qmd[kRasterWidth], qmd[kRasterHeightDepth] & 0xffff, qmd[kRasterHeightDepth] >> 16});
            locals.push_back({qmd[kThreadsWord] >> 16, qmd[kThreadsWord + 1] & 0xffff, qmd[kThreadsWord + 1] >> 16});
            const uint64_t root = uint64_t(qmd[kQmdRootLo + 1] & 0xff) << 32 | qmd[kQmdRootLo];
            std::array<uint32_t, 8> words{};
            memcpy(words.data(), g.at(root + kRootPush + 4 * kMaskedRegionWord), sizeof words);
            regions.push_back(words);
        });
        id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:gMaskedState];
        [e setImageblockWidth:kBlock[0] height:kBlock[1]];
        [e dispatchThreads:MTLSizeMake(c.grid[0], c.grid[1], c.grid[2])
            threadsPerThreadgroup:MTLSizeMake(kThreads[0], kThreads[1], kThreads[2])];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted) << (cb.error.description.UTF8String ?: "");
        NSString *path = [(id)cb valueForKey:@"switchMetalPath"];
        EXPECT_EQ(std::string(path.UTF8String ?: ""), "gm20b");
        ASSERT_FALSE(launched.empty());
        uint64_t groupsCovered = 0;
        uint32_t want[8] = {};
        ASSERT_TRUE(gm20b::computeRegionWords({0, 0, 0}, c.grid, {kThreads[0], kThreads[1], kThreads[2]}, want));
        for (size_t k = 0; k < launched.size(); ++k) {
            groupsCovered += uint64_t(launched[k][0]) * launched[k][1] * launched[k][2];
            EXPECT_EQ(locals[k], (std::array<uint32_t, 3>{kThreads[0], kThreads[1], kThreads[2]}));
            for (size_t i = 0; i < 8; ++i)
                EXPECT_EQ(regions[k][i], want[i]) << "launch " << k << " word " << i;
        }
        EXPECT_EQ(groupsCovered, uint64_t(c.groups[0]) * c.groups[1] * c.groups[2]);
    }
}

}  // namespace
