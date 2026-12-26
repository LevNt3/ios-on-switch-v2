// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_ASYNC_FLIGHT_H
#define SWITCH_ASYNC_FLIGHT_H

#if __has_include(<IOKit/IOLocks.h>)
#include <IOKit/IOLocks.h>
#endif
#if defined(KERNEL) && __has_include(<kern/clock.h>)
#include <kern/clock.h>
#endif
#if defined(KERNEL) && __has_include(<mach/mach_time.h>)
#include <mach/mach_time.h>
#endif

// Coordinates a single in-flight asynchronous bus transfer with a blocking drain path (suspend/stop).
struct SwitchAsyncFlight {
    IOLock *drainLock = nullptr;
    bool inFlight = false;
    int lastStatus = 0;

    bool init()
    {
        if (!drainLock)
            drainLock = IOLockAlloc();
        return drainLock != nullptr;
    }

    void destroy()
    {
        if (drainLock) {
            IOLockFree(drainLock);
            drainLock = nullptr;
        }
    }

    void begin()
    {
        if (drainLock) {
            IOLockLock(drainLock);
            inFlight = true;
            IOLockUnlock(drainLock);
        }
    }

    void abort()
    {
        if (drainLock) {
            IOLockLock(drainLock);
            inFlight = false;
            IOLockWakeup(drainLock, &inFlight, false);
            IOLockUnlock(drainLock);
        }
    }

    template <typename DoneSource> void complete(int status, DoneSource *doneSource)
    {
        __atomic_store_n(&lastStatus, status, __ATOMIC_RELEASE);
        if (drainLock) {
            IOLockLock(drainLock);
            inFlight = false;
            IOLockWakeup(drainLock, &inFlight, false);
            IOLockUnlock(drainLock);
        }
        if (doneSource)
            doneSource->interruptOccurred(nullptr, nullptr, 0);
    }

    int status() const
    {
        return __atomic_load_n(&lastStatus, __ATOMIC_ACQUIRE);
    }

    void drain()
    {
        if (!drainLock)
            return;
        IOLockLock(drainLock);
        while (inFlight)
            IOLockSleep(drainLock, &inFlight, THREAD_UNINT);
        IOLockUnlock(drainLock);
    }

    bool drainTimeoutMs(uint32_t timeoutMs)
    {
        if (!drainLock)
            return true;
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        IOLockLock(drainLock);
        while (inFlight && mach_absolute_time() < deadline) {
            if (IOLockSleepDeadline(drainLock, &inFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        const bool stuck = inFlight;
        IOLockUnlock(drainLock);
        return !stuck;
    }
};

#endif
