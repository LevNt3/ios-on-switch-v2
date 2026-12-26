// Minimal host stand-ins for compiling SwitchPD.cpp, SwitchPDRequest.cpp and SwitchPDSettings.cpp directly in
// //drivers/SwitchUSB/test without pulling in SwitchBattery's full harness.
#ifndef SWITCH_TEST_SWITCH_PD_NONBLOCKING_STUBS_H
#define SWITCH_TEST_SWITCH_PD_NONBLOCKING_STUBS_H
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestMutexLocks.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

inline uint64_t &gPdNow = gNow;
inline uint64_t &gPdSleptMs = gSleptMS;
inline uint64_t &gPdDelayedUs = gDelayedUS;
inline std::vector<std::string> gPdLog;

inline void pdStubLog(const char *format, va_list ap)
{
    char line[1024];
    vsnprintf(line, sizeof(line), format, ap);
    std::string text(line);
    if (!text.empty() && text.back() == '\n')
        text.pop_back();
    gPdLog.push_back(std::move(text));
}

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, format);
    pdStubLog(format, ap);
    va_end(ap);
}

#define OS_LOG_DEFAULT   nullptr
#define os_log(log, ...) IOLog(__VA_ARGS__)

struct PdStubPanic : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] __attribute__((format(printf, 1, 2))) inline void panic(const char *format, ...)
{
    char line[512];
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    throw PdStubPanic(line);
}

class IOWorkLoop;
class IOService;

class IONotifier : public OSObject {
public:
    bool removed = false;

    void remove()
    {
        removed = true;
    }
};

using IOServiceInterestHandler = IOReturn (*)(void *target, void *refCon, UInt32 messageType, IOService *provider,
                                              void *messageArgument, vm_size_t argSize);

inline std::vector<std::pair<IOServiceInterestHandler, void *>> gPdPowerInterests;

inline IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler handler, void *target, void * = nullptr)
{
    static IONotifier notifier;
    gPdPowerInterests.emplace_back(handler, target);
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

    virtual bool init()
    {
        return true;
    }

    bool attach(IOService *)
    {
        retain();
        return true;
    }

    void detach(IOService *)
    {
        release();
    }

    virtual void stop(IOService *)
    {}

    void registerService()
    {}

    void setName(const char *)
    {}

    static IOService *getResourceService()
    {
        static IOService *resources = new IOService;
        return resources;
    }
};

#include "kits/SwitchTestStubs/SwitchTestIOKit.h"

#endif
