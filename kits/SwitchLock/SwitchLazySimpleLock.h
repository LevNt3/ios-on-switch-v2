// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_LAZY_SIMPLE_LOCK_H
#define SWITCH_LAZY_SIMPLE_LOCK_H

#if __has_include(<IOKit/IOLocks.h>)
#include <IOKit/IOLocks.h>
#endif

template <typename Slot> inline IOSimpleLock *switch_lazy_simple_lock(Slot &slot)
{
    IOSimpleLock *lock = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(lock != nullptr, 1))
        return lock;
    IOSimpleLock *fresh = IOSimpleLockAlloc();
    if (!fresh)
        return nullptr;
    IOSimpleLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&slot, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    IOSimpleLockFree(fresh);
    return expected;
}

template <typename Slot> inline void switch_lazy_simple_lock_free(Slot &slot)
{
    IOSimpleLock *lock = __atomic_exchange_n(&slot, static_cast<IOSimpleLock *>(nullptr), __ATOMIC_ACQ_REL);
    if (lock)
        IOSimpleLockFree(lock);
}

#endif
