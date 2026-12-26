// SPDX-License-Identifier: MIT
// What a small process (iconservicesagent, a widget extension, a snapshot service) pays for our Metal device, over the
// kernel model: at its open, its first state, its first icon drawn and read back, and after the release its going-clean
// warning runs (GpuMemoryRelease Critical). Each stage's line: the kernel BOs it holds by kind, which a device maps
// into the task (iokit_mapped there), the plugin's malloc growth (the model's own BO memory left out), dirty pages by
// owner, threads and kernel calls. Budgets are per process: jetsam's inactive limit for a daemon is per build (15 MB
// for iconservicesagent on 24B119) and Apple's own frameworks take most of it.
#include "facade_harness.h"
#include "footprint_breakdown.h"
#include "bazel/testing/fresh_process.h"

#import <IOSurface/IOSurface.h>
#include <malloc/malloc.h>
#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <mutex>

namespace {

using namespace harness;

constexpr MTLPixelFormat kFormat = MTLPixelFormatBGRA8Unorm;
constexpr NSUInteger kIcon = 136;  // a 68 pt home screen icon at 2x

std::array<std::atomic<uint32_t>, 64> &calls()
{
    static std::array<std::atomic<uint32_t>, 64> c{};
    return c;
}

struct Stage {
    std::string name;
    uint64_t control = 0, chunks = 0, imports = 0, mallocBytes = 0, footprint = 0, mapped = 0, kept = 0;
    gm20b::Device::Held held;
    uint64_t backings = 0, backingBytes = 0, compressed = 0;
    uint32_t controlCount = 0, chunkCount = 0, importCount = 0, threads = 0, calls = 0, channels = 0;
    std::map<std::string, int64_t> dirty;
};

uint32_t threadCount()
{
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
        return 0;
    for (mach_msg_type_number_t i = 0; i < n; i++)
        mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), vm_address_t(list), n * sizeof(thread_act_t));
    return n;
}

Stage sample(const char *name)
{
    Stage s;
    s.name = name;
    uint64_t modelBytes = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        for (const auto &[handle, bo] : kernel_model::model.bos) {
            if (bo.import) {
                s.imports += bo.bytes;
                s.importCount++;
            } else if (bo.control) {
                s.control += bo.bytes;
                s.controlCount++;
            } else {
                s.chunks += bo.bytes;
                s.chunkCount++;
            }
        }
        for (const auto &[token, bytes] : kernel_model::model.memory)
            modelBytes += bytes.capacity();
    }
    malloc_statistics_t heap = {};
    malloc_zone_statistics(nullptr, &heap);
    s.mallocBytes = heap.size_in_use > modelBytes ? heap.size_in_use - modelBytes : 0;
    s.footprint = harness::footprint();
    s.threads = threadCount();
    for (const auto &c : calls())
        s.calls += c.load(std::memory_order_relaxed);
    s.channels = calls()[TegraGM20BMethodChannelCreate].load(std::memory_order_relaxed);
    s.dirty = footprint::dirtyByOwner();
    if (gRM) {
        gRM->raw->held(s.held, true);
        s.mapped = gRM->raw->controlMappedBytes() + s.held.chunks + s.held.writeCombined;
        s.kept = s.held.kept;
        s.backings = gRM->raw->stats.backings.load();
        s.compressed = gRM->raw->stats.compHeldBytes.load();
        s.backingBytes = gRM->raw->stats.backingBytes.load();
    }
    return s;
}

