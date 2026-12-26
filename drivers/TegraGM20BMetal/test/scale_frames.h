// SPDX-License-Identifier: MIT
// Core Animation shaped command buffers on the facade (facade_harness.h): passes into a few targets that each pass
// after its target's first loads, each draw a quad of its own vertices, transform and colour by setBytes under a scissor
// of its own, as the render server's scale animations record them (boot 21: 10-16 passes, 67-134 draws a buffer).
#pragma once
#include "facade_harness.h"
#import <IOSurface/IOSurface.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace scale_frames {

struct Opened {
    id<MTLDevice> device;
    id<MTLRenderPipelineState> state;
};

inline Opened openFresh(bool renderServer = false)
{
    const std::string pack = harness::writePack(harness::packKey(MTLPixelFormatBGRA8Unorm));
    const std::string metallib = harness::writeMetallib();
    if (renderServer)
        metal_prepare(pack.c_str(), 0);
    id<MTLDevice> device = harness::open(pack);
    if (!device)
        return Opened{};
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
    id<MTLRenderPipelineState> state =
        [device newRenderPipelineStateWithDescriptor:harness::descriptor(library, MTLPixelFormatBGRA8Unorm)
                                               error:&error];
    return Opened{device, state};
}

// The process's one raw device (a second open would replace the first's runtime state) and its BGRA8 state
inline const Opened &opened()
{
    static const Opened made = openFresh(false);
    return made;
}

inline id<MTLTexture> surfaceTarget(id<MTLDevice> device, uint32_t width = 64, uint32_t height = 64)
{
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(width),
        (id)kIOSurfaceHeight : @(height),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(width * 4),
        (id)kIOSurfaceAllocSize : @(width * 4 * height),
        (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
    });
    if (!surface)
        return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:width
                                                                                 height:height
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    CFRelease(surface);
    return tex;
}

struct FirstJobHold {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t releaseSem = dispatch_semaphore_create(0);
    std::atomic<bool> held{false};
    bool released = false;

    void install(kernel_model::Model &m, std::atomic<size_t> *makeCalls = nullptr)
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        if (makeCalls) {
            m.promiseCalled = [&m, makeCalls] {
                if (m.promiseCalls.back().op == TegraGM20BPromiseMake)
                    makeCalls->fetch_add(1, std::memory_order_release);
            };
        }
        m.jobAdded = [this, &m] {
            const auto &j = m.jobs.back();
            __atomic_store_n(&m.fence(j.channel - 1).completed, j.seqno, __ATOMIC_RELEASE);
            if (!held.exchange(true, std::memory_order_acq_rel)) {
                dispatch_semaphore_signal(entered);
                dispatch_semaphore_wait(releaseSem, DISPATCH_TIME_FOREVER);
            }
        };
    }

    bool waitEntered(int seconds = 10)
    {
        return dispatch_semaphore_wait(entered,
                                       dispatch_time(DISPATCH_TIME_NOW, int64_t(seconds) * int64_t(NSEC_PER_SEC))) == 0;
    }

    void release()
    {
        if (!released) {
            released = true;
            dispatch_semaphore_signal(releaseSem);
        }
    }

    ~FirstJobHold()
    {
        release();
    }
};

inline bool waitScheduledWithin(id<MTLCommandBuffer> cb, std::chrono::milliseconds timeout, std::thread &waiter)
{
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> waited = done->get_future();
    waiter = std::thread([cb, done] {
        [cb waitUntilScheduled];
        done->set_value();
    });
    return waited.wait_for(timeout) == std::future_status::ready;
}

struct Shape {
    int passes = 15, draws = 90, targets = 4;
    uint32_t width = 640, height = 360;
};

inline std::vector<id<MTLTexture>> targets(id<MTLDevice> device, const Shape &shape)
{
    std::vector<id<MTLTexture>> made;
    for (int i = 0; i < shape.targets; i++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:shape.width
                                                                                     height:shape.height
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        made.push_back([device newTextureWithDescriptor:td]);
    }
    return made;
}

// The memoryless colour 1 Core Animation's states draw beside (boot 21's PBGRAXm_A2Xhf: c1 BGRA8, nothing written)
inline id<MTLTexture> scratch(id<MTLDevice> device, const Shape &shape)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:shape.width
                                                                                 height:shape.height
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeMemoryless;
    td.usage = MTLTextureUsageRenderTarget;
    return [device newTextureWithDescriptor:td];
}

