// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define SWITCH_TEST_STACK_OS_OBJECTS 1
#include "kits/SwitchTestStubs/SwitchTestMutexLocks.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestThreadCall.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

#ifndef FREAD
#define FREAD 0x0001
#endif
#ifndef FWRITE
#define FWRITE 0x0002
#endif
#ifndef F_FULLFSYNC
#define F_FULLFSYNC 51
#endif
#ifndef MNT_WAIT
#define MNT_WAIT 1
#endif

constexpr int UIO_READ = 0;
constexpr int UIO_WRITE = 1;
constexpr int UIO_SYSSPACE = 2;
#ifndef IO_NOAUTH
#define IO_NOAUTH 1
#endif
#ifndef IO_UNIT
#define IO_UNIT 2
#endif

struct vnode {};

constexpr vnode_t NULLVP = nullptr;
using vfs_context_t = void *;

inline vfs_context_t vfs_context_kernel()
{
    return nullptr;
}

inline void *vfs_context_ucred(vfs_context_t)
{
    return nullptr;
}

inline void *vfs_context_proc(vfs_context_t)
{
    return nullptr;
}

inline void IOLog(const char *, ...)
{}

namespace nvram_stub {
inline unsigned gFailLockAllocAfter = 0xffffffffu;
inline unsigned gLockAllocCalls = 0;
inline unsigned gFailThreadCallAfter = 0xffffffffu;
inline unsigned gThreadCallAllocCalls = 0;
inline unsigned gCancelWaitCalls = 0;
inline unsigned gPowerRemoveCalls = 0;
inline unsigned gDelayedEnterCalls = 0;
inline bool gCanSleepContext = true;
inline std::vector<uint32_t> gThreadCallOptions;

inline const bool gInitHooks = [] {
    gShouldFailIOLockAlloc = [] {
        return gLockAllocCalls++ >= gFailLockAllocAfter;
    };
    switch_test_thread_call::gOnAlloc = [](thread_call_options_t options) {
        gThreadCallOptions.push_back(options);
        return gThreadCallAllocCalls++ < gFailThreadCallAfter;
    };
    switch_test_thread_call::gOnCancelWait = [] {
        ++gCancelWaitCalls;
    };
    switch_test_thread_call::gOnDelayedEnter = [] {
        ++gDelayedEnterCalls;
    };
    return true;
}();
}  // namespace nvram_stub

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *result)
{
    *result = static_cast<uint64_t>(interval) * static_cast<uint64_t>(scale);
}

using thread_t = void *;
constexpr thread_t THREAD_NULL = nullptr;
using thread_continue_t = void (*)(void *, wait_result_t);

inline kern_return_t kernel_thread_start(thread_continue_t cont, void *param, thread_t *out)
{
    auto *t = new std::thread([cont, param] {
        cont(param, 0);
    });
    t->detach();
    delete t;
    if (out)
        *out = reinterpret_cast<thread_t>(1);
    return KERN_SUCCESS;
}

inline void thread_deallocate(thread_t)
{}

inline thread_t current_thread()
{
    return reinterpret_cast<thread_t>(1);
}

inline void thread_terminate(thread_t)
{}

class IORegistryPlane {};

extern const IORegistryPlane *gIODTPlane;

class IORegistryEntry : public OSObject {
public:
    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *plane = nullptr);

    virtual OSObject *getProperty(const char *) const
    {
        return nullptr;
    }
};

class IONotifier : public OSObject {
public:
    void remove()
    {
        ++nvram_stub::gPowerRemoveCalls;
        release();
    }
};

class IOPMrootDomain;
using IOServiceInterestHandler = IOReturn (*)(void *, void *, UInt32, class IOService *, void *, vm_size_t);

struct IOPowerStateChangeNotification {
    void *powerRef;
    unsigned long returnValue;
    unsigned long stateNumber;
    IOPMPowerFlags stateFlags;
};

class IOService : public IORegistryEntry {
public:
    static IOService *getResourceService();
    static IOPMrootDomain *getPMRootDomain();
    static OSDictionary *serviceMatching(const char *name);
    static IOService *copyMatchingService(OSDictionary *matching);

    virtual bool init()
    {
        return true;
    }

    virtual bool attach(IOService *)
    {
        return true;
    }

    virtual void detach(IOService *)
    {}

    virtual bool start(IOService *)
    {
        return true;
    }

    virtual void stop(IOService *)
    {
        ++stopCalls;
    }

    void free() override
    {
        ++freeCalls;
    }

    virtual void registerService(IOOptionBits = 0)
    {}

    unsigned stopCalls = 0;
    unsigned freeCalls = 0;
};

class IOPMrootDomain : public IOService {};

class IODTNVRAM : public IOService {
public:
    virtual void sync()
    {
        ++syncCalls;
        if (onSync)
            onSync();
    }

    unsigned syncCalls = 0;
    void (*onSync)() = nullptr;
};

class IONVRAMController : public IOService {
public:
    void registerService(IOOptionBits options = 0) override
    {
        IOService::registerService(options);
    }

    virtual void sync()
    {}

    virtual IOReturn select(uint32_t)
    {
        return kIOReturnSuccess;
    }

    virtual IOReturn eraseBank()
    {
        return kIOReturnSuccess;
    }

    virtual IOReturn read(IOByteCount, UInt8 *, IOByteCount) = 0;
    virtual IOReturn write(IOByteCount, UInt8 *, IOByteCount) = 0;
};

extern "C" {
inline boolean_t ml_at_interrupt_context(void)
{
    return nvram_stub::gCanSleepContext ? 0 : 1;
}

inline boolean_t ml_get_interrupts_enabled(void)
{
    return nvram_stub::gCanSleepContext ? 1 : 0;
}

inline boolean_t preemption_enabled(void)
{
    return nvram_stub::gCanSleepContext ? 1 : 0;
}

inline unsigned int panic_active(void)
{
    return 0;
}

int vnode_open(const char *path, int fmode, int cmode, int flags, vnode_t *vpp, vfs_context_t ctx);
int vn_rdwr(int rw, vnode_t vp, caddr_t base, int len, off_t offset, int segflg, int ioflg, void *cred, int *aresid,
            void *p);
int VNOP_FSYNC(vnode_t vp, int waitfor, vfs_context_t ctx);
int VNOP_IOCTL(vnode_t vp, unsigned long command, caddr_t data, int fflag, vfs_context_t ctx);
int vnode_close(vnode_t vp, int flags, vfs_context_t ctx);
IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler handler, void *self, void *ref = nullptr);
IOReturn acknowledgeSleepWakeNotification(void *PMrefcon);
}
