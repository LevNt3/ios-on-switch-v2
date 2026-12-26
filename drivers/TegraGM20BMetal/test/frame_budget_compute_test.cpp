// SPDX-License-Identifier: MIT
// What Core Animation's variable blur pyramid costs the frame path built by its compute kernels (facade_compute.h
// encodePyramid: three dispatches in one encoder) beside the same four levels as render passes, through the facade
// over the kernel model as frame_budget_test.cpp measures a frame: the recording thread's instructions a call, the
// submit worker's a dispatch and a pass, and the kernel calls each thread made. A frame is sixteen pyramids, kept
// across frames or made from a heap and handed back as Core Animation's surfaces are.
#include "facade_compute.h"
#include "frame_budget.h"
#include "../TegraGM20BMetal.h"
#include "../encode_mallocs.h"
#include "../lock.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

@protocol FrameBudgetComputeCoreAnimationSPI
- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex;
- (NSDictionary<NSString *, NSNumber *> *)switchMetalEncodeProfile;  // TegraGM20BMetalEncodeCounters.mm
@end

namespace {

using namespace frame_budget;
using namespace harness;

constexpr uint32_t kWidth = 96, kHeight = 64, kLevels = 4, kPyramids = 16, kCopy = 1, kDown = 2;

enum Step {
    BeginCompute = kPyramidCalls,
    EndCompute,
    HeapPyramid,
    HeapPyramidFree,
    kSteps
};

// A step's name, its target in microseconds and each build's ceiling in instructions a call: about 15% over the most
// its cheapest of 24 rounds read on either iOS version (frame_budget.h)
struct Budget {
    const char *name;
    double targetUs;
    uint64_t ceiling[kBuilds];
};

constexpr Budget kBudget[kSteps] = {
    {"set the compute state", 0.5, {330, 330, 330}},
    {"set a kernel texture", 0.3, {500, 500, 500}},
    {"set the imageblock size", 0.2, {55, 55, 55}},
    {"set a kernel buffer", 0.3, {250, 250, 250}},
    {"dispatch, its kernel looked up", 0.5, {3600, 3550, 3550}},
    {"dispatch, the kernel before", 0.5, {1400, 1400, 1400}},
    {"begin a compute encoder", 1, {1000, 1000, 1000}},
    {"end a compute encoder", 1, {1600, 1580, 1580}},
    {"new heap pyramid", 2, {5200, 5100, 5100}},
    {"hand a heap pyramid back", 1, {740, 710, 710}},
};

// The submit worker's ceilings, in instructions a level: by the kernels of a kept pyramid, by those of a pyramid new
// that frame, and as a render pass of one draw
constexpr double kWorkerDispatch[kBuilds] = {7500, 6900, 6450}, kWorkerFreshDispatch[kBuilds] = {7400, 6950, 6400},
                 kWorkerPass[kBuilds] = {18450, 16150, 15400};

struct Meter {
    uint64_t spent[kSteps] = {}, passes = 0;
    uint32_t calls[kSteps] = {};
};

template <typename Call> void step(Meter &m, int s, Call &&call)
{
    const uint64_t before = instructions();
    call();
    const uint64_t took = instructions() - before;
    m.spent[s] += took > readCost() ? took - readCost() : 0;
    m.calls[s]++;
}

struct Opened {
    id<MTLDevice> device;
    id<MTLRenderPipelineState> state;
    id<MTLComputePipelineState> copy, down;
    id<MTLSamplerState> sampler;
    id<MTLCommandQueue> queue;
};

id<MTLComputePipelineState> kernelState(id<MTLDevice> device, id<MTLLibrary> library, uint32_t kernel)
{
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:@(kernelName(kernel).c_str())];
    return [device newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:nil];
}

