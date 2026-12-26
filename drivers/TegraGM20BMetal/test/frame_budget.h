// SPDX-License-Identifier: MIT
// What frame_budget_test.cpp counts with: instructions retired by the calling thread and by a named thread of the
// process, the kernel model's own instructions taken off the thread that called it, and the kernel calls of a frame by
// method and by who made them.
#pragma once
#include <dispatch/dispatch.h>
#import <IOSurface/IOSurface.h>
#include "bazel/testing/fresh_process.h"
#include "facade_harness.h"

#include <libproc.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

extern "C" int thread_selfcounts(int type, void *buf, size_t nbytes);

@protocol FrameBudgetCoreAnimationSPI
- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex;
@end

namespace frame_budget {

// The device's clock at one instruction a cycle: what turns a count into the microseconds the budget is written in. A
// Cortex-A57 retires fewer than one a cycle on cold data, so a count under its ceiling is necessary and not sufficient.
constexpr double kInstructionsPerUs = 1785.0;

// The build of the plugin a budget test is over (test/BUILD.bazel BUDGET_BUILDS): every diagnostic with the opt-in stats and
// profile, the console's default debug build, or release's. Each has ceilings of its own, about 15% over the most its
// cheapest of 24 rounds has read on either iOS version: a busy host's counts move by up to 9%, and one set sized for
// the costliest build would let a release build's step double unseen.
enum Build {
    EveryDiagnostic,
    Console,
    Release,
    kBuilds
};

constexpr const char *kBuildNames[kBuilds] = {"every diagnostic", "the console's", "release's"};

#if defined(SWITCH_DEBUG) && !SWITCH_DEBUG
constexpr Build kBuild = Release;
#elif defined(SWITCH_STATS_GPU) && !SWITCH_STATS_GPU
constexpr Build kBuild = Console;
#else
constexpr Build kBuild = EveryDiagnostic;
#endif

inline uint64_t instructions()
{
    uint64_t words[2] = {};
    return thread_selfcounts(1, words, sizeof words) ? 0 : words[0];
}

// Whether this host counts a thread's instructions: a loop that reads and writes memory a known number of times counts
// at least that many. Where the counter answers nothing every span reads 0 and every ceiling would hold.
inline bool countsInstructions()
{
    constexpr uint64_t kTurns = 100000;
    volatile uint64_t sum = 0;
    const uint64_t before = instructions();
    for (uint64_t i = 0; i < kTurns; i++)
        sum = sum + i;
    return instructions() - before >= kTurns;
}

// What two reads of the counter cost between them, taken off every span measured with a pair
inline uint64_t readCost()
{
    static const uint64_t cost = [] {
        uint64_t fewest = UINT64_MAX;
        for (int i = 0; i < 64; i++) {
            const uint64_t a = instructions(), b = instructions();
            fewest = std::min(fewest, b - a);
        }
        return fewest;
    }();
    return cost;
}

// The system-wide id of the process's thread named `name`, 0 where it has none
inline uint64_t threadNamed(const char *name)
{
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS || !list)
        return 0;
    uint64_t found = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_extended_info_data_t info{};
        mach_msg_type_number_t size = THREAD_EXTENDED_INFO_COUNT;
        if (!found &&
            thread_info(list[i], THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &size) == KERN_SUCCESS &&
            strcmp(info.pth_name, name) == 0) {
            thread_identifier_info_data_t ident{};
            mach_msg_type_number_t identSize = THREAD_IDENTIFIER_INFO_COUNT;
            if (thread_info(list[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&ident), &identSize) ==
                KERN_SUCCESS)
                found = ident.thread_id;
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), vm_size_t(count) * sizeof(thread_t));
    return found;
}

// Instructions retired by thread `tid` of this process on every kind of core (proc_info's PROC_PIDTHREADCOUNTS, whose
// record is one entry a performance level), UINT64_MAX where the host answers none
inline uint64_t threadInstructions(uint64_t tid)
{
    constexpr int kThreadCounts = 34;

    struct Level {
        uint64_t instructions, cycles, userTime, systemTime, energy;
    };

    static const int levels = [] {
        int n = 1;
        size_t size = sizeof n;
        return sysctlbyname("hw.nperflevels", &n, &size, nullptr, 0) == 0 && n > 0 ? n : 1;
    }();
    std::vector<uint64_t> record((8 + size_t(levels) * sizeof(Level)) / 8);
    if (proc_pidinfo(getpid(), kThreadCounts, tid, record.data(), int(record.size() * 8)) <= 0)
        return UINT64_MAX;
    uint64_t total = 0;
    for (int i = 0; i < levels; i++) {
        Level level;
        memcpy(&level, record.data() + 1 + size_t(i) * (sizeof(Level) / 8), sizeof level);
        total += level.instructions;
    }
    return total;
}

