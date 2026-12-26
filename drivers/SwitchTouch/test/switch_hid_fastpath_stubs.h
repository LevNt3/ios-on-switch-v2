// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal host stubs for testing drivers/SwitchTouch/SwitchHIDFastPath.cpp directly.
#ifndef SWITCH_TEST_SWITCH_HID_FASTPATH_STUBS_H
#define SWITCH_TEST_SWITCH_HID_FASTPATH_STUBS_H
#include <map>
#include <string>

#include "kits/SwitchTestStubs/SwitchTestMutexLocks.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline void IOLog(const char *, ...)
{}

class IONotifier : public OSObject {};

class IOService;
using IOServiceMatchingNotificationHandler = bool (*)(void *target, void *refCon, IOService *newService,
                                                      IONotifier *notifier);

inline const char *gIOFirstPublishNotification = "IOFirstPublish";

class IOService : public OSObject {
    IOService *provider = nullptr;
    std::map<std::string, const OSObject *> props;

public:
    static inline IOServiceMatchingNotificationHandler gHandler = nullptr;
    static inline void *gTarget = nullptr;
    static inline void *gRefCon = nullptr;

    ~IOService() override
    {
        for (auto &[k, v] : props)
            v->release();
    }

    void setProvider(IOService *p)
    {
        provider = p;
    }

    IOService *getProvider() const
    {
        return provider;
    }

    bool setProperty(const char *key, const OSObject *val)
    {
        if (!key || !val)
            return false;
        val->retain();
        auto it = props.find(key);
        if (it != props.end()) {
            it->second->release();
            it->second = val;
        } else {
            props.emplace(key, val);
        }
        return true;
    }

    bool setProperty(const char *key, const char *val)
    {
        const OSString *s = OSString::withCString(val);
        const bool ok = setProperty(key, s);
        OSSafeReleaseNULL(s);
        return ok;
    }

    OSObject *getProperty(const char *key) const
    {
        auto it = props.find(key);
        return it == props.end() ? nullptr : const_cast<OSObject *>(it->second);
    }

    static OSDictionary *serviceMatching(const char *)
    {
        return OSDictionary::withCapacity(1);
    }

    static IONotifier *addMatchingNotification(const char *, OSDictionary *, IOServiceMatchingNotificationHandler fn,
                                               void *target, void *refCon = nullptr)
    {
        gHandler = fn;
        gTarget = target;
        gRefCon = refCon;
        return new IONotifier;
    }
};

#endif
