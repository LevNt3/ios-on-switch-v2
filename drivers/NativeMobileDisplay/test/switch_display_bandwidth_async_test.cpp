// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <mutex>
#include <string>
#include <vector>
#include "../../SwitchPower/SwitchDisplayBandwidth.h"
#include "display_overlay_test_base.h"

namespace {

using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;

struct OSObject {};

struct IOSimpleLock {
    std::mutex mutex;
};

IOSimpleLock *IOSimpleLockAlloc()
{
    return new IOSimpleLock;
}

void IOSimpleLockFree(IOSimpleLock *lock)
{
    delete lock;
}

__attribute__((no_thread_safety_analysis)) void IOSimpleLockLock(IOSimpleLock *lock)
{
    lock->mutex.lock();
}

__attribute__((no_thread_safety_analysis)) void IOSimpleLockUnlock(IOSimpleLock *lock)
{
    lock->mutex.unlock();
}

using thread_call_param_t = void *;
using thread_call_func_t = display_test::ThreadCallStub::Func;
using thread_call = display_test::ThreadCallStub;
using thread_call_t = thread_call *;
constexpr int THREAD_CALL_PRIORITY_KERNEL = 2, THREAD_CALL_OPTIONS_ONCE = 1;

thread_call_t thread_call_allocate_with_options(thread_call_func_t func, thread_call_param_t param, int pri, int opt)
{
    return thread_call::allocate(func, param, pri, opt);
}

bool thread_call_enter(thread_call_t call)
{
    return thread_call::enter(call);
}

bool thread_call_cancel_wait(thread_call_t call)
{
    return thread_call::cancelWait(call);
}

bool thread_call_free(thread_call_t call)
{
    return thread_call::destroy(call);
}

std::vector<switch_display_memory_head> gEmcCalls;
int gEmcError = 0;
unsigned gRetains = 0;

void IOLog(const char *, ...)
{}

int switch_emc_display_memory_ready()
{
    return 1;
}

int switch_emc_display_memory_reserve(const switch_display_memory_head *request)
{
    gEmcCalls.push_back(*request);
    return gEmcError;
}

using Loop = display_test::WorkLoopStub;

struct Display : OSObject, display_test::BandwidthDisplayBase {
    bool kickDeferred = false;
    unsigned kicks = 0;
    Loop loop;

    Display()
    {
        EXPECT_TRUE(displayMemory.configure(display_test::switchPanelMode(), 720, 1280, false));
    }

    ~Display()
    {
        stopDisplayMemoryWorker();
    }

    Loop *getWorkLoop()
    {
        return &loop;
    }

    void retain()
    {
        ++gRetains;
    }

    void release()
    {
        EXPECT_GT(gRetains, 0u);
        --gRetains;
    }

    void kickSwapQueue()
    {
        ++kicks;
    }

    const void *firstUntaken() const
    {
        return nullptr;
    }

#include "../SwitchDisplayBandwidthDisplay.h"
};

Display::PlaneSet overlaySet()
{
    const native_planes::Layer layer = display_test::makeBgraLayer(1440, 2560);
    Display::PlaneSet set = {};
    set.window[0].on = true;
    set.window[0].slot = 1;
    set.window[0].depth = 1;
    EXPECT_TRUE(native_planes::imageOf(layer, 720, 1280, set.window[0].image));
    return set;
}

class AsyncDisplayBandwidth : public testing::Test {
protected:
    void SetUp() override
    {
        gEmcCalls.clear();
        gEmcError = 0;
        gRetains = 0;
    }

    void TearDown() override
    {
        EXPECT_EQ(gRetains, 0u);
    }

