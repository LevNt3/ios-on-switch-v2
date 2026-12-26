// Host stand-ins for the kernel interfaces drivers/SwitchTouch/SwitchTouch.cpp and drivers/TegraI2C/TegraI2C.cpp use
// (IOKit event sources and work loops, IOLock sleep/wakeup, os_log, mach time), for tests/switch_touch_harness.cpp.
// test_switch_touch.py points <IOKit/...>, <kern/clock.h>, <os/log.h>, <pexpert/pexpert.h> and <libkern/OSAtomic.h>
// here. Each driver is its own translation unit (both have an anonymous-namespace kBus), so everything here is inline.
//
// One thread plays every kernel thread: the harness's event queue (gSchedule) runs model events, interrupt actions and
// wake-ups in time order. Time is a fake clock in nanoseconds (mach ticks are nanoseconds here). A thread that sleeps
// (IOLockSleepDeadline, IOSleep, IODelay) runs the queue until it is woken or its time is up, so the I2C controller's
// interrupt actions run nested inside the touch work loop's wait, as they would on the I2C work loop's own thread.
#ifndef SWITCH_TEST_SWITCH_TOUCH_STUBS_H
#define SWITCH_TEST_SWITCH_TOUCH_STUBS_H
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#define SWITCH_TEST_CUSTOM_DELAY 1
#define SWITCH_TEST_CUSTOM_LOCK_SLEEP 1
#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

// The harness's scheduler: runs `what` at `when` (never before gNow). gRunUntil runs every event due by `until` in time
// order and leaves gNow there; it returns early (true) once `stop` says so.
inline std::multimap<uint64_t, std::function<void()>> gQueue;

inline void gSchedule(uint64_t when, std::function<void()> what)
{
    gQueue.emplace(when < gNow ? gNow : when, std::move(what));
}

inline std::function<void()> gAfterEvent;  // the harness's line checks after each event (interrupt delivery)

inline bool gRunUntil(uint64_t until, const std::function<bool()> &stop = nullptr)
{
    for (;;) {
        if (gAfterEvent)
            gAfterEvent();  // a register write may have raised a line since the last event
        if (stop && stop())
            return true;
        auto first = gQueue.begin();
        if (first == gQueue.end() || first->first > until)
            break;
        gNow = first->first;
        auto what = std::move(first->second);
        gQueue.erase(first);
        what();
        if (gAfterEvent)
            gAfterEvent();
    }
    if (until > gNow)
        gNow = until;
    return stop && stop();
}

inline void IODelay(unsigned us)
{
    gRunUntil(gNow + us * 1000ull);
}

inline void IOSleep(unsigned ms)
{
    gRunUntil(gNow + ms * 1000000ull);
}

inline bool PE_parse_boot_argn(const char *, void *, int)
{
    return false;
}

inline bool PE_parse_boot_arg_str(const char *, char *, int)
{
    return false;
}

class IOService : public OSObject {
public:
    IOService *provider = nullptr;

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

    void free() override
    {}

    bool attach(IOService *to)
    {
        provider = to;
        retain();
        return true;
    }

    static IOService *getResourceService()
    {
        static IOService *resources = new IOService;
        return resources;
    }
};

class IOEventSource;
inline std::function<void(IOEventSource *)> gOnEventSourceEnabled;

class IOEventSource : public OSObject {
public:
    OSObject *owner = nullptr;
    bool enabled = false;

    virtual void enable()
    {
        enabled = true;
        if (gOnEventSourceEnabled)
            gOnEventSourceEnabled(this);
    }

    virtual void disable()
    {
        enabled = false;
    }
};

class IOWorkLoop : public OSObject {
public:
    typedef IOReturn (*Action)(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);
    static inline IOWorkLoop *last = nullptr;
    static inline unsigned created = 0;

    static IOWorkLoop *workLoop()
    {
        auto *wl = new IOWorkLoop;
        last = wl;
        ++created;
        return wl;
    }

    IOReturn addEventSource(IOEventSource *)
    {
        return kIOReturnSuccess;
    }

