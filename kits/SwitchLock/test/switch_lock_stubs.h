// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

using IOInterruptState = int;

struct IOLock {
    std::mutex mu;
    int lockCount = 0;
};

struct IOSimpleLock {
    std::mutex mu;
};

inline std::atomic<int> gTestIOLockAllocs{0};
inline std::atomic<int> gTestIOLockFrees{0};
inline std::atomic<int> gTestSimpleLockAllocs{0};
inline std::atomic<int> gTestSimpleLockFrees{0};

inline IOLock *IOLockAlloc()
{
    gTestIOLockAllocs.fetch_add(1, std::memory_order_relaxed);
    return new IOLock();
}

inline void IOLockFree(IOLock *l)
{
    gTestIOLockFrees.fetch_add(1, std::memory_order_relaxed);
    delete l;
}

inline void IOLockLock(IOLock *l) __attribute__((no_thread_safety_analysis))
{
    l->mu.lock();
    ++l->lockCount;
}

inline void IOLockUnlock(IOLock *l) __attribute__((no_thread_safety_analysis))
{
    l->mu.unlock();
}

inline IOSimpleLock *IOSimpleLockAlloc()
{
    gTestSimpleLockAllocs.fetch_add(1, std::memory_order_relaxed);
    return new IOSimpleLock();
}

inline void IOSimpleLockFree(IOSimpleLock *l)
{
    gTestSimpleLockFrees.fetch_add(1, std::memory_order_relaxed);
    delete l;
}

inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) __attribute__((no_thread_safety_analysis))
{
    l->mu.lock();
    return 1;
}

inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState)
    __attribute__((no_thread_safety_analysis))
{
    l->mu.unlock();
}

#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

using event_t = void *;
using thread_continue_t = void (*)(void *, int);
#define THREAD_CONTINUE_NULL nullptr

inline void *gTestLastWakeup = nullptr;
inline int gTestWakeups = 0;

inline void thread_wakeup(event_t event)
{
    gTestLastWakeup = event;
    ++gTestWakeups;
}

inline int thread_block(thread_continue_t)
{
    return 0;
}

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *result)
{
    *result = static_cast<uint64_t>(interval) * scale;
}

class IOEventSource : public OSObject {
public:
    virtual bool init(OSObject *owner)
    {
        owner_ = owner;
        return true;
    }

    void signalWorkAvailable()
    {
        ++signals_;
    }

    virtual bool checkForWork()
    {
        return false;
    }

    int signals() const
    {
        return signals_;
    }

protected:
    OSObject *owner_ = nullptr;
    int signals_ = 0;
};
