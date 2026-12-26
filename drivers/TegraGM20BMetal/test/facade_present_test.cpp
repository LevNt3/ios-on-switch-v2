// SPDX-License-Identifier: MIT
// A command buffer's drawables and IOSurface writes on the facade over the kernel model. One that failed before it
// was submitted presents none of its drawables, as Metal's presentDrawable handler presents only from a command buffer
// with no error, and withdraws the writes it was to make (TegraGM20BJobABI.h method 34 Withdraw): its writer promises
// where it was held on a shared event, else the writes themselves, so a present of one of those surfaces from elsewhere
// is refused instead of showing the frame before. One that was submitted presents once and calls method 34 for nothing.
// In the render server such a command buffer ends the process with its cause (TegraGM20BMetalFinish.mm withholdPresents).
#include "facade_drawn.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>
#include <pthread.h>
#include <unistd.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// libsyscall's abort_with_reason, stood in for as the kernel model stands in for IOKit: its reason on stderr, and the
// process ends as the real one ends it
extern "C" void abort_with_reason(uint32_t, uint64_t, const char *reason, uint64_t)
{
    fprintf(stderr, "abort_with_reason: %s\n", reason ? reason : "");
    fflush(stderr);
    _exit(70);
}

struct RecordedPresent {
    enum class Kind : uint8_t {
        Immediate,
        AtTime,
        AfterMinimumDuration
    };

    Kind kind;
    CFTimeInterval value;
    std::string threadName;
};

@interface RecordingDrawable : NSObject <MTLDrawable>
@property (nonatomic, readonly) int presents;
- (void)setOnPresent:(std::function<void(const RecordedPresent &)>)callback;
- (std::vector<RecordedPresent>)recorded;
@end

@implementation RecordingDrawable {
    std::mutex _lock;
    std::vector<RecordedPresent> _events;
    std::function<void(const RecordedPresent &)> _onPresent;
}

static std::string currentThreadName()
{
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    return name;
}

- (void)setOnPresent:(std::function<void(const RecordedPresent &)>)callback
{
    std::lock_guard<std::mutex> l(_lock);
    _onPresent = std::move(callback);
}

- (int)presents
{
    std::lock_guard<std::mutex> l(_lock);
    return int(_events.size());
}

- (std::vector<RecordedPresent>)recorded
{
    std::lock_guard<std::mutex> l(_lock);
    return _events;
}

- (void)recordKind:(RecordedPresent::Kind)kind value:(CFTimeInterval)value
{
    const RecordedPresent event{kind, value, currentThreadName()};
    std::function<void(const RecordedPresent &)> cb;
    {
        std::lock_guard<std::mutex> l(_lock);
        _events.push_back(event);
        cb = _onPresent;
    }
    if (cb)
        cb(event);
}

- (void)present
{
    [self recordKind:RecordedPresent::Kind::Immediate value:0];
}

- (void)presentAtTime:(CFTimeInterval)presentationTime
{
    [self recordKind:RecordedPresent::Kind::AtTime value:presentationTime];
}

- (void)presentAfterMinimumDuration:(CFTimeInterval)duration
{
    [self recordKind:RecordedPresent::Kind::AfterMinimumDuration value:duration];
}

- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block
{
    (void)block;
}

- (CFTimeInterval)presentedTime
{
    return 0;
}

- (NSUInteger)drawableID
{
    return 0;
}

@end

@interface SurfaceDrawable : RecordingDrawable
@property (nonatomic, strong) id<MTLTexture> texture;
@end

@implementation SurfaceDrawable
@end

namespace {

using namespace drawn;

struct OrderLog {
    std::mutex lock;
    std::vector<std::string> items;

    void add(std::string item)
    {
        std::lock_guard<std::mutex> l(lock);
        items.push_back(std::move(item));
    }

    std::vector<std::string> snapshot()
    {
        std::lock_guard<std::mutex> l(lock);
        return items;
    }
};

struct FenceGate {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<uint32_t, uint32_t>> submitted;
    bool waiting = false;
    bool release = false;
    bool killed = false;

    void install(kernel_model::Model &m, std::function<void(size_t count)> onJob = {})
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        m.jobAdded = [this, &m, onJob = std::move(onJob)] {
            const uint32_t ch = m.jobs.back().channel;
            const uint32_t seq = m.jobs.back().seqno;
            size_t count = 0;
            {
                std::lock_guard<std::mutex> g(mu);
                submitted.push_back({ch, seq});
                count = submitted.size();
            }
            cv.notify_all();
            if (onJob)
                onJob(count);
        };
        m.blockUntil = [this](uint32_t, uint32_t) {
            std::unique_lock<std::mutex> g(mu);
            waiting = true;
            cv.notify_all();
            cv.wait(g, [&] {
                return release || killed;
            });
            return !killed;
        };
    }

    bool isWaiting()
    {
        std::lock_guard<std::mutex> g(mu);
        return waiting;
    }

    bool waitKernelWait(int seconds = 10)
    {
        std::unique_lock<std::mutex> g(mu);
        return cv.wait_for(g, std::chrono::seconds(seconds), [&] {
            return waiting;
        });
    }

    void completeAll(kernel_model::Model &m)
    {
        std::vector<std::pair<uint32_t, uint32_t>> jobs;
        {
            std::lock_guard<std::mutex> g(mu);
            jobs = submitted;
        }
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            for (const auto &[ch, seq] : jobs)
                __atomic_store_n(&m.fence(ch - 1).completed, seq, __ATOMIC_RELEASE);
        }
        {
            std::lock_guard<std::mutex> g(mu);
            release = true;
        }
        cv.notify_all();
    }

    bool fault(kernel_model::Model &m, uint32_t error)
    {
        if (!waitKernelWait())
            return false;
        uint32_t ch = 0;
        {
            std::lock_guard<std::mutex> g(mu);
            if (submitted.empty())
                return false;
            ch = submitted.back().first;
        }
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            m.kill(ch, error);
        }
        {
            std::lock_guard<std::mutex> g(mu);
            killed = true;
        }
        cv.notify_all();
        return true;
    }
};

struct PresentEnv {
    Opened o;
    id<MTLCommandQueue> queue = nil;
    id<MTLCommandQueue> blockQueue = nil;
    id<MTLTexture> frame = nil;
    id<MTLTexture> scratch = nil;
    bool ok = false;

    void init(bool renderServer = false, bool withBlocker = false)
    {
        o = openPacked(renderServer);
        ASSERT_TRUE(o.device != nil && o.state != nil) << o.why;
        queue = [o.device newCommandQueue];
        frame = surfaceTarget(o.device);
        ASSERT_TRUE(frame != nil);
        if (withBlocker) {
            blockQueue = [o.device newCommandQueue];
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kPacked width:64 height:64 mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageRenderTarget;
            scratch = [o.device newTextureWithDescriptor:td];
            ASSERT_TRUE(scratch != nil);
        }
        ASSERT_GE(warmChannel(queue, frame, o.state), 1u);
        ok = true;
    }
};

