// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_LOCKS_H
#define SWITCH_TEST_STUBS_LOCKS_H

#ifndef SWITCH_TEST_UNCHECKED_LOCKS
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#endif
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline void (*gAsyncDrainHook)() = nullptr;
inline bool gAsyncDraining = false;

struct IOLock {
    bool held = false;
};

inline IOLock *IOLockAlloc()
{
    return new IOLock;
}

inline void IOLockFree(IOLock *lock)
{
    delete lock;
}

inline void IOLockLock(IOLock *lock)
{
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
    if (lock->held)
        throw Panic("IOLock taken twice");
#endif
    lock->held = true;
}

inline bool IOLockTryLock(IOLock *lock)
{
    if (lock->held)
        return false;
    lock->held = true;
    return true;
}

inline void IOLockUnlock(IOLock *lock)
{
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
    if (!lock->held)
        throw Panic("IOLock released while not held");
#endif
    lock->held = false;
}

#ifndef SWITCH_TEST_CUSTOM_LOCK_SLEEP
inline int IOLockSleep(IOLock *lock, void *, int)
{
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
    if (!lock->held)
        throw Panic("IOLockSleep without lock held");
#endif
    lock->held = false;
    if (gAsyncDrainHook && !gAsyncDraining) {
        gAsyncDraining = true;
        gAsyncDrainHook();
        gAsyncDraining = false;
    }
    lock->held = true;
    return 0;
}

inline void IOLockWakeup(IOLock *, void *, bool)
{}
#endif

struct IOSimpleLock {
    bool held = false;
};

inline IOSimpleLock *IOSimpleLockAlloc()
{
    return new IOSimpleLock;
}

inline void IOSimpleLockFree(IOSimpleLock *lock)
{
    delete lock;
}

inline void IOSimpleLockLock(IOSimpleLock *lock)
{
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
    if (lock->held)
        throw Panic("IOSimpleLock taken twice");
#endif
    lock->held = true;
}

inline void IOSimpleLockUnlock(IOSimpleLock *lock)
{
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
    if (!lock->held)
        throw Panic("IOSimpleLock released while not held");
#endif
    lock->held = false;
}

inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    IOSimpleLockLock(lock);
    return 1;
}

inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState)
{
    IOSimpleLockUnlock(lock);
}

#endif  // SWITCH_TEST_STUBS_LOCKS_H
