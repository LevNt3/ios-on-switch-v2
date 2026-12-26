// SPDX-License-Identifier: MIT
// A kernel's buffer bound at an address off 16 bytes whose record names no residual word for it, on the facade over
// the kernel model (facade_compute.h): a slot its program never addresses, bound in place at its base rounded down
// to 16 bytes (gm20b::kernelBufferDescriptor) with no copy around the launch, where raw once refused it as compute.off16.
// A texture over a buffer whose rows and start are 16 bytes off 32 is sampled through a pool image the copy engine
// fills (gpu.cpp createBufferTexture), where raw once refused to make it. None of it opens m2v.
#include "facade_compute.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using namespace harness;

constexpr uint32_t kCopy = 4, kCompute = 1, kBytes = 256, kOffset = 4;
// NVB0B5 OFFSET_IN_UPPER .. OFFSET_OUT_LOWER, LINE_LENGTH_IN, LAUNCH_DMA; NVB1C0 SEND_PCAS_A
constexpr uint32_t kOffsetIn = 0x0400, kOffsetOutLower = 0x040c, kLineLength = 0x0418, kLaunchDma = 0x0300,
                   kSendPcasA = 0x02b4;

id<MTLDevice> gDevice;
id<MTLComputePipelineState> gState, gTextureState;

// Kernel 0's record with one buffer entry at slot 0 that it writes, its residual word none
gm20b::PackKernel noResidualRecord(uint32_t maxThreads)
{
    gm20b::PackKernel k = kernelRecord(0, maxThreads);
    k.entries = 1;
    k.setBytes = 16;
    k.entry[0] = {0, uint8_t(gm20b::KernelBuffer), 0, 0};
    return k;
}

// Kernel 1's record: the RGBA8 texture at slot 0, read
gm20b::PackKernel textureRecord(uint32_t maxThreads)
{
    gm20b::AirHash air;
    air.fill(uint8_t(kKernelSeed + 1));
    const uint32_t threads[3] = {2, 1, 1};
    gm20b::BoundTexture bound[1] = {{0, MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 1, 1, {2, 3, 4, 5}}};
    const std::string key =
        gm20b::computeKey(air, "", maxThreads, false, threads, "", gm20b::computeTextures(bound, 1), "");
    gm20b::PackKernel k = kernelRecord(1, maxThreads);
    k.keyHash = gm20b::computeKeyHash(key);
    k.entries = 1;
    k.setBytes = 16;
    k.entry[0] = {0, uint8_t(gm20b::KernelTexture), 0, 0};
    k.readOnlyEntries = 1;
    return k;
}

struct Copy {
    uint64_t in, out;
    uint32_t bytes;
};

struct Submitted {
    std::string order;  // C a data copy, L a launch
    std::vector<Copy> copies;
};

// The copy engine's data copies and the compute launches of every job submitted from `first` on, in order
Submitted submitted(size_t first)
{
    Submitted s;
    uint32_t offsets[4] = {}, line = 0;
    kernel_model::forEachJobMethod(first, [&](uint32_t sub, uint32_t m, uint32_t value) {
        if (sub == kCopy && m >= kOffsetIn && m <= kOffsetOutLower)
            offsets[(m - kOffsetIn) / 4] = value;
        else if (sub == kCopy && m == kLineLength)
            line = value;
        else if (sub == kCopy && m == kLaunchDma && (value & 3)) {
            s.order += 'C';
            s.copies.push_back(
                {uint64_t(offsets[0]) << 32 | offsets[1], uint64_t(offsets[2]) << 32 | offsets[3], line});
        } else if (sub == kCompute && m == kSendPcasA) {
            s.order += 'L';
        }
    });
    return s;
}

class FacadeKernelWindow : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        const uint32_t maxThreads = defaultMaxThreads();
        gDevice =
            open(writePack(packKey(MTLPixelFormatBGRA8Unorm), {noResidualRecord(maxThreads), textureRecord(maxThreads)},
                           {kernelFacts(0, maxThreads), kernelFacts(1, maxThreads)}));
        ASSERT_TRUE(gDevice != nil);
        id<MTLComputePipelineState> states[2] = {};
        openKernelStates(gDevice, states, 2);
        gState = states[0];
        gTextureState = states[1];
    }

    // One command buffer of a dispatch per offset, each binding `buffer` at slot 0 there, in one encoder
    struct Ran {
        MTLCommandBufferStatus status;
        Submitted work;
    };

    Ran dispatch(id<MTLBuffer> buffer, std::initializer_list<NSUInteger> offsets)
    {
        const size_t jobs = kernel_model::model.jobs.size();
        id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:gState];
        for (NSUInteger offset : offsets) {
            [e setBuffer:buffer offset:offset atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        return {cb.status, submitted(jobs)};
    }
};

TEST_F(FacadeKernelWindow, ABufferOffSixteenWithNoResidualWordRunsRawInPlace)
{
    id<MTLBuffer> buffer = [gDevice newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
    ASSERT_TRUE(buffer != nil);
    ASSERT_NE((buffer.gpuAddress + kOffset) & 15, 0u);
    for (const NSUInteger offset : {NSUInteger(kOffset), NSUInteger(16)}) {
        SCOPED_TRACE(offset);
        dispatch(buffer, {offset});  // the first finds the kernel in the pack off the encoding thread
        const Ran ran = dispatch(buffer, {offset});
        EXPECT_EQ(ran.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(ran.work.order, "L") << "no copy around the launch";
    }
}

TEST_F(FacadeKernelWindow, ATextureOverABufferWithRowsOffThirtyTwoIsSampledThroughItsPoolImage)
{
    constexpr NSUInteger kRow = 48, kStart = 48, kWidth = 12, kHeight = 8;
    id<MTLBuffer> buffer = [gDevice newBufferWithLength:kStart + kRow * kHeight options:MTLResourceStorageModeShared];
    ASSERT_TRUE(buffer != nil);
    ASSERT_EQ((buffer.gpuAddress + kStart) % 32, 16u);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:kWidth
                                                                                height:kHeight
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [buffer newTextureWithDescriptor:d offset:kStart bytesPerRow:kRow];
    ASSERT_TRUE(texture != nil);
    auto run = [&] {
        const size_t jobs = kernel_model::model.jobs.size();
        id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:gTextureState];
        [e setTexture:texture atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        return Ran{cb.status, submitted(jobs)};
    };
    run();
    const Ran ran = run();
    EXPECT_EQ(ran.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(ran.work.order, "CL") << "its pool image filled from the rows, then the launch; nothing written back";
}

// dispatch_regions.h: threads past 2^32 - 1 on an axis have no thread_position_in_grid; the command buffer fails
// with an error line, nothing launched, m2v never opened (raw once refused it to m2v as compute.nokernel)
TEST_F(FacadeKernelWindow, AGridPastAThreadsPositionFailsTheCommandBuffer)
{
    id<MTLBuffer> buffer = [gDevice newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
    ASSERT_TRUE(buffer != nil);
    for (int run = 0; run < 2; ++run) {
        const size_t jobs = kernel_model::model.jobs.size();
        id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:gState];
        [e setBuffer:buffer offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(NSUInteger(1) << 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
        EXPECT_EQ(cb.error.code, MTLCommandBufferErrorInvalidResource);
        EXPECT_EQ(submitted(jobs).order.find('L'), std::string::npos);
    }
}

}  // namespace
