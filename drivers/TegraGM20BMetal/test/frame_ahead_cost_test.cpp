// SPDX-License-Identifier: MIT
// What the submit worker pays, in instructions, to encode a glass frame ahead of its commit against encoding it whole
// at the commit, on the render server's device over the kernel model: the frame budget's glass frame
// (frame_budget_test.cpp), its element passes drawing into a heap's textures or into kept ones, with a number of
// Private textures the process made and no frame names. Such a texture waits in the fresh queue
// (fresh_queue.h) for the submission that first names it, and an encoder that does not name it owes it nothing.
#include "frame_budget.h"
#include "scale_frames.h"
#include "../TegraGM20BMetal.h"
#include "../TegraGM20BMetalFresh.h"

#import <IOSurface/IOSurface.h>

#include <gtest/gtest.h>

#include "bazel/testing/fresh_process.h"

#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace frame_budget;

constexpr auto kDirectStep = [](int, auto &&fn) {
    fn();
};

GlassScene &scene()
{
    return glassScene(1);
}

void pass(id<MTLCommandBuffer> cb, id<MTLTexture> target, bool clear, id<MTLTexture> source, int draws, uint32_t frame)
{
    recordGlassPass(cb, target, clear, source, draws, frame, scene(), kDirectStep);
}

// What a glass element's passes draw into and sample: a heap's textures made for it and handed back after it, textures
// kept across frames, or the heap's as targets and the kept ones as sources
enum class Intermediates : uint8_t {
    Fresh,
    Kept,
    KeptSources,
};

// Control Center's shape: 117 passes, 129 draws, and with a heap 80 textures made and handed back
void glassFrame(id<MTLCommandBuffer> cb, uint32_t frame, Intermediates intermediates)
{
    recordGlassFrame(cb, frame, scene(), intermediates != Intermediates::Kept,
                     intermediates == Intermediates::KeptSources, 1, kDirectStep);
}

// `ahead` off: the worker is held from before the frame's first encoder until after its commit, so it meets the frame
// committed and encodes all of it at its turn (cut into the render server's six jobs). `waiting`: Private textures the
// process holds that no frame names.
struct Arm {
    const char *name;
    Intermediates intermediates;
    bool ahead;
    int waiting;
};

// Before a frame's commit the worker has encoded ahead all it will, so every frame of an arm is the same work and the
// cheapest of them is no frame the worker fell behind in (what it does not reach ahead it encodes whole, which hides an
// encoder's cost): by the debug builds' switchMetalWaitAhead, and where the build has none by a pause many times what
// the worker needs
void settleAhead(id<MTLCommandBuffer> cb)
{
    static const SEL waitAhead = sel_registerName("switchMetalWaitAhead");
    if ([(id)cb respondsToSelector:waitAhead])
        (void)scale_frames::waitAhead(cb);
    else
        usleep(3000);
}

// The submit worker's kernel calls (kernel_model::arriving and returning): its jobs, and the instructions the model
// spent answering it, which stand for the kernel's and come off its count. Another thread's calls are that thread's:
// the model's work for the compressed memory thread in a frame is no part of what the worker spent.
std::atomic<uint64_t> gWorkerModel{0}, gWorkerJobs{0};
thread_local uint64_t tArrivedAt = 0;

bool onWorker()
{
    static thread_local const bool worker = [] {
        char name[64] = "";
        pthread_getname_np(pthread_self(), name, sizeof name);
        return !strcmp(name, "com.brunostjohn.switch.gm20b.submit");
    }();
    return worker;
}

int workerArrived(uint32_t method, const void *)
{
    if (onWorker()) {
        gWorkerJobs.fetch_add(method == TegraGM20BMethodSubmitJob, std::memory_order_relaxed);
        tArrivedAt = instructions();
    }
    return KERN_SUCCESS;
}

void workerReturned(uint32_t)
{
    if (onWorker())
        gWorkerModel.fetch_add(instructions() - tArrivedAt, std::memory_order_relaxed);
}

struct Cost {
    uint64_t worker = UINT64_MAX;
    uint64_t jobs = UINT64_MAX;  // the worker's in the frame that made fewest
};