bool waitSem(dispatch_semaphore_t sem, int seconds = 10)
{
    return dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, int64_t(seconds) * int64_t(NSEC_PER_SEC))) ==
           0;
}

void autoCompleteJobs(kernel_model::Model &m)
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    m.jobAdded = [&m] {
        const auto &j = m.jobs.back();
        __atomic_store_n(&m.fence(j.channel - 1).completed, j.seqno, __ATOMIC_RELEASE);
    };
}

void encodeFailingPass(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> state)
{
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = target;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    // a pass of no visibility buffer: Metal's validation stops it, so the command buffer fails as it is recorded
    [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    [e setRenderPipelineState:state];
    [e setVertexBytes:kTriangle length:sizeof kTriangle atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

void drawManyInto(id<MTLCommandBuffer> cb, id<MTLTexture> t, id<MTLRenderPipelineState> state, int passes)
{
    for (int p = 0; p < passes; ++p)
        drawInto(cb, t, state);
}

id<MTLCommandBuffer> makeNonDirect(id<MTLCommandQueue> q, id<MTLTexture> tex, id<MTLRenderPipelineState> state,
                                   id<MTLDrawable> drawable = nil)
{
    id<MTLCommandBuffer> cb = [q commandBuffer];
    drawInto(cb, tex, state);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit endEncoding];
    if (drawable)
        [cb presentDrawable:drawable];
    return cb;
}

void presentAllThree(id<MTLCommandBuffer> cb, id<MTLDrawable> drawable, CFTimeInterval atTime, CFTimeInterval minDur)
{
    [cb presentDrawable:drawable];
    [cb presentDrawable:drawable atTime:atTime];
    [cb presentDrawable:drawable afterMinimumDuration:minDur];
}

void expectThreeRecordedPresents(RecordingDrawable *drawable, CFTimeInterval atTime, CFTimeInterval minDur,
                                 std::vector<RecordedPresent> *out = nullptr)
{
    const std::vector<RecordedPresent> events = [drawable recorded];
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].kind, RecordedPresent::Kind::Immediate);
    EXPECT_DOUBLE_EQ(events[0].value, 0.0);
    EXPECT_EQ(events[1].kind, RecordedPresent::Kind::AtTime);
    EXPECT_DOUBLE_EQ(events[1].value, atTime);
    EXPECT_EQ(events[2].kind, RecordedPresent::Kind::AfterMinimumDuration);
    EXPECT_DOUBLE_EQ(events[2].value, minDur);
    if (out)
        *out = events;
}

id<MTLBuffer> makeSurfaceBuffer(id<MTLDevice> device)
{
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @64,
        (id)kIOSurfaceHeight : @64,
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @256,
        (id)kIOSurfaceAllocSize : @(64 * 256),
        (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
    });
    if (!surface)
        return nil;
    id<MTLBuffer> buf = [(id)device newBufferWithIOSurface:surface];
    CFRelease(surface);
    return buf;
}

struct JobPauseGate {
    struct Slot {
        dispatch_semaphore_t entered = dispatch_semaphore_create(0);
        dispatch_semaphore_t release = dispatch_semaphore_create(0);
        bool released = false;
    };

    std::vector<Slot> slots;
    std::atomic<size_t> count{0};
    int refuseAfterSlot = -1;

    explicit JobPauseGate(size_t pauses, int refuseSlot = -1) : slots(pauses), refuseAfterSlot(refuseSlot)
    {}

    ~JobPauseGate()
    {
        for (size_t i = 0; i < slots.size(); ++i)
            release(i);
    }

    void install(kernel_model::Model &m, std::atomic<size_t> *makes = nullptr, bool logWithdraw = false)
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        if (makes) {
            m.promiseCalled = [&m, makes] {
                if (m.promiseCalls.back().op == TegraGM20BPromiseMake)
                    makes->fetch_add(1, std::memory_order_release);
            };
        } else if (logWithdraw) {
            m.promiseCalled = [&m] {
                const auto &call = m.promiseCalls.back();
                if (call.op == TegraGM20BPromiseWithdraw) {
                    fprintf(stderr, "promise_withdraw:%u\n", call.promise);
                    fflush(stderr);
                }
            };
        }
        m.jobAdded = [this, &m] {
            const auto &j = m.jobs.back();
            __atomic_store_n(&m.fence(j.channel - 1).completed, j.seqno, __ATOMIC_RELEASE);
            const size_t idx = count.fetch_add(1, std::memory_order_acq_rel);
            if (idx < slots.size()) {
                dispatch_semaphore_signal(slots[idx].entered);
                dispatch_semaphore_wait(slots[idx].release, DISPATCH_TIME_FOREVER);
                if (int(idx) == refuseAfterSlot)
                    m.refuse = 1;
            }
        };
    }

    bool waitEntered(size_t idx, int seconds = 10)
    {
        return waitSem(slots[idx].entered, seconds);
    }

    void release(size_t idx)
    {
        if (!slots[idx].released) {
            slots[idx].released = true;
            dispatch_semaphore_signal(slots[idx].release);
        }
    }
};

bool waitScheduledWithin(id<MTLCommandBuffer> cb, std::chrono::milliseconds timeout, std::thread &waiter)
{
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> waited = done->get_future();
    waiter = std::thread([cb, done] {
        [cb waitUntilScheduled];
        done->set_value();
    });
    return waited.wait_for(timeout) == std::future_status::ready;
}

// The kernel refuses the job of a command buffer that draws into an IOSurface and presents it three ways: none of the
// presents is made, and with no promise to withdraw the surface's write itself is, naming its import. The next command
// buffer presents once, with the jobs of one that presents nothing and no further call of method 34.
void refusedCommandBufferPresentsNothing()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;
    kernel_model::Model &m = kernel_model::model;
    CountingDrawable *refused = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    presentAllThree(cb, refused, 0, 0);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        m.refuse = 1;
    }
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
    EXPECT_EQ(refused.presents, 0);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), 1u);
        EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseWithdraw));
        ASSERT_EQ(m.promiseCalls[0].handles.size(), 1u);
        EXPECT_EQ(m.imports.count(m.promiseCalls[0].handles[0]), 1u) << "the surface's import";
    }
    jobsOfDrawn(env.queue, env.frame, env.o.state, nil);  // what the refusal left to write is written first
    const size_t plain = jobsOfDrawn(env.queue, env.frame, env.o.state, nil);
    CountingDrawable *shown = [CountingDrawable new];
    EXPECT_EQ(jobsOfDrawn(env.queue, env.frame, env.o.state, shown), plain);
    EXPECT_EQ(shown.presents, 1);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_EQ(m.promiseCalls.size(), 1u);
    }
}