std::string line(const Stage &base, const Stage &s)
{
    char text[512];
    snprintf(text, sizeof text,
             "%-14s CPU-mapped (iokit_mapped) %5llu KiB, kept imports %llu KiB; control %4llu KiB in %2u, chunks %5llu "
             "KiB in %2u, imports %5llu KiB in %2u; plugin malloc %+6lld KiB; threads %+d; kernel calls %u "
             "(channels %u); dirty grew:",
             s.name.c_str(), (unsigned long long)(s.mapped >> 10), (unsigned long long)(s.kept >> 10),
             (unsigned long long)(s.control >> 10), s.controlCount, (unsigned long long)(s.chunks >> 10), s.chunkCount,
             (unsigned long long)(s.imports >> 10), s.importCount,
             (long long)(int64_t(s.mallocBytes) - int64_t(base.mallocBytes)) / 1024, int(s.threads) - int(base.threads),
             s.calls, s.channels);
    char held[240];
    snprintf(held, sizeof held,
             "; held: chunks %llu KiB in %u (pinned %llu, reuse %llu), write-combined %llu KiB, heaps %llu KiB; "
             "pass backings %llu (%llu KiB)",
             (unsigned long long)(s.held.chunks >> 10), s.held.chunkCount, (unsigned long long)(s.held.pinned >> 10),
             (unsigned long long)(s.held.reuse >> 10), (unsigned long long)(s.held.writeCombined >> 10),
             (unsigned long long)(s.held.heaps >> 10), (unsigned long long)s.backings,
             (unsigned long long)(s.backingBytes >> 10));
    return text + footprint::growth(base.dirty, s.dirty, 8) + held;
}

void note(const std::string &text)
{
    std::ofstream(dir() + "/small_process.txt", std::ios::app) << text << "\n";
}

void show()
{
    std::ifstream in(dir() + "/small_process.txt");
    for (std::string text; std::getline(in, text);)
        printf("small process: %s\n", text.c_str());
}

IOSurfaceRef iconSurface()
{
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(kIcon),
        (id)kIOSurfaceHeight : @(kIcon),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(kIcon * 4),
        (id)kIOSurfaceAllocSize : @(kIcon * kIcon * 4),
        (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
    });
}

// One icon drawn into `surface` (null: a private texture), read back into `readback`
id<MTLCommandBuffer> drawIcon(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state,
                              id<MTLBuffer> readback, IOSurfaceRef surface = nullptr)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat width:kIcon height:kIcon mipmapped:NO];
    td.storageMode = surface ? MTLStorageModeShared : MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target =
        surface ? [device newTextureWithDescriptor:td iosurface:surface plane:0] : [device newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:state];
    const float vertices[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    [e setVertexBytes:vertices length:sizeof vertices atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:target
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(kIcon, kIcon, 1)
                        toBuffer:readback
               destinationOffset:0
          destinationBytesPerRow:kIcon * 4
        destinationBytesPerImage:kIcon * kIcon * 4];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb;
}

struct Stages {
    Stage base, opened, stated, drawn, released, surfaces;
};

// The icon service's own pattern: an icon drawn into a surface it then stores and lets go. The import stays for the
// surface's next texture only while someone else holds the surface; the next keep gives back one no one holds.
void drawIntoSurfaces(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state,
                      id<MTLBuffer> readback)
{
    IOSurfaceRef stored = iconSurface(), next = iconSurface();
    @autoreleasepool {
        EXPECT_EQ(drawIcon(device, queue, state, readback, stored).status, MTLCommandBufferStatusCompleted);
    }
    EXPECT_EQ(gRM->raw->keptImports().keptImports, 1u) << "a surface its creator holds is kept for its next texture";
    CFRelease(stored);
    @autoreleasepool {
        EXPECT_EQ(drawIcon(device, queue, state, readback, next).status, MTLCommandBufferStatusCompleted);
    }
    EXPECT_EQ(gRM->raw->keptImports().keptImports, 1u) << "the next keep left a surface no one holds";
    CFRelease(next);
}

// The setBytes pool's grows begun and ended (gm20bBytesGrowProbe), to sample a release's result once every grow begun
// before it has ended: one stamped before the release gives back what it made after it, as the kernel would see it
struct Grows {
    std::mutex lock;
    std::condition_variable changed;
    int begun = 0, ended = 0;
};

Grows &grows()
{
    static Grows *g = new Grows;
    return *g;
}

void countGrows(SwitchMetalGrowStage stage)
{
    Grows &g = grows();
    std::lock_guard<std::mutex> l(g.lock);
    g.begun += stage == SwitchMetalGrowStage::Begins;
    g.ended += stage == SwitchMetalGrowStage::Ends;
    g.changed.notify_all();
}

