// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>

using IOReturn = int32_t;
using task_t = void *;
constexpr IOReturn kIOReturnSuccess = 0;
#ifndef PAGE_SIZE
constexpr uint64_t PAGE_SIZE = 16384;
#endif
using IOLock = std::mutex;
inline thread_local uint32_t switch_test_thread_locks_held = 0;
inline std::atomic<uint32_t> switch_test_releases_while_locked{0};

inline IOLock *IOLockAlloc()
{
    return new (std::nothrow) IOLock;
}

inline void IOLockFree(IOLock *lock)
{
    delete lock;
}

inline void IOLockLock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
    lock->lock();
    ++switch_test_thread_locks_held;
}

inline void IOLockUnlock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
    --switch_test_thread_locks_held;
    lock->unlock();
}

#define IONew(type, count)             new (std::nothrow) type[count]
#define IONewZero(type, count)         new (std::nothrow) type[count]()
#define IODelete(pointer, type, count) delete[] (pointer)

class OSObject {
public:
    std::atomic<uint32_t> refs{1};

    void retain()
    {
        ++refs;
    }

    void release()
    {
        if (switch_test_thread_locks_held)
            ++switch_test_releases_while_locked;
        --refs;
    }
};

class IOMemoryDescriptor : public OSObject {
public:
    uint64_t address = 0x100000;
    uint64_t length = 0;

    uint64_t getLength() const
    {
        return length;
    }
};

struct switch_gpu_backing {
    std::atomic<uint32_t> refs{1};
    void *owner = nullptr;
    void (*release)(void *) = nullptr;
};
