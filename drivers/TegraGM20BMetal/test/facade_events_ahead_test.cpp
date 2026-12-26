// SPDX-License-Identifier: MIT
// Runs of shared events the submit worker encodes ahead across (gm20bEventsCrossAhead), over a kernel with event words
// whose jobs deliver their signals: each command buffer completes with every draw run once, and a signal the worker
// crossed ahead of the commit is the value a CPU reader sees once the command buffer completed.
#include "glass_frame.h"
#include "kernel_event_signals.h"
#include "../TegraGM20BMetalInternal.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>

namespace {

constexpr int kDrawsPerPass = 4;

struct Ahead {
    int encoders = 0, pipelined = 0;
    uint32_t stops = 0;  // stopped, vetoed or given back
};

struct Events {
    id<MTLCommandQueue> queue;
    glass_frame::Scene scene;
    id<MTLSharedEvent> event;
    id<MTLBuffer> a, b;
    id<MTLCommandBuffer> cb;
    uint64_t drawn = 0;
    int passes = 0;

    Events()
    {
        kernel_event_signals::on();
        id<MTLDevice> device = glass_frame::opened().device;
        queue = [device newCommandQueue];
        scene = glass_frame::scene();
        event = [device newSharedEvent];
        event.signaledValue = 3;
        a = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        b = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        cb = [queue commandBuffer];
        [cb enqueue];
        drawn = gRM->stats.draws.load(std::memory_order_relaxed);
    }

    void draw(int count)
    {
        for (int p = 0; p < count; p++)
            glass_frame::pass(cb, scene.offscreen, passes++ == 0, nil, kDrawsPerPass, 0);
    }

    void copy()
    {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:64];
        [blit endEncoding];
    }

    // Committed once the worker has encoded ahead all it will, and completed with each pass's draws run once
    Ahead completed()
    {
        (void)scale_frames::waitAhead(cb);
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        EXPECT_EQ(gRM->stats.draws.load(std::memory_order_relaxed) - drawn, uint64_t(passes) * kDrawsPerPass);
        NSDictionary *p =
            ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
        return {[p[@"encoders"] intValue], [p[@"pipelined"] intValue],
                [p[@"stopped"] unsignedIntValue] | [p[@"veto"] unsignedIntValue] |
                    [p[@"given_back"] unsignedIntValue]};
    }
};

void expectWhole(const Ahead &ahead)
{
    EXPECT_EQ(ahead.pipelined, ahead.encoders - 2);
    EXPECT_EQ(ahead.stops, 0u);
}

TEST(GM20BFacadeEventsAhead, TwoRunsAreBothCrossedAndTheSignalDelivered)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        Events s;
        s.draw(4);
        [s.cb encodeWaitForEvent:s.event value:3];
        s.draw(4);
        [s.cb encodeSignalEvent:s.event value:4];
        [s.cb encodeWaitForEvent:s.event value:2];
        s.draw(8);
        expectWhole(s.completed());
        EXPECT_EQ(s.event.signaledValue, 4u);
    });
}

// A run after a blit and a run after a compute encoder, each past a first crossing between two passes
TEST(GM20BFacadeEventsAhead, ARunAfterABlitOrAComputeEncoderIsCrossedPastAFirstCrossing)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        Events s;
        s.draw(4);
        [s.cb encodeWaitForEvent:s.event value:3];
        s.draw(2);
        s.copy();
        [s.cb encodeSignalEvent:s.event value:4];
        [s.cb encodeWaitForEvent:s.event value:2];
        s.draw(2);
        [[s.cb computeCommandEncoder] endEncoding];
        [s.cb encodeWaitForEvent:s.event value:1];
        s.draw(4);
        const Ahead ahead = s.completed();
        EXPECT_EQ(ahead.encoders, 14);
        expectWhole(ahead);
        EXPECT_EQ(s.event.signaledValue, 4u);
    });
}

// The wait for 4 is for a value only this command buffer's own signal makes: not reached as the worker meets it, so
// the encode ahead stops there, and the commit's encode orders it behind the signal
TEST(GM20BFacadeEventsAhead, AWaitForTheBuffersOwnSignalStopsTheEncodeAheadAndCompletes)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        Events s;
        s.draw(4);
        [s.cb encodeWaitForEvent:s.event value:3];
        s.copy();
        [s.cb encodeSignalEvent:s.event value:4];
        [[s.cb computeCommandEncoder] endEncoding];
        [s.cb encodeWaitForEvent:s.event value:4];
        s.draw(4);
        s.copy();
        [s.cb encodeWaitForEvent:s.event value:1];
        s.draw(6);
        const Ahead ahead = s.completed();
        EXPECT_EQ(ahead.pipelined, 6);
        EXPECT_EQ(s.event.signaledValue, 4u);
    });
}

TEST(GM20BFacadeEventsAhead, ASignalAfterTheLastEncoderIsDelivered)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        Events s;
        s.draw(12);
        [s.cb encodeWaitForEvent:s.event value:3];
        [s.cb encodeSignalEvent:s.event value:5];
        expectWhole(s.completed());
        EXPECT_EQ(s.event.signaledValue, 5u);
    });
}

// A signal ahead of the first encoder is none the worker crosses: the encode ahead is given back whole
TEST(GM20BFacadeEventsAhead, ASignalBeforeTheFirstEncoderIsDelivered)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        Events s;
        [s.cb encodeSignalEvent:s.event value:6];
        [s.cb encodeWaitForEvent:s.event value:3];
        s.draw(12);
        EXPECT_EQ(s.completed().pipelined, 0);
        EXPECT_EQ(s.event.signaledValue, 6u);
    });
}

}  // namespace