const Opened &opened()
{
    static const Opened made = [] {
        const gm20b::PackEntry sampled = {0, gm20b::EntryTexture, 2, 0, gm20b::SamplerSlot, 0, 0};
        const uint32_t maxThreads = uint32_t([MTLComputePipelineDescriptor new].maxTotalThreadsPerThreadgroup);
        const std::string pack =
            writePack(packKey(MTLPixelFormatBGRA8Unorm),
                      {pyramidRecord(kCopy, maxThreads, kPyramidCopyThreads, kPyramidCopyBlock, 1, kLevels),
                       pyramidRecord(kDown, maxThreads, kPyramidStepThreads, kPyramidStepBlock, kLevels, kLevels)},
                      {kernelFacts(kCopy, maxThreads), kernelFacts(kDown, maxThreads)}, true, "", {}, {sampled});
        const std::string metallib = writeMetallib();
        kernel_model::model.infoFlags |= TegraGM20BInfoCompression;
        metal_prepare(pack.c_str(), 0);
        id<MTLDevice> device = open(pack);
        if (!device)
            return Opened{};
        metal_complete_states(dir().c_str());
        NSError *error = nil;
        id<MTLLibrary> drawn = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
        const std::string bytes = kernelLibrary();
        id<MTLLibrary> kernels = [device newLibraryWithData:dispatch_data_create(bytes.data(), bytes.size(), nullptr,
                                                                                 DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                                      error:&error];
        return Opened{
            device,
            [device newRenderPipelineStateWithDescriptor:descriptor(drawn, MTLPixelFormatBGRA8Unorm) error:&error],
            kernelState(device, kernels, kCopy),
            kernelState(device, kernels, kDown),
            [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]],
            [device newCommandQueue]};
    }();
    return made;
}

MTLTextureDescriptor *levelsDescriptor(uint32_t level, uint32_t levels)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:std::max(kWidth >> level, 1u)
                                                                                height:std::max(kHeight >> level, 1u)
                                                                             mipmapped:levels > 1];
    d.mipmapLevelCount = levels;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (levels > 1 ? kBlockWritesUsage : 0);
    return d;
}

struct Scene {
    id<MTLTexture> source, pyramid;
    std::vector<id<MTLTexture>> levels;  // the render route's targets, one a level
    id<MTLHeap> heap;
    id<MTLBuffer> uniforms, vertices, indices;
};

Scene &scene()
{
    static Scene made = [] {
        id<MTLDevice> device = opened().device;
        Scene s;
        s.source = [device newTextureWithDescriptor:levelsDescriptor(0, 1)];
        s.pyramid = [device newTextureWithDescriptor:levelsDescriptor(0, kLevels)];
        for (uint32_t level = 0; level < kLevels; level++)
            s.levels.push_back([device newTextureWithDescriptor:levelsDescriptor(level, 1)]);
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 16u << 20;
        hd.storageMode = MTLStorageModePrivate;
        hd.type = MTLHeapTypeAutomatic;
        s.heap = [device newHeapWithDescriptor:hd];
        s.uniforms = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
        const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
        s.indices = [device newBufferWithBytes:quad length:sizeof quad options:MTLResourceStorageModeShared];
        s.vertices = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
        return s;
    }();
    return made;
}

// A level as Core Animation's render route makes it: one pass into `target` of one quad sampling `from`
void pass(Meter &m, id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLTexture> from)
{
    const Opened &o = opened();
    Scene &s = scene();
    const uint64_t before = instructions();
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = target;
    d.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    [e setRenderPipelineState:o.state];
    [e setVertexBuffer:s.vertices offset:0 atIndex:0];
    [(id<FrameBudgetComputeCoreAnimationSPI>)e setFragmentTexture:from
                                                   atTextureIndex:0
                                                     samplerState:o.sampler
                                                   atSamplerIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                  indexCount:6
                   indexType:MTLIndexTypeUInt16
                 indexBuffer:s.indices
           indexBufferOffset:0];
    [e endEncoding];
    m.passes += instructions() - before;
}

enum class Route {
    Passes,
    Kernels,
    FreshKernels,
};

// What one frame of `kPyramids` pyramids cost: the recording thread by step, the submit worker's instructions less the
// model's, and the kernel calls each made
struct Cost {
    Meter meter;
    uint64_t worker = UINT64_MAX;
    uint64_t callsRecording = 0, callsWorker = 0;
    // the kernel calls by method of the submit worker, and of any thread but it, the recorder and the memory release's
    // queue; and those other threads' calls in the round that made fewest
    uint64_t workerCalls[kMethods] = {}, otherCalls[kMethods] = {};
    uint64_t fewestOthers = UINT64_MAX;
    uint64_t workerLocks =
        UINT64_MAX;  // the locks the submit worker's encode took (encode_profile.h EncodeCount::Locks)
};

// The locks the submit worker's encodes have taken since the device opened; 0 in a build that counts none
uint64_t workerLocks()
{
#if SWITCH_METAL_ENCODE_PROFILE
    return [(id<FrameBudgetComputeCoreAnimationSPI>)opened().device switchMetalEncodeProfile][@"locks"]
        .unsignedLongLongValue;
#else
    return 0;
#endif
}

