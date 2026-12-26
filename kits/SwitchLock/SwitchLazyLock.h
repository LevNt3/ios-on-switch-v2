// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_LAZY_LOCK_H
#define SWITCH_LAZY_LOCK_H

#if __has_include(<IOKit/IOLocks.h>)
#include <IOKit/IOLocks.h>
#endif

template <typename Slot> inline IOLock *switch_lazy_lock(Slot &slot)
{
    IOLock *lock = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(lock != nullptr, 1))
        return lock;
    IOLock *fresh = IOLockAlloc();
    if (!fresh)
        return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&slot, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    IOLockFree(fresh);
    return expected;
}

template <typename Slot> inline void switch_lazy_lock_free(Slot &slot)
{
    IOLock *lock = __atomic_exchange_n(&slot, static_cast<IOLock *>(nullptr), __ATOMIC_ACQ_REL);
    if (lock)
        IOLockFree(lock);
}

class SwitchLockGuard {
public:
    explicit SwitchLockGuard(IOLock *lock) : lock_(lock)
    {
        if (lock_)
            IOLockLock(lock_);
    }

    ~SwitchLockGuard()
    {
        if (lock_)
            IOLockUnlock(lock_);
    }

    SwitchLockGuard(const SwitchLockGuard &) = delete;
    SwitchLockGuard &operator=(const SwitchLockGuard &) = delete;

private:
    IOLock *lock_;
};

#endif
