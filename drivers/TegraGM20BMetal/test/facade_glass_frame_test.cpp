// SPDX-License-Identifier: MIT
// What a Control Center shaped frame (glass_frame.h) does to the render server's submission path, a row per thing such
// frames add: how many of its encoders the submit worker encoded ahead of its commit and what stopped the rest
// (TegraGM20BMetalPipeline.mm), how its early schedule came out (TegraGM20BMetalSchedule.mm tryEarlySchedule), the kernel
// calls its commit and its worker made, and what commitAndWaitUntilSubmitted costs the committing thread. Settled
// rows wait for the worker before the commit, so what they report is the code's and not the host's speed; paced rows
// record a pass every 120 us as Core Animation does and are printed only. The table goes to glass_frame.txt.
#include "glass_frame.h"
#include "kernel_event_signals.h"
#include "../TegraGM20BMetalInternal.h"
#include "../frame_cpu_counts.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>

// Predication, as MPSGraph encodes control flow with it
@protocol GlassPredicatedEncoder
- (void)encodeStartIf:(id<MTLBuffer>)buffer
               offset:(NSUInteger)offset
           comparison:(NSUInteger)comparison
       referenceValue:(uint32_t)reference;
- (BOOL)encodeEndIf;
@end

namespace {

using Clock = std::chrono::steady_clock;
using glass_frame::Features;

constexpr int kFrames = 8, kWarm = 3;
constexpr auto kPace = std::chrono::microseconds(120);

std::atomic<pthread_t> gCommitter{nullptr};
std::atomic<uint64_t> gCommitterCalls{0}, gOtherCalls{0}, gOtherPromiseCalls{0}, gEventCalls{0};

// kernel_model::arriving: the promise and job calls into the kernel, by whether the committing thread made them. A
// call of any other method (memory, a channel) is a one-off no frame owes. What the model's kernel cannot see is not
// counted either: an event's signaledValue is IOSurface's own, so the wait rows' counts are a lower bound for the device.
// An event's import and its word are counted apart, on any thread: the worker makes them as it crosses an event ahead,
// once for an event and not again in a steady frame.
int countCall(uint32_t method, const void *)
{
    if (method == TegraGM20BMethodEventImport || method == TegraGM20BMethodEventWord)
        gEventCalls.fetch_add(1, std::memory_order_relaxed);
    if (method != TegraGM20BMethodSubmitJob && method != TegraGM20BMethodWriterPromise)
        return KERN_SUCCESS;
    const bool committer = pthread_equal(pthread_self(), gCommitter.load(std::memory_order_relaxed));
    (committer ? gCommitterCalls : gOtherCalls).fetch_add(1, std::memory_order_relaxed);
    if (!committer && method == TegraGM20BMethodWriterPromise)
        gOtherPromiseCalls.fetch_add(1, std::memory_order_relaxed);
    return KERN_SUCCESS;
}

// The submissions the model's kernel refused kIOReturnNotReady and the driver made again, by the kernel's reason: a
// job sent with the uses the kernel kept for its channel (TegraGM20BJobSameUses) after a bind or a buffer object of the
// connection changed, or one naming a resource set generation that had ended. Each is a kernel call that made no job.
// sentKept: the jobs the kernel took with its kept uses (none in a settled row: a frame's jobs differ in their uses).
struct Refused {
    unsigned keptUses = 0, endedSet = 0, sentKept = 0;
};

Refused refusedNow()
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    return {kernel_model::model.sameUseMisses, kernel_model::model.staleSets, kernel_model::model.sameUseHits};
}

struct Row {
    const char *name;
    Features features;
    // settled, the frame reaches its commit encoded but for the two encoders a commit always finds unencoded
    // (gm20bPublishEncoder), is scheduled early behind one promise, and leaves in the job of what was encoded ahead and
    // at most one more
    bool whole = true;
};

struct Frame {
    int encoders = 0, ahead = 0;
    uint32_t stopped = 0, veto = 0, givenBack = 0;
    int early = -1;  // gm20b::EarlyOutcome its queue head's try came out as
    size_t jobsRecording = 0, jobs = 0, promises = 0;
    uint64_t committerCalls = 0, otherCalls = 0, otherPromiseCalls = 0;
    Refused refused;             // of its submissions
    uint64_t eventCalls = 0;     // event imports and event words, from its first encoder to its completion
    uint64_t sleeps = 0;         // times that call slept for another thread
    bool handlerInside = false;  // its scheduled handler ran on the committing thread, inside that call
    // commitAndWaitUntilSubmitted, as backboardd's render thread calls it: its duration and its time on a core
    double commitUs = 0, commitCpuUs = 0;
};