Cost frame(const Arm &arm, uint32_t number, uint64_t workerTid)
{
    const GlassOpened &o = glassOpened();
    Cost c;
    @autoreleasepool {
        std::optional<scale_frames::WorkerHold> hold;
        if (!arm.ahead)
            hold.emplace();
        const uint64_t model0 = gWorkerModel, jobs0 = gWorkerJobs;
        const uint64_t worker0 = threadInstructions(workerTid);
        id<MTLCommandBuffer> cb = [o.queue commandBuffer];
        [cb enqueue];
        [cb addCompletedHandler:^(id<MTLCommandBuffer>){
        }];
        glassFrame(cb, number, arm.intermediates);
        if (arm.ahead)
            settleAhead(cb);
        [cb commit];
        hold.reset();
        [cb waitUntilScheduled];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        const uint64_t worker1 = threadInstructions(workerTid);
        if (worker0 != UINT64_MAX && worker1 != UINT64_MAX)
            c.worker = worker1 - worker0 - std::min(worker1 - worker0, gWorkerModel - model0);
        c.jobs = gWorkerJobs - jobs0;
    }
    return c;
}

constexpr int kWarm = 8, kRounds = 24, kProcesses = 5;

constexpr int kWaiting = 16;

enum ArmIndex : size_t {
    FreshAhead,
    FreshWhole,
    KeptAhead,
    KeptSourcesAhead,
    KeptWhole,
    FreshAheadWaiting,
    FreshWholeWaiting,
    KeptAheadWaiting,
    kArmCount
};

constexpr Arm kArms[kArmCount] = {
    {"fresh into fresh, ahead", Intermediates::Fresh, true, 0},
    {"fresh into fresh, whole", Intermediates::Fresh, false, 0},
    {"kept into kept, ahead", Intermediates::Kept, true, 0},
    {"kept sources into fresh, ahead", Intermediates::KeptSources, true, 0},
    {"kept into kept, whole", Intermediates::Kept, false, 0},
    {"fresh into fresh, ahead, 16 waiting", Intermediates::Fresh, true, kWaiting},
    {"fresh into fresh, whole, 16 waiting", Intermediates::Fresh, false, kWaiting},
    {"kept into kept, ahead, 16 waiting", Intermediates::Kept, true, kWaiting},
};

struct Costs {
    Cost arm[kArmCount];
};

void measure(Costs &costs)
{
    ASSERT_TRUE(countsInstructions()) << "this host counts no instructions";
    const GlassOpened &o = glassOpened();
    ASSERT_TRUE(o.device != nil && o.state != nil);
    kernel_model::arriving.store(workerArrived, std::memory_order_release);
    kernel_model::returning.store(workerReturned, std::memory_order_release);
    // every texture the frames name drawn once: none of them waits in the fresh queue for its first submission
    (void)frame({"", Intermediates::Kept, true, 0}, 0, 0);
    (void)frame({"", Intermediates::Fresh, true, 0}, 0, 0);
    const uint64_t worker = threadNamed("com.brunostjohn.switch.gm20b.submit");
    ASSERT_NE(worker, 0u);
    ASSERT_TRUE(threadInstructions(worker) != UINT64_MAX) << "this host counts no other thread's instructions";
    for (size_t a = 0; a < kArmCount; a++) {
        const Arm &arm = kArms[a];
        @autoreleasepool {
            EXPECT_FALSE(gm20bHasFreshPending()) << arm.name << ": a texture waits before the arm made any";
            std::vector<id<MTLTexture>> waiting;
            for (int i = 0; i < arm.waiting; i++)
                waiting.push_back([o.device newTextureWithDescriptor:glassDescriptor(64, 64)]);
            EXPECT_EQ(gm20bHasFreshPending(), arm.waiting != 0) << arm.name;
            for (int round = 0; round < kWarm + kRounds; round++) {
                const Cost c = frame(arm, uint32_t(round), worker);
                if (round < kWarm)
                    continue;
                costs.arm[a].worker = std::min(costs.arm[a].worker, c.worker);
                costs.arm[a].jobs = std::min(costs.arm[a].jobs, c.jobs);
            }
            EXPECT_EQ(gm20bHasFreshPending(), arm.waiting != 0) << arm.name << ": after its frames";
        }
    }
    kernel_model::clearHooks();
}

