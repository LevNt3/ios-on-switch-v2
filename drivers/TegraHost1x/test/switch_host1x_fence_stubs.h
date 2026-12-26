// SPDX-License-Identifier: BSD-2-Clause-Patent
// The kernel as TegraHost1x.cpp and SwitchHost1xFence.cpp see it, for the fence test: a sleep runs the test's hook in
// place of the scheduler, the hand-off source and the bound timer record what they were asked to do.
#pragma once
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

using IOReturn = int;
using IOOptionBits = uint32_t;
using event_t = void *;
using wait_result_t = int;
using thread_continue_t = void (*)(void *, wait_result_t);
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOOptionBits kIOMapWriteCombineCache = 0x400;
constexpr int THREAD_UNINT = 0, THREAD_WAITING = -1, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1;
constexpr thread_continue_t THREAD_CONTINUE_NULL = nullptr;
constexpr uint32_t kMicrosecondScale = 1000, kMillisecondScale = 1000000;
constexpr uint64_t NSEC_PER_USEC = 1000, NSEC_PER_MSEC = 1000000;
constexpr size_t PAGE_SIZE = 16384;

// Simple locks held: XNU panics on a mutex, sleep or allocation then ("with preemption disabled"); those stubs throw.
inline int switch_test_preemption_off;

inline void switch_test_may_block(const char *what)
{
    if (switch_test_preemption_off)
        throw std::runtime_error(std::string(what) + " with preemption disabled");
}

struct IOLock {
    bool held;
};

inline IOLock *IOLockAlloc()
{
    switch_test_may_block("IOLockAlloc");
    return new IOLock{};
}

inline void IOLockFree(IOLock *lock)
{
    delete lock;
}

inline void IOLockLock(IOLock *lock)
{
    switch_test_may_block("IOLockLock");
    if (lock->held)
        throw std::runtime_error("lock taken twice");
    lock->held = true;
}

inline void IOLockUnlock(IOLock *lock)
{
    lock->held = false;
}

// held: the filter's lock; disabled: taken by thread code (interrupts off), which the filter never is.
struct IOSimpleLock {
    bool held, disabled;
};

using IOInterruptState = bool;

inline IOSimpleLock *IOSimpleLockAlloc()
{
    switch_test_may_block("IOSimpleLockAlloc");
    return new IOSimpleLock{};
}

inline void IOSimpleLockFree(IOSimpleLock *lock)
{
    delete lock;
}

inline void IOSimpleLockLock(IOSimpleLock *lock)
{
    if (lock->held)
        throw std::runtime_error("simple lock taken twice");
    lock->held = true;
    ++switch_test_preemption_off;
}

inline void IOSimpleLockUnlock(IOSimpleLock *lock)
{
    lock->held = false;
    --switch_test_preemption_off;
}

inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    IOSimpleLockLock(lock);
    lock->disabled = true;
    return true;
}

inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState)
{
    lock->disabled = false;
    IOSimpleLockUnlock(lock);
}

inline uint32_t switch_test_wakeups;
inline uint64_t switch_test_wait_deadline;
inline event_t switch_test_wait_event;

inline void IOLockWakeup(IOLock *, void *, bool)
{
    ++switch_test_wakeups;
}

inline void thread_wakeup(event_t)
{
    switch_test_may_block("thread_wakeup");
    ++switch_test_wakeups;
}

// Called with the lock released and the deadline: returns THREAD_AWAKENED or THREAD_TIMED_OUT.
inline std::function<int(uint64_t deadline)> switch_test_sleep;

inline wait_result_t assert_wait_deadline(event_t event, int, uint64_t deadline)
{
    switch_test_wait_event = event;
    switch_test_wait_deadline = deadline;
    return THREAD_WAITING;
}

inline wait_result_t thread_block(thread_continue_t)
{
    switch_test_may_block("thread_block");
    if (!switch_test_sleep)
        throw std::runtime_error("unexpected sleep");
    return switch_test_sleep(switch_test_wait_deadline);
}

inline int IOLockSleepDeadline(IOLock *lock, void *, uint64_t deadline, int)
{
    switch_test_may_block("IOLockSleepDeadline");
    if (!switch_test_sleep)
        throw std::runtime_error("unexpected sleep");
    lock->held = false;
    const int result = switch_test_sleep(deadline);
    lock->held = true;
    return result;
}

inline int IOLockSleep(IOLock *lock, void *event, int interruptible)
{
    return IOLockSleepDeadline(lock, event, 0, interruptible);
}

// Every IOLog line, for the tests that read them.
inline std::vector<std::string> switch_test_iolog;

inline void IOLog(const char *format, ...)
{
    switch_test_may_block("IOLog");
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    switch_test_iolog.emplace_back(text);
}

inline void IODelay(unsigned)
{}

#define IONew(type, count)             new (std::nothrow) type[count]
#define IONewZero(type, count)         new (std::nothrow) type[count]()
#define IODelete(pointer, type, count) delete[] (pointer)