Cost frame(Route route, uint64_t workerTid)
{
    const Opened &o = opened();
    Scene &s = scene();
    Cost c;
    KernelCalls &k = kernelCalls();
    @autoreleasepool {
        k.reset();
        const uint64_t worker0 = threadInstructions(workerTid), locks0 = workerLocks();
        id<MTLCommandBuffer> cb = [o.queue commandBuffer];
        for (uint32_t i = 0; i < kPyramids; i++) {
            if (route == Route::Passes) {
                for (uint32_t level = 0; level < kLevels; level++)
                    pass(c.meter, cb, s.levels[level], level ? s.levels[level - 1] : s.source);
                continue;
            }
            id<MTLTexture> pyramid = s.pyramid;
            if (route == Route::FreshKernels)
                step(c.meter, HeapPyramid, [&] {
                    pyramid = [s.heap newTextureWithDescriptor:levelsDescriptor(0, kLevels)];
                });
            id<MTLComputeCommandEncoder> e = nil;
            step(c.meter, BeginCompute, [&] {
                e = [cb computeCommandEncoder];
            });
            encodePyramid(e, o.copy, o.down, s.source, pyramid, s.uniforms, [&](PyramidCall which, auto &&call) {
                step(c.meter, which, call);
            });
            step(c.meter, EndCompute, [&] {
                [e endEncoding];
            });
            if (route == Route::FreshKernels)
                step(c.meter, HeapPyramidFree, [&] {
                    [pyramid makeAliasable];
                    pyramid = nil;
                });
        }
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << (cb.error.description.UTF8String ?: "");
        const uint64_t worker1 = threadInstructions(workerTid);
        if (worker0 != UINT64_MAX && worker1 != UINT64_MAX)
            c.worker = worker1 - worker0 - std::min(worker1 - worker0, k.modelWorker.load());
        c.fewestOthers = 0;
        for (size_t i = 0; i < kMethods; i++) {
            c.workerCalls[i] = k.calls[CallerWorker][i];
            c.otherCalls[i] = k.calls[CallerOther][i];
            c.callsRecording += k.calls[CallerRecorder][i];
            c.callsWorker += c.workerCalls[i];
            c.fewestOthers += c.otherCalls[i];
        }
        c.workerLocks = workerLocks() - locks0;
    }
    return c;
}

constexpr int kWarm = 8, kRounds = 24;

// The cheapest of the measured rounds, each step and thread on its own: a busy host only ever adds
Cost fewest(Route route, uint64_t workerTid)
{
    Cost best;
    for (uint64_t &s : best.meter.spent)
        s = UINT64_MAX;
    best.meter.passes = UINT64_MAX;
    best.callsWorker = UINT64_MAX;
    for (int round = 0; round < kWarm + kRounds; round++) {
        const Cost c = frame(route, workerTid);
        if (round < kWarm)
            continue;
        for (int s = 0; s < kSteps; s++) {
            best.meter.spent[s] = std::min(best.meter.spent[s], c.meter.spent[s]);
            best.meter.calls[s] = c.meter.calls[s];
        }
        best.meter.passes = std::min(best.meter.passes, c.meter.passes);
        best.worker = std::min(best.worker, c.worker);
        best.callsRecording = std::max(best.callsRecording, c.callsRecording);
        best.callsWorker = std::min(best.callsWorker, c.callsWorker);
        best.fewestOthers = std::min(best.fewestOthers, c.fewestOthers);
        for (size_t i = 0; i < kMethods; i++) {
            best.workerCalls[i] = std::max(best.workerCalls[i], c.workerCalls[i]);
            best.otherCalls[i] = std::max(best.otherCalls[i], c.otherCalls[i]);
        }
        best.workerLocks = std::min(best.workerLocks, c.workerLocks);
    }
    return best;
}

// A route's kernel calls by caller and kind, as frame_budget_test.cpp's expectFrameCalls holds a frame's: the worker's
// are its writer promise and its jobs in every round, and any other thread makes at most one chunk ahead in a round
// (the setBytes pool's grow) and nothing in the round that made fewest. So no thread but the frame's two does any of
// a dispatch's work a frame: a kernel made at each frame's dispatch on the compiler's queue would show here.
void expectRouteCalls(const Cost &c, const char *route)
{
    for (size_t i = 0; i < kMethods; i++) {
        if (i != TegraGM20BMethodSubmitJob && i != TegraGM20BMethodWriterPromise)
            EXPECT_EQ(c.workerCalls[i], 0u) << route << ": the worker's method " << i;
        const bool chunk = i == TegraGM20BMethodBoAlloc || i == TegraGM20BMethodMap || i == TegraGM20BMethodVmBind ||
                           i == TegraGM20BMethodResourceSetCreate;
        EXPECT_LE(c.otherCalls[i], chunk ? 1u : 0u) << route << ": another thread's method " << i;
    }
    EXPECT_EQ(c.fewestOthers, 0u) << route << ": another thread called the kernel in every round";
}