const char *const kEarly[] = {"made", "shape", "pending", "order", "small", "busy", "kernel"};
const char *const kVetoes[] = {"-",       "counters", "shadows", "variant", "probes", "parallel", "ops",
                               "refused", "planar",   "native",  "failed",  "other",  "device",   "channel"};

std::string vetoNames(uint32_t bits)
{
    std::string out;
    for (; bits; bits &= bits - 1) {
        const unsigned bit = unsigned(__builtin_ctz(bits));
        out += (out.empty() ? "" : "+") + std::string(bit < std::size(kVetoes) ? kVetoes[bit] : "?");
    }
    return out.empty() ? "-" : out;
}

size_t jobCount()
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    return kernel_model::model.jobs.size();
}

size_t promiseMakes()
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    return size_t(std::count_if(kernel_model::model.promiseCalls.begin(), kernel_model::model.promiseCalls.end(),
                                [](const auto &c) {
                                    return c.op == TegraGM20BPromiseMake;
                                }));
}

double us(Clock::duration d)
{
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()) / 1000.0;
}

double median(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

// One frame as backboardd's render thread makes it: enqueued before its first encoder, a scheduled and a completed
// handler, committed and waited for scheduled in one call. `settled`: the worker has encoded ahead all it will before the commit.
Frame frame(id<MTLCommandQueue> queue, glass_frame::Scene &scene, const Features &features, uint32_t number,
            bool settled)
{
    gm20b::FrameCpuCounts &counts = gm20b::frameCpuCounts();
    uint64_t early0[size_t(gm20b::EarlyOutcome::Count)];
    for (size_t k = 0; k < std::size(early0); k++)
        early0[k] = counts.early[k];
    Frame f;
    const size_t jobs0 = jobCount();
    const uint64_t events0 = gEventCalls;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb enqueue];
    [cb addCompletedHandler:^(id<MTLCommandBuffer>){
    }];
    __block pthread_t handlerThread = nullptr;
    [cb addScheduledHandler:^(id<MTLCommandBuffer>) {
        handlerThread = pthread_self();
    }];
    void (^paced)(void) = nil;
    if (!settled)
        paced = ^{
            std::this_thread::sleep_for(kPace);
        };
    glass_frame::record(cb, scene, features, number, paced);
    if (settled)
        (void)scale_frames::waitAhead(cb);
    const size_t jobs1 = jobCount(), promises0 = promiseMakes();
    const uint64_t mine0 = gCommitterCalls, other0 = gOtherCalls, otherPromises0 = gOtherPromiseCalls;
    const Refused refused0 = refusedNow();
    const uint64_t sleeps0 = gRM->stats.scheduledWaits.load(std::memory_order_relaxed);
    const auto committing = Clock::now();
    const uint64_t onCore = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    ((BOOL (*)(id, SEL))objc_msgSend)((id)cb, sel_registerName("commitAndWaitUntilSubmitted"));
    f.commitCpuUs = double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - onCore) / 1000.0;
    f.commitUs = us(Clock::now() - committing);
    f.handlerInside = handlerThread && pthread_equal(handlerThread, pthread_self());
    f.sleeps = gRM->stats.scheduledWaits.load(std::memory_order_relaxed) - sleeps0;
    f.committerCalls = gCommitterCalls - mine0;
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted)
        << cb.error.description.UTF8String << " (" << [[(id)cb valueForKey:@"switchMetalPath"] UTF8String] << ")";
    if (features.signal)
        EXPECT_EQ(scene.signalled.signaledValue, scene.signals) << "frame " << number << "'s signal was not delivered";
    f.otherCalls = gOtherCalls - other0;
    f.otherPromiseCalls = gOtherPromiseCalls - otherPromises0;
    const Refused refused1 = refusedNow();
    f.refused = {refused1.keptUses - refused0.keptUses, refused1.endedSet - refused0.endedSet,
                 refused1.sentKept - refused0.sentKept};
    f.eventCalls = gEventCalls - events0;
    f.jobsRecording = jobs1 - jobs0;
    f.jobs = jobCount() - jobs1;
    f.promises = promiseMakes() - promises0;
    for (size_t k = 0; k < std::size(early0); k++)
        if (counts.early[k] != early0[k])
            f.early = int(k);
    NSDictionary *p = ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
    f.encoders = [p[@"encoders"] intValue];
    f.ahead = [p[@"pipelined"] intValue];
    f.stopped = [p[@"stopped"] unsignedIntValue];
    f.veto = [p[@"veto"] unsignedIntValue];
    f.givenBack = [p[@"given_back"] unsignedIntValue];
    return f;
}

