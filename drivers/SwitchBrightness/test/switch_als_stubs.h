// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal host stubs for testing drivers/SwitchBrightness/SwitchALS.cpp directly.
#ifndef SWITCH_TEST_SWITCH_ALS_STUBS_H
#define SWITCH_TEST_SWITCH_ALS_STUBS_H
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define SWITCH_TEST_UNCHECKED_LOCKS 1
#define SWITCH_TEST_CUSTOM_LOCK_SLEEP 1
#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline uint64_t &gNowNS = gNow;

inline int IOLockSleep(IOLock *, void *, int)
{
    return 0;
}

inline int (*gOnLockSleepDeadline)(IOLock *, void *, uint64_t) = nullptr;

inline int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t deadline, int)
{
    if (gOnLockSleepDeadline) {
        lock->held = false;
        const int result = gOnLockSleepDeadline(lock, event, deadline);
        lock->held = true;
        return result;
    }
    return THREAD_TIMED_OUT;
}

inline void IOLockWakeup(IOLock *, void *, bool)
{}

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
constexpr int THREAD_CALL_PRIORITY_KERNEL = 0;
constexpr int THREAD_CALL_OPTIONS_ONCE = 1;

struct ThreadCallStub {
    thread_call_func_t func = nullptr;
    thread_call_param_t param0 = nullptr;
    bool queued = false;
};

using thread_call_t = ThreadCallStub *;
inline bool gDeferThreadCalls = false;
inline std::vector<ThreadCallStub *> gPendingThreadCalls;
inline unsigned gThreadCallCancelWaitCalls = 0;

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t func, thread_call_param_t param0, int, int)
{
    auto *call = new ThreadCallStub;
    call->func = func;
    call->param0 = param0;
    return call;
}

inline bool thread_call_enter(thread_call_t call)
{
    if (!call)
        return false;
    if (gDeferThreadCalls) {
        if (call->queued)
            return true;
        call->queued = true;
        gPendingThreadCalls.push_back(call);
        return false;
    }
    call->func(call->param0, nullptr);
    return false;
}

inline bool thread_call_cancel_wait(thread_call_t call)
{
    ++gThreadCallCancelWaitCalls;
    if (!call || !call->queued)
        return false;
    call->queued = false;
    for (auto it = gPendingThreadCalls.begin(); it != gPendingThreadCalls.end(); ++it) {
        if (*it == call) {
            gPendingThreadCalls.erase(it);
            break;
        }
    }
    return true;
}

inline void thread_call_free(thread_call_t call)
{
    delete call;
}

inline std::vector<std::string> gLogs;

inline void IOLog(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}

[[noreturn]] inline void panic(const char *msg, ...)
{
    std::fprintf(stderr, "PANIC: %s\n", msg);
    std::abort();
}

struct FakeHIDEvent {
    uintptr_t *vtable;
    void *pad;
    void *data;
    uint32_t type = 0;
    uint64_t timestamp = 0;
    int32_t level = -1;
    int32_t ch0 = -1;
    int32_t ch1 = -1;
    int refs = 1;
};

static_assert(offsetof(FakeHIDEvent, data) == 0x10, "SwitchALS checks _data at +0x10");

struct OSMetaClass {
    static inline unsigned allocs = 0;
    static inline std::vector<FakeHIDEvent *> live;
    static inline uintptr_t eventVtable[32] = {};

    static OSObject *allocClassWithName(const char *name);
};

class IOService : public OSObject {
public:
    virtual bool init()
    {
        return true;
    }

    virtual bool start(IOService *)
    {
        return true;
    }

    virtual void stop(IOService *)
    {}

    bool attach(IOService *)
    {
        retain();
        return true;
    }

    void detach(IOService *)
    {
        release();
    }

    void registerService()
    {}

    static IOService *getResourceService()
    {
        static IOService *res = new IOService;
        return res;
    }
};

#define SWITCH_TEST_TIMER_SILENT_DISARMED 1
#include "kits/SwitchTestStubs/SwitchTestIOKit.h"

#endif
