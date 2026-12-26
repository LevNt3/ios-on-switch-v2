// SPDX-License-Identifier: BSD-2-Clause-Patent
// The fence lists in the kernel: one lock, the syncpoint interrupt's action, the work-loop hand-off and one timer for
// the bounds; and the filter waiters, which the interrupt's primary filter runs under a simple lock. See
// SwitchHost1xFence.h.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include "SwitchHost1xFence.h"
#include "SwitchHost1xFenceList.h"
#include "SwitchHost1xIntr.h"
#include "TegraHost1x.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"

namespace {
constexpr uint32_t kGraceMs = 50;

struct Registers {
    volatile uint8_t *sync;

    uint32_t read(uint32_t offset) const
    {
        return switch_mmio_read32(sync, offset);
    }

    void write(uint32_t offset, uint32_t value) const
    {
        switch_mmio_write32(sync, offset, value);
    }
};

IOSimpleLock *gLock;  // protects fence lists, filter waiters, hand-off, and bound timer across IRQ filter & threads
Registers gRegisters;
SwitchHost1xFenceList<Registers> gList;
// Syncpoints whose channel stopped (switch_host1x_fences_fail) and has not restarted: a bound or a CPU wait that starts
// on one fails at once, as the stop would have failed it.
uint32_t gStopped[SwitchHost1xFenceList<Registers>::kSyncpts / 32];

bool stoppedLocked(uint32_t id)
{
    return (gStopped[id / 32] & (1u << (id % 32))) != 0;
}

SwitchHost1xExpired gHandOff;
IOInterruptEventSource *gKick;
IOLock *gBoundsLock;  // serializes thread_call_* on gBounds in thread context (lock order: gBoundsLock -> gLock)
thread_call_t gBounds;
uint64_t gBoundsDesired, gBoundsGen;
uint64_t gBoundsArmedAt, gBoundsAppliedGen;
uint32_t gIntid;
bool gUp, gStrict;

// A filter waiter's own fence (first, so the list's callback finds the waiter) arms its threshold and is expired by
// the pass like any other. Free -> waiting (published once queued) -> retired (cancelled while down) -> free.
struct FilterWaiter {
    switch_host1x_fence fence;
    void (*fn)(void *);
    void *ctx;
    uint32_t generation;
    uint8_t state;
    bool fired;
};

enum : uint8_t {
    kWaiterFree,
    kWaiterRetired,
    kWaiterWaiting
};

constexpr uint32_t kFilterWaiters = 8;
FilterWaiter gWaiters[kFilterWaiters];

void waiterExpired(switch_host1x_fence *, int)
{}

// Collected under gLock and flushed after releasing it so thread_wakeup never runs under an IOSimpleLock.
struct FenceWakeups {
    static constexpr uint32_t kInline = 32;
    event_t events[kInline];
    uint32_t count = 0;

    bool push(event_t event)
    {
        if (count == kInline)
            return false;
        events[count++] = event;
        return true;
    }

    void flush() const
    {
        for (uint32_t i = 0; i < count; ++i)
            thread_wakeup(events[i]);
    }
};

uint64_t deadlineIn(uint32_t us)
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    return deadline;
}

void desireBoundsLocked(uint64_t deadline)
{
    if (!gUp || !deadline)
        return;
    if (gBoundsDesired && gBoundsDesired <= deadline)
        return;
    gBoundsDesired = deadline;
    ++gBoundsGen;
}

void clearBoundsLocked(bool force = false)
{
    if (!gBoundsDesired || (!force && gList.hasBounded()))
        return;
    gBoundsDesired = 0;
    ++gBoundsGen;
}

void syncBounds()
{
    if (!gBoundsLock || !gBounds)
        return;
    IOLockLock(gBoundsLock);
    for (;;) {
        const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
        const uint64_t gen = gBoundsGen;
        const uint64_t desired = gUp ? gBoundsDesired : 0;
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        if (gen == gBoundsAppliedGen && desired == gBoundsArmedAt)
            break;
        if (desired) {
            thread_call_enter_delayed(gBounds, desired);
            __atomic_store_n(&gBoundsArmedAt, desired, __ATOMIC_RELEASE);
        } else {
            if (gBoundsArmedAt)
                thread_call_cancel(gBounds);
            __atomic_store_n(&gBoundsArmedAt, 0, __ATOMIC_RELEASE);
        }
        gBoundsAppliedGen = gen;
    }
    IOLockUnlock(gBoundsLock);
}

