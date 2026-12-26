// SPDX-License-Identifier: MIT
// A frame that allocates while the setBytes pool's grow (a utility-QoS thread) is inside its resource set registration
// over the kernel model: the frame, its texture's chunk added to the set included, completes with the grow still held
// there, as a preempted grow would be. Before, the texture's add waited for the grow's registration to end.
#include "facade_harness.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {

using namespace harness;

constexpr MTLPixelFormat kFormat = MTLPixelFormatBGRA8Unorm;
constexpr auto kHeldAtMost = std::chrono::seconds(10);  // the hold's own end, should the frame wait for it
constexpr double kMarginMs = 100;  // a frame behind the held grow would be the whole hold (10 s) longer

struct Hold {
    std::mutex lock;
    std::condition_variable changed;
    bool armed = false, held = false, released = false, expired = false;
};

Hold &hold()
{
    static Hold *h = new Hold;
    return *h;
}

// The grow runs on the global utility queue; its registration is the first ResourceSetCreate made there once armed
int holdTheGrowsRegistration(uint32_t method, const void *)
{
    if (method != TegraGM20BMethodResourceSetCreate)
        return KERN_SUCCESS;
    const char *queue = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
    if (!queue || !strstr(queue, "utility"))
        return KERN_SUCCESS;
    Hold &h = hold();
    std::unique_lock<std::mutex> l(h.lock);
    if (!h.armed || h.held)
        return KERN_SUCCESS;
    h.held = true;
    h.changed.notify_all();
    h.expired = !h.changed.wait_for(l, kHeldAtMost, [&] {
        return h.released;
    });
    return KERN_SUCCESS;
}

// A 2048 x 1024 render target made and drawn into, committed and waited for: the texture's memory is a new chunk, which
// joins the resource set
double allocatingFrame(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state)
{
    const auto t0 = std::chrono::steady_clock::now();
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat width:2048 height:1024 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:td];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:state];
    const float vertices[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    [e setVertexBytes:vertices length:sizeof vertices atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void aFrameDoesNotWaitForAHeldGrow()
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
    double unheld = 0;
    @autoreleasepool {
        unheld = allocatingFrame(device, queue, state);
    }
    Hold &h = hold();
    kernel_model::arriving.store(holdTheGrowsRegistration, std::memory_order_release);
    @autoreleasepool {
        // a release empties the pool; the next frame's completion asks for a grow, held in its registration. A grow
        // that meets another thread's registration joins it and makes none of its own, so the setup goes again
        bool held = false;
        for (int attempt = 0; attempt < 8 && !held; attempt++) {
            gRawRelease.release(GpuMemoryRelease::Pressure::Critical);
            {
                std::lock_guard<std::mutex> l(h.lock);
                h.armed = true;
            }
            draw(device, state, kFormat);
            std::unique_lock<std::mutex> l(h.lock);
            held = h.changed.wait_for(l, std::chrono::seconds(1), [&] {
                return h.held;
            });
            h.armed = held;
        }
        ASSERT_TRUE(held) << "no setBytes grow registered the set";
        const double heldMs = allocatingFrame(device, queue, state);
        {
            std::lock_guard<std::mutex> l(h.lock);
            EXPECT_FALSE(h.expired) << "the frame waited out the grow's hold";
            h.released = true;
            h.changed.notify_all();
        }
        fprintf(stderr, "frame with its texture's chunk: %.1f ms, %.1f ms with the grow held in its registration\n",
                unheld, heldMs);
        EXPECT_LE(heldMs, unheld + kMarginMs) << "the frame waited for the grow's registration";
    }
    kernel_model::arriving.store(nullptr, std::memory_order_release);
}

}  // namespace

TEST(GM20BFacadeSetRegistration, AFrameDoesNotWaitForAHeldGrow)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        aFrameDoesNotWaitForAHeldGrow();
    });
}
