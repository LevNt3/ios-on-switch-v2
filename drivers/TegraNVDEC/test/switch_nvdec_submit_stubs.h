// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdlib>
#include "kits/SwitchEngineIO/test/switch_engine_host_stubs.h"

inline uint32_t switch_test_ionew_zero_calls = 0;

// Set by a test that expects one sleep: what wakes the sleeper, run with the lock dropped as IOLockSleep drops it.
inline void (*switch_test_while_asleep)() = nullptr;

inline void IOLockSleep(IOLock *lock, void *, int)
{
    auto *wake = switch_test_while_asleep;
    if (!wake)
        throw std::runtime_error("unexpected CPU sleep");
    switch_test_while_asleep = nullptr;
    IOLockUnlock(lock);
    wake();
    IOLockLock(lock);
}

#define IONew(type, count)             static_cast<type *>(std::malloc(sizeof(type) * (count)))
#define IONewZero(type, count)         (++switch_test_ionew_zero_calls, static_cast<type *>(std::calloc((count), sizeof(type))))
#define IODelete(pointer, type, count) ((void)(count), std::free(pointer))

class IOMemoryDescriptor {};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {};

using IOOptionBits = uint32_t;
