// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_RETAINED_SERVICE_H
#define SWITCH_RETAINED_SERVICE_H

#include "SwitchLazySimpleLock.h"

template <typename T, int LoadOrder = __ATOMIC_ACQUIRE>
inline T *switch_retained_service_retain(IOSimpleLock *&lock, T *&service)
{
    IOSimpleLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (!l)
        return nullptr;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(l);
    T *cur = __atomic_load_n(&service, LoadOrder);
    if (cur)
        cur->retain();
    IOSimpleLockUnlockEnableInterrupt(l, state);
    return cur;
}

template <typename T, int StoreOrder = __ATOMIC_RELEASE>
inline void switch_retained_service_clear(IOSimpleLock *&lock, T *&service, T *expected)
{
    IOSimpleLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    T *dropped = nullptr;
    if (l) {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(l);
        if (__atomic_load_n(&service, __ATOMIC_RELAXED) == expected) {
            __atomic_store_n(&service, static_cast<T *>(nullptr), StoreOrder);
            dropped = expected;
        }
        IOSimpleLockUnlockEnableInterrupt(l, state);
    } else {
        T *cur = expected;
        if (__atomic_compare_exchange_n(&service, &cur, static_cast<T *>(nullptr), false, StoreOrder, __ATOMIC_RELAXED))
            dropped = expected;
    }
    if (dropped)
        dropped->release();
}

template <typename T> struct SwitchRetainedService {
    IOSimpleLock *lock = nullptr;
    T *service = nullptr;

    T *retain()
    {
        return switch_retained_service_retain<T, __ATOMIC_ACQUIRE>(lock, service);
    }

    bool publish(T *next)
    {
        IOSimpleLock *l = switch_lazy_simple_lock(lock);
        if (!l)
            return false;
        if (next)
            next->retain();
        T *old = nullptr;
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(l);
        old = __atomic_exchange_n(&service, next, __ATOMIC_ACQ_REL);
        IOSimpleLockUnlockEnableInterrupt(l, state);
        if (old)
            old->release();
        return true;
    }

    void clear(T *expected)
    {
        switch_retained_service_clear<T, __ATOMIC_RELEASE>(lock, service, expected);
    }
};

#endif