std::vector<Frame> frames(const Features &features, bool settled)
{
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    std::vector<Frame> made;
    for (int n = 0; n < kWarm + kFrames; n++) {
        const Frame f = frame(queue, scene, features, uint32_t(n), settled);
        if (n >= kWarm)
            made.push_back(f);
    }
    return made;
}

// The last frame's shape (every settled frame past the warm ones has it) with the frames' medians of the times
std::string line(const char *name, bool settled, const std::vector<Frame> &made)
{
    const Frame &f = made.back();
    std::vector<double> commit, onCore;
    for (const Frame &each : made) {
        commit.push_back(each.commitUs);
        onCore.push_back(each.commitCpuUs);
    }
    Refused row;
    for (const Frame &each : made) {
        row.keptUses += each.refused.keptUses;
        row.endedSet += each.refused.endedSet;
        row.sentKept += each.refused.sentKept;
    }
    char out[800];
    snprintf(
        out, sizeof out,
        "%-10s %-7s encoders %3d ahead %3d stopped %-8s veto %-8s given back %-8s early %-7s jobs %zu (+%zu "
        "recording) promises %zu calls %llu committing %llu worker %llu event; over its %zu frames %u jobs on kept "
        "uses, refused %u kept uses %u ended set; commitAndWaitUntilSubmitted %.0f "
        "us, %.0f on a core (least %.0f; %llu sleeps), scheduled handler %s\n",
        name, settled ? "settled" : "paced", f.encoders, f.ahead, vetoNames(f.stopped).c_str(),
        vetoNames(f.veto).c_str(), vetoNames(f.givenBack).c_str(), f.early < 0 ? "none" : kEarly[f.early], f.jobs,
        f.jobsRecording, f.promises, (unsigned long long)f.committerCalls, (unsigned long long)f.otherCalls,
        (unsigned long long)f.eventCalls, made.size(), row.sentKept, row.keptUses, row.endedSet, median(commit),
        median(onCore), *std::min_element(onCore.begin(), onCore.end()), (unsigned long long)f.sleeps,
        f.handlerInside ? "in the call" : "on another thread");
    return out;
}

const Row kRows[] = {
    {"chain", {}},
    {"heap", {.heap = true}},
    {"backdrop", {.backdrop = true}},
    {"mips", {.mips = true}},
    {"xr", {.xr = true}},
    // the stand-in of a texture the frame wrote is drawn again by the commit's encode alone (VetoShadows)
    {"xr-written", {.xrWritten = true}, false},
    {"signal", {.signal = true}},
    {"wait", {.wait = true}},
    {"wait-first", {.waitFirst = true}},
    // the worker reads the command buffer's border flag as it enters each encoder ahead (the sanitized run's row)
    {"border", {.border = true}},
    {"waits", {.waitEach = true}},
    {"compute", {.compute = true}},
    {"compute-chain", {.computeChain = true}},
    {"all",
     {.heap = true, .backdrop = true, .mips = true, .xr = true, .signal = true, .wait = true, .waitFirst = true}},
};

void expectWhole(const Frame &f, const std::string &text)
{
    EXPECT_EQ(f.ahead, f.encoders - 2) << text;
    EXPECT_EQ(f.stopped | f.veto | f.givenBack, 0u) << text;
    EXPECT_EQ(f.early, int(gm20b::EarlyOutcome::Made)) << text;
    EXPECT_LE(f.jobs, 2u) << text;
    EXPECT_EQ(f.promises, 1u) << text;
    EXPECT_EQ(f.committerCalls, 0u) << "the committing thread calls the kernel: " << text;
    // The worker's calls are its one promise and its submissions, and a submission either makes a job or is refused
    // kIOReturnNotReady and made again (resource_set.cpp submitInSet): the job named a resource set generation that
    // another thread of the connection ended between the worker's view of the set and the kernel's check (a member
    // freed or unbound by the idle release or a kept pool, a CPU write lease released at a completion). No frame of
    // an unchanged shape causes that itself, so the machine's load decides whether one lands in a frame: at most one,
    // and none in the row's least (below).
    const unsigned refused = f.refused.endedSet + f.refused.keptUses;
    EXPECT_EQ(f.otherPromiseCalls, 1u) << "the worker's one promise call: " << text;
    EXPECT_EQ(f.otherCalls - f.otherPromiseCalls, f.jobs + refused)
        << "a submission that made no job and that the kernel did not refuse for its set or its kept uses: " << text;
    EXPECT_LE(refused, 1u) << "more than one refused submission in a frame: " << text;
    EXPECT_EQ(f.eventCalls, 0u) << "an event import or event word call in a steady frame: " << text;
}

