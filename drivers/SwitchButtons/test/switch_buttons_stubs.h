// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_SWITCH_BUTTONS_STUBS_H
#define SWITCH_TEST_SWITCH_BUTTONS_STUBS_H
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline uint64_t &gNowNS = gNow;

inline void IOLog(const char *, ...)
{}

#define OS_LOG_DEFAULT nullptr
#define os_log(...)    ((void)0)

[[noreturn]] inline void panic(const char *msg, ...)
{
    std::fprintf(stderr, "PANIC: %s\n", msg);
    std::abort();
}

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

    static IOService *getResourceService()
    {
        static IOService *res = new IOService;
        return res;
    }
};

#define SWITCH_TEST_EVENTSOURCE_DISABLED_DEFAULT 1
#define SWITCH_TEST_TIMER_SILENT_DISARMED 1
#include "kits/SwitchTestStubs/SwitchTestIOKit.h"

#endif
