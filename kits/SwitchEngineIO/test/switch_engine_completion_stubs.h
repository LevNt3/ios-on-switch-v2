// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <vector>
#include <mach/port.h>

#include "kits/SwitchTestStubs/SwitchTestTypes.h"

using io_user_reference_t = uint64_t;
using OSAsyncReference64 = io_user_reference_t[8];
constexpr int THREAD_CALL_PRIORITY_KERNEL = 0;
constexpr uint32_t THREAD_CALL_OPTIONS_ONCE = 1;

struct IOLock {
    bool locked = false;
};

inline uint32_t switch_test_lock_acquisitions = 0;
inline uint32_t switch_test_active_locks = 0;
inline std::function<void()> switch_test_on_sleep;

inline IOLock *IOLockAlloc()
{
    return new IOLock;
}

inline void IOLockFree(IOLock *lock)
{
    EXPECT_FALSE(lock->locked);
    delete lock;
}

inline void IOLockLock(IOLock *lock)
{
    EXPECT_FALSE(lock->locked);
    lock->locked = true;
    ++switch_test_lock_acquisitions;
    ++switch_test_active_locks;
}

inline void IOLockUnlock(IOLock *lock)
{
    EXPECT_TRUE(lock->locked);
    lock->locked = false;
    EXPECT_GT(switch_test_active_locks, 0u);
    --switch_test_active_locks;
}

inline void IOLockSleep(IOLock *lock, void *, int)
{
    EXPECT_TRUE(lock->locked);
    IOLockUnlock(lock);
    if (switch_test_on_sleep)
        switch_test_on_sleep();
    IOLockLock(lock);
}

inline void IOLockWakeup(IOLock *lock, void *, bool)
{
    EXPECT_TRUE(lock->locked);
}

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);

struct thread_call {
    thread_call_func_t fire = nullptr;
    thread_call_param_t param = nullptr;
    bool pending = false;
};

using thread_call_t = thread_call *;
inline bool switch_test_defer_worker = true;
inline thread_call_t switch_test_last_call = nullptr;

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t fire, thread_call_param_t param, int,
                                                       uint32_t)
{
    switch_test_last_call = new thread_call{fire, param, false};
    return switch_test_last_call;
}

inline bool thread_call_enter(thread_call_t call)
{
    const bool already = call->pending;
    call->pending = true;
    if (!switch_test_defer_worker) {
        call->pending = false;
        call->fire(call->param, nullptr);
    }
    return already;
}

inline bool thread_call_cancel_wait(thread_call_t call)
{
    const bool was = call->pending;
    call->pending = false;
    return was;
}

inline void thread_call_free(thread_call_t call)
{
    if (switch_test_last_call == call)
        switch_test_last_call = nullptr;
    delete call;
}

inline void switch_test_run_worker()
{
    if (switch_test_last_call && switch_test_last_call->pending) {
        switch_test_last_call->pending = false;
        switch_test_last_call->fire(switch_test_last_call->param, nullptr);
    }
}

inline void switch_test_drain_worker()
{
    while (switch_test_last_call && switch_test_last_call->pending) {
        switch_test_last_call->pending = false;
        switch_test_last_call->fire(switch_test_last_call->param, nullptr);
    }
}

struct SwitchTestSent {
    mach_port_t port;
    IOReturn result;
    std::vector<io_user_reference_t> arguments;
};

inline std::vector<SwitchTestSent> switch_test_sent;
inline std::vector<mach_port_t> switch_test_released_ports;
inline std::map<mach_port_t, int> switch_test_rights;
inline std::function<void(mach_port_t)> switch_test_on_release;

inline void switch_test_refer(OSAsyncReference64 reference, mach_port_t port, task_t)
{
    std::memset(reference, 0, sizeof(OSAsyncReference64));
    reference[0] = port;
}

class IOUserClient {
public:
    static IOReturn releaseNotificationPort(mach_port_t port)
    {
        EXPECT_GT(switch_test_rights[port], 0) << "send right count overflow";
        --switch_test_rights[port];
        switch_test_released_ports.push_back(port);
        if (switch_test_on_release)
            switch_test_on_release(port);
        return kIOReturnSuccess;
    }
};

class IOMemoryDescriptor {};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {};