uint64_t draws()
{
    return gRM->stats.draws.load(std::memory_order_relaxed);
}

void withKernelEvents(bool on = true)
{
    if (on)
        return kernel_event_signals::on();
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    kernel_model::model.kernelEvents = false;
}

TEST(GM20BFacadeGlassFrame, WhatAControlCenterShapedFrameMeets)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    ASSERT_TRUE(((SwitchMetalTexture *)glass_frame::scene().xr)->_raw.standIn != nullptr)
        << "the pack's conversion state gives BGR10_XR its stand-in";
    ASSERT_TRUE(glass_frame::opened().kernel != nil);
    ASSERT_TRUE(gRM->completion->settleTwins(uint64_t(5) * NSEC_PER_SEC))
        << "the forms the states' creation asks the store for, whose kernel calls are no frame's";
    gCommitter.store(pthread_self());
    kernel_model::arriving.store(countCall);
    const char *at = getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    std::ofstream report(std::string(at ? at : ".") + "/glass_frame.txt");
    for (const bool settled : {true, false})
        for (const Row &row : kRows) {
            const std::vector<Frame> made = frames(row.features, settled);
            const std::string text = line(row.name, settled, made);
            report << text;
            printf("%s", text.c_str());
            if (settled && row.whole) {
                for (const Frame &f : made)
                    expectWhole(f, text);
                const Frame &least = *std::min_element(made.begin(), made.end(), [](const Frame &a, const Frame &b) {
                    return a.otherCalls - a.jobs < b.otherCalls - b.jobs;
                });
                EXPECT_EQ(least.otherCalls, least.jobs + 1) << "the row's least is its promise and its jobs: " << text;
            }
        }
    char rates[4096];
    const size_t n = metal_frame_rates(rates, sizeof rates);
    printf("%.*s\n", int(n), rates);
    kernel_model::arriving.store(nullptr);
    // the rows with an event made these calls in their first frames: zero in a steady frame is a count that counts
    EXPECT_GT(gEventCalls.load(), 0u) << "no event import or event word call was seen at all";
    printf("event imports and event words over every row's frames: %llu\n", (unsigned long long)gEventCalls.load());
}

// A state asks for the kernel of a shape it has not been dispatched in on the store's queue, where the pack is read
// first (TegraGM20BMetalCompute.mm): until that answers, the dispatch is one whose kernel is not made yet, which the
// encode ahead stops at and the early schedule refuses. So the first frame a state is dispatched in may lose both from
// the dispatch on, whether or not the answer came before its commit; every later frame is whole.
TEST(GM20BFacadeGlassFrame, AStatesFirstDispatchInAShapeIsAskedOnceAndLaterFramesAreWhole)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    ASSERT_TRUE(gRM->completion->settleTwins(uint64_t(5) * NSEC_PER_SEC));
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    scene.kernel = glass_frame::blurState(glass_frame::opened().device);
    ASSERT_TRUE(scene.kernel != nil);
    const Features features{.compute = true};
    const Frame first = frame(queue, scene, features, 0, true);
    EXPECT_EQ(first.encoders, 118);
    printf("a state's first dispatch: ahead %d of %d, stopped %s, early %s, jobs %zu\n", first.ahead, first.encoders,
           vetoNames(first.stopped).c_str(), first.early < 0 ? "none" : kEarly[first.early], first.jobs);
    EXPECT_TRUE(first.ahead == first.encoders - 2 || (first.stopped & VetoOps)) << vetoNames(first.stopped);
    for (uint32_t n = 1; n < 4; n++) {
        const Frame later = frame(queue, scene, features, n, true);
        EXPECT_EQ(later.ahead, later.encoders - 2) << n;
        EXPECT_EQ(later.stopped | later.veto | later.givenBack, 0u) << n;
        EXPECT_EQ(later.early, int(gm20b::EarlyOutcome::Made)) << n;
    }
}

