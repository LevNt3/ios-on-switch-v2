// Host stand-ins for the kernel interfaces drivers/SwitchBattery/SwitchBattery.cpp and drivers/SwitchUSB/SwitchPD.cpp
// use (IOKit, IOPMPowerSource, OSDictionary and friends, IOLock, os_log, mach time), for switch_charging_test.cpp.
// BUILD.bazel points <IOKit/...>, <libkern/...> and <os/log.h> here (host_shims) and compiles each driver as its own
// translation unit. A work loop runs actions at once on the caller's thread; timers keep a deadline on a fake clock
// that the test advances; interrupt sources are fired by the test. A stand-in used wrongly (a lock released that is
// not held, a detach from another provider, a timer fired that is not armed) panics: the scenario fails.
#ifndef SWITCH_TEST_SWITCH_CHARGING_STUBS_H
#define SWITCH_TEST_SWITCH_CHARGING_STUBS_H
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t deadline, int inter)
{
    (void)IOLockSleep(lock, event, inter);
    if (gNow >= deadline)
        return THREAD_TIMED_OUT;
    gNow = deadline;
    return THREAD_TIMED_OUT;
}

inline bool gEmcBatteryBoostAllowed = true;
inline unsigned gEmcBatteryBoostCalls = 0;

extern "C" inline void switch_emc_set_battery_boost_allowed(bool allowed)
{
    gEmcBatteryBoostAllowed = allowed;
    ++gEmcBatteryBoostCalls;
}

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
constexpr unsigned THREAD_CALL_PRIORITY_KERNEL = 0;
constexpr unsigned THREAD_CALL_OPTIONS_ONCE = 1u;

struct thread_call {
    thread_call_func_t fn = nullptr;
    thread_call_param_t p0 = nullptr;
    bool pending = false;
};

using thread_call_t = thread_call *;
inline std::vector<thread_call *> gThreadCalls;

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t fn, thread_call_param_t p0, unsigned,
                                                       unsigned)
{
    auto *c = new thread_call{fn, p0, false};
    gThreadCalls.push_back(c);
    return c;
}

inline bool thread_call_enter(thread_call_t call)
{
    if (!call)
        return false;
    const bool was = call->pending;
    call->pending = true;
    return was;
}

inline bool thread_call_cancel(thread_call_t call)
{
    if (!call)
        return false;
    const bool was = call->pending;
    call->pending = false;
    return was;
}

inline bool thread_call_cancel_wait(thread_call_t call)
{
    return thread_call_cancel(call);
}

inline bool thread_call_free(thread_call_t call)
{
    if (!call)
        return true;
    gThreadCalls.erase(std::remove(gThreadCalls.begin(), gThreadCalls.end(), call), gThreadCalls.end());
    delete call;
    return true;
}

class IOWorkLoop;
class IOService;

typedef IOReturn (*IOServiceInterestHandler)(void *target, void *refCon, UInt32 messageType, IOService *provider,
                                             void *messageArgument, vm_size_t argSize);

class IONotifier : public OSObject {
public:
    void remove()
    {}
};

struct StubPowerInterest {
    IOServiceInterestHandler handler;
    void *target;
};

inline std::vector<StubPowerInterest> gPowerInterests;

inline void stubSystemPowerMessage(UInt32 type)
{
    for (const StubPowerInterest &interest : gPowerInterests)
        interest.handler(interest.target, nullptr, type, nullptr, nullptr, 0);
}

inline IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler handler, void *target, void * = nullptr)
{
    static IONotifier notifier;
    gPowerInterests.push_back({handler, target});
    return &notifier;
}

class IOService : public OSObject {
public:
    IOService *getPMRootDomain()
    {
        return this;
    }

    virtual IOWorkLoop *getWorkLoop() const
    {
        return nullptr;
    }

    virtual IOReturn setProperties(OSObject *)
    {
        return kIOReturnUnsupported;
    }

    IOService *provider = nullptr;
    bool registered = false;
    std::string name;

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
    {
        auto &all = published();
        all.erase(std::remove(all.begin(), all.end(), this), all.end());
    }

    bool attach(IOService *to)
    {
        provider = to;
        retain();
        return true;
    }

    void detach(IOService *from)
    {
        if (provider != from)
            throw Panic("detach from a provider not attached to");
        provider = nullptr;
        release();
    }