void growsEnded()
{
    Grows &g = grows();
    std::unique_lock<std::mutex> l(g.lock);
    EXPECT_TRUE(g.changed.wait_for(l, std::chrono::seconds(10), [&] {
        return g.ended == g.begun;
    })) << "a setBytes grow did not end";
}

// Every command buffer of `queue` committed so far has finished its completion, its setBytes chunks back in the pool
// included: a queue's completions run in order, so an empty command buffer's completed handler runs after them
void completionsDone(id<MTLCommandQueue> queue)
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
    EXPECT_TRUE(done->changed.wait_for(l, std::chrono::seconds(10), [&] {
        return done->ran;
    })) << "the queue's completions did not finish";
}

Stages measure()
{
    gm20bBytesGrowProbe.store(countGrows, std::memory_order_release);
    kernel_model::arriving.store(
        +[](uint32_t method, const void *) -> int {
            if (method < calls().size())
                calls()[method].fetch_add(1, std::memory_order_relaxed);
            return int(KERN_SUCCESS);
        },
        std::memory_order_release);
    const std::string pack = writePack(packKey(kFormat));
    const std::string metallib = writeMetallib();
    Stages st;
    st.base = sample("start");
    id<MTLDevice> device = open(pack);
    EXPECT_NE(device, nil);
    if (!device)
        return st;
    st.opened = sample("open");
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
    id<MTLRenderPipelineState> state =
        library ? [device newRenderPipelineStateWithDescriptor:descriptor(library, kFormat) error:&error] : nil;
    EXPECT_NE(state, nil) << (error ? error.description.UTF8String : "");
    if (!state)
        return st;
    st.stated = sample("first state");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    @autoreleasepool {
        id<MTLBuffer> readback = [device newBufferWithLength:kIcon * kIcon * 4 options:MTLResourceStorageModeShared];
        for (int i = 0; i < 6; i++)
            EXPECT_EQ(drawIcon(device, queue, state, readback).status, MTLCommandBufferStatusCompleted);
        st.drawn = sample("six icons");
    }
    completionsDone(queue);
    gRawRelease.release(GpuMemoryRelease::Pressure::Critical);
    growsEnded();
    st.released = sample("given back");
    @autoreleasepool {
        id<MTLBuffer> readback = [device newBufferWithLength:kIcon * kIcon * 4 options:MTLResourceStorageModeShared];
        drawIntoSurfaces(device, queue, state, readback);
    }
    completionsDone(queue);
    gRawRelease.release(GpuMemoryRelease::Pressure::Critical);
    growsEnded();
    st.surfaces = sample("surface icons");
    for (const Stage *s : {&st.opened, &st.stated, &st.drawn, &st.released, &st.surfaces})
        note(line(st.base, *s));
    // Budgets: what a process that opens the device holds mapped before it draws (the header pools, root table, zero
    // page and colour tables; the interlock tickets are GPU-only), and after the release its going-clean warning runs
    // (the rings and those tables; every chunk and kept import gone)
    EXPECT_LE(st.opened.mapped, 448u << 10);
    EXPECT_EQ(st.opened.channels, 0u) << "a process that has not drawn has no channel";
    EXPECT_LE(st.released.mapped, 960u << 10);
    EXPECT_EQ(st.released.chunks, 0u);
    EXPECT_EQ(st.released.kept, 0u);
    EXPECT_EQ(st.surfaces.kept, 0u);
    // the release gives back every pass backing no open command buffer holds, and with it the chunk it kept
    EXPECT_EQ(st.surfaces.backings, 0u) << "a pass backing outlives the release";
    EXPECT_EQ(st.surfaces.held.chunks, 0u) << "a chunk outlives the release";
    EXPECT_EQ(st.surfaces.compressed, 0u) << "compressed memory outlives the release";
    EXPECT_LE(int64_t(st.released.mallocBytes) - int64_t(st.base.mallocBytes), int64_t(768) << 10);
    kernel_model::arriving.store(nullptr, std::memory_order_release);
    gm20bBytesGrowProbe.store(nullptr, std::memory_order_release);
    return st;
}

