// Host stand-ins for the kernel interfaces drivers/SwitchMotion/SwitchMotion.cpp uses (IOKit, os_log, mach time), for
// switch_motion_test.cpp. BUILD.bazel points <IOKit/...> and <os/log.h> here (host_shims). The work loop runs
// everything at once on the caller's thread; time is a fake clock that IOSleep and IODelay advance. A stand-in used
// wrongly (a detach from another provider, a timer fired that is not armed) panics: the scenario fails.
#ifndef SWITCH_TEST_SWITCH_MOTION_STUBS_H
#define SWITCH_TEST_SWITCH_MOTION_STUBS_H
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#define SWITCH_TEST_UNCHECKED_LOCKS 1
#define SWITCH_TEST_CUSTOM_LOCK_SLEEP 1
#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline std::function<void()> gOnLockSleep;
inline unsigned gLockWakeups = 0;
inline unsigned gLockSleepTimeouts = 0;

inline void IOLockWakeup(IOLock *, void *, bool)
{
    ++gLockWakeups;
}

inline int IOLockSleepDeadline(IOLock *lock, void *, uint64_t, uint32_t)
{
    if (gOnLockSleep) {
        const unsigned before = gLockWakeups;
        auto cb = gOnLockSleep;
        gOnLockSleep = nullptr;
        IOLockUnlock(lock);
        cb();
        IOLockLock(lock);
        if (gLockWakeups != before)
            return THREAD_AWAKENED;
    }
    ++gLockSleepTimeouts;
    return THREAD_TIMED_OUT;
}

class IOService : public OSObject {
public:
    IOService *provider = nullptr;
    bool registered = false;
    std::string imu;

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
    }

    virtual bool serializeProperties(OSSerialize *) const
    {
        return true;
    }

    OSDictionary *dictionaryWithProperties() const
    {
        return new OSDictionary;
    }

    bool setProperty(const char *key, const char *value)
    {
        if (!strcmp(key, "IMU"))
            imu = value;
        return true;
    }

    static IOService *getResourceService()
    {
        static IOService *resources = new IOService;
        return resources;
    }
};

#define SWITCH_TEST_AUTO_FIRE_US_TIMERS 1
#include "kits/SwitchTestStubs/SwitchTestIOKit.h"
#endif