constexpr size_t kMethods = 48;

// Who made a kernel call: the recording thread (`recorder`), the submit worker, the memory release's queue (which the
// host's own memory pressure runs, not the frame), or any other thread
enum Caller : uint8_t {
    CallerRecorder,
    CallerWorker,
    CallerRelease,
    CallerOther,
    kCallers
};

// Kernel calls since reset() by caller and method, and the instructions the model spent answering each thread's
// (kernel_model::arriving and returning): the model stands for the kernel, so its own work is taken off the thread that
// called it
struct KernelCalls {
    std::atomic<pthread_t> recorder{nullptr};
    std::array<std::array<std::atomic<uint64_t>, kMethods>, kCallers> calls{};
    // The kernel model's own instructions, on the recording thread and on the submit worker: each thread's span has its
    // own taken off, never another thread's
    std::atomic<uint64_t> modelMine{0}, modelWorker{0};

    void reset()
    {
        for (auto &caller : calls)
            for (auto &n : caller)
                n = 0;
        modelMine = modelWorker = 0;
    }
};

inline KernelCalls &kernelCalls()
{
    static KernelCalls calls;
    return calls;
}

inline thread_local uint64_t gArrivedAt = 0;
inline thread_local Caller gArrivedFrom = CallerOther;

// Per call, not per thread: a dispatch pool's thread runs the release's queue at one time and another queue at another.
// After the arrival's stamp, so the model's answer takes its cost.
inline Caller caller(const KernelCalls &c)
{
    if (pthread_equal(pthread_self(), c.recorder.load(std::memory_order_relaxed)))
        return CallerRecorder;
    const char *queue = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
    if (queue && !strcmp(queue, "com.brunostjohn.switch.gpu-memory"))
        return CallerRelease;
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    return strcmp(name, "com.brunostjohn.switch.gm20b.submit") ? CallerOther : CallerWorker;
}

inline int arrived(uint32_t method, const void *)
{
    gArrivedAt = instructions();
    KernelCalls &c = kernelCalls();
    gArrivedFrom = caller(c);
    c.calls[gArrivedFrom][std::min<size_t>(method, kMethods - 1)].fetch_add(1, std::memory_order_relaxed);
    return KERN_SUCCESS;
}

inline void returned(uint32_t)
{
    KernelCalls &c = kernelCalls();
    const uint64_t spent = instructions() - gArrivedAt;
    if (gArrivedFrom == CallerRecorder)
        c.modelMine.fetch_add(spent, std::memory_order_relaxed);
    else if (gArrivedFrom == CallerWorker)
        c.modelWorker.fetch_add(spent, std::memory_order_relaxed);
}

inline void watchKernel()
{
    kernelCalls().recorder.store(pthread_self(), std::memory_order_relaxed);
    kernel_model::arriving.store(arrived, std::memory_order_release);
    kernel_model::returning.store(returned, std::memory_order_release);
}

inline std::string samplesPath(const char *tag, pid_t parent)
{
    const char *dir = getenv("TEST_TMPDIR");
    return std::string(dir ? dir : "/tmp") + "/" + tag + "_" + std::to_string(parent);
}

template <class Sample, class Measure, class KeepCheaper>
inline Sample cheapestOfProcesses(const char *tag, int count, Measure &&measure, KeepCheaper &&keepCheaper)
{
    static_assert(std::is_trivially_copyable_v<Sample>, "a sample goes through a file as its bytes");
    for (int i = 0; i < count; i++)
        switch_ios::test::ExpectPassesInFreshProcess([&] {
            Sample sample{};
            measure(sample);
            if (::testing::Test::HasFatalFailure())
                return;
            FILE *out = fopen(samplesPath(tag, getppid()).c_str(), "ab");
            ASSERT_TRUE(out != nullptr);
            fwrite(&sample, sizeof sample, 1, out);
            fclose(out);
        });
    Sample best{};
    int processes = 0;
    if (FILE *in = fopen(samplesPath(tag, getpid()).c_str(), "rb")) {
        Sample sample{};
        while (fread(&sample, sizeof sample, 1, in) == 1) {
            if (processes++)
                keepCheaper(best, sample);
            else
                best = sample;
        }
        fclose(in);
    }
    EXPECT_EQ(processes, count);
    return best;
}

