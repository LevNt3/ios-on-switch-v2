// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_MUTEX_LOCKS_H
#define SWITCH_TEST_STUBS_MUTEX_LOCKS_H

#include <chrono>
#include <condition_variable>
#include <mutex>

#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline bool (*gShouldFailIOLockAlloc)() = nullptr;

struct IOLock {
    std::mutex mutex;
    std::condition_variable cv;
    bool held = false;
    bool freed = false;
};

inline IOLock *IOLockAlloc()
{
    if (gShouldFailIOLockAlloc && gShouldFailIOLockAlloc())
        return nullptr;
    return new IOLock;
}

inline void IOLockFree(IOLock *lock)
{
    if (!lock)
        return;
    lock->freed = true;
    delete lock;
}

inline void IOLockLock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->mutex.lock();
    lock->held = true;
}

inline void IOLockUnlock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->held = false;
    lock->mutex.unlock();
}

inline int IOLockSleep(IOLock *lock, void *, int) __attribute__((no_thread_safety_analysis))
{
    std::unique_lock<std::mutex> ul(lock->mutex, std::adopt_lock);
    lock->held = false;
    lock->cv.wait(ul);
    lock->held = true;
    ul.release();
    return THREAD_AWAKENED;
}

#ifdef SWITCH_TEST_MUTEX_SLEEP_DEADLINE
inline int IOLockSleepDeadline(IOLock *lock, void *, uint64_t deadline, int) __attribute__((no_thread_safety_analysis))
{
    const uint64_t now = mach_absolute_time();
    std::unique_lock<std::mutex> ul(lock->mutex, std::adopt_lock);
    lock->held = false;
    bool woke = false;
    if (deadline > now)
        woke = lock->cv.wait_for(ul, std::chrono::nanoseconds(deadline - now)) == std::cv_status::no_timeout;
    lock->held = true;
    ul.release();
    return woke ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}
#endif

inline void IOLockWakeup(IOLock *lock, void *, bool oneThread)
{
    if (oneThread)
        lock->cv.notify_one();
    else
        lock->cv.notify_all();
}

struct IOSimpleLock {
#ifdef SWITCH_TEST_RECURSIVE_SIMPLE_LOCK
    std::recursive_mutex mutex;
#else
    std::mutex mutex;
#endif
};

inline IOSimpleLock *IOSimpleLockAlloc()
{
    return new IOSimpleLock;
}

inline void IOSimpleLockFree(IOSimpleLock *lock)
{
    delete lock;
}

inline void IOSimpleLockLock(IOSimpleLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->mutex.lock();
}

inline void IOSimpleLockUnlock(IOSimpleLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->mutex.unlock();
}

inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->mutex.lock();
    return 1;
}

inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState)
    __attribute__((no_thread_safety_analysis))
{
    lock->mutex.unlock();
}

#endif  // SWITCH_TEST_STUBS_MUTEX_LOCKS_H