double perCall(const Meter &m, int s)
{
    return m.calls[s] ? double(m.spent[s]) / m.calls[s] : 0;
}

uint64_t recorded(const Meter &m)
{
    uint64_t n = 0;
    for (int s = 0; s < kSteps; s++)
        n += s == HeapPyramid || s == HeapPyramidFree ? 0 : m.spent[s];
    return n;
}

TEST(GM20BFrameBudgetCompute, APyramidsDispatchesUnderTheirCeilingsBesideItsRenderPasses)
{
    ASSERT_TRUE(countsInstructions()) << "this host counts no instructions: no step can be held to its ceiling";
    const Opened &o = opened();
    ASSERT_TRUE(o.device != nil && o.state != nil && o.copy != nil && o.down != nil);
    watchKernel();
    (void)frame(Route::Passes, 0);
    const uint64_t worker = threadNamed("com.brunostjohn.switch.gm20b.submit");
    ASSERT_NE(worker, 0u);
    const uint64_t soFar = threadInstructions(worker);
    ASSERT_TRUE(soFar != UINT64_MAX && soFar != 0) << "this host counts no other thread's instructions";

    const Cost passes = fewest(Route::Passes, worker), kept = fewest(Route::Kernels, worker),
               fresh = fewest(Route::FreshKernels, worker);
    constexpr double kUnits = kPyramids * kLevels;
    const char *at = getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    std::ofstream report(std::string(at ? at : dir().c_str()) + "/frame_budget_compute.txt");
    char line[512];
    const auto put = [&](const char *text) {
        report << text;
        fputs(text, stdout);
    };
    snprintf(line, sizeof line, "compute budget: the plugin's build, whose ceilings these are held to: %s\n",
             kBuildNames[kBuild]);
    put(line);
    put("compute budget: step | instructions a call (kept pyramid, heap pyramid) | us a call at 1785 a us | target us "
        "| calls a frame\n");
    for (int s = 0; s < kSteps; s++) {
        const double a = perCall(kept.meter, s), b = perCall(fresh.meter, s), worst = std::max(a, b);
        snprintf(line, sizeof line, "compute budget: %-30s | %7.0f %7.0f | %6.2f | %4.1f | %4u\n", kBudget[s].name, a,
                 b, worst / kInstructionsPerUs, kBudget[s].targetUs, fresh.meter.calls[s]);
        put(line);
        if (const uint64_t ceiling = kBudget[s].ceiling[kBuild])
            EXPECT_LE(worst, double(ceiling)) << kBudget[s].name;
    }
    snprintf(line, sizeof line,
             "compute budget: a level on the recording thread: %.0f instructions (%.2f us) as a render pass of one "
             "draw, %.0f (%.2f us) by the pyramid's kernels (three dispatches for its four levels)\n",
             double(passes.meter.passes) / kUnits, double(passes.meter.passes) / kUnits / kInstructionsPerUs,
             double(recorded(kept.meter)) / kUnits, double(recorded(kept.meter)) / kUnits / kInstructionsPerUs);
    put(line);
    snprintf(line, sizeof line,
             "compute budget: a level on the submit worker: %.0f instructions (%.2f us) as a render pass, %.0f (%.2f "
             "us) by the kernels of a kept pyramid, %.0f (%.2f us) of a pyramid new that frame\n",
             double(passes.worker) / kUnits, double(passes.worker) / kUnits / kInstructionsPerUs,
             double(kept.worker) / kUnits, double(kept.worker) / kUnits / kInstructionsPerUs,
             double(fresh.worker) / kUnits, double(fresh.worker) / kUnits / kInstructionsPerUs);
    put(line);
    snprintf(
        line, sizeof line,
        "compute budget: kernel calls a frame, recording thread and submit worker: render passes %llu and %llu, kept "
        "pyramids %llu and %llu, heap pyramids %llu and %llu\n",
        (unsigned long long)passes.callsRecording, (unsigned long long)passes.callsWorker,
        (unsigned long long)kept.callsRecording, (unsigned long long)kept.callsWorker,
        (unsigned long long)fresh.callsRecording, (unsigned long long)fresh.callsWorker);
    put(line);
    snprintf(line, sizeof line,
             "compute budget: the locks the submit worker's encode takes a frame at least: render passes %llu, kept "
             "pyramids %llu, heap pyramids %llu\n",
             (unsigned long long)passes.workerLocks, (unsigned long long)kept.workerLocks,
             (unsigned long long)fresh.workerLocks);
    put(line);
    // a pyramid new that frame has its levels' headers from its creation (Device::makeStoreViews): the submit worker
    // takes no lock to bind one, as for a pyramid kept across frames (20 a frame of sixteen where each dispatch made
    // its level's header at its bind)
    EXPECT_EQ(kept.workerLocks, 0u);
    EXPECT_EQ(fresh.workerLocks, 0u);
    // the recording thread only enqueues: no call of a dispatch reaches the kernel from it in any round, and the worker
    // makes what a frame of render passes makes, one promise and two jobs, in the round that made fewest (a worker left
    // behind by a busy host cuts the frame into more jobs)
    EXPECT_EQ(kept.callsRecording, 0u);
    EXPECT_EQ(fresh.callsRecording, 0u);
    EXPECT_LE(kept.callsWorker, 3u);
    EXPECT_LE(fresh.callsWorker, 3u);
    expectRouteCalls(kept, "kept pyramids");
    expectRouteCalls(fresh, "heap pyramids");
    EXPECT_GT(kept.worker, 0u) << "the worker's instructions read as none";
    EXPECT_LE(double(kept.worker) / kUnits, kWorkerDispatch[kBuild]);
    EXPECT_LE(double(fresh.worker) / kUnits, kWorkerFreshDispatch[kBuild]);
    EXPECT_LE(double(passes.worker) / kUnits, kWorkerPass[kBuild]);
    kernel_model::clearHooks();
}