// Held on a shared event nothing signalled, a command buffer promises the IOSurface it writes and arms its bound;
// signalled, its job is refused: the promise is withdrawn, not given back as if its write had come, and its drawable is
// not presented
void heldCommandBufferWithdrawsItsPromise()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;
    id<MTLSharedEvent> event = [env.o.device newSharedEvent];
    ASSERT_TRUE(event != nil);
    kernel_model::Model &m = kernel_model::model;
    CountingDrawable *drawable = [CountingDrawable new];
    dispatch_semaphore_t made = dispatch_semaphore_create(0);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        m.promiseCalled = [made, &m] {
            if (m.promiseCalls.back().op == TegraGM20BPromiseMake)
                dispatch_semaphore_signal(made);
        };
    }
    const kernel_model::HooksCleared cleared;
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    [cb encodeWaitForEvent:event value:1];
    drawInto(cb, env.frame, env.o.state);
    [cb presentDrawable:drawable];
    [cb commit];
    ASSERT_TRUE(waitSem(made)) << "held: its write is promised";
    uint32_t promiseOp = 0;
    uint32_t promise = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_FALSE(m.promiseCalls.empty());
        promiseOp = m.promiseCalls[0].op;
        promise = m.promiseCalls[0].promise;
        m.refuse = 1;
    }
    ASSERT_EQ(promiseOp, uint32_t(TegraGM20BPromiseMake));
    event.signaledValue = 1;
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
    EXPECT_EQ(drawable.presents, 0);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), 3u);
        EXPECT_EQ(m.promiseCalls[1].op, uint32_t(TegraGM20BPromiseArm)) << "its bound handed to the kernel";
        EXPECT_EQ(m.promiseCalls[2].op, uint32_t(TegraGM20BPromiseWithdraw));
        EXPECT_EQ(m.promiseCalls[2].promise, promise);
        EXPECT_TRUE(m.promiseCalls[2].handles.empty());
    }
}

// A command buffer that failed as it was recorded, committed behind one whose job the kernel is still taking: its
// waitUntilScheduled returns only once its write is withdrawn, so a present its caller then makes of the surface is
// refused rather than showing the frame before. Both are recorded before the submit worker is stopped inside the
// model's SubmitJob, as recording may call the model.
void failedWaitReturnsOnceItsWriteIsWithdrawn()
{
    PresentEnv env;
    env.init(false, true);
    if (!env.ok)
        return;
    id<MTLCommandBuffer> failed = [env.queue commandBuffer];
    encodeFailingPass(failed, env.frame, env.o.state);
    id<MTLCommandBuffer> ahead = [env.queue commandBuffer];
    drawInto(ahead, env.scratch, env.o.state);
    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(1);
    gate.install(m);
    [ahead commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [failed commit];
    std::promise<size_t> seen;
    std::future<size_t> returned = seen.get_future();
    std::thread waiter([&seen, &m, failed] {
        [failed waitUntilScheduled];
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        seen.set_value(m.promiseCalls.size());
    });
    EXPECT_NE(returned.wait_for(std::chrono::milliseconds(200)), std::future_status::ready)
        << "returned while the worker had not reached it";
    gate.release(0);
    EXPECT_EQ(returned.get(), 1u);
    waiter.join();
    [failed waitUntilCompleted];
    [ahead waitUntilCompleted];
    EXPECT_EQ(failed.status, MTLCommandBufferStatusError);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), 1u);
        EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseWithdraw));
        EXPECT_EQ(m.promiseCalls[0].handles.size(), 1u);
    }
}

// A presenting command buffer that fails as it is recorded (a pass with no visibility buffer, which Metal's validation
// stops), committed: `drawable` is never presented
id<MTLCommandBuffer> commitFailedFrame(const Opened &o, CountingDrawable *drawable)
{
    id<MTLCommandQueue> queue = [o.device newCommandQueue];
    id<MTLTexture> frame = surfaceTarget(o.device);
    if (!frame) {
        ADD_FAILURE() << "no IOSurface render target";
        return nil;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    encodeFailingPass(cb, frame, o.state);
    [cb presentDrawable:drawable];
    [cb commit];
    return cb;
}

// The render server's failed frame ends the process, the cause in its reason; the stand-in exits 70 with it. The end
// comes before the command buffer completes (TegraGM20BMetalFinish.mm: withholdPresents, then the status).
void renderServerFailedFrameEndsTheProcess()
{
    const Opened o = openPacked(true);
    ASSERT_TRUE(o.device != nil && o.state != nil) << o.why;
    id<MTLCommandBuffer> cb = commitFailedFrame(o, [CountingDrawable new]);
    ASSERT_TRUE(cb != nil);
    [cb waitUntilCompleted];
    ADD_FAILURE() << "the render server's failed frame completed and did not end the process";
}

// Any other process's failed frame presents nothing and carries Metal's error; the process goes on
void clientFailedFrameCarriesMetalsError()
{
    const Opened o = openPacked();
    ASSERT_TRUE(o.device != nil && o.state != nil) << o.why;
    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = commitFailedFrame(o, drawable);
    ASSERT_TRUE(cb != nil);
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
    EXPECT_EQ(drawable.presents, 0);
}

void nonRenderServerDefersAllThreePresentsUntilCompletion()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    const kernel_model::HooksCleared cleared;
    gate.install(m);

    OrderLog order;
    OrderLog *orderPtr = &order;
    RecordingDrawable *drawable = [RecordingDrawable new];
    [drawable setOnPresent:[orderPtr](const RecordedPresent &ev) {
        orderPtr->add("present:" + std::to_string(int(ev.kind)));
    }];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    presentAllThree(cb, drawable, 123.5, 0.032);
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        orderPtr->add("completed");
    }];
    [cb commit];
    [cb waitUntilScheduled];
    ASSERT_TRUE(gate.waitKernelWait()) << "presenting non-compositor range must be observed and wait on fence";
    EXPECT_EQ(drawable.presents, 0) << "non-RenderServer presented before GPU fence retired";

    gate.completeAll(m);
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);

    std::vector<RecordedPresent> events;
    expectThreeRecordedPresents(drawable, 123.5, 0.032, &events);
    for (const RecordedPresent &ev : events) {
        EXPECT_NE(ev.threadName, "com.brunostjohn.switch.gm20b.completion");
        EXPECT_NE(ev.threadName, "com.brunostjohn.switch.gm20b.submit");
    }
    EXPECT_EQ(order.snapshot(), (std::vector<std::string>{"present:0", "present:1", "present:2", "completed"}));
}