// Waiters (no callback) and filter waiters are retired here under gLock (filter-safe); callbacks move to `callbacks`,
// and waiter wakeups are collected into `wakeups` to be flushed once gLock is released.
void sortLocked(SwitchHost1xExpired &done, SwitchHost1xExpired &callbacks, uint8_t state, FenceWakeups &wakeups,
                SwitchHost1xExpired *waiterOverflow = nullptr)
{
    for (auto *fence = done.take(); fence;) {
        auto *next = fence->next;
        if (fence->signaled == waiterExpired) {
            reinterpret_cast<FilterWaiter *>(fence)->state = kWaiterFree;
            fence->state = SWITCH_HOST1X_FENCE_IDLE;
        } else if (fence->signaled) {
            fence->state = state;
            callbacks.push(fence);
        } else if (wakeups.push(reinterpret_cast<event_t>(fence))) {
            fence->state = SWITCH_HOST1X_FENCE_IDLE;
        } else if (waiterOverflow) {
            fence->state = SWITCH_HOST1X_FENCE_HANDED_OFF;
            waiterOverflow->push(fence);
        } else {
            fence->state = SWITCH_HOST1X_FENCE_IDLE;
        }
        fence = next;
    }
}

// Outside the work loop, callbacks are handed to it; returns true when caller must kick gKick after unlocking gLock.
bool settleLocked(SwitchHost1xExpired &done, FenceWakeups &wakeups)
{
    clearBoundsLocked();
    const bool idle = !gHandOff.first;
    sortLocked(done, gHandOff, SWITCH_HOST1X_FENCE_HANDED_OFF, wakeups, &gHandOff);
    return idle && gHandOff.first != nullptr;
}

void maybeKick(bool kick)
{
    if (kick)
        gKick->interruptOccurred(nullptr, nullptr, 0);
}

[[noreturn]] void panicLost(const switch_host1x_fence *fence)
{
    char gic[192];
    switch_interrupt_describe(gIntid, gic, sizeof(gic));
    const uint32_t id = fence->syncpt;
    panic("TegraHost1x: syncpoint %u threshold interrupt lost (INTID %u): value %u threshold %u INT_STATUS[%u] %#x, %s",
          id, gIntid, gList.value(gRegisters, id), fence->threshold, id / 32, gList.status(gRegisters, id), gic);
}

void kicked(OSObject *, IOInterruptEventSource *, int)
{
    switch_host1x_intr_handle();
}

void bounds(thread_call_param_t, thread_call_param_t)
{
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    uint64_t grace = 0, next = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(kGraceMs) * NSEC_PER_MSEC, &grace);
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    gBoundsDesired = 0;
    ++gBoundsGen;
    const switch_host1x_fence *lost = nullptr;
    if (gUp && gList.hasBounded()) {
        lost = gList.overdue(gRegisters, mach_absolute_time(), grace, gStrict, TEGRA_HOST1X_ETIMEDOUT,
                             TEGRA_HOST1X_ELOST, done, &next);
        if (!lost && next)
            desireBoundsLocked(next);
    }
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    if (lost)
        panicLost(lost);
    syncBounds();
    maybeKick(kick);
}
}  // namespace