// A wait for a value its event does not hold yet stops the encode ahead and holds what follows it: nothing after it is
// submitted until the value is signalled, and then the rest runs.
TEST(GM20BFacadeGlassFrame, AWaitNotYetReachedHoldsWhatFollowsIt)
{
#if __has_feature(thread_sanitizer)
    // IOSurfaceSharedEvent delivers its notification through IOSurface.framework, which the sanitizer does not see
    GTEST_SKIP();
#endif
    ASSERT_TRUE(glass_frame::opened().device != nil);
    // the event is the CPU's here: the model's kernel hears no value the test sets
    withKernelEvents(false);
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    id<MTLSharedEvent> event = [glass_frame::opened().device newSharedEvent];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int p = 0; p < 12; p++) {
        if (p == 6)
            [cb encodeWaitForEvent:event value:1];
        glass_frame::pass(cb, scene.offscreen, p == 0, nil, 4, 0);
    }
    (void)scale_frames::waitAhead(cb);
    const uint64_t drawn = draws();
    [cb commit];
    for (int spin = 0; spin < 2000 && draws() - drawn < 24; spin++)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(draws() - drawn, 24u) << "the six passes before the wait, and none after it";
    EXPECT_NE(cb.status, MTLCommandBufferStatusCompleted);
    event.signaledValue = 1;
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
    EXPECT_EQ(draws() - drawn, 48u);
    withKernelEvents();
}

// The worker stops ahead of a wait not reached as the frame records; the value is reached before the commit. The
// commit's turn takes the wait out of the frame's ranges: scheduled early, every draw once.
TEST(GM20BFacadeGlassFrame, AWaitReachedBeforeTheCommitNoLongerSplitsTheFrame)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    id<MTLSharedEvent> event = [glass_frame::opened().device newSharedEvent];
    gm20b::FrameCpuCounts &counts = gm20b::frameCpuCounts();
    for (uint32_t n = 0; n < 3; n++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        for (int p = 0; p < 24; p++) {
            if (p == 12)
                [cb encodeWaitForEvent:event value:n + 1];
            glass_frame::pass(cb, scene.offscreen, p == 0, nil, 4, n);
        }
        (void)scale_frames::waitAhead(cb);
        event.signaledValue = n + 1;
        const uint64_t drawn = draws(), made = counts.early[size_t(gm20b::EarlyOutcome::Made)];
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        EXPECT_EQ(draws() - drawn, 96u);
        EXPECT_EQ(counts.early[size_t(gm20b::EarlyOutcome::Made)] - made, 1u);
        NSDictionary *p =
            ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
        EXPECT_EQ([p[@"pipelined"] intValue], 12) << [[p description] UTF8String];
        EXPECT_NE([p[@"stopped"] unsignedIntValue] & VetoOps, 0u) << [[p description] UTF8String];
    }
}

// The worker goes on across a signal it will release into its event's word, and the commit then keeps that signal as a
// range of its own (the kernel's event words gone): what the worker encoded past the signal is not the first range's.
// The encode ahead is given back and the frame encoded range by range, every draw once.
TEST(GM20BFacadeGlassFrame, AnEncodeAheadPastAnEventTheCommitKeepsIsGivenBack)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    const Features features{.signal = true};
    uint64_t each = 0;
    for (uint32_t n = 0; n < 4; n++) {
        const bool kept = n == 3;
        const uint64_t drawn = draws();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        glass_frame::record(cb, scene, features, n, nil);
        (void)scale_frames::waitAhead(cb);
        const bool flushedBeforeCommit = draws() > drawn;
        if (kept)
            gRM->eventWords.store(false, std::memory_order_relaxed);
        [cb commit];
        [cb waitUntilCompleted];
        gRM->eventWords.store(true, std::memory_order_relaxed);
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        NSDictionary *p =
            ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
        if (!kept) {
            each = draws() - drawn;
            EXPECT_EQ([p[@"given_back"] unsignedIntValue], 0u) << [[p description] UTF8String];
            continue;
        }
        EXPECT_EQ(draws() - drawn, each) << "every draw of the frame once";
        EXPECT_NE([p[@"given_back"] unsignedIntValue] & VetoOps, 0u) << [[p description] UTF8String];
        if (!flushedBeforeCommit)
            EXPECT_EQ([p[@"pipelined"] intValue], 0) << [[p description] UTF8String];
        else
            EXPECT_LT([p[@"pipelined"] intValue], 58) << [[p description] UTF8String];
    }
}