    IOReturn removeEventSource(IOEventSource *)
    {
        return kIOReturnSuccess;
    }

    IOReturn runAction(Action action, OSObject *target, void *a0 = nullptr, void *a1 = nullptr, void *a2 = nullptr,
                       void *a3 = nullptr)
    {
        return action(target, a0, a1, a2, a3);
    }

    void *getThread() const
    {
        return nullptr;
    }
};

// Interrupt event sources. A source with a provider is a level line the harness delivers (its own line checks, after
// the work loop's latency); a provider-less one is software-triggered: interruptOccurred() runs its action on the work
// loop gWorkLoopUs later, as IOInterruptEventSource::normalInterruptOccurred's signal would.
inline uint64_t gWorkLoopNs = 40000;  // primary interrupt to work-loop action (r7z display stats: fe-late 35-47 us)

class IOInterruptEventSource : public IOEventSource {
public:
    typedef void (*Action)(OSObject *owner, IOInterruptEventSource *sender, int count);
    Action action = nullptr;
    IOService *provider = nullptr;
    unsigned actions = 0;
    static inline std::vector<IOInterruptEventSource *> all;

    static IOInterruptEventSource *interruptEventSource(OSObject *owner, Action action, IOService *provider = nullptr,
                                                        int = 0)
    {
        auto *source = new IOInterruptEventSource;
        source->owner = owner;
        source->action = action;
        source->provider = provider;
        all.push_back(source);
        return source;
    }

    void run()
    {
        ++actions;
        action(owner, this, 1);
    }

    void interruptOccurred(void *, IOService *, int)
    {
        gSchedule(gNow + gWorkLoopNs, [this] {
            if (enabled)
                run();
        });
    }
};

class IOFilterInterruptEventSource : public IOInterruptEventSource {
public:
    typedef bool (*Filter)(OSObject *owner, IOFilterInterruptEventSource *sender);
    Filter filter = nullptr;
    static inline std::vector<IOFilterInterruptEventSource *> filters;

    static IOFilterInterruptEventSource *filterInterruptEventSource(OSObject *owner, Action action, Filter filter,
                                                                    IOService *provider = nullptr, int = 0)
    {
        auto *source = new IOFilterInterruptEventSource;
        source->owner = owner;
        source->action = action;
        source->filter = filter;
        source->provider = provider;
        filters.push_back(source);
        return source;
    }
};

class IOTimerEventSource : public IOEventSource {
public:
    typedef void (*Action)(OSObject *owner, IOTimerEventSource *sender);
    Action action = nullptr;
    bool armed = false;
    uint32_t ms = 0;
    static inline IOTimerEventSource *last = nullptr;

    static IOTimerEventSource *timerEventSource(OSObject *owner, Action action)
    {
        auto *source = new IOTimerEventSource;
        source->owner = owner;
        source->action = action;
        last = source;
        return source;
    }

    IOReturn setTimeoutMS(uint32_t timeout)
    {
        armed = true;
        ms = timeout;
        return kIOReturnSuccess;
    }

    void cancelTimeout()
    {
        armed = false;
    }
};

// --- Locks ------------------------------------------------------------------------------------------------------
// A non-recursive lock (a second holder fails the test). Sleep releases it while the queue runs; a wakeup reaches the
// sleeper gWakeNs later (the scheduler's thread wake).
typedef void *thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define THREAD_CONTINUE_NULL static_cast<thread_continue_t>(nullptr)
constexpr wait_result_t THREAD_WAITING = -1;

inline uint64_t gWakeNs = 30000;

inline std::map<void *, uint64_t> gWakeups;  // event -> when its sleeper runs again
inline event_t gWaitEvent = nullptr;
inline uint64_t gWaitDeadline = 0;

inline thread_t current_thread()
{
    return nullptr;
}

inline wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t, uint64_t deadline)
{
    gWaitEvent = event;
    gWaitDeadline = deadline;
    gWakeups.erase(event);
    return THREAD_WAITING;
}

inline void clear_wait(thread_t, wait_result_t)
{
    gWaitEvent = nullptr;
}