// What a dispatch costs the committing thread beside its instructions: the locks it takes (lock.h LockCount) and the
// allocations it makes (encode_mallocs.h), counted in the build that counts them. A dispatch with the kernel of the one
// before takes no lock and makes no allocation. One after a state or a texture changed looks its kernel up under the
// state's lock and makes its kernel set on the heap: printed, and held where it is until the lookup is an answer the
// encoder keeps.
TEST(GM20BFrameBudgetCompute, ADispatchWithTheKernelBeforeTakesNoLockAndMakesNoAllocation)
{
#if SWITCH_METAL_LOCK_PROFILE && SWITCH_METAL_ENCODE_PROFILE
    const Opened &o = opened();
    ASSERT_TRUE(o.device != nil && o.copy != nil && o.down != nil);
    Scene &s = scene();
    for (int warm = 0; warm < 8; warm++)
        (void)frame(Route::Kernels, 0);

    struct Counted {
        uint64_t calls = 0, locks = 0, mallocs = 0;
    } again, lookedUp;

    bool counted = true;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [o.queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        for (uint32_t i = 0; i < kPyramids; i++)
            encodePyramid(e, o.copy, o.down, s.source, s.pyramid, s.uniforms, [&](PyramidCall which, auto &&call) {
                if (which != PyramidDispatch && which != PyramidDispatchAgain)
                    return call();
                Counted &c = which == PyramidDispatchAgain ? again : lookedUp;
                uint64_t before = 0, after = 0, waits = 0, ticks = 0;
                gm20b::LockCount::here(before, waits, ticks);
                gm20b::EncodeProfile profile;
                {
                    gm20b::EncodeMallocs mallocs(profile);
                    call();
                }
                gm20b::LockCount::here(after, waits, ticks);
                counted &= profile.mallocsCounted;
                c.calls++;
                c.locks += after - before;
                c.mallocs += profile.counts[size_t(gm20b::EncodeCount::Mallocs)];
            });
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << (cb.error.description.UTF8String ?: "");
    }
    ASSERT_TRUE(counted) << "another malloc logger is set: no allocation was counted";
    printf("compute budget: on the committing thread, %llu dispatches with the kernel before: %llu locks, %llu "
           "allocations; %llu that look their kernel up: %llu locks, %llu allocations\n",
           (unsigned long long)again.calls, (unsigned long long)again.locks, (unsigned long long)again.mallocs,
           (unsigned long long)lookedUp.calls, (unsigned long long)lookedUp.locks,
           (unsigned long long)lookedUp.mallocs);
    EXPECT_EQ(again.calls, uint64_t(kPyramids) * (kLevels - 3));
    EXPECT_EQ(again.locks, 0u);
    EXPECT_EQ(again.mallocs, 0u);
    EXPECT_LE(lookedUp.locks, lookedUp.calls) << "a lookup takes the state's lock once";
#else
    GTEST_SKIP() << "this build counts no locks or allocations (SWITCH_PROF_GPU)";
#endif
}

}  // namespace
