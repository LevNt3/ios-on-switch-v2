// SPDX-License-Identifier: MIT
// Safe CPU resolve fast path for small host-visible counter ranges vs GPU compute resolve when in-flight writes exist.
#include "facade_compiler_store.h"
#include "../TegraGM20BMetalCounters.h"
#include "../counter_kernel.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>
#include <cstring>
#include <vector>

namespace {

using namespace harness;

void cpuFastPathAndSameCbGpuOrdering()
{
    LibraryCompiler compiler;
    ASSERT_TRUE(compiler.serve());
    compiler.made.metallib =
        made_metallib::thin({gm20b::counters::kResolveFunction, gm20b::counters::kResolveBytesFunction}, {2, 2},
                            {made_metallib::wrappedBitcode(0x61), made_metallib::wrappedBitcode(0x62)}, {}, 0xC4);
    kernel_model::model.powerUp({0x70000000ull, 0x912345678ull});
    id<MTLDevice> device = completing();
    ASSERT_TRUE(device != nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    ASSERT_TRUE(queue != nil);

    NSError *error = nil;
    id<MTLCounterSampleBuffer> samples =
        [(SwitchMetalDevice *)device newCounterSampleBufferWithLength:16 * gm20b::counters::kSampleBytes
                                                                label:@"test"
                                                                error:&error];
    ASSERT_TRUE(samples != nil);
    auto *sb = (SwitchMetalCounterSampleBuffer *)samples;
    ASSERT_NE(sb->_storage, nullptr);
    ASSERT_NE(sb->_storage->_raw.cpu, nullptr);

    auto *records = reinterpret_cast<gm20b::counters::Record *>(sb->_storage->_raw.cpu);
    for (uint32_t i = 0; i < 6; ++i) {
        records[i].payload = i == 3 ? 0u : gm20b::counters::kPayload;
        records[i].zero = 0;
        records[i].units = 0x70000000ull + 384ull * i;
    }

    id<MTLBuffer> dst = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
    ASSERT_TRUE(dst != nil);
    std::memset(dst.contents, 0x33, 128);

    // 1. Idle CPU fast path (aligned and unaligned offsets): resolves directly with 0 compute dispatches and 0 compiles.
    const size_t jobsBefore = kernel_model::model.jobs.size();
    const size_t asksBefore = compiler.asked.size();
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit resolveCounters:samples inRange:NSMakeRange(1, 4) destinationBuffer:dst destinationOffset:8];
        [blit resolveCounters:samples inRange:NSMakeRange(0, 2) destinationBuffer:dst destinationOffset:41];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    }
    EXPECT_FALSE(computeLaunched(jobsBefore));
    EXPECT_EQ(compiler.asked.size(), asksBefore);

    const TegraGM20BAbiClockAnchors anchors = gm20bClockAnchorsNow();
    const auto *out = static_cast<const uint8_t *>(dst.contents);
    for (size_t i = 0; i < 8; ++i)
        EXPECT_EQ(out[i], 0x33u);
    for (uint32_t i = 0; i < 4; ++i) {
        uint64_t got = 0;
        std::memcpy(&got, out + 8 + i * 8, sizeof got);
        EXPECT_EQ(got, gm20b::counters::resolved(records[1 + i], anchors)) << "aligned sample " << i;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        uint64_t got = 0;
        std::memcpy(&got, out + 41 + i * 8, sizeof got);
        EXPECT_EQ(got, gm20b::counters::resolved(records[i], anchors)) << "unaligned sample " << i;
    }
    EXPECT_EQ(out[40], 0x33u);
    EXPECT_EQ(out[57], 0x33u);

    // 2. Same-CB GPU write ordering path: sampling counters earlier in the CB forces the GPU compute resolve dispatch.
    const size_t jobsGpuBefore = kernel_model::model.jobs.size();
    id<MTLBuffer> gpuDst = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    ASSERT_TRUE(gpuDst != nil);
    std::memset(gpuDst.contents, 0x55, 64);
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLBlitPassDescriptor *desc = [MTLBlitPassDescriptor blitPassDescriptor];
        desc.sampleBufferAttachments[0].sampleBuffer = samples;
        desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
        desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
        id<MTLBlitCommandEncoder> writer = [cb blitCommandEncoderWithDescriptor:desc];
        [writer fillBuffer:dst range:NSMakeRange(64, 16) value:0x77];
        [writer endEncoding];

        id<MTLBlitCommandEncoder> resolver = [cb blitCommandEncoder];
        [resolver resolveCounters:samples inRange:NSMakeRange(0, 2) destinationBuffer:gpuDst destinationOffset:0];
        [resolver endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    }
    EXPECT_TRUE(computeLaunched(jobsGpuBefore));
    EXPECT_GT(compiler.asked.size(), asksBefore);
}

}  // namespace

TEST(GM20BFacadeCounterResolve, IdleSmallSharedRangeResolvesOnCpuAndInFlightPreservesGpuOrder)
{
    switch_ios::test::ExpectPassesInFreshProcess(cpuFastPathAndSameCbGpuOrdering);
}