    void registerService()
    {
        registered = true;
        published().push_back(this);
    }

    // Every registered service, in order, for the tests to find what a driver published.
    static std::vector<IOService *> &published()
    {
        static std::vector<IOService *> all;
        return all;
    }

    std::map<std::string, OSObject *> properties;  // retained, as the registry does

    bool setProperty(const char *key, OSObject *value)
    {
        value->retain();
        auto &slot = properties[key];
        if (slot)
            slot->release();
        slot = value;
        return true;
    }

    OSObject *getProperty(const char *key) const
    {
        auto it = properties.find(key);
        return it == properties.end() ? nullptr : it->second;
    }

    void setName(const char *n)
    {
        name = n;
    }

    static IOService *getResourceService()
    {
        static IOService *resources = new IOService;
        return resources;
    }
};

// IOPMPowerSource: the properties land in `ps` (numbers) and `psDicts` (the adapter details).
#define kIOPMFullyChargedKey                "FullyCharged"
#define kIOPMPSBatteryTemperatureKey        "Temperature"
#define kIOPMPSDesignCapacityKey            "DesignCapacity"
#define kIOPMPSSerialKey                    "Serial"
#define kIOPMPSAdapterDetailsKey            "AdapterDetails"
#define kIOPMPSAdapterDetailsFamilyKey      "FamilyCode"
#define kIOPMPSAdapterDetailsWattsKey       "Watts"
#define kIOPMPSAdapterDetailsVoltage        "AdapterVoltage"
#define kIOPMPSAdapterDetailsAmperageKey    "Current"
#define kIOPMPSAdapterDetailsDescriptionKey "Description"
constexpr int kIOPSFamilyCodeDisconnected = 0;
constexpr int kIOPSFamilyCodeUSBHost = (int)0xe0004000;
constexpr int kIOPSFamilyCodeUSBChargingPort = (int)0xe0004006;
constexpr int kIOPSFamilyCodeUSBCPD = (int)0xe000400a;

class IOPMPowerSource : public IOService {
public:
    std::map<std::string, long long> ps;
    std::map<std::string, std::string> strings;
    OSDictionary adapter;
    std::map<std::string, OSDictionary> dicts;  // every dictionary property by key (AdapterDetails, ChargerData)
    bool charging = false, external = false;
    unsigned capacity = 0, updates = 0;

    bool start(IOService *) override
    {
        return true;
    }

    void setBatteryInstalled(bool)
    {}

    void setExternalConnected(bool v)
    {
        external = v;
    }

    void setExternalChargeCapable(bool)
    {}

    void setIsCharging(bool v)
    {
        charging = v;
    }

    void setAtCriticalLevel(bool)
    {}

    void setCurrentCapacity(unsigned v)
    {
        capacity = v;
    }

    void setMaxCapacity(unsigned)
    {}

    void setVoltage(unsigned v)
    {
        ps["Voltage"] = v;
    }

    // The published booleans by their IOPMPowerSource keys, as powerd reads them.
    long long isChargingKey() const
    {
        return charging;
    }

    void setAmperage(int v)
    {
        ps["Amperage"] = v;
    }

    void setCycleCount(unsigned v)
    {
        ps["CycleCount"] = v;
    }

    void setPSProperty(const OSSymbol *key, OSObject *value)
    {
        if (auto *n = dynamic_cast<OSNumber *>(value))
            ps[key->text] = (long long)(int32_t)n->value;
        if (auto *b = dynamic_cast<OSBoolean *>(value))
            ps[key->text] = b->value;
        if (auto *t = dynamic_cast<OSString *>(value))
            strings[key->text] = t->text;
        if (auto *d = dynamic_cast<OSDictionary *>(value)) {
            dicts[key->text] = *d;
            if (key->text == kIOPMPSAdapterDetailsKey)
                adapter = *d;
        }
    }

    void updateStatus()
    {
        ++updates;
    }
};

#define SWITCH_TEST_DEFERRED_INTERRUPT_OCCURRED 1
#include "kits/SwitchTestStubs/SwitchTestIOKit.h"

inline const bool gInitChargingTimerHook = [] {
    gAfterTimerFireHook = [] {
        if (gAsyncDrainHook && !gAsyncDraining) {
            gAsyncDraining = true;
            gAsyncDrainHook();
            gAsyncDraining = false;
        }
    };
    return true;
}();
#endif