// The last texture over a surface its creator already let go (the icon service's last icon before it idles): the
// import goes back as the texture does, with no later keep or trim to find it
void lastTextureOverALetGoSurface()
{
    id<MTLDevice> device = open(writePack(packKey(kFormat)));
    ASSERT_NE(device, nil);
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat width:kIcon height:kIcon mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    const size_t importsBefore = kernel_model::model.imports.size();
    @autoreleasepool {
        IOSurfaceRef surface = iconSurface();
        ASSERT_NE(surface, nullptr);
        id<MTLTexture> texture = [device newTextureWithDescriptor:td iosurface:surface plane:0];
        CFRelease(surface);
        ASSERT_NE(texture, nil);
        EXPECT_EQ(kernel_model::model.imports.size(), importsBefore + 1) << "the texture imported its surface";
        texture = nil;
    }
    EXPECT_EQ(gRM->raw->keptImports().keptImports, 0u) << "an import kept a surface no one else holds";
    EXPECT_EQ(kernel_model::model.imports.size(), importsBefore) << "the surface's pages are still imported";
}

// The setBytes pool's grow ahead, held at one of its stages until the release has returned: the order a busy system can
// give them, since nothing orders the grow (a global queue) against the release
struct Overtaking {
    std::mutex lock;
    std::condition_variable changed;
    SwitchMetalGrowStage holdAt = SwitchMetalGrowStage::Begins;
    bool released = false;
    int begun = 0, held = 0, ended = 0;
};

Overtaking &overtaking()
{
    static Overtaking *o = new Overtaking;
    return *o;
}

constexpr auto kBound = std::chrono::seconds(10);

void holdTheGrowUntilTheRelease(SwitchMetalGrowStage stage)
{
    Overtaking &o = overtaking();
    std::unique_lock<std::mutex> l(o.lock);
    o.begun += stage == SwitchMetalGrowStage::Begins;
    o.ended += stage == SwitchMetalGrowStage::Ends;
    o.changed.notify_all();
    if (stage != o.holdAt || o.released)
        return;
    o.held++;
    o.changed.notify_all();
    o.changed.wait_for(l, kBound, [&] {
        return o.released;
    });
}

// The setBytes pool's grow ahead, which the icons' completions ask for, held at `holdAt` while the release the
// going-clean warning runs goes by: nothing the grow made stays after it
void releaseNotOvertaken(SwitchMetalGrowStage holdAt)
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
    Overtaking &o = overtaking();
    o.holdAt = holdAt;
    gm20bBytesGrowProbe.store(holdTheGrowUntilTheRelease, std::memory_order_release);
    @autoreleasepool {
        id<MTLBuffer> readback = [device newBufferWithLength:kIcon * kIcon * 4 options:MTLResourceStorageModeShared];
        for (int i = 0; i < 6; i++)
            EXPECT_EQ(drawIcon(device, queue, state, readback).status, MTLCommandBufferStatusCompleted);
    }
    {
        std::unique_lock<std::mutex> l(o.lock);
        ASSERT_TRUE(o.changed.wait_for(l, kBound, [&] {
            return o.held > 0;
        })) << "no grow of the setBytes pool reached the stage held: the icons asked for none";
    }
    gRawRelease.release(GpuMemoryRelease::Pressure::Critical);
    {
        std::unique_lock<std::mutex> l(o.lock);
        o.released = true;
        o.changed.notify_all();
        ASSERT_TRUE(o.changed.wait_for(l, kBound, [&] {
            return o.ended == o.begun;
        })) << "the held grow did not end";
    }
    gm20bBytesGrowProbe.store(nullptr, std::memory_order_release);
    gm20b::Device::Held held;
    ASSERT_TRUE(gRM->raw->held(held, true));
    EXPECT_EQ(held.writeCombined, 0u) << "a setBytes chunk made around the release stays";
    EXPECT_LE(gRM->raw->controlMappedBytes() + held.writeCombined, 960u << 10)
        << "the rings and tables alone stay mapped after the release";
}