constexpr uint32_t kGlassWidth = 640, kGlassHeight = 360;
constexpr int kGlassElements = 16, kGlassLevels = 4;

enum GlassStep : int {
    GlassStepBeginPass = 3,
    GlassStepSetState = 4,
    GlassStepVertexBuffer = 5,
    GlassStepVertexBufferOffset = 6,
    GlassStepVertexBytes = 7,
    GlassStepFragmentBytes = 8,
    GlassStepTextureSampler = 9,
    GlassStepScissor = 10,
    GlassStepDrawIndexed = 11,
    GlassStepEndPass = 12,
    GlassStepHeapTexture = 15,
    GlassStepHeapTextureFree = 16,
};

struct GlassOpened {
    id<MTLDevice> device;
    id<MTLRenderPipelineState> state;
    id<MTLSamplerState> sampler;
    id<MTLCommandQueue> queue;
    MTLRenderPipelineDescriptor *descriptor;
};

inline const GlassOpened &glassOpened()
{
    static const GlassOpened made = [] {
        const gm20b::PackEntry sampled = {0, gm20b::EntryTexture, 2, 0, gm20b::SamplerSlot, 0, 0};
        gm20b::PackEntry transform = {};
        transform.offset = 16;
        transform.kind = gm20b::EntryUbo;
        transform.stage = 1;
        transform.slot = 2;
        gm20b::PackEntry colour = {};
        colour.offset = 32;
        colour.kind = gm20b::EntryUbo;
        colour.stage = 2;
        colour.slot = 0;
        const std::string pack = harness::writePack(harness::packKey(MTLPixelFormatBGRA8Unorm), {}, {}, true, "", {},
                                                    {sampled, transform, colour});
        const std::string metallib = harness::writeMetallib();
        // as the Switch's kernel answers: a private texture of a heap is compressed memory from the device's pool
        kernel_model::model.infoFlags |= TegraGM20BInfoCompression;
        metal_prepare(pack.c_str(), 0);
        id<MTLDevice> device = harness::open(pack);
        if (!device)
            return GlassOpened{};
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
        MTLRenderPipelineDescriptor *d = harness::descriptor(library, MTLPixelFormatBGRA8Unorm);
        return GlassOpened{device, [device newRenderPipelineStateWithDescriptor:d error:&error],
                           [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], [device newCommandQueue],
                           d};
    }();
    return made;
}

inline MTLTextureDescriptor *glassDescriptor(uint32_t width, uint32_t height)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return d;
}

inline uint32_t glassLevelSide(uint32_t side, int level)
{
    return std::max<uint32_t>(side >> std::min(level, kGlassLevels - 1), 16);
}

struct GlassScene {
    std::vector<id<MTLTexture>> framebuffers, targets, kept;
    std::vector<MTLTextureDescriptor *> levels;
    id<MTLHeap> heap;
    id<MTLBuffer> vertices, indices;
};

inline GlassScene &glassScene(int targetCount = 4)
{
    static GlassScene made = [targetCount] {
        id<MTLDevice> device = glassOpened().device;
        GlassScene s;
        for (int i = 0; i < 3; i++) {
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
                (id)kIOSurfaceWidth : @(kGlassWidth),
                (id)kIOSurfaceHeight : @(kGlassHeight),
                (id)kIOSurfaceBytesPerElement : @4,
                (id)kIOSurfaceBytesPerRow : @(kGlassWidth * 4),
                (id)kIOSurfaceAllocSize : @(kGlassWidth * 4 * kGlassHeight),
                (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
            });
            MTLTextureDescriptor *d = glassDescriptor(kGlassWidth, kGlassHeight);
            d.storageMode = MTLStorageModeShared;
            s.framebuffers.push_back([device newTextureWithDescriptor:d iosurface:surface plane:0]);
            CFRelease(surface);
        }
        for (int i = 0; i < targetCount; i++)
            s.targets.push_back([device newTextureWithDescriptor:glassDescriptor(kGlassWidth, kGlassHeight)]);
        for (int level = 0; level <= kGlassLevels; level++) {
            s.levels.push_back(
                glassDescriptor(glassLevelSide(kGlassWidth, level), glassLevelSide(kGlassHeight, level)));
            s.kept.push_back([device newTextureWithDescriptor:s.levels.back()]);
        }
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 64u << 20;
        hd.storageMode = MTLStorageModePrivate;
        hd.type = MTLHeapTypeAutomatic;
        s.heap = [device newHeapWithDescriptor:hd];
        const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
        s.indices = [device newBufferWithBytes:quad length:sizeof quad options:MTLResourceStorageModeShared];
        s.vertices = [device newBufferWithLength:64 * 256 options:MTLResourceStorageModeShared];
        return s;
    }();
    return made;
}

