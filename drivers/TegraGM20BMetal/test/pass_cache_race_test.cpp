// SPDX-License-Identifier: MIT
// Concurrent zero-copy stack POD descriptor reads across multiple threads under TSan: no shared pass cache, no locks,
// and zero texture retention once each recording returns.
#import <Metal/Metal.h>
#include "../TegraGM20BMetalPassCache.h"
#include <gtest/gtest.h>
#include <atomic>
#include <thread>
#include <vector>

namespace {

constexpr int kShapes = 8, kRounds = 512;

SwitchMetalTexture *fakeColorTexture()
{
    SwitchMetalTexture *t = [SwitchMetalTexture new];
    t->_gm20bOk = true;
    t->_raw.format = MTLPixelFormatBGRA8Unorm;
    t->_raw.samples = 1;
    t->_raw.renderable = true;
    t->_raw.blockLinear = true;
    t->_raw.width = 64;
    t->_raw.height = 64;
    t->_raw.layers = 1;
    return t;
}

MTLRenderPassDescriptor *colourPass(SwitchMetalTexture *target, MTLLoadAction load, double red)
{
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = (id<MTLTexture>)target;
    d.colorAttachments[0].loadAction = load;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    d.colorAttachments[0].clearColor = MTLClearColorMake(red, 0.25, 0.5, 1.0);
    return d;
}

class GM20BPassReadRace : public testing::Test {
protected:
    static void SetUpTestSuite()
    {
        gm20bPoolCommandBuffers();
    }
};

TEST_F(GM20BPassReadRace, ConcurrentFastAndFullPodReadsAreRaceFree)
{
    std::atomic<int> fastHits{0}, fullReads{0};
    auto worker = [&](int tid) {
        @autoreleasepool {
            std::vector<SwitchMetalTexture *> textures;
            std::vector<MTLRenderPassDescriptor *> passes;
            for (int i = 0; i < kShapes; i++) {
                SwitchMetalTexture *t = fakeColorTexture();
                textures.push_back(t);
                passes.push_back(
                    colourPass(t, i % 2 ? MTLLoadActionLoad : MTLLoadActionClear, double(tid * 16 + i) / 64.0));
            }
            for (int r = 0; r < kRounds; r++) {
                @autoreleasepool {
                    SwitchMetalCommandBuffer *cb = [SwitchMetalCommandBuffer new];
                    gm20bTakeRecording(cb);
                    SwitchMetalRenderEncoder *e = [SwitchMetalRenderEncoder new];
                    for (int i = 0; i < kShapes; i++) {
                        SwitchMetalPass facts{};
                        if (gm20bPassReadFast(cb, passes[size_t(i)], e, facts)) {
                            EXPECT_EQ((id)facts.color[0].texture, (id)textures[size_t(i)]);
                            fastHits.fetch_add(1, std::memory_order_relaxed);
                        }
                        SwitchMetalPassDesc pd;
                        gm20bPassReadDesc(passes[size_t(i)], pd);
                        EXPECT_TRUE(pd.fromPod);
                        EXPECT_EQ((id)pd.color[0].texture, (id)textures[size_t(i)]);
                        fullReads.fetch_add(1, std::memory_order_relaxed);
                    }
                    gm20bRecordingDone(cb);
                }
            }
        }
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++)
        threads.emplace_back(worker, t);
    for (std::thread &th : threads)
        th.join();
    EXPECT_EQ(fastHits.load(), 4 * kRounds * kShapes);
    EXPECT_EQ(fullReads.load(), 4 * kRounds * kShapes);
}

TEST_F(GM20BPassReadRace, RecordingsPassedBetweenThreadsRetainNoTexturesOnceReturned)
{
    __weak SwitchMetalTexture *gone;
    @autoreleasepool {
        SwitchMetalTexture *target = fakeColorTexture();
        gone = target;
        const auto run = [&](MTLRenderPassDescriptor *d) {
            for (int n = 0; n < kRounds; n++) {
                @autoreleasepool {
                    SwitchMetalCommandBuffer *cb = [SwitchMetalCommandBuffer new];
                    gm20bTakeRecording(cb);
                    SwitchMetalRenderEncoder *e = [SwitchMetalRenderEncoder new];
                    SwitchMetalPass facts{};
                    ASSERT_TRUE(gm20bPassReadFast(cb, d, e, facts));
                    EXPECT_EQ((id)facts.color[0].texture, (id)target);
                    gm20bRecordingDone(cb);
                }
            }
        };
        MTLRenderPassDescriptor *mine = colourPass(target, MTLLoadActionClear, 0.1),
                                *theirs = colourPass(target, MTLLoadActionLoad, 0.2);
        std::thread other(run, theirs);
        run(mine);
        other.join();
    }
    EXPECT_EQ(gone, nil) << "a returned recording kept a pass texture alive";
}

}  // namespace
