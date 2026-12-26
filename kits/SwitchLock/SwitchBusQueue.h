// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_BUS_QUEUE_H
#define SWITCH_BUS_QUEUE_H

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <stdint.h>

#ifdef __cplusplus

enum SwitchBusPhase : uint8_t {
    kSwitchBusIdle = 0,
    kSwitchBusStarting,
    kSwitchBusWire,
    kSwitchBusFinishing,
};

constexpr uint8_t kSwitchBusReqSync = 1u << 0;

template <typename Req> inline void switch_bus_fifo_push(Req *&head, Req *&tail, Req *req)
{
    req->next = nullptr;
    if (tail)
        tail->next = req;
    else
        head = req;
    tail = req;
}

template <typename Req> inline Req *switch_bus_fifo_pop(Req *&head, Req *&tail)
{
    Req *const req = head;
    if (!req)
        return nullptr;
    head = req->next;
    if (!head)
        tail = nullptr;
    req->next = nullptr;
    return req;
}

template <typename Bus> inline void switch_bus_pop_next_locked(Bus &b)
{
    b.active = switch_bus_fifo_pop(b.head, b.tail);
    b.phase = kSwitchBusStarting;
}

template <typename Bus, typename Req> inline bool switch_bus_complete_locked(Bus &b, Req *req, int status)
{
    req->status = status;
    if (req->internal_flags & kSwitchBusReqSync) {
        req->internal_done = 1;
        thread_wakeup(reinterpret_cast<event_t>(&req->internal_done));
        return false;
    }
    switch_bus_fifo_push(b.doneHead, b.doneTail, req);
    return true;
}

template <typename Bus> inline void switch_bus_set_idle_locked(Bus &b)
{
    b.active = nullptr;
    b.phase = kSwitchBusIdle;
    if (b.idleWaiters) {
        b.idleWaiters = false;
        thread_wakeup(reinterpret_cast<event_t>(&b.phase));
    }
}

template <typename Bus> inline void switch_bus_arm_wire_locked(Bus &b, uint64_t deadline)
{
    b.wireGen = ++b.xferGen;
    b.wireDeadline = deadline;
    b.timeoutGrace = false;
    b.graceDeadline = 0;
    b.phase = kSwitchBusWire;
}

template <typename Bus, typename LockFn, typename UnlockFn>
inline void switch_bus_drain_done(Bus &b, LockFn &&lockBus, UnlockFn &&unlockBus)
{
    for (;;) {
        const auto s = lockBus(b);
        auto *const req = switch_bus_fifo_pop(b.doneHead, b.doneTail);
        if (!req) {
            unlockBus(b, s);
            return;
        }
        const auto cb = req->complete;
        void *const ctx = req->ctx;
        const int status = req->status;
        unlockBus(b, s);
        if (cb)
            cb(ctx, status);
    }
}

template <typename Bus, typename Req, typename LockFn, typename UnlockFn, typename WaitFn>
inline int switch_bus_wait_sync(Bus &b, Req &req, LockFn &&lockBus, UnlockFn &&unlockBus, WaitFn &&assertWait)
{
    for (;;) {
        const auto s = lockBus(b);
        if (req.internal_done) {
            const int status = req.status;
            unlockBus(b, s);
            return status;
        }
        assertWait(&req.internal_done);
        unlockBus(b, s);
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

template <typename Bus, typename LockFn, typename UnlockFn, typename CancelFn, typename WaitFn>
inline void switch_bus_wait_idle(Bus &b, LockFn &&lockBus, UnlockFn &&unlockBus, CancelFn &&cancelTimeout,
                                 WaitFn &&assertWait)
{
    for (;;) {
        const auto s = lockBus(b);
        if (b.phase == kSwitchBusIdle) {
            cancelTimeout(b.timeoutCall);
            unlockBus(b, s);
            return;
        }
        b.idleWaiters = true;
        assertWait(&b.phase);
        unlockBus(b, s);
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

// First expiry with a live interrupt arms a grace window; second expiry returns true if the same transfer is still on
// the wire so the driver can report a lost interrupt.
template <typename Bus, typename LockFn, typename UnlockFn, typename DelayFn>
inline bool switch_bus_timeout_grace_or_lost(Bus &b, uint32_t myGen, bool grace, uint32_t graceMs, LockFn &&lockBus,
                                             UnlockFn &&unlockBus, DelayFn &&delayCall)
{
    if (!grace) {
        uint64_t graceEnd = 0;
        clock_interval_to_deadline(graceMs, kMillisecondScale, &graceEnd);
        const auto s = lockBus(b);
        if (b.phase == kSwitchBusWire && b.wireGen == myGen) {
            b.timeoutGrace = true;
            b.graceDeadline = graceEnd;
            delayCall(b.timeoutCall, graceEnd);
        }
        unlockBus(b, s);
        return false;
    }
    const auto s = lockBus(b);
    const bool stillWire = (b.phase == kSwitchBusWire && b.wireGen == myGen);
    unlockBus(b, s);
    return stillWire;
}

#endif
#endif