void deferredPresentsKeepStrictQueueFifoOrder()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    OrderLog order;
    OrderLog *orderPtr = &order;
    dispatch_semaphore_t inHandler1 = dispatch_semaphore_create(0);
    dispatch_semaphore_t releaseHandler1 = dispatch_semaphore_create(0);
    RecordingDrawable *d1 = [RecordingDrawable new];
    RecordingDrawable *d2 = [RecordingDrawable new];
    [d1 setOnPresent:[orderPtr](const RecordedPresent &) {
        orderPtr->add("present1");
    }];
    [d2 setOnPresent:[orderPtr](const RecordedPresent &) {
        orderPtr->add("present2");
    }];

    id<MTLCommandBuffer> cb1 = [env.queue commandBuffer];
    drawInto(cb1, env.frame, env.o.state);
    [cb1 presentDrawable:d1];
    [cb1 addCompletedHandler:^(id<MTLCommandBuffer>) {
        orderPtr->add("completed1");
        dispatch_semaphore_signal(inHandler1);
        dispatch_semaphore_wait(releaseHandler1, DISPATCH_TIME_FOREVER);
    }];

    id<MTLCommandBuffer> cb2 = [env.queue commandBuffer];
    drawInto(cb2, env.frame, env.o.state);
    [cb2 presentDrawable:d2];
    [cb2 addCompletedHandler:^(id<MTLCommandBuffer>) {
        orderPtr->add("completed2");
    }];

    [cb1 commit];
    [cb2 commit];
    ASSERT_TRUE(waitSem(inHandler1));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (cb2.status != MTLCommandBufferStatusCompleted && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    ASSERT_EQ(cb2.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(d1.presents, 1);
    EXPECT_EQ(d2.presents, 0) << "frame 2 presented ahead of frame 1 on the same queue";

    dispatch_semaphore_signal(releaseHandler1);
    [cb1 waitUntilCompleted];
    [cb2 waitUntilCompleted];
    EXPECT_EQ(order.snapshot(), (std::vector<std::string>{"present1", "completed1", "present2", "completed2"}));
}

void postSubmitGpuFaultWithholdsDeferredPresents()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    const kernel_model::HooksCleared cleared;
    gate.install(m);

    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    presentAllThree(cb, drawable, 10.0, 0.016);
    [cb commit];
    [cb waitUntilScheduled];
    EXPECT_EQ(drawable.presents, 0);

    ASSERT_TRUE(gate.fault(m, 1));
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
    EXPECT_EQ(cb.error.code, MTLCommandBufferErrorPageFault);
    EXPECT_EQ(drawable.presents, 0) << "faulted command buffer must not present";
}

void renderServerKeepsScheduledTimePresent()
{
    PresentEnv env;
    env.init(true);
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    const kernel_model::HooksCleared cleared;
    gate.install(m);

    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    [cb presentDrawable:drawable];
    [cb commit];
    [cb waitUntilScheduled];
    EXPECT_EQ(drawable.presents, 1) << "RenderServer must present at scheduled time while fence is in flight";

    gate.completeAll(m);
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(drawable.presents, 1);
}

void postCommitPresentBeforeAndAfterCompletionAndDroppedUncommitted()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    __weak CountingDrawable *weakDropped = nil;
    @autoreleasepool {
        CountingDrawable *dropped = [CountingDrawable new];
        weakDropped = dropped;
        id<MTLCommandBuffer> uncommitted = [env.queue commandBuffer];
        [uncommitted presentDrawable:dropped];
    }
    EXPECT_EQ(weakDropped, nil) << "uncommitted command buffer leaked its deferred drawable";

    RecordingDrawable *emptyDrawable = [RecordingDrawable new];
    id<MTLCommandBuffer> emptyCb = [env.queue commandBuffer];
    [emptyCb presentDrawable:emptyDrawable];
    [emptyCb commit];
    [emptyCb waitUntilCompleted];
    EXPECT_EQ(emptyCb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(emptyDrawable.presents, 1);

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    dispatch_semaphore_t firstInSubmit = dispatch_semaphore_create(0);
    dispatch_semaphore_t releaseFirstSubmit = dispatch_semaphore_create(0);
    dispatch_semaphore_t thirdInSubmit = dispatch_semaphore_create(0);
    dispatch_semaphore_t releaseThirdSubmit = dispatch_semaphore_create(0);
    const kernel_model::HooksCleared cleared;

    struct Unblock {
        FenceGate &gate;
        kernel_model::Model &m;
        dispatch_semaphore_t first, third;
        bool active = true;

        ~Unblock()
        {
            if (!active)
                return;
            dispatch_semaphore_signal(first);
            dispatch_semaphore_signal(third);
            gate.completeAll(m);
        }
    };

    Unblock unblock{gate, m, releaseFirstSubmit, releaseThirdSubmit};
    std::atomic<size_t> afterCount{0};
    gate.install(m, [&](size_t count) {
        if (count == 1) {
            const auto &j = m.jobs.back();
            __atomic_store_n(&m.fence(j.channel - 1).completed, j.seqno, __ATOMIC_RELEASE);
        }
    });
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        m.afterSubmitJob = [&afterCount, firstInSubmit, releaseFirstSubmit, thirdInSubmit, releaseThirdSubmit] {
            const size_t n = afterCount.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n == 1) {
                dispatch_semaphore_signal(firstInSubmit);
                dispatch_semaphore_wait(releaseFirstSubmit, DISPATCH_TIME_FOREVER);
            } else if (n == 3) {
                dispatch_semaphore_signal(thirdInSubmit);
                dispatch_semaphore_wait(releaseThirdSubmit, DISPATCH_TIME_FOREVER);
            }
        };
    }

    id<MTLCommandBuffer> cb0 = [env.queue commandBuffer];
    drawInto(cb0, env.frame, env.o.state);
    id<MTLCommandBuffer> cb1 = [env.queue commandBuffer];
    drawInto(cb1, env.frame, env.o.state);
    id<MTLCommandBuffer> cb2 = [env.queue commandBuffer];
    drawInto(cb2, env.frame, env.o.state);
    [cb0 commit];
    ASSERT_TRUE(waitSem(firstInSubmit));
    [cb1 commit];
    [cb2 commit];
    dispatch_semaphore_signal(releaseFirstSubmit);
    ASSERT_TRUE(waitSem(thirdInSubmit));
    [cb1 waitUntilScheduled];
    EXPECT_FALSE(gate.isWaiting()) << "quiet range must not wake completionLoop before presentDrawable";

    RecordingDrawable *before = [RecordingDrawable new];
    [cb1 presentDrawable:before];
    EXPECT_EQ(before.presents, 0);
    ASSERT_TRUE(gate.waitKernelWait(2)) << "post-commit presentDrawable must wake completionLoop on a quiet range";

    unblock.active = false;
    dispatch_semaphore_signal(releaseThirdSubmit);
    gate.completeAll(m);
    [cb0 waitUntilCompleted];
    [cb1 waitUntilCompleted];
    [cb2 waitUntilCompleted];
    ASSERT_EQ(cb1.status, MTLCommandBufferStatusCompleted);
    const std::vector<RecordedPresent> beforeEvents = [before recorded];
    ASSERT_EQ(beforeEvents.size(), 1u);
    EXPECT_EQ(beforeEvents[0].kind, RecordedPresent::Kind::Immediate);
    EXPECT_NE(beforeEvents[0].threadName, "com.brunostjohn.switch.gm20b.completion");

    dispatch_semaphore_t afterDone = dispatch_semaphore_create(0);
    RecordingDrawable *after = [RecordingDrawable new];
    [after setOnPresent:[afterDone](const RecordedPresent &) {
        dispatch_semaphore_signal(afterDone);
    }];
    [cb1 presentDrawable:after atTime:42.25];
    ASSERT_TRUE(waitSem(afterDone));
    const std::vector<RecordedPresent> afterEvents = [after recorded];
    ASSERT_EQ(afterEvents.size(), 1u);
    EXPECT_EQ(afterEvents[0].kind, RecordedPresent::Kind::AtTime);
    EXPECT_DOUBLE_EQ(afterEvents[0].value, 42.25);
    EXPECT_NE(afterEvents[0].threadName, "com.brunostjohn.switch.gm20b.completion");

    kernel_model::clearHooks();
    id<MTLCommandQueue> failQueue = [env.o.device newCommandQueue];
    dispatch_queue_t serial = dispatch_queue_create("com.brunostjohn.switch.test.present.fail", DISPATCH_QUEUE_SERIAL);
    ((SwitchMetalQueue *)failQueue)->_completionQueue = serial;
    id<MTLCommandBuffer> cbFail = [failQueue commandBuffer];
    drawInto(cbFail, env.frame, env.o.state);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        m.refuse = 1;
    }
    [cbFail commit];
    [cbFail waitUntilCompleted];
    ASSERT_EQ(cbFail.status, MTLCommandBufferStatusError);
    CountingDrawable *afterFail = [CountingDrawable new];
    [cbFail presentDrawable:afterFail];
    dispatch_sync(serial, ^{
                  });
    EXPECT_EQ(afterFail.presents, 0);
}