// Pass `p` of `shape`: its encoder begun on `cb`, drawn, ended; with `beside`, that memoryless colour 1 cleared and
// not stored; `begun` runs on the encoder before its draws
inline void pass(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> state, const std::vector<id<MTLTexture>> &into,
                 const Shape &shape, int p, uint32_t frame, id<MTLTexture> beside = nil,
                 void (^begun)(id<MTLRenderCommandEncoder>) = nil)
{
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = into[size_t(p) % into.size()];
    d.colorAttachments[0].loadAction = p < shape.targets ? MTLLoadActionClear : MTLLoadActionLoad;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (beside) {
        d.colorAttachments[1].texture = beside;
        d.colorAttachments[1].loadAction = MTLLoadActionClear;
        d.colorAttachments[1].storeAction = MTLStoreActionDontCare;
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    if (begun)
        begun(e);
    [e setRenderPipelineState:state];
    const int draws = shape.draws / shape.passes + (p < shape.draws % shape.passes ? 1 : 0);
    for (int i = 0; i < draws; i++) {
        const float x = float((i * 37 + p * 11 + frame) % 97) / 97.0f - 0.5f, y = float((i * 13 + p) % 89) / 89.0f;
        const float vertices[16] = {x, y, 0, 1, x + 0.25f, y, 0, 1, x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 0, 1};
        const float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, float(frame % 7) * 0.01f, 0, 0, 1};
        const float colour[4] = {float(i % 5) / 5, float(p % 3) / 3, 0.5f, 1};
        [e setVertexBytes:vertices length:sizeof vertices atIndex:0];
        [e setVertexBytes:transform length:sizeof transform atIndex:2];
        [e setFragmentBytes:colour length:sizeof colour atIndex:0];
        const NSUInteger sx = NSUInteger(i * 17 % 400), sy = NSUInteger(i * 11 % 200);
        [e setScissorRect:MTLScissorRect{sx, sy, 200, 120}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
}

inline id<MTLCommandBuffer> record(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state,
                                   const std::vector<id<MTLTexture>> &into, const Shape &shape, uint32_t frame)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int p = 0; p < shape.passes; p++)
        pass(cb, state, into, shape, p, frame);
    return cb;
}

// The words of the model's jobs from `first` on, one line a job: its index, word count and the words in hex
inline std::string jobWords(size_t first)
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    std::string out;
    char line[32];
    for (size_t j = first; j < kernel_model::model.jobs.size(); j++) {
        const auto &words = kernel_model::model.jobs[j].words;
        snprintf(line, sizeof line, "job %zu %zu:", j - first, words.size());
        out += line;
        for (uint32_t w : words) {
            snprintf(line, sizeof line, " %08x", w);
            out += line;
        }
        out += "\n";
    }
    return out;
}

// Blocks until the submit worker encoded ahead everything `cb` published so far, or gave it back (debug builds'
// switchMetalWaitAhead): the given-back reasons (SwitchMetalPipelineVeto), 0 where none. Asked before the commit, of a command buffer
// the worker was handed and no veto stands on: what the worker did is then done whatever the host's load.
inline uint32_t waitAhead(id<MTLCommandBuffer> cb)
{
    return
        [((NSNumber * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalWaitAhead")) unsignedIntValue];
}

// The submit worker held inside another thread's move of its own (gm20bExcludingSubmissions runs it on the worker between
// its submissions) from construction until release(): what it is handed meanwhile waits, as on a loaded host
class WorkerHold {
public:
    WorkerHold()
    {
        mover_ = std::thread([this] {
            gm20bExcludingSubmissions([this] {
                std::unique_lock<std::mutex> l(lock_);
                held_ = true;
                changed_.notify_all();
                changed_.wait(l, [&] {
                    return released_;
                });
                return true;
            });
        });
        std::unique_lock<std::mutex> l(lock_);
        changed_.wait(l, [&] {
            return held_;
        });
    }

    ~WorkerHold()
    {
        release();
    }

    void release()
    {
        {
            std::lock_guard<std::mutex> l(lock_);
            released_ = true;
        }
        changed_.notify_all();
        if (mover_.joinable())
            mover_.join();
    }

private:
    std::mutex lock_;
    std::condition_variable changed_;
    bool held_ = false, released_ = false;
    std::thread mover_;
};

}  // namespace scale_frames