// The cheapest of kProcesses fresh processes, arm by arm: a busy host only ever adds (frame_budget_test.cpp)
Costs cheapest()
{
    return cheapestOfProcesses<Costs>(
        "frame_ahead_cost", kProcesses,
        [](Costs &sample) {
            for (Cost &c : sample.arm)
                c = Cost{};
            measure(sample);
        },
        [](Costs &best, const Costs &sample) {
            for (size_t a = 0; a < kArmCount; a++) {
                best.arm[a].worker = std::min(best.arm[a].worker, sample.arm[a].worker);
                best.arm[a].jobs = std::min(best.arm[a].jobs, sample.arm[a].jobs);
            }
        });
}

// One measurement for the file's tests
const Costs &measured()
{
    static const Costs costs = cheapest();
    return costs;
}

// The most a frame may cost over the frame it is compared with. A busy host moves the cheapest of an arm's rounds by a
// percent or two, and with textures waiting an encoder's resources are looked at once more (170 to 300 instructions an
// encoder as measured, a debug build's trace of fresh uses among them: up to 2% of a frame). What the comparisons
// guard against cost a fifth of a frame encoded whole and its double encoded ahead.
constexpr double kMargin = 1.10;

// A texture that waits for its first use is found from the resources a submission names, so the worker neither locks nor
// walks the fresh queue for an encoder that names none: the textures a process holds undrawn cost its frames no more
// than that look, encoded ahead (an encoder at a time) or whole. Each one cost every encoder entered ahead about 2,000
// instructions.
TEST(GM20BFrameAheadCost, ATextureNoFrameNamesCostsAFrameNothing)
{
    const Costs &costs = measured();
    const char *at = getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    std::ofstream report(std::string(at ? at : harness::dir().c_str()) + "/frame_ahead_cost.txt");
    char line[256];
    for (size_t a = 0; a < kArmCount; a++) {
        snprintf(line, sizeof line,
                 "ahead cost (%s): %-36s worker %8llu instructions (%4.0f us at 1785 a us), %llu jobs\n",
                 kBuildNames[kBuild], kArms[a].name, (unsigned long long)costs.arm[a].worker,
                 double(costs.arm[a].worker) / kInstructionsPerUs, (unsigned long long)costs.arm[a].jobs);
        report << line;
        fputs(line, stdout);
    }
    const auto worker = [&](ArmIndex a) {
        return double(costs.arm[a].worker);
    };
    EXPECT_LE(worker(FreshAheadWaiting), worker(FreshAhead) * kMargin) << "encoded ahead, into a heap's textures";
    EXPECT_LE(worker(KeptAheadWaiting), worker(KeptAhead) * kMargin) << "encoded ahead, into kept textures";
    EXPECT_LE(worker(FreshWholeWaiting), worker(FreshWhole) * kMargin) << "encoded whole at the commit";
}

// Encoding a frame ahead of its commit costs the worker no more than encoding it whole at the commit (which the render
// server's cut makes six jobs of, against two): what the ahead adds is an encoder's resources named as it is entered
// and its look ahead for what it cannot take. With textures waiting too, as a process has them.
TEST(GM20BFrameAheadCost, AFrameEncodedAheadCostsNoMoreThanEncodedWhole)
{
    const Costs &costs = measured();
    const auto worker = [&](ArmIndex a) {
        return double(costs.arm[a].worker);
    };
    EXPECT_LE(worker(FreshAhead), worker(FreshWhole) * kMargin);
    EXPECT_LE(worker(KeptAhead), worker(KeptWhole) * kMargin);
    EXPECT_LE(worker(FreshAheadWaiting), worker(FreshWholeWaiting) * kMargin) << kWaiting << " textures waiting";
    EXPECT_EQ(costs.arm[FreshAhead].jobs, 2u);
    EXPECT_EQ(costs.arm[FreshAheadWaiting].jobs, 2u);
}

// A heap with no arena (a size no arena takes) has the device make its textures, which queues a Private one for its
// first contents before it is the heap's. A heap's texture is owed none, so it leaves the queue as it becomes the
// heap's and does not wait there for as long as it lives. One the device makes for no heap waits, until it is freed.
TEST(GM20BFrameAheadCost, AHeapsTextureDoesNotWait)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        const GlassOpened &o = glassOpened();
        ASSERT_TRUE(o.device != nil);
        ASSERT_FALSE(gm20bHasFreshPending());
        @autoreleasepool {
            id<MTLTexture> devices = [o.device newTextureWithDescriptor:glassDescriptor(64, 64)];
            ASSERT_TRUE(devices != nil);
            EXPECT_TRUE(gm20bHasFreshPending());
        }
        EXPECT_FALSE(gm20bHasFreshPending()) << "a freed texture's entry stayed in the queue";
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = NSUIntegerMax;
        hd.storageMode = MTLStorageModePrivate;
        hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [o.device newHeapWithDescriptor:hd];
        ASSERT_TRUE(heap != nil);
        ASSERT_EQ(((SwitchMetalHeap *)heap)->_arena, 0u) << "the heap got an arena: its textures are not the device's";
        id<MTLTexture> heaps = [heap newTextureWithDescriptor:glassDescriptor(64, 64)];
        ASSERT_TRUE(heaps != nil);
        EXPECT_FALSE(gm20bHasFreshPending()) << "a heap's texture waits for first contents it is never given";
    });
}