bool switch_host1x_intr_init(IOWorkLoop *loop, volatile uint8_t *sync, uint32_t intid)
{
    gRegisters.sync = sync;
    gIntid = intid;
    gBoundsDesired = gBoundsGen = 0;
    __atomic_store_n(&gBoundsArmedAt, 0, __ATOMIC_RELAXED);
    gBoundsAppliedGen = 0;
    gBoundsLock = IOLockAlloc();
    gBounds = thread_call_allocate_with_options(bounds, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    gKick = IOInterruptEventSource::interruptEventSource(loop, &kicked);
    IOSimpleLock *lock = IOSimpleLockAlloc();
    if (!lock || !gBoundsLock || !gBounds || !gKick || loop->addEventSource(gKick) != kIOReturnSuccess) {
        if (gKick) {
            gKick->release();
            gKick = nullptr;
        }
        if (gBounds) {
            thread_call_free(gBounds);
            gBounds = nullptr;
        }
        if (gBoundsLock) {
            IOLockFree(gBoundsLock);
            gBoundsLock = nullptr;
        }
        if (lock)
            IOSimpleLockFree(lock);
        gRegisters.sync = nullptr;
        return false;
    }
    gKick->enable();
    __atomic_store_n(&gLock, lock, __ATOMIC_RELEASE);
    return true;
}

void switch_host1x_intr_teardown(IOWorkLoop *loop)
{
    if (gLock)
        switch_host1x_intr_stop();
    if (gKick) {
        gKick->disable();
        if (loop)
            loop->removeEventSource(gKick);
        gKick->release();
        gKick = nullptr;
    }
    if (gBounds) {
        thread_call_cancel_wait(gBounds);
        thread_call_free(gBounds);
        gBounds = nullptr;
    }
    if (gBoundsLock) {
        IOLockFree(gBoundsLock);
        gBoundsLock = nullptr;
    }
    if (IOSimpleLock *lock = __atomic_exchange_n(&gLock, nullptr, __ATOMIC_ACQ_REL))
        IOSimpleLockFree(lock);
    gRegisters.sync = nullptr;
}

bool switch_host1x_intr_filter()
{
    IOSimpleLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return false;
    FenceWakeups wakeups;
    IOSimpleLockLock(lock);
    bool needAction = false;
    if (gUp) {
        for (auto &waiter : gWaiters) {
            if (waiter.state != kWaiterWaiting || waiter.fired ||
                !switch_host1x_reached(gList.value(gRegisters, waiter.fence.syncpt), waiter.fence.threshold))
                continue;
            waiter.fired = true;
            waiter.fn(waiter.ctx);
        }
        SwitchHost1xExpired done;
        const bool fired = gList.interrupt(gRegisters, done);
        clearBoundsLocked();
        sortLocked(done, gHandOff, SWITCH_HOST1X_FENCE_HANDED_OFF, wakeups, &gHandOff);
        if (fired)
            (void)gList.status(gRegisters, 0);  // flush posted INT_DISABLE/INT_STATUS before dropping level SPI
        const bool needBoundsCancel = !gBoundsDesired && __atomic_load_n(&gBoundsArmedAt, __ATOMIC_ACQUIRE) != 0;
        needAction = gHandOff.first != nullptr || needBoundsCancel;
    }
    IOSimpleLockUnlock(lock);
    wakeups.flush();
    return needAction;
}

void switch_host1x_intr_handle()
{
    SwitchHost1xExpired callbacks;
    bool more = false;
    do {
        SwitchHost1xExpired done;
        FenceWakeups wakeups;
        const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
        done.append(gHandOff);
        if (gUp) {
            gList.interrupt(gRegisters, done);
            clearBoundsLocked();
        }
        sortLocked(done, callbacks, SWITCH_HOST1X_FENCE_DELIVERING, wakeups, &gHandOff);
        more = gHandOff.first != nullptr;
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        wakeups.flush();
    } while (more);
    syncBounds();
    for (auto *fence = callbacks.take(); fence;) {
        auto *next = fence->next;
        auto *signaled = fence->signaled;
        const int status = fence->status;
        __atomic_store_n(&fence->state, SWITCH_HOST1X_FENCE_IDLE, __ATOMIC_RELEASE);
        signaled(fence, status);
        fence = next;
    }
}

uint32_t switch_host1x_fences_fail(uint32_t id, int status)
{
    if (!gLock || id >= SwitchHost1xFenceList<Registers>::kSyncpts)
        return 0;
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    uint32_t failed = 0;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    gStopped[id / 32] |= 1u << (id % 32);
    if (gUp)
        failed = gList.fail(gRegisters, id, status, done);
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    syncBounds();
    maybeKick(kick);
    return failed;
}

void switch_host1x_fences_resume(uint32_t id)
{
    if (!gLock || id >= SwitchHost1xFenceList<Registers>::kSyncpts)
        return;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    gStopped[id / 32] &= ~(1u << (id % 32));
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
}

bool switch_host1x_fence_names(uint32_t id)
{
    if (!gLock || id >= SwitchHost1xFenceList<Registers>::kSyncpts)
        return false;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    const bool named = gList.names(id);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    return named;
}

void switch_host1x_intr_stop()
{
    if (!gLock)
        return;
    FenceWakeups wakeups;
    IOLockLock(gBoundsLock);
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    __atomic_store_n(&gUp, false, __ATOMIC_RELEASE);
    if (gRegisters.sync)
        gList.disarmAll(gRegisters);
    clearBoundsLocked(true);
    const uint64_t gen = gBoundsGen;
    gList.forEachActive([&](switch_host1x_fence *fence) {
        if (!fence->signaled)
            (void)wakeups.push(reinterpret_cast<event_t>(fence));
    });
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    if (gBounds && gBoundsArmedAt)
        thread_call_cancel(gBounds);
    __atomic_store_n(&gBoundsArmedAt, 0, __ATOMIC_RELEASE);
    gBoundsAppliedGen = gen;
    IOLockUnlock(gBoundsLock);
    wakeups.flush();
    if (gKick)
        gKick->disable();
    if (gBounds)
        thread_call_cancel_wait(gBounds);
}

void switch_host1x_intr_start()
{
    if (!gLock)
        return;
    if (gKick)
        gKick->enable();
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    gList.disarmAll(gRegisters);
    __atomic_store_n(&gUp, true, __ATOMIC_RELEASE);
    gList.rearm(gRegisters, done);
    if (const uint64_t next = gList.earliestDeadline())
        desireBoundsLocked(next);
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    syncBounds();
    maybeKick(kick);
}

extern "C" void switch_host1x_fence_init(switch_host1x_fence *fence, uint32_t syncpt, uint32_t threshold,
                                         void (*signaled)(switch_host1x_fence *, int))
{
    *fence = {};
    fence->syncpt = syncpt;
    fence->threshold = threshold;
    fence->signaled = signaled;
}

extern "C" int switch_host1x_fence_add(switch_host1x_fence *fence, uint32_t boundUs)
{
    if (!gLock)
        return TEGRA_HOST1X_ENODEV;
    if (!fence || fence->syncpt >= SwitchHost1xFenceList<Registers>::kSyncpts ||
        __atomic_load_n(&fence->state, __ATOMIC_ACQUIRE) != SWITCH_HOST1X_FENCE_IDLE)
        return TEGRA_HOST1X_EINVAL;
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    if (!gUp) {
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        return TEGRA_HOST1X_ENODEV;
    }
    fence->graced = 0;
    fence->deadline = boundUs ? deadlineIn(boundUs) : 0;
    gList.add(gRegisters, fence, done);
    if (fence->state == SWITCH_HOST1X_FENCE_QUEUED && fence->deadline && stoppedLocked(fence->syncpt))
        gList.fail(gRegisters, fence->syncpt, TEGRA_HOST1X_ETIMEDOUT, done);
    if (fence->state == SWITCH_HOST1X_FENCE_QUEUED && fence->deadline)
        desireBoundsLocked(fence->deadline);
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    syncBounds();
    maybeKick(kick);
    return TEGRA_HOST1X_OK;
}

extern "C" void switch_host1x_fence_watch(switch_host1x_fence *fence, uint32_t boundUs)
{
    if (!gLock || !fence)
        return;
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    const bool up = gUp;
    if (fence->state == SWITCH_HOST1X_FENCE_QUEUED) {
        fence->graced = 0;
        gList.setDeadline(fence, deadlineIn(boundUs));
        if (up) {
            if (stoppedLocked(fence->syncpt))
                gList.fail(gRegisters, fence->syncpt, TEGRA_HOST1X_ETIMEDOUT, done);
            else
                desireBoundsLocked(fence->deadline);
        }
    }
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    if (up)
        syncBounds();
    maybeKick(kick);
}

#define SWITCH_HOST1X_FENCE_REMOVE_DEFINED 1

extern "C" bool switch_host1x_fence_remove(switch_host1x_fence *fence)
{
    if (!gLock || !fence)
        return false;
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    const bool up = gUp;
    bool removed = up ? gList.remove(gRegisters, fence, done) : gList.unlinkOnly(fence);
    if (!removed && fence->state == SWITCH_HOST1X_FENCE_HANDED_OFF && gHandOff.erase(fence)) {
        fence->state = SWITCH_HOST1X_FENCE_IDLE;
        removed = true;
    }
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    if (up)
        syncBounds();
    maybeKick(kick);
    return removed;
}

extern "C" int switch_host1x_filter_wait(uint32_t syncpt, uint32_t threshold, void (*fn)(void *), void *ctx,
                                         switch_host1x_filter_handle *handle)
{
    if (!gLock)
        return TEGRA_HOST1X_ENODEV;
    if (syncpt >= SwitchHost1xFenceList<Registers>::kSyncpts || !fn || !handle)
        return TEGRA_HOST1X_EINVAL;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    if (!gUp) {
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        return TEGRA_HOST1X_ENODEV;
    }
    if (switch_host1x_reached(gList.value(gRegisters, syncpt), threshold)) {
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        return SWITCH_HOST1X_FILTER_PASSED;
    }
    FilterWaiter *waiter = nullptr;
    for (auto &slot : gWaiters)
        if (!waiter && slot.state == kWaiterFree)
            waiter = &slot;
    if (!waiter) {
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        return TEGRA_HOST1X_ENOMEM;
    }
    waiter->state = kWaiterRetired;
    switch_host1x_fence_init(&waiter->fence, syncpt, threshold, waiterExpired);
    waiter->fn = fn;
    waiter->ctx = ctx;
    waiter->fired = false;
    ++waiter->generation;
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    gList.add(gRegisters, &waiter->fence, done);
    const bool queued = waiter->fence.state == SWITCH_HOST1X_FENCE_QUEUED;
    if (queued)
        waiter->state = kWaiterWaiting;
    const bool kick = settleLocked(done, wakeups);
    *handle = (uint64_t(waiter->generation) << 32) | uint64_t(waiter - gWaiters);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    maybeKick(kick);
    return queued ? int(TEGRA_HOST1X_OK) : int(SWITCH_HOST1X_FILTER_PASSED);
}

extern "C" bool switch_host1x_filter_cancel(switch_host1x_filter_handle handle)
{
    const uint64_t index = handle & 0xffffffffu;
    if (!gLock || index >= kFilterWaiters)
        return false;
    auto &waiter = gWaiters[index];
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    const bool up = gUp;
    const bool mine = waiter.generation == uint32_t(handle >> 32) && waiter.state == kWaiterWaiting;
    const bool ran = waiter.fired;
    if (mine)
        waiter.state = kWaiterRetired;
    SwitchHost1xExpired done;
    if (mine && (up ? gList.remove(gRegisters, &waiter.fence, done) : gList.unlinkOnly(&waiter.fence)))
        waiter.state = kWaiterFree;
    const bool kick = settleLocked(done, wakeups);
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    if (up)
        syncBounds();
    maybeKick(kick);
    return mine && !ran;
}

// A waiter is a fence without a callback, woken once gLock is released. A wait that ends with the syncpoint past the
// threshold but its fence still queued, after a grace period for an action under way, means the interrupt never reached
// the CPU: a panic once strict (an engine was proven and published), TEGRA_HOST1X_ELOST while its probe is still
// running.
extern "C" int tegra_host1x_syncpt_wait(uint32_t id, uint32_t threshold, uint32_t timeoutUs)
{
    return tegra_host1x_syncpt_wait_unless(id, threshold, timeoutUs, nullptr, 0);
}

extern "C" void tegra_host1x_syncpt_kick(uint32_t id)
{
    if (!gLock || id >= SwitchHost1xFenceList<Registers>::kSyncpts)
        return;
    FenceWakeups wakeups;
    const IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    gList.forEach(id, [&](switch_host1x_fence *fence) {
        if (!fence->signaled)
            (void)wakeups.push(reinterpret_cast<event_t>(fence));
    });
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
}

extern "C" int tegra_host1x_syncpt_wait_unless(uint32_t id, uint32_t threshold, uint32_t timeoutUs,
                                               const uint32_t *errors, uint32_t seen)
{
    if (!gLock)
        return TEGRA_HOST1X_ENODEV;
    if (id >= SwitchHost1xFenceList<Registers>::kSyncpts)
        return TEGRA_HOST1X_EINVAL;
    switch_host1x_fence waiter;
    switch_host1x_fence_init(&waiter, id, threshold, nullptr);
    SwitchHost1xExpired done;
    FenceWakeups wakeups;
    IOInterruptState ints = IOSimpleLockLockDisableInterrupt(gLock);
    if (!gUp) {
        IOSimpleLockUnlockEnableInterrupt(gLock, ints);
        return TEGRA_HOST1X_ENODEV;
    }
    gList.add(gRegisters, &waiter, done);
    if (waiter.state == SWITCH_HOST1X_FENCE_QUEUED && stoppedLocked(id))
        gList.fail(gRegisters, id, TEGRA_HOST1X_ETIMEDOUT, done);
    bool kick = settleLocked(done, wakeups);
    uint64_t deadline = deadlineIn(timeoutUs);
    int ret = TEGRA_HOST1X_OK;
    bool lostPanic = false;
    for (bool grace = false;
         waiter.state == SWITCH_HOST1X_FENCE_QUEUED || waiter.state == SWITCH_HOST1X_FENCE_HANDED_OFF;) {
        if (waiter.state == SWITCH_HOST1X_FENCE_HANDED_OFF) {
            if (gHandOff.erase(&waiter))
                waiter.state = SWITCH_HOST1X_FENCE_IDLE;
            break;
        }
        if (!gUp) {
            ret = TEGRA_HOST1X_ENODEV;
            break;
        }
        if (errors && __atomic_load_n(errors, __ATOMIC_ACQUIRE) != seen) {
            ret = TEGRA_HOST1X_EFALCON;
            break;
        }
        if (kick || wakeups.count) {
            const bool doKick = kick;
            const FenceWakeups pending = wakeups;
            kick = false;
            wakeups.count = 0;
            IOSimpleLockUnlockEnableInterrupt(gLock, ints);
            pending.flush();
            maybeKick(doKick);
            ints = IOSimpleLockLockDisableInterrupt(gLock);
            continue;
        }
        wait_result_t wr = assert_wait_deadline(reinterpret_cast<event_t>(&waiter), THREAD_UNINT, deadline);
        if (wr == THREAD_WAITING) {
            IOSimpleLockUnlockEnableInterrupt(gLock, ints);
            wr = thread_block(THREAD_CONTINUE_NULL);
            ints = IOSimpleLockLockDisableInterrupt(gLock);
        }
        if (wr != THREAD_TIMED_OUT)
            continue;
        if (waiter.state != SWITCH_HOST1X_FENCE_QUEUED)
            continue;
        if (!gUp) {
            ret = TEGRA_HOST1X_ENODEV;
            break;
        }
        if (!switch_host1x_reached(gList.value(gRegisters, id), threshold)) {
            ret = TEGRA_HOST1X_ETIMEDOUT;  // the engine did not get there: its failure, not the interrupt's
            break;
        }
        if (grace) {
            if (!__atomic_load_n(&gStrict, __ATOMIC_ACQUIRE)) {
                ret = TEGRA_HOST1X_ELOST;
                break;
            }
            lostPanic = true;
            break;
        }
        grace = true;
        clock_interval_to_deadline(kGraceMs, kMillisecondScale, &deadline);
    }
    const bool up = gUp;
    if (!lostPanic) {
        if (waiter.state == SWITCH_HOST1X_FENCE_QUEUED) {
            if (up)
                gList.remove(gRegisters, &waiter, done);
            else
                gList.unlinkOnly(&waiter);
        } else if (waiter.state == SWITCH_HOST1X_FENCE_HANDED_OFF && gHandOff.erase(&waiter)) {
            waiter.state = SWITCH_HOST1X_FENCE_IDLE;
        }
        kick |= settleLocked(done, wakeups);
    }
    IOSimpleLockUnlockEnableInterrupt(gLock, ints);
    wakeups.flush();
    if (up && !lostPanic)
        syncBounds();
    if (lostPanic)
        panicLost(&waiter);
    maybeKick(kick);
    return ret ? ret : waiter.status;
}

extern "C" void tegra_host1x_set_strict(void)
{
    __atomic_store_n(&gStrict, true, __ATOMIC_RELEASE);
}