void compositorEarlyScheduledPresentsOnPromiseBeforeLastRangeSubmits()
{
    PresentEnv env;
    env.init(true, true);
    if (!env.ok)
        return;

    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawManyInto(cb, env.frame, env.o.state, 15);
    [cb presentDrawable:drawable];
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    kernel_model::Model &m = kernel_model::model;
    size_t jobsBefore = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        jobsBefore = m.jobs.size();
    }
    const kernel_model::HooksCleared cleared;
    std::atomic<size_t> makes{0};
    JobPauseGate gate(2);
    gate.install(m, &makes);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1)) << "first range never entered SubmitJob";
    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::seconds(2), waiter);
    EXPECT_TRUE(early) << "RenderServer waitUntilScheduled blocked on the submit worker";
    EXPECT_EQ(makes.load(std::memory_order_acquire), 1u);
    if (early) {
        EXPECT_EQ(drawable.presents, 1);
        EXPECT_EQ(cb.status, MTLCommandBufferStatusScheduled);
    }

    gate.release(1);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(drawable.presents, 1);

    std::lock_guard<std::mutex> l(kernel_model::callLock);
    ASSERT_GT(m.jobs.size(), jobsBefore + 2);
    EXPECT_EQ(m.jobs[jobsBefore + 1].flags & TegraGM20BJobFulfills, 0u);
    EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
    ASSERT_EQ(m.promiseCalls.size(), 1u);
    EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseMake));
    ASSERT_EQ(m.promiseCalls[0].handles.size(), 1u);
    EXPECT_EQ(m.imports.count(m.promiseCalls[0].handles[0]), 1u);
}

void compositorEarlyScheduledRefusedFrameWithdrawsPromiseAndEndsProcess()
{
    PresentEnv env;
    env.init(true, true);
    if (!env.ok)
        return;

    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawManyInto(cb, env.frame, env.o.state, 15);
    [cb presentDrawable:drawable];
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(2, 1);
    gate.install(m, nullptr, true);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1));
    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::seconds(2), waiter);
    if (!early) {
        gate.release(1);
        waiter.join();
        ADD_FAILURE() << "RenderServer waitUntilScheduled blocked before refusal";
        return;
    }
    waiter.join();
    ASSERT_EQ(drawable.presents, 1);
    gate.release(1);
    [cb waitUntilCompleted];
    ADD_FAILURE() << "refused early-scheduled RenderServer frame did not end the process";
}

void compositorEarlyScheduledRefusedNonPresentingFrameWithdrawsPromise()
{
    PresentEnv env;
    env.init(true, true);
    if (!env.ok)
        return;

    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawManyInto(cb, env.frame, env.o.state, 15);
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(2, 1);
    gate.install(m);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1));
    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::seconds(2), waiter);
    EXPECT_TRUE(early);
    gate.release(1);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusError);

    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), 2u);
        EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseMake));
        EXPECT_EQ(m.promiseCalls[1].op, uint32_t(TegraGM20BPromiseWithdraw));
        EXPECT_EQ(m.promiseCalls[1].promise, m.promiseCalls[0].promise);
        EXPECT_TRUE(m.promiseCalls[1].handles.empty());
        m.jobAdded = nullptr;
    }

    id<MTLCommandBuffer> next = [env.queue commandBuffer];
    drawInto(next, env.frame, env.o.state);
    [next commit];
    [next waitUntilCompleted];
    EXPECT_EQ(next.status, MTLCommandBufferStatusCompleted);
}

void nonCompositorClientSchedulesWithoutPromisesAndDefersPresent()
{
    PresentEnv env;
    env.init(false, true);
    if (!env.ok)
        return;

    CountingDrawable *drawable = [CountingDrawable new];
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawManyInto(cb, env.frame, env.o.state, 15);
    [cb presentDrawable:drawable];
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    kernel_model::Model &m = kernel_model::model;
    std::atomic<size_t> makes{0};
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(2);
    gate.install(m, &makes);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1));
    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::milliseconds(200), waiter);
    EXPECT_TRUE(early) << "an app's waitUntilScheduled waited for its job's submission";
    EXPECT_EQ(drawable.presents, 0) << "an app's drawable was presented before its command buffer completed";
    EXPECT_EQ(makes.load(std::memory_order_acquire), 0u) << "an app made a writer promise";

    gate.release(1);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(drawable.presents, 1);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_TRUE(m.promiseCalls.empty());
    }
}

void nonCompositorSurfaceWriterWaitsForSubmissionBeforeScheduled()
{
    PresentEnv env;
    env.init(false, true);
    if (!env.ok)
        return;

    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    const kernel_model::HooksCleared cleared;
    SubmitPauseGate gate(1);
    autoCompleteJobs(kernel_model::model);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];

    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::milliseconds(150), waiter);
    EXPECT_FALSE(early) << "non-presenting IOSurface writer scheduled before kernel submission";

    gate.release(0);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
}

