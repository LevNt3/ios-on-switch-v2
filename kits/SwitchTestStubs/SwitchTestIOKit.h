// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_IOKIT_H
#define SWITCH_TEST_STUBS_IOKIT_H

#include <algorithm>
#include <cstdint>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

class IOService;

class IOEventSource : public OSObject {
public:
    OSObject *owner = nullptr;
#ifdef SWITCH_TEST_EVENTSOURCE_DISABLED_DEFAULT
    bool enabled = false;
#else
    bool enabled = true;
#endif
    bool attached = false;

    void enable()
    {
        enabled = true;
    }

    void disable()
    {
        enabled = false;
    }
};

class IOWorkLoop : public OSObject {
public:
    using Action = IOReturn (*)(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);
    static inline IOWorkLoop *last = nullptr;
    static inline unsigned created = 0;
    static inline unsigned live = 0;
    static inline unsigned runActionCalls = 0;

    unsigned runActionCount = 0;
    unsigned inGateDepth = 0;
    int removedSources = 0;
    std::vector<IOEventSource *> sources;

    IOWorkLoop()
    {
        ++live;
    }

    ~IOWorkLoop() override
    {
        --live;
    }

    static IOWorkLoop *workLoop()
    {
        auto *wl = new IOWorkLoop;
        last = wl;
        ++created;
        return wl;
    }

    IOReturn addEventSource(IOEventSource *source)
    {
        if (source) {
            source->attached = true;
            sources.push_back(source);
        }
        return kIOReturnSuccess;
    }

    IOReturn removeEventSource(IOEventSource *source)
    {
        ++removedSources;
        if (source) {
            source->attached = false;
            sources.erase(std::remove(sources.begin(), sources.end(), source), sources.end());
        }
        return kIOReturnSuccess;
    }

    IOReturn runAction(Action action, OSObject *target, void *a0 = nullptr, void *a1 = nullptr, void *a2 = nullptr,
                       void *a3 = nullptr)
    {
        ++runActionCount;
        ++runActionCalls;
        ++inGateDepth;
        const IOReturn r = action(target, a0, a1, a2, a3);
        --inGateDepth;
        return r;
    }
};

class IOInterruptEventSource : public IOEventSource {
public:
    using Action = void (*)(OSObject *owner, IOInterruptEventSource *sender, int count);
    Action action = nullptr;
    IOService *provider = nullptr;
    bool pending = false;
    static inline std::vector<IOInterruptEventSource *> all;

    ~IOInterruptEventSource() override
    {
        all.erase(std::remove(all.begin(), all.end(), this), all.end());
    }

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

    void fire()
    {
        if (enabled && action)
            action(owner, this, 1);
    }

    void interruptOccurred()
    {
        fire();
    }

    virtual void interruptOccurred(void *, IOService *, int)
    {
#ifdef SWITCH_TEST_DEFERRED_INTERRUPT_OCCURRED
        if (enabled)
            pending = true;
#else
        if (enabled && action)
            action(owner, this, 1);
#endif
    }
};

class IOFilterInterruptEventSource : public IOInterruptEventSource {
public:
    using Filter = bool (*)(OSObject *owner, IOFilterInterruptEventSource *sender);
    Filter filter = nullptr;
    static inline uint64_t filterDelayNS = 0;

    static IOFilterInterruptEventSource *filterInterruptEventSource(OSObject *owner, Action action, Filter filter,
                                                                    IOService *provider = nullptr, int = 0)
    {
        auto *source = new IOFilterInterruptEventSource;
        source->owner = owner;
        source->action = action;
        source->filter = filter;
        source->provider = provider;
        all.push_back(source);
        return source;
    }

    void interruptOccurred(void *, IOService *, int) override
    {
        if (!enabled)
            return;
        if (filter && !filter(owner, this))
            return;
        gNow += filterDelayNS;
        if (action)
            action(owner, this, 1);
    }
};

inline void (*gAfterTimerFireHook)() = nullptr;

class IOTimerEventSource : public IOEventSource {
public:
    using Action = void (*)(OSObject *owner, IOTimerEventSource *sender);
    Action action = nullptr;
    bool armed = false;
    uint64_t deadline = 0;
    uint32_t ms = 0;
    uint32_t us = 0;
    uint32_t timeoutMs = 0;
    unsigned usArms = 0;
    uint32_t lastOptions = 0;
    uint64_t lastLeeway = 0;
    uint64_t lastIntervalUS = 0;
    uint64_t lastLeewayUS = 0;
    unsigned index = 0;
    static inline bool deferUsTimers = false;
    static inline IOTimerEventSource *last = nullptr;
    static inline std::vector<IOTimerEventSource *> all;

    ~IOTimerEventSource() override
    {
        all.erase(std::remove(all.begin(), all.end(), this), all.end());
    }

    static IOTimerEventSource *timerEventSource(OSObject *owner, Action action)
    {
        auto *source = new IOTimerEventSource;
        source->owner = owner;
        source->action = action;
        source->index = static_cast<unsigned>(all.size());
        last = source;
        all.push_back(source);
        return source;
    }

    static IOTimerEventSource *timerEventSource(uint32_t, OSObject *owner, Action action)
    {
        return timerEventSource(owner, action);
    }

    IOReturn wakeAtTime(uint64_t abs)
    {
        armed = true;
        deadline = abs;
        return kIOReturnSuccess;
    }

    IOReturn setTimeoutMS(uint32_t timeout)
    {
#ifdef SWITCH_TEST_REQUIRE_ATTACHED_TIMER
        if (!attached)
            panic("setTimeoutMS on detached timer");
#endif
        armed = true;
        ms = timeout;
        us = timeout * 1000u;
        timeoutMs = timeout;
        deadline = gNow + static_cast<uint64_t>(timeout) * 1000000ull;
        lastOptions = 0;
        lastLeeway = 0;
        lastIntervalUS = static_cast<uint64_t>(timeout) * 1000ull;
        lastLeewayUS = 0;
        return kIOReturnSuccess;
    }

    IOReturn setTimeoutUS(uint32_t timeout)
    {
        armed = true;
        ms = 0;
        us = timeout;
        ++usArms;
        deadline = gNow + static_cast<uint64_t>(timeout) * 1000ull;
        lastIntervalUS = timeout;
        lastLeewayUS = 0;
#ifdef SWITCH_TEST_AUTO_FIRE_US_TIMERS
        if (!deferUsTimers) {
            gNow += static_cast<uint64_t>(timeout) * 1000ull;
            armed = false;
            action(owner, this);
        }
#endif
        return kIOReturnSuccess;
    }

    IOReturn setTimeout(uint32_t options, uint64_t interval, uint64_t leeway)
    {
        armed = true;
        deadline = gNow + interval;
        lastOptions = options;
        lastLeeway = leeway;
        lastIntervalUS = interval / 1000ull;
        lastLeewayUS = leeway / 1000ull;
        return kIOReturnSuccess;
    }

    void cancelTimeout()
    {
        armed = false;
    }

    void fire()
    {
        if (!armed) {
#ifdef SWITCH_TEST_TIMER_SILENT_DISARMED
            return;
#else
            panic("timer fired while not armed");
#endif
        }
#ifdef SWITCH_TEST_AUTO_FIRE_US_TIMERS
        if (us && !ms)
            gNow += static_cast<uint64_t>(us) * 1000ull;
#endif
        armed = false;
        action(owner, this);
        if (gAfterTimerFireHook)
            gAfterTimerFireHook();
    }
};

#endif  // SWITCH_TEST_STUBS_IOKIT_H