template <class StepFn>
inline void recordGlassPass(id<MTLCommandBuffer> cb, id<MTLTexture> target, bool clear, id<MTLTexture> source,
                            int draws, uint32_t frame, GlassScene &s, StepFn &&runStep)
{
    const GlassOpened &o = glassOpened();
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = target;
    d.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = nil;
    runStep(GlassStepBeginPass, [&] {
        e = [cb renderCommandEncoderWithDescriptor:d];
    });
    runStep(GlassStepSetState, [&] {
        [e setRenderPipelineState:o.state];
    });
    for (int i = 0; i < draws; i++) {
        const float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, float((frame + uint32_t(i)) % 7) * 0.01f,
                                     0, 0, 1};
        const float colour[4] = {float(i % 5) / 5, 0.25f, 0.5f, 1};
        const NSUInteger offset = NSUInteger(i % 64) * 64;
        if (!i)
            runStep(GlassStepVertexBuffer, [&] {
                [e setVertexBuffer:s.vertices offset:offset atIndex:0];
            });
        else
            runStep(GlassStepVertexBufferOffset, [&] {
                [e setVertexBufferOffset:offset atIndex:0];
            });
        runStep(GlassStepVertexBytes, [&] {
            [e setVertexBytes:transform length:sizeof transform atIndex:2];
        });
        runStep(GlassStepFragmentBytes, [&] {
            [e setFragmentBytes:colour length:sizeof colour atIndex:0];
        });
        if (source)
            runStep(GlassStepTextureSampler, [&] {
                [(id<FrameBudgetCoreAnimationSPI>)e setFragmentTexture:source
                                                        atTextureIndex:0
                                                          samplerState:o.sampler
                                                        atSamplerIndex:0];
            });
        runStep(GlassStepScissor, [&] {
            [e setScissorRect:MTLScissorRect{NSUInteger(i * 17 % 8), NSUInteger(i * 11 % 8), 8, 8}];
        });
        runStep(GlassStepDrawIndexed, [&] {
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                          indexCount:6
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:s.indices
                   indexBufferOffset:0];
        });
    }
    runStep(GlassStepEndPass, [&] {
        [e endEncoding];
    });
}

template <class StepFn>
inline void recordGlassFrame(id<MTLCommandBuffer> cb, uint32_t frame, GlassScene &s, bool heap, bool keptSources,
                             int draws, StepFn &&runStep)
{
    id<MTLTexture> dest = s.targets[0];
    recordGlassPass(cb, dest, true, nil, 4, frame, s, runStep);
    recordGlassPass(cb, dest, false, nil, 4, frame, s, runStep);
    for (int element = 0; element < kGlassElements; element++) {
        std::vector<id<MTLTexture>> levels = s.kept;
        for (int level = 0; heap && level <= kGlassLevels; level++)
            runStep(GlassStepHeapTexture, [&] {
                levels[size_t(level)] = [s.heap newTextureWithDescriptor:s.levels[size_t(level)]];
            });
        const std::vector<id<MTLTexture>> &from = keptSources ? s.kept : levels;
        recordGlassPass(cb, levels[0], true, dest, draws, frame, s, runStep);
        for (int level = 1; level < kGlassLevels; level++)
            recordGlassPass(cb, levels[size_t(level)], true, from[size_t(level - 1)], draws, frame, s, runStep);
        recordGlassPass(cb, levels[kGlassLevels], true, from[kGlassLevels - 1], draws, frame, s, runStep);
        recordGlassPass(cb, levels[kGlassLevels - 1], true, from[kGlassLevels], draws, frame, s, runStep);
        recordGlassPass(cb, dest, false, from[kGlassLevels - 1], draws, frame, s, runStep);
        for (int level = 0; heap && level <= kGlassLevels; level++)
            runStep(GlassStepHeapTextureFree, [&] {
                [levels[size_t(level)] makeAliasable];
                levels[size_t(level)] = nil;
            });
    }
    recordGlassPass(cb, dest, false, nil, 4, frame, s, runStep);
    recordGlassPass(cb, dest, false, nil, 4, frame, s, runStep);
    recordGlassPass(cb, s.framebuffers[frame % s.framebuffers.size()], true, dest, 1, frame, s, runStep);
}

}  // namespace frame_budget