void compositorSerializesEarlyPromisesOnSameSurface()
{
    PresentEnv env;
    env.init(true, true);
    if (!env.ok)
        return;

    id<MTLCommandBuffer> cb1 = [env.queue commandBuffer];
    drawManyInto(cb1, env.frame, env.o.state, 15);
    id<MTLCommandBuffer> cb2 = [env.queue commandBuffer];
    drawManyInto(cb2, env.frame, env.o.state, 15);
    id<MTLCommandBuffer> cb3 = [env.queue commandBuffer];
    drawManyInto(cb3, env.frame, env.o.state, 15);
    id<MTLCommandBuffer> cb4 = [env.queue commandBuffer];
    drawManyInto(cb4, env.frame, env.o.state, 15);
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    std::atomic<size_t> makes{0};
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(3);
    gate.install(kernel_model::model, &makes);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb1 commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1));
    std::thread waiter1;
    const bool early1 = waitScheduledWithin(cb1, std::chrono::seconds(2), waiter1);
    EXPECT_TRUE(early1) << "first compositor CB must early-schedule";
    EXPECT_EQ(makes.load(std::memory_order_acquire), 1u);
    waiter1.join();

    // Pipelined double/triple-buffered compositor frames chain early promises on the same surface without Busy stalls.
    [cb2 commit];
    [cb3 commit];
    [cb4 commit];
    gate.release(1);

    ASSERT_TRUE(gate.waitEntered(2));
    std::thread waiter2, waiter3, waiter4;
    EXPECT_TRUE(waitScheduledWithin(cb2, std::chrono::seconds(2), waiter2))
        << "second compositor CB writing same IOSurface must chain early promise";
    waiter2.join();
    EXPECT_TRUE(waitScheduledWithin(cb3, std::chrono::seconds(2), waiter3))
        << "third compositor CB writing same IOSurface must chain early promise";
    waiter3.join();
    EXPECT_EQ(makes.load(std::memory_order_acquire), 3u);
    EXPECT_FALSE(waitScheduledWithin(cb4, std::chrono::milliseconds(150), waiter4))
        << "fourth concurrent CB writing same IOSurface must respect per-surface cap of 3";

    gate.release(2);
    waiter4.join();
    [blocker waitUntilCompleted];
    for (id<MTLCommandBuffer> cb : {cb1, cb2, cb3, cb4}) {
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    }
    EXPECT_EQ(makes.load(std::memory_order_acquire), 4u);
}

void compositorEarlyPromisesCoverSurfaceBufferAndTextureBufferWrites()
{
    PresentEnv env;
    env.init(true, true);
    if (!env.ok)
        return;

    id<MTLBuffer> surfBuf = makeSurfaceBuffer(env.o.device);
    ASSERT_NE(surfBuf, nil);
    id<MTLBuffer> tbBuf = makeSurfaceBuffer(env.o.device);
    ASSERT_NE(tbBuf, nil);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texBuf = [tbBuf newTextureWithDescriptor:td offset:0 bytesPerRow:256];
    ASSERT_NE(texBuf, nil);

    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawManyInto(cb, env.frame, env.o.state, 10);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:surfBuf range:NSMakeRange(0, 256) value:0x5a];
    [blit endEncoding];
    drawInto(cb, texBuf, env.o.state);
    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);

    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;
    JobPauseGate gate(2);
    gate.install(m);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    [cb commit];
    gate.release(0);

    ASSERT_TRUE(gate.waitEntered(1));
    std::thread waiter;
    const bool early = waitScheduledWithin(cb, std::chrono::seconds(2), waiter);
    EXPECT_TRUE(early) << "compositor CB writing surface buffer and texture-buffer must early-schedule";
    gate.release(1);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);

    std::lock_guard<std::mutex> l(kernel_model::callLock);
    ASSERT_EQ(m.promiseCalls.size(), 1u);
    EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseMake));
    EXPECT_EQ(m.promiseCalls[0].handles.size(), 3u);
    for (uint64_t h : m.promiseCalls[0].handles)
        EXPECT_EQ(m.imports.count(h), 1u);
}

void clientSurfaceDrawablePresentsAtScheduledTimeWithWriterPromise()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    const kernel_model::HooksCleared cleared;
    gate.install(m);

    SurfaceDrawable *drawable = [SurfaceDrawable new];
    drawable.texture = env.frame;
    id<MTLCommandBuffer> cb = makeNonDirect(env.queue, env.frame, env.o.state);
    presentAllThree(cb, drawable, 123.5, 0.032);
    [cb commit];
    [cb waitUntilScheduled];

    EXPECT_EQ(drawable.presents, 3) << "IOSurface-backed client drawable must present at scheduled time";
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), 1u);
        EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseMake));
        ASSERT_EQ(m.promiseCalls[0].handles.size(), 1u);
        EXPECT_EQ(m.imports.count(m.promiseCalls[0].handles[0]), 1u);
    }

    expectThreeRecordedPresents(drawable, 123.5, 0.032);

    ASSERT_TRUE(gate.waitKernelWait()) << "scheduled client frame must still submit and wait on GPU fence";
    gate.completeAll(m);
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(drawable.presents, 3);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
    }
}

void clientSurfaceDrawableDirectCommitSubmitsBeforePresentingWithNoPromise()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    FenceGate gate;
    const kernel_model::HooksCleared cleared;
    gate.install(m);

    size_t jobsBefore = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        jobsBefore = m.jobs.size();
    }

    SurfaceDrawable *drawable = [SurfaceDrawable new];
    drawable.texture = env.frame;
    id<MTLCommandBuffer> cb = [env.queue commandBuffer];
    drawInto(cb, env.frame, env.o.state);
    presentAllThree(cb, drawable, 123.5, 0.032);
    [cb commit];

    EXPECT_EQ(cb.status, MTLCommandBufferStatusScheduled);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_EQ(m.jobs.size(), jobsBefore + 1u) << "direct commit must submit GPU job before presenting";
        EXPECT_TRUE(m.promiseCalls.empty()) << "direct commit already submitted so it must not create writer promises";
    }
    [cb waitUntilScheduled];

    EXPECT_EQ(drawable.presents, 3) << "direct-committed client frame must present on handler queue before scheduled";
    std::vector<RecordedPresent> events;
    expectThreeRecordedPresents(drawable, 123.5, 0.032, &events);
    for (const RecordedPresent &e : events)
        EXPECT_EQ(e.threadName, "com.brunostjohn.switch.gm20b.handlers")
            << "direct commit must not invoke presentDrawable synchronously on the committing thread";

    ASSERT_TRUE(gate.waitKernelWait());
    gate.completeAll(m);
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(drawable.presents, 3);
}