// An icon encoded and not committed: its setBytes take a chunk now, which goes back to the pool at its completion
id<MTLCommandBuffer> encodeIcon(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat width:kIcon height:kIcon mipmapped:NO];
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
    return cb;
}

uint64_t bytesChunksKept()
{
    NSDictionary *stats = ((NSDictionary * (*)(id, SEL)) objc_msgSend)(NSClassFromString(@"SwitchMetalCommandBuffer"),
                                                                       sel_registerName("switchMetalBytesChunkStats"));
    return [stats[@"kept"] unsignedLongLongValue];
}

// A grow a release overtook gives back the one chunk it made, not what came back to the pool after the release: three
// command buffers that complete between the release and the grow's publish leave their chunks in the pool
void whatCameBackAfterTheReleaseStays()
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
    Overtaking &o = overtaking();
    o.holdAt = SwitchMetalGrowStage::Made;
    gm20bBytesGrowProbe.store(holdTheGrowUntilTheRelease, std::memory_order_release);
    @autoreleasepool {
        id<MTLBuffer> readback = [device newBufferWithLength:kIcon * kIcon * 4 options:MTLResourceStorageModeShared];
        for (int i = 0; i < 6; i++)
            EXPECT_EQ(drawIcon(device, queue, state, readback).status, MTLCommandBufferStatusCompleted);
    }
    {
        std::unique_lock<std::mutex> l(o.lock);
        ASSERT_TRUE(o.changed.wait_for(l, kBound, [&] {
            return o.held > 0;
        })) << "no grow of the setBytes pool reached the stage held: the icons asked for none";
    }
    gRawRelease.release(GpuMemoryRelease::Pressure::Critical);
    ASSERT_EQ(bytesChunksKept(), 0u) << "a client's critical release keeps no setBytes chunk";
    constexpr uint64_t kTogether = 3;
    @autoreleasepool {
        id<MTLCommandBuffer> cbs[kTogether];
        for (uint64_t i = 0; i < kTogether; i++)
            cbs[i] = encodeIcon(device, queue, state);
        for (id<MTLCommandBuffer> cb : cbs)
            [cb commit];
        for (id<MTLCommandBuffer> cb : cbs) {
            [cb waitUntilCompleted];
            EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        }
    }
    ASSERT_EQ(bytesChunksKept(), kTogether) << "the command buffers after the release gave their chunks back";
    {
        std::unique_lock<std::mutex> l(o.lock);
        o.released = true;
        o.changed.notify_all();
        ASSERT_TRUE(o.changed.wait_for(l, kBound, [&] {
            return o.ended == o.begun;
        })) << "the held grow did not end";
    }
    gm20bBytesGrowProbe.store(nullptr, std::memory_order_release);
    EXPECT_EQ(bytesChunksKept(), kTogether) << "the overtaken grow took back more than the one chunk it made";
}

}  // namespace

TEST(GM20BFacadeSmallProcess, AGrowAskedBeforeAReleaseAndBegunAfterItMakesNothing)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        releaseNotOvertaken(SwitchMetalGrowStage::Begins);
    });
}

TEST(GM20BFacadeSmallProcess, AChunkMadeAsAReleaseRunsIsGivenBackAfterIt)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        releaseNotOvertaken(SwitchMetalGrowStage::Made);
    });
}

TEST(GM20BFacadeSmallProcess, WhatCameBackAfterAReleaseStaysWhenTheOvertakenGrowGivesBack)
{
    switch_ios::test::ExpectPassesInFreshProcess(whatCameBackAfterTheReleaseStays);
}

TEST(GM20BFacadeSmallProcess, TheLastTextureOverALetGoSurfaceTakesItsImportWithIt)
{
    switch_ios::test::ExpectPassesInFreshProcess(lastTextureOverALetGoSurface);
}

TEST(GM20BFacadeSmallProcess, WhatOpeningDrawingAndGivingBackCosts)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        measure();
    });
    show();
}
