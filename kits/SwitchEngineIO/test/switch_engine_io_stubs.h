// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include <mach/port.h>

#include "kits/SwitchTestStubs/SwitchTestTypes.h"

using io_user_reference_t = uint64_t;
using OSAsyncReference64 = io_user_reference_t[8];

class OSDictionary;
class IOMemoryDescriptor;

constexpr int THREAD_CALL_PRIORITY_KERNEL = 0;
constexpr uint32_t THREAD_CALL_OPTIONS_ONCE = 1;

inline void IOLog(const char *, ...)
{}

struct IOLock {
    bool locked = false;
};

inline uint32_t gActiveLocks = 0;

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
    ++gActiveLocks;
}

inline void IOLockUnlock(IOLock *lock)
{
    EXPECT_TRUE(lock->locked);
    lock->locked = false;
    --gActiveLocks;
}

inline void IOLockSleep(IOLock *lock, void *, int)
{
    EXPECT_TRUE(lock->locked);
}

inline void IOLockWakeup(IOLock *, void *, bool)
{}

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);

struct FakeThreadCall {
    thread_call_func_t fn = nullptr;
    thread_call_param_t param = nullptr;
    bool pending = false;
};

using thread_call_t = FakeThreadCall *;
inline thread_call_t gLastCall = nullptr;

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t fn, thread_call_param_t param, int, uint32_t)
{
    gLastCall = new FakeThreadCall{fn, param, false};
    return gLastCall;
}

inline bool thread_call_enter(thread_call_t call)
{
    const bool was = call->pending;
    call->pending = true;
    return was;
}

inline bool thread_call_cancel_wait(thread_call_t call)
{
    const bool was = call->pending;
    call->pending = false;
    return was;
}

inline void thread_call_free(thread_call_t call)
{
    if (gLastCall == call)
        gLastCall = nullptr;
    delete call;
}

inline void runPendingWorker()
{
    while (gLastCall && gLastCall->pending) {
        gLastCall->pending = false;
        gLastCall->fn(gLastCall->param, nullptr);
    }
}

struct IOExternalMethodArguments {
    uint32_t scalarInputCount = 0;
    uint32_t scalarOutputCount = 0;
    const void *structureInput = nullptr;
    uint32_t structureInputSize = 0;
    IOMemoryDescriptor *structureInputDescriptor = nullptr;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr;
};

inline std::vector<mach_port_t> gReleasedPorts;

class IOService {
public:
    bool attachOk = true;
    bool startOk = true;
    int attaches = 0;
    int detaches = 0;
    int starts = 0;
    int registers = 0;
    int releases = 0;

    virtual ~IOService() = default;

    bool attach(IOService *)
    {
        ++attaches;
        return attachOk;
    }

    void detach(IOService *)
    {
        ++detaches;
    }

    bool start(IOService *)
    {
        ++starts;
        return startOk;
    }

    void registerService()
    {
        ++registers;
    }

    virtual void release()
    {
        ++releases;
    }
};

class IOUserClient : public IOService {
public:
    static IOReturn releaseNotificationPort(mach_port_t port)
    {
        gReleasedPorts.push_back(port);
        return kIOReturnSuccess;
    }
};