void clientSurfaceDrawableAtCommitEarlySchedulesUnbackedAndDefersWhenBackedUp()
{
    PresentEnv env;
    env.init(false, true);
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;

    // Unbacked queue on a non-main thread: scheduleAppEarly creates the writer promise and presents inline at commit.
    {
        for (int i = 0; i < 200 && gRM->waitingCommitted.load(std::memory_order_acquire) != 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_EQ(gRM->waitingCommitted.load(std::memory_order_acquire), 0u);
        const kernel_model::HooksCleared cleared;
        SubmitPauseGate gate(1);
        autoCompleteJobs(m);

        SurfaceDrawable *drawable = [SurfaceDrawable new];
        drawable.texture = env.frame;
        id<MTLCommandBuffer> cb = nil;
        std::thread([&] {
            pthread_setname_np("test.bg.commit");
            cb = makeNonDirect(env.queue, env.frame, env.o.state, drawable);
            [cb commit];
            EXPECT_EQ(cb.status, MTLCommandBufferStatusScheduled);
            EXPECT_EQ(drawable.presents, 1) << "unbacked background immediate present must complete inline at commit";
            [cb waitUntilScheduled];
        }).join();

        const std::vector<RecordedPresent> events = [drawable recorded];
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].kind, RecordedPresent::Kind::Immediate);
        EXPECT_EQ(events[0].threadName, "test.bg.commit");

        ASSERT_TRUE(gate.waitEntered(0));
        gate.release(0);
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            ASSERT_EQ(m.promiseCalls.size(), 1u);
            EXPECT_EQ(m.promiseCalls[0].op, uint32_t(TegraGM20BPromiseMake));
            EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
        }
    }

    // Backed-up submit worker: commit defers promise creation and present until gm20b.submit reaches queueHead.
    {
        const kernel_model::HooksCleared cleared;
        SubmitPauseGate gate(2);
        size_t promisesBefore = 0;
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            promisesBefore = m.promiseCalls.size();
        }
        autoCompleteJobs(m);

        id<MTLCommandBuffer> blocker = makeNonDirect(env.blockQueue, env.scratch, env.o.state);
        [blocker commit];
        ASSERT_TRUE(gate.waitEntered(0));

        SurfaceDrawable *drawable = [SurfaceDrawable new];
        drawable.texture = env.frame;
        id<MTLCommandBuffer> cb = nil;
        std::thread([&] {
            pthread_setname_np("test.bg.backed");
            cb = makeNonDirect(env.queue, env.frame, env.o.state, drawable);
            [cb commit];
        }).join();

        EXPECT_EQ(cb.status, MTLCommandBufferStatusCommitted)
            << "backed-up submit worker must not early-schedule at commit";
        EXPECT_EQ(drawable.presents, 0) << "backed-up submit worker must defer present until queueHead";

        gate.release(0);
        ASSERT_TRUE(gate.waitEntered(1));
        [cb waitUntilScheduled];
        EXPECT_EQ(drawable.presents, 1);
        const std::vector<RecordedPresent> events = [drawable recorded];
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].threadName, "com.brunostjohn.switch.gm20b.handlers");

        gate.release(1);
        [blocker waitUntilCompleted];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            ASSERT_EQ(m.promiseCalls.size(), promisesBefore + 1u);
            EXPECT_EQ(m.promiseCalls.back().op, uint32_t(TegraGM20BPromiseMake));
        }
    }

    // Main thread immediate present never runs inline inside commit (dispatches through _handlerExec).
    {
        SurfaceDrawable *drawable = [SurfaceDrawable new];
        drawable.texture = env.frame;
        id<MTLCommandBuffer> cb = makeNonDirect(env.queue, env.frame, env.o.state, drawable);
        [cb commit];
        [cb waitUntilScheduled];
        [cb waitUntilCompleted];
        const std::vector<RecordedPresent> events = [drawable recorded];
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].threadName, "com.brunostjohn.switch.gm20b.handlers");
    }
}

void nonCompositorDeferredSurfaceWriterPromisesAtCommitBeforeWorkerRuns()
{
    PresentEnv env;
    env.init(false, true);
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;

    {
        size_t jobsBefore = 0, promisesBefore = 0;
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            jobsBefore = m.jobs.size();
            promisesBefore = m.promiseCalls.size();
        }
        id<MTLCommandBuffer> direct = [env.queue commandBuffer];
        drawInto(direct, env.frame, env.o.state);
        [direct commit];
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            EXPECT_EQ(m.jobs.size(), jobsBefore + 1u);
            EXPECT_EQ(m.promiseCalls.size(), promisesBefore);
        }
        [direct waitUntilCompleted];
        ASSERT_EQ(direct.status, MTLCommandBufferStatusCompleted);
    }

    SubmitPauseGate gate(1);
    size_t promisesBefore = 0, jobsAtBlocker = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        promisesBefore = m.promiseCalls.size();
    }
    autoCompleteJobs(m);

    id<MTLCommandBuffer> blocker = [env.blockQueue commandBuffer];
    drawInto(blocker, env.scratch, env.o.state);
    id<MTLCommandBuffer> cb = makeNonDirect(env.queue, env.frame, env.o.state);

    [blocker commit];
    ASSERT_TRUE(gate.waitEntered(0));
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        jobsAtBlocker = m.jobs.size();
    }

    [cb commit];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCommitted);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_EQ(m.jobs.size(), jobsAtBlocker) << "worker is paused so cb's job has not submitted yet";
        ASSERT_EQ(m.promiseCalls.size(), promisesBefore + 1u)
            << "deferred non-presenting IOSurface writer must make a kernel writer promise before commit returns";
        EXPECT_EQ(m.promiseCalls.back().op, uint32_t(TegraGM20BPromiseMake));
        ASSERT_EQ(m.promiseCalls.back().handles.size(), 1u);
        EXPECT_EQ(m.imports.count(m.promiseCalls.back().handles[0]), 1u);
    }

    std::thread waiter;
    EXPECT_FALSE(waitScheduledWithin(cb, std::chrono::milliseconds(150), waiter))
        << "commit-time promise must not early-schedule waitUntilScheduled for a non-presenting IOSurface writer";

    gate.release(0);
    waiter.join();
    [blocker waitUntilCompleted];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_GT(m.jobs.size(), jobsAtBlocker);
        EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
    }
}

void nonCompositorDeferredSurfaceWriterRefusalWithdrawsPromiseAndFreesCap()
{
    PresentEnv env;
    env.init();
    if (!env.ok)
        return;

    kernel_model::Model &m = kernel_model::model;
    const kernel_model::HooksCleared cleared;

    // Exceed kMaxEarlyPromisesPerSurface (3) across sequential refused deferred writers on the same IOSurface so any
    // leaked early-promised reservation causes the 4th writer to stop promising.
    for (int round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        size_t promisesBefore = 0;
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            promisesBefore = m.promiseCalls.size();
            m.refuse = 1;
        }
        id<MTLCommandBuffer> cb = makeNonDirect(env.queue, env.frame, env.o.state);
        [cb commit];
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusError);
        {
            std::lock_guard<std::mutex> l(kernel_model::callLock);
            ASSERT_EQ(m.promiseCalls.size(), promisesBefore + 2u);
            EXPECT_EQ(m.promiseCalls[promisesBefore].op, uint32_t(TegraGM20BPromiseMake));
            EXPECT_EQ(m.promiseCalls[promisesBefore + 1].op, uint32_t(TegraGM20BPromiseWithdraw));
            EXPECT_EQ(m.promiseCalls[promisesBefore + 1].promise, m.promiseCalls[promisesBefore].promise);
            EXPECT_TRUE(m.promiseCalls[promisesBefore + 1].handles.empty());
        }
    }

    size_t promisesBefore = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        promisesBefore = m.promiseCalls.size();
    }
    id<MTLCommandBuffer> ok = makeNonDirect(env.queue, env.frame, env.o.state);
    [ok commit];
    [ok waitUntilCompleted];
    EXPECT_EQ(ok.status, MTLCommandBufferStatusCompleted);
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_EQ(m.promiseCalls.size(), promisesBefore + 1u);
        EXPECT_EQ(m.promiseCalls.back().op, uint32_t(TegraGM20BPromiseMake));
        EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
    }
}

}  // namespace