[[noreturn]] inline void panic(const char *format, ...)
{
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    throw std::runtime_error(text);
}

inline uint64_t switch_test_now;

inline uint64_t mach_absolute_time()
{
    return switch_test_now;
}

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = switch_test_now + uint64_t(interval) * scale;
}

inline void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *out)
{
    *out = nanoseconds;
}

class OSObject {
public:
    void release()
    {}
};

class IOService : public OSObject {};

class IOBufferMemoryDescriptor : public OSObject {};

inline uint32_t switch_test_kicks;

class IOInterruptEventSource : public OSObject {
public:
    using Action = void (*)(OSObject *, IOInterruptEventSource *, int);

    static IOInterruptEventSource *interruptEventSource(OSObject *, Action, IOService * = nullptr, int = 0)
    {
        return new IOInterruptEventSource;
    }

    void enable()
    {
        enabled = true;
    }

    void disable()
    {
        enabled = false;
    }

    void interruptOccurred(void *, IOService *, int)
    {
        ++switch_test_kicks;
    }

    Action action = nullptr;
    bool enabled = false;
};

class IOFilterInterruptEventSource : public IOInterruptEventSource {
public:
    using Filter = bool (*)(OSObject *, IOFilterInterruptEventSource *);

    static IOFilterInterruptEventSource *filterInterruptEventSource(OSObject *, Action action, Filter filter,
                                                                    IOService *, int)
    {
        auto *source = new IOFilterInterruptEventSource;
        source->action = action;
        source->filter = filter;
        made().push_back(source);
        return source;
    }

    // Every source made, in order: the syncpoint line's first, then the general interrupt's.
    static std::vector<IOFilterInterruptEventSource *> &made()
    {
        static std::vector<IOFilterInterruptEventSource *> sources;
        return sources;
    }

    Filter filter = nullptr;
};

class IOWorkLoop : public OSObject {
public:
    static IOWorkLoop *workLoop()
    {
        static IOWorkLoop loop;
        return &loop;
    }

    IOReturn addEventSource(IOInterruptEventSource *)
    {
        return kIOReturnSuccess;
    }

    IOReturn removeEventSource(IOInterruptEventSource *)
    {
        return kIOReturnSuccess;
    }

    using Action = IOReturn (*)(OSObject *, void *, void *, void *, void *);

    IOReturn runAction(Action action, OSObject *target, void *arg0 = nullptr, void *arg1 = nullptr,
                       void *arg2 = nullptr, void *arg3 = nullptr)
    {
        return action(target, arg0, arg1, arg2, arg3);
    }
};

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
constexpr int THREAD_CALL_PRIORITY_KERNEL = 0, THREAD_CALL_OPTIONS_ONCE = 1;

// Each call made: host1x's bound timer, which is the one entered delayed, and an engine's cancellation, which the test
// runs once it was entered.
struct thread_call {
    thread_call_func_t fire;
    thread_call_param_t param;
    uint32_t entered;
};

using thread_call_t = thread_call *;
inline thread_call_func_t switch_test_bounds;
inline uint64_t switch_test_bounds_at;

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t function, thread_call_param_t param, int, int)
{
    return new thread_call{function, param, 0};
}

inline uint32_t switch_test_bounds_cancels;
inline uint32_t switch_test_bounds_cancel_waits;

inline bool thread_call_enter_delayed(thread_call_t call, uint64_t deadline)
{
    switch_test_may_block("thread_call_enter_delayed");
    switch_test_bounds = call->fire;
    switch_test_bounds_at = deadline;
    return false;
}

inline bool thread_call_cancel(thread_call_t)
{
    switch_test_may_block("thread_call_cancel");
    ++switch_test_bounds_cancels;
    switch_test_bounds_at = 0;
    return true;
}

inline bool thread_call_cancel_wait(thread_call_t)
{
    switch_test_may_block("thread_call_cancel_wait");
    ++switch_test_bounds_cancel_waits;
    switch_test_bounds_at = 0;
    return true;
}

inline void thread_call_free(thread_call_t call)
{
    switch_test_may_block("thread_call_free");
    delete call;
}

inline bool thread_call_enter(thread_call_t call)
{
    switch_test_may_block("thread_call_enter");
    ++call->entered;
    return false;
}

// DEBUG builds of SwitchHost1xChannels.cpp write their stats line here.
inline std::string switch_test_log;
#define OS_LOG_DEFAULT         nullptr
#define os_log(log, ...)       switch_test_os_log(__VA_ARGS__)
#define os_log_error(log, ...) switch_test_os_log(__VA_ARGS__)

inline void switch_test_os_log(const char *format, ...)
{
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    switch_test_log = text;
}

inline void absolutetime_to_nanoseconds(uint64_t absolute, uint64_t *out)
{
    *out = absolute;
}