// When encode-ahead opened a prefix and fell >11 encoders behind before commit, the remainder stays one committed job
// (prefix + 1 = 2 jobs) instead of being sliced by splitCommittedRange into up to 6 jobs.
TEST(GM20BFrameAheadCost, NoCommittedCutAfterAnAheadPrefix)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        const GlassOpened &o = glassOpened();
        ASSERT_TRUE(o.device != nil && o.state != nil);
        GlassScene &s = scene();
        id<MTLTexture> dest = s.targets[0];
        kernel_model::arriving.store(workerArrived, std::memory_order_release);
        kernel_model::returning.store(workerReturned, std::memory_order_release);
        const auto allCompressed = [&] {
            if (!__atomic_load_n(&((SwitchMetalTexture *)dest)->_raw.privateComp.kind, __ATOMIC_ACQUIRE))
                return false;
            for (id<MTLTexture> t : s.kept)
                if (!__atomic_load_n(&((SwitchMetalTexture *)t)->_raw.privateComp.kind, __ATOMIC_ACQUIRE))
                    return false;
            return true;
        };
        for (int warm = 0; warm < 50; ++warm) {
            (void)frame({"", Intermediates::Kept, true, 0}, 0, 0);
            if (allCompressed())
                break;
            usleep(2000);
        }
        const auto acceptedJobs = [] {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            return kernel_model::model.submitJobs;
        };
        const unsigned jobs0 = acceptedJobs();
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [o.queue commandBuffer];
            [cb enqueue];
            const auto finishElement = [&] {
                for (int level = 1; level < kGlassLevels; level++)
                    pass(cb, s.kept[size_t(level)], true, s.kept[size_t(level - 1)], 1, 1);
                pass(cb, s.kept[kGlassLevels], true, s.kept[kGlassLevels - 1], 1, 1);
                pass(cb, s.kept[kGlassLevels - 1], true, s.kept[kGlassLevels], 1, 1);
                pass(cb, dest, false, s.kept[kGlassLevels - 1], 1, 1);
            };
            pass(cb, dest, true, nil, 4, 1);
            pass(cb, dest, false, nil, 4, 1);
            for (int element = 0; element < 3; element++) {
                pass(cb, s.kept[0], true, dest, 1, 1);
                finishElement();
            }
            settleAhead(cb);
            if (![(id)cb respondsToSelector:sel_registerName("switchMetalWaitAhead")])
                usleep(7000);
            {
                MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
                d.colorAttachments[0].texture = s.kept[0];
                d.colorAttachments[0].loadAction = MTLLoadActionClear;
                d.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
                gm20bPipelineStop((SwitchMetalCommandBuffer *)cb, VetoShadows);
                [e setRenderPipelineState:o.state];
                [e setVertexBuffer:s.vertices offset:0 atIndex:0];
                [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                              indexCount:6
                               indexType:MTLIndexTypeUInt16
                             indexBuffer:s.indices
                       indexBufferOffset:0];
                [e endEncoding];
            }
            finishElement();
            for (int element = 4; element < kGlassElements; element++) {
                pass(cb, s.kept[0], true, dest, 1, 1);
                finishElement();
            }
            pass(cb, dest, false, nil, 4, 1);
            pass(cb, dest, false, nil, 4, 1);
            pass(cb, s.framebuffers[0], true, dest, 1, 1);
            [cb commit];
            [cb waitUntilCompleted];
            ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        }
        const unsigned jobs = acceptedJobs() - jobs0;
        EXPECT_EQ(jobs, 2u) << "committed remainder after ahead prefix was cut into extra jobs";
        kernel_model::clearHooks();
    });
}

}  // namespace