TEST(GM20BFacadePresent, TheRenderServersFailedFrameEndsItsProcessWithTheCause)
{
    switch_ios::test::ExpectExitInFreshProcess(
        renderServerFailedFrameEndsTheProcess, 70,
        "abort_with_reason: SwitchMetal: the compositor's frame failed in the driver: .+");
}

TEST(GM20BFacadePresent, AnotherProcesssFailedFrameEndsNoProcess)
{
    switch_ios::test::ExpectPassesInFreshProcess(clientFailedFrameCarriesMetalsError);
}

TEST(GM20BFacadePresent, ACommandBufferTheKernelRefusedPresentsNothingAndWithdrawsItsWrite)
{
    switch_ios::test::ExpectPassesInFreshProcess(refusedCommandBufferPresentsNothing);
}

TEST(GM20BFacadePresent, AHeldCommandBufferTheKernelRefusedWithdrawsItsPromise)
{
#if __has_feature(thread_sanitizer)
    // IOSurfaceSharedEvent delivers its Mach notification callback through uninstrumented IOSurface.framework.
    GTEST_SKIP();
#endif
    switch_ios::test::ExpectPassesInFreshProcess(heldCommandBufferWithdrawsItsPromise);
}

TEST(GM20BFacadePresent, AFailedCommandBuffersWaitUntilScheduledReturnsOnceItsWriteIsWithdrawn)
{
    switch_ios::test::ExpectPassesInFreshProcess(failedWaitReturnsOnceItsWriteIsWithdrawn);
}

TEST(GM20BFacadePresent, NonRenderServerDefersAllThreePresentFormsUntilGpuCompletion)
{
    switch_ios::test::ExpectPassesInFreshProcess(nonRenderServerDefersAllThreePresentsUntilCompletion);
}

TEST(GM20BFacadePresent, DeferredPresentsKeepStrictPerQueueFifoOrder)
{
    switch_ios::test::ExpectPassesInFreshProcess(deferredPresentsKeepStrictQueueFifoOrder);
}

TEST(GM20BFacadePresent, PostSubmitGpuFaultWithholdsDeferredPresents)
{
    switch_ios::test::ExpectPassesInFreshProcess(postSubmitGpuFaultWithholdsDeferredPresents);
}

TEST(GM20BFacadePresent, RenderServerKeepsScheduledTimePresent)
{
    switch_ios::test::ExpectPassesInFreshProcess(renderServerKeepsScheduledTimePresent);
}

TEST(GM20BFacadePresent, PostCommitPresentsAndUncommittedDropBehaveCleanly)
{
    switch_ios::test::ExpectPassesInFreshProcess(postCommitPresentBeforeAndAfterCompletionAndDroppedUncommitted);
}

TEST(GM20BFacadePresent, CompositorEarlyScheduledPresentsOnPromiseBeforeLastRangeSubmits)
{
    switch_ios::test::ExpectPassesInFreshProcess(compositorEarlyScheduledPresentsOnPromiseBeforeLastRangeSubmits);
}

TEST(GM20BFacadePresent, CompositorEarlyScheduledRefusedFrameWithdrawsPromiseAndEndsProcess)
{
    switch_ios::test::ExpectExitInFreshProcess(
        compositorEarlyScheduledRefusedFrameWithdrawsPromiseAndEndsProcess, 70,
        "promise_withdraw:[0-9]+\nabort_with_reason: SwitchMetal: the compositor's frame failed in the driver: .+");
}

TEST(GM20BFacadePresent, CompositorEarlyScheduledRefusedNonPresentingFrameWithdrawsPromise)
{
    switch_ios::test::ExpectPassesInFreshProcess(compositorEarlyScheduledRefusedNonPresentingFrameWithdrawsPromise);
}

TEST(GM20BFacadePresent, NonCompositorClientSchedulesWithoutPromisesAndDefersPresent)
{
    switch_ios::test::ExpectPassesInFreshProcess(nonCompositorClientSchedulesWithoutPromisesAndDefersPresent);
}

TEST(GM20BFacadePresent, NonCompositorSurfaceWriterWaitsForSubmissionBeforeScheduled)
{
    switch_ios::test::ExpectPassesInFreshProcess(nonCompositorSurfaceWriterWaitsForSubmissionBeforeScheduled);
}

TEST(GM20BFacadePresent, CompositorSerializesEarlyPromisesOnSameSurface)
{
    switch_ios::test::ExpectPassesInFreshProcess(compositorSerializesEarlyPromisesOnSameSurface);
}

TEST(GM20BFacadePresent, CompositorEarlyPromisesCoverSurfaceBufferAndTextureBufferWrites)
{
    switch_ios::test::ExpectPassesInFreshProcess(compositorEarlyPromisesCoverSurfaceBufferAndTextureBufferWrites);
}

TEST(GM20BFacadePresent, ClientSurfaceDrawablePresentsAtScheduledTimeWithWriterPromise)
{
    switch_ios::test::ExpectPassesInFreshProcess(clientSurfaceDrawablePresentsAtScheduledTimeWithWriterPromise);
}

TEST(GM20BFacadePresent, ClientSurfaceDrawableDirectCommitSubmitsBeforePresentingWithNoPromise)
{
    switch_ios::test::ExpectPassesInFreshProcess(clientSurfaceDrawableDirectCommitSubmitsBeforePresentingWithNoPromise);
}

TEST(GM20BFacadePresent, ClientSurfaceDrawableAtCommitEarlySchedulesUnbackedAndDefersWhenBackedUp)
{
    switch_ios::test::ExpectPassesInFreshProcess(
        clientSurfaceDrawableAtCommitEarlySchedulesUnbackedAndDefersWhenBackedUp);
}

TEST(GM20BFacadePresent, NonCompositorDeferredSurfaceWriterPromisesAtCommitBeforeWorkerRuns)
{
    switch_ios::test::ExpectPassesInFreshProcess(nonCompositorDeferredSurfaceWriterPromisesAtCommitBeforeWorkerRuns);
}

TEST(GM20BFacadePresent, NonCompositorDeferredSurfaceWriterRefusalWithdrawsPromiseAndFreesCap)
{
    switch_ios::test::ExpectPassesInFreshProcess(nonCompositorDeferredSurfaceWriterRefusalWithdrawsPromiseAndFreesCap);
}