// A predication record can withhold dispatches recorded before it, which the worker may have encoded already: a
// command buffer that records one is encoded whole at its commit, nothing of it kept from the encode ahead.
TEST(GM20BFacadeGlassFrame, APredicationRecordVetoesTheEncodeAheadWhole)
{
    ASSERT_TRUE(glass_frame::opened().device != nil);
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    id<MTLBuffer> word = [glass_frame::opened().device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int p = 0; p < 16; p++) {
        if (p == 8) {
            id<MTLComputeCommandEncoder, GlassPredicatedEncoder> compute =
                (id<MTLComputeCommandEncoder, GlassPredicatedEncoder>)[cb computeCommandEncoder];
            [compute encodeStartIf:word offset:0 comparison:0 referenceValue:1];
            [compute encodeEndIf];
            [compute endEncoding];
        }
        glass_frame::pass(cb, scene.offscreen, p == 0, nil, 4, 0);
    }
    (void)scale_frames::waitAhead(cb);
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
    NSDictionary *p = ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
    EXPECT_EQ([p[@"pipelined"] intValue], 0) << [[p description] UTF8String];
    EXPECT_NE([p[@"veto"] unsignedIntValue] & VetoOps, 0u) << [[p description] UTF8String];
}

// A command buffer too short to be handed to the worker that begins with a reached wait: its one range, the wait's
// command at its front, is encoded whole at the commit.
TEST(GM20BFacadeGlassFrame, AShortFrameThatBeginsWithAReachedWaitIsOneJob)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    id<MTLSharedEvent> event = [glass_frame::opened().device newSharedEvent];
    event.signaledValue = 7;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb encodeWaitForEvent:event value:7];
    glass_frame::pass(cb, scene.offscreen, true, nil, 1, 0);
    [cb encodeWaitForEvent:event value:5];
    glass_frame::pass(cb, scene.offscreen, false, nil, 1, 0);
    const size_t jobs = jobCount();
    const uint64_t drawn = draws();
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
    EXPECT_EQ(jobCount() - jobs, 1u);
    EXPECT_EQ(draws() - drawn, 2u);
}

TEST(GM20BFacadeGlassFrame, PreCommitPrefixFlushSubmitsBeforeCommitAndCompletesCleanly)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    ASSERT_TRUE(gRM->completion->settleTwins(uint64_t(5) * NSEC_PER_SEC));
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    const Features cases[] = {
        {.backdrop = true},
        {.heap = true, .backdrop = true, .mips = true, .xr = true, .signal = true, .wait = true, .waitFirst = true},
    };
    uint32_t frameNo = 0;
    for (const Features &features : cases) {
        // Warm once so state creation and event leases are settled before measuring pre-commit flushes.
        (void)frame(queue, scene, features, frameNo++, true);
        const uint64_t drawnBefore = draws();
        (void)frame(queue, scene, features, frameNo++, true);
        const uint64_t expectedDraws = draws() - drawnBefore;

        const uint64_t pacedDrawsBefore = draws();
        const Frame paced = frame(queue, scene, features, frameNo++, false);
        EXPECT_GE(paced.jobsRecording, 1u);
        EXPECT_LE(paced.jobsRecording, 2u);
        EXPECT_EQ(paced.early, int(gm20b::EarlyOutcome::Made));
        EXPECT_EQ(paced.promises, 1u);
        EXPECT_EQ(draws() - pacedDrawsBefore, expectedDraws);
        EXPECT_EQ(gRM->committed.load(std::memory_order_acquire), 0u);
    }
}

TEST(GM20BFacadeGlassFrame, PreCommitPrefixFlushOrphanReleasesCommitted)
{
    withKernelEvents();
    ASSERT_TRUE(glass_frame::opened().device != nil);
    ASSERT_TRUE(gRM->completion->settleTwins(uint64_t(5) * NSEC_PER_SEC));
    id<MTLCommandQueue> queue = [glass_frame::opened().device newCommandQueue];
    glass_frame::Scene scene = glass_frame::scene();
    const size_t jobs0 = jobCount();
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        for (int p = 0; p < 24; ++p) {
            glass_frame::pass(cb, (p & 1) ? scene.offscreen : scene.levels[0], true, nil, 4, 0);
            if (p == 10)
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        (void)scale_frames::waitAhead(cb);
        EXPECT_GE(jobCount() - jobs0, 1u);
    }
    gm20bReleaseAhead(true);
    const auto deadline = Clock::now() + std::chrono::milliseconds(200);
    while (gRM->committed.load(std::memory_order_acquire) != 0 && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_EQ(gRM->committed.load(std::memory_order_acquire), 0u);
}

}  // namespace