inline void thread_wakeup(event_t event)
{
    gWakeups[event] = gNow + gWakeNs;
    gSchedule(gNow + gWakeNs, [] {});
}

inline wait_result_t thread_block(thread_continue_t)
{
    event_t event = gWaitEvent;
    const uint64_t deadline = gWaitDeadline;
    gWaitEvent = nullptr;
    const bool woken = gRunUntil(deadline, [event] {
        const auto it = gWakeups.find(event);
        return it != gWakeups.end() && it->second <= gNow;
    });
    if (woken)
        gWakeups.erase(event);
    return woken ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

inline void IOLockWakeup(IOLock *, void *event, bool)
{
    gWakeups[event] = gNow + gWakeNs;
    gSchedule(gNow + gWakeNs, [] {});  // the sleeper's turn is an event of its own
}

inline int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t deadline, uint32_t)
{
    IOLockUnlock(lock);
    gWakeups.erase(event);
    const bool woken = gRunUntil(deadline, [event] {
        const auto it = gWakeups.find(event);
        return it != gWakeups.end() && it->second <= gNow;
    });
    if (woken)
        gWakeups.erase(event);
    IOLockLock(lock);
    return woken ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

// --- Thread calls (<kern/thread_call.h>) ----------------------------------------------------------------------------
typedef int kern_return_t;
typedef int thread_policy_flavor_t;
typedef int *thread_policy_t;
typedef uint32_t mach_msg_type_number_t;

struct thread_precedence_policy_data_t {
    int importance;
};

enum {
    THREAD_PRECEDENCE_POLICY = 3,
    THREAD_PRECEDENCE_POLICY_COUNT = 1,
};

inline void thread_set_thread_name(thread_t, const char *)
{}

extern "C" inline kern_return_t thread_policy_set(thread_t, thread_policy_flavor_t, thread_policy_t,
                                                  mach_msg_type_number_t)
{
    return 0;
}

typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t param0, thread_call_param_t param1);

enum {
    THREAD_CALL_PRIORITY_HIGH = 0,
    THREAD_CALL_PRIORITY_KERNEL = 1,
    THREAD_CALL_PRIORITY_USER = 2,
    THREAD_CALL_PRIORITY_LOW = 3,
    THREAD_CALL_PRIORITY_KERNEL_HIGH = 4,
};

enum {
    THREAD_CALL_OPTIONS_ONCE = 0x1,
};

struct StubThreadCall {
    thread_call_func_t fn = nullptr;
    thread_call_param_t param0 = nullptr;
    uint64_t token = 0;
    bool pending = false;
    bool running = false;
    bool rearm = false;
};

typedef StubThreadCall *thread_call_t;

inline uint64_t gThreadCallDelayNs = 0;

inline void stubScheduleThreadCall(thread_call_t call)
{
    call->pending = true;
    const uint64_t tok = ++call->token;
    gSchedule(gNow + gThreadCallDelayNs, [call, tok] {
        if (!call->pending || call->token != tok)
            return;
        call->pending = false;
        call->running = true;
        call->fn(call->param0, nullptr);
        call->running = false;
        if (call->rearm) {
            call->rearm = false;
            stubScheduleThreadCall(call);
        }
    });
}

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t fn, thread_call_param_t param0, int, uint32_t)
{
    auto *tc = new StubThreadCall;
    tc->fn = fn;
    tc->param0 = param0;
    return tc;
}

inline boolean_t thread_call_enter(thread_call_t call)
{
    if (!call)
        return 0;
    const boolean_t wasPending = call->pending ? 1 : 0;
    if (call->running) {
        call->rearm = true;
        return wasPending;
    }
    stubScheduleThreadCall(call);
    return wasPending;
}

inline boolean_t thread_call_cancel_wait(thread_call_t call)
{
    if (!call)
        return 0;
    const boolean_t wasPending = call->pending ? 1 : 0;
    ++call->token;
    call->pending = false;
    call->rearm = false;
    return wasPending;
}

inline boolean_t thread_call_free(thread_call_t call)
{
    delete call;
    return 1;
}
#endif