    static void runWorker()
    {
        ASSERT_NE(Display::displayMemoryAsync.call, nullptr);
        ASSERT_TRUE(Display::displayMemoryAsync.call->pending);
        auto *call = Display::displayMemoryAsync.call;
        call->pending = false;
        call->func(call->param, nullptr);
    }
};

TEST_F(AsyncDisplayBandwidth, UncoveredRaiseQueuesAsyncAndCoveredRaiseSucceedsImmediately)
{
    Display display;
    const Display::PlaneSet set = overlaySet();

    EXPECT_FALSE(display.planeReserveBandwidth(set));
    EXPECT_TRUE(gEmcCalls.empty()) << "must not call SwitchEMC synchronously under Display gate";
    EXPECT_EQ(gRetains, 1u);

    display.kickDeferred = true;
    runWorker();
    EXPECT_EQ(gEmcCalls.size(), 1u);
    EXPECT_EQ(gEmcCalls[0].bandwidth_envelope, 1u);
    EXPECT_EQ(display.kicks, 1u);
    EXPECT_FALSE(display.kickDeferred);
    EXPECT_EQ(gRetains, 0u);

    EXPECT_TRUE(display.planeReserveBandwidth(set));
    EXPECT_EQ(gEmcCalls.size(), 1u) << "committed reservation covers raise with no EMC call";
}

TEST_F(AsyncDisplayBandwidth, RefusedReservationIsCachedWithoutReschedulingLoop)
{
    Display display;
    const Display::PlaneSet set = overlaySet();
    gEmcError = -12;

    EXPECT_FALSE(display.planeReserveBandwidth(set));
    runWorker();
    EXPECT_EQ(gEmcCalls.size(), 1u);
    EXPECT_EQ(display.kicks, 0u);
    EXPECT_EQ(gRetains, 0u);

    EXPECT_FALSE(display.planeReserveBandwidth(set));
    EXPECT_FALSE(Display::displayMemoryAsync.call->pending);
    EXPECT_EQ(gEmcCalls.size(), 1u);
}

TEST_F(AsyncDisplayBandwidth, UiPlanQueuesAsynchronouslyWithoutBlocking)
{
    Display display;
    display.applyUiMemoryPlan();
    EXPECT_TRUE(display.displayMemory.holding());
    EXPECT_TRUE(gEmcCalls.empty());
    ASSERT_TRUE(Display::displayMemoryAsync.call->pending);

    runWorker();
    ASSERT_EQ(gEmcCalls.size(), 1u);
    EXPECT_EQ(gEmcCalls[0].bandwidth_envelope, 0u);
    EXPECT_EQ(gRetains, 0u);
}

TEST_F(AsyncDisplayBandwidth, RefusedAsyncUiPlanRetriesOnNextApply)
{
    Display display;
    gEmcError = -16;
    display.applyUiMemoryPlan();
    EXPECT_TRUE(display.displayMemory.holding());
    ASSERT_TRUE(Display::displayMemoryAsync.call->pending);

    runWorker();
    ASSERT_EQ(gEmcCalls.size(), 1u);
    EXPECT_EQ(gRetains, 0u);

    gEmcError = 0;
    display.applyUiMemoryPlan();
    ASSERT_TRUE(Display::displayMemoryAsync.call->pending);

    runWorker();
    ASSERT_EQ(gEmcCalls.size(), 2u);
    EXPECT_EQ(gEmcCalls[1].bandwidth_envelope, 0u);
    EXPECT_EQ(gRetains, 0u);

    display.applyUiMemoryPlan();
    EXPECT_FALSE(Display::displayMemoryAsync.call->pending);
}

TEST_F(AsyncDisplayBandwidth, SuspendAndStopCancelPendingWorkerCleanly)
{
    Display display;
    const Display::PlaneSet set = overlaySet();

    EXPECT_FALSE(display.planeReserveBandwidth(set));
    EXPECT_EQ(gRetains, 1u);
    display.quiesceDisplayMemoryWorkerForSuspend();
    EXPECT_EQ(gRetains, 0u);
    EXPECT_FALSE(Display::displayMemoryAsync.call->pending);
    EXPECT_FALSE(display.planeReserveBandwidth(set));
    EXPECT_FALSE(Display::displayMemoryAsync.call->pending);

    display.resumeDisplayMemoryWorkerAfterResume();
    EXPECT_FALSE(display.planeReserveBandwidth(set));
    EXPECT_EQ(gRetains, 1u);
    display.stopDisplayMemoryWorker();
    EXPECT_EQ(gRetains, 0u);
    EXPECT_EQ(Display::displayMemoryAsync.call, nullptr);
    EXPECT_EQ(Display::displayMemoryAsync.lock, nullptr);
}

TEST_F(AsyncDisplayBandwidth, SyncReserveAfterResumeCommitsImmediatelyWithoutEagain)
{
    Display display;
    const Display::PlaneSet set = overlaySet();

    EXPECT_FALSE(display.planeReserveBandwidth(set));
    runWorker();
    ASSERT_EQ(gEmcCalls.size(), 1u);
    display.quiesceDisplayMemoryWorkerForSuspend();
    display.resumeDisplayMemoryWorkerAfterResume();

    EXPECT_TRUE(display.planeReserveBandwidth(set, true));
    EXPECT_EQ(gEmcCalls.size(), 2u);
    EXPECT_EQ(gEmcCalls[1].bandwidth_envelope, 1u);
    EXPECT_FALSE(Display::displayMemoryAsync.call->pending);
    EXPECT_EQ(gRetains, 0u);

    EXPECT_TRUE(display.planeReserveBandwidth(set));
    EXPECT_EQ(gEmcCalls.size(), 2u);
}

}  // namespace
