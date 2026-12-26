// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <functional>
#include <new>
#include "kits/SwitchEngineIO/test/switch_engine_host_stubs.h"

inline std::function<void(void *event)> switch_test_on_sleep;

inline void IOLockSleep(IOLock *lock, void *event, int)
{
    if (switch_test_on_sleep) {
        IOLockUnlock(lock);
        switch_test_on_sleep(event);
        IOLockLock(lock);
        return;
    }
    throw std::runtime_error("unexpected CPU sleep");
}

#define IONew(type, count)             new (std::nothrow) type[count]
#define IONewZero(type, count)         new (std::nothrow) type[count]()
#define IODelete(pointer, type, count) delete[] (pointer)
