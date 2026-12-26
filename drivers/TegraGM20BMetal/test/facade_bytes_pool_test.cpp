// SPDX-License-Identifier: MIT
// The setBytes pool over the kernel model: a command buffer takes a chunk that holds what its kind of command buffer
// needs, whatever else the pool keeps, so no frame outgrows its chunk and has two merged on another thread at its
// completion.
#include "facade_harness.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace {

using namespace harness;

constexpr MTLPixelFormat kFormat = MTLPixelFormatBGRA8Unorm;
constexpr NSUInteger kBytes = 4096;  // the most one setBytes may carry
constexpr int kDraws = 24;           // 96 KiB of setBytes: more than one 64 KiB chunk, less than two
constexpr auto kBound = std::chrono::seconds(10);

struct Grows {
    std::mutex lock;
    std::condition_variable changed;
    int ended = 0;
};

Grows &grows()
{
    static Grows *g = new Grows;
    return *g;
}

void noteGrow(SwitchMetalGrowStage stage)
{
    if (stage != SwitchMetalGrowStage::Ends)
        return;
    Grows &g = grows();
    std::lock_guard<std::mutex> l(g.lock);
    g.ended++;
    g.changed.notify_all();
}

std::atomic<uint32_t> gFrees{0}, gAllocs{0};

int countChunkCalls(uint32_t method, const void *)
{
    if (method == TegraGM20BMethodBoFree)
        gFrees.fetch_add(1, std::memory_order_relaxed);
    if (method == TegraGM20BMethodBoAlloc)
        gAllocs.fetch_add(1, std::memory_order_relaxed);
    return KERN_SUCCESS;
}

// A frame of kDraws draws, each with a full setBytes, committed and waited for
void drawFrame(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:td];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:state];
    float bytes[kBytes / sizeof(float)] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    for (int i = 0; i < kDraws; i++) {
        [e setVertexBytes:bytes length:sizeof bytes atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
}

// Every command buffer of `queue` committed so far has finished its completion, chunks given back included: a queue's
// completions run in order, so an empty command buffer's completed handler runs after them
void settle(id<MTLCommandQueue> queue)
{
    struct Done {
        std::mutex lock;
        std::condition_variable changed;
        bool ran = false;
    };

    auto done = std::make_shared<Done>();
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        std::lock_guard<std::mutex> l(done->lock);
        done->ran = true;
        done->changed.notify_all();
    }];
    [cb commit];
    std::unique_lock<std::mutex> l(done->lock);
    ASSERT_TRUE(done->changed.wait_for(l, kBound, [&] {
        return done->ran;
    })) << "the queue's completions did not finish";
}

void waitForGrows(int ended)
{
    Grows &g = grows();
    std::unique_lock<std::mutex> l(g.lock);
    ASSERT_TRUE(g.changed.wait_for(l, kBound, [&] {
        return g.ended >= ended;
    })) << "the setBytes pool's grow did not end";
}

// The first frame of 96 KiB outgrows the 64 KiB it is given and has its two chunks merged at completion, and the pool
// grows by a chunk behind it. The same frame again must find one chunk that holds it: the grow made after the merge
// is the newest chunk, and a grow sized by the last chunk taken (64 KiB) put it on top of the merged one
void aFrameTakesOneChunkThatHoldsIt()
{
    const std::string metallib = writeMetallib();
    id<MTLDevice> device = open(writePack(packKey(kFormat)));
    ASSERT_NE(device, nil);
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
    id<MTLRenderPipelineState> state =
        library ? [device newRenderPipelineStateWithDescriptor:descriptor(library, kFormat) error:&error] : nil;
    ASSERT_NE(state, nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    gm20bBytesGrowProbe.store(noteGrow, std::memory_order_release);
    @autoreleasepool {
        drawFrame(device, queue, state);
        settle(queue);
        waitForGrows(1);
        kernel_model::arriving.store(countChunkCalls, std::memory_order_release);
        drawFrame(device, queue, state);
        settle(queue);
        kernel_model::arriving.store(nullptr, std::memory_order_release);
    }
    gm20bBytesGrowProbe.store(nullptr, std::memory_order_release);
    EXPECT_EQ(gFrees.load(), 0u) << "the frame outgrew the chunk it took and had two merged at its completion";
    EXPECT_EQ(gAllocs.load(), 0u) << "a chunk was made for a frame the pool already held one for";
}

}  // namespace

TEST(GM20BFacadeBytesPool, AFrameTakesOneChunkThatHoldsIt)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        aFrameTakesOneChunkThatHoldsIt();
    });
}
