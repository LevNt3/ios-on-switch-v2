// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <os/log.h>
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "SwitchPower.h"

extern "C" __attribute__((weak)) void switch_gpu_cltm_ceiling_pct(unsigned int percent)
{
    (void)percent;
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs external linkage
class AppleDieTempController : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(AppleDieTempController);
    IOLock *lock = nullptr;
    uint32_t gpuPercent = 100u;
    uint32_t cpuPercent = 100u;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
#if DEVELOPMENT || DEBUG
    void readPercent(uint32_t *gpu, uint32_t *cpu) const
    {
        if (gpu)
            *gpu = __atomic_load_n(&gpuPercent, __ATOMIC_ACQUIRE);
        if (cpu)
            *cpu = __atomic_load_n(&cpuPercent, __ATOMIC_ACQUIRE);
    }
#endif
};

OSDefineMetaClassAndStructors(AppleDieTempController, IOService);
#if DEVELOPMENT || DEBUG
static AppleDieTempController *gCltmController;
#endif

bool AppleDieTempController::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    lock = IOLockAlloc();
    if (!lock) {
        IOService::stop(provider);
        return false;
    }
    setProperty("NativeSandboxGrantProcess", "thermalmonitord");
    setProperty("GPUMaxPower", 100u, 32);
    registerService();
    return true;
}

void AppleDieTempController::stop(IOService *provider)
{
#if DEVELOPMENT || DEBUG
    AppleDieTempController *expected = this;
    (void)__atomic_compare_exchange_n(&gCltmController, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
#endif
    IOService::stop(provider);
}

void AppleDieTempController::free()
{
#if DEVELOPMENT || DEBUG
    AppleDieTempController *expected = this;
    (void)__atomic_compare_exchange_n(&gCltmController, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
#endif
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    IOService::free();
}

IOReturn AppleDieTempController::setProperties(OSObject *properties)
{
    const OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || !dict->getCount()) {
        switch_refusal("AppleDieTempController", "not a dictionary", "setProperties without mitigation values");
        return kIOReturnBadArgument;
    }
    OSCollectionIterator *keys = OSCollectionIterator::withCollection(dict);
    if (!keys)
        return kIOReturnNoMemory;
    bool hasGpu = false;
    bool hasCpu = false;
    uint32_t reqGpu = 100u;
    uint32_t reqCpu = 100u;
    IOReturn result = kIOReturnSuccess;
    while (const OSSymbol *key = OSDynamicCast(OSSymbol, keys->getNextObject())) {
        const bool isGpu = key->isEqualTo("GPUMaxPower");
        const bool isCpu = key->isEqualTo("CPUMaxPower");
        if (!isGpu && !isCpu) {
            switch_refusal("AppleDieTempController", "unknown key", "%s is not an allowed mitigation key",
                           key->getCStringNoCopy());
            result = kIOReturnBadArgument;
            continue;
        }
        const OSNumber *value = OSDynamicCast(OSNumber, dict->getObject(key));
        if (!value) {
            result = kIOReturnBadArgument;
            continue;
        }
        uint32_t pct = value->unsigned32BitValue();
        if (pct > 100u)
            pct = 100u;
        if (isGpu) {
            hasGpu = true;
            reqGpu = pct;
        } else {
            hasCpu = true;
            reqCpu = pct;
        }
    }
    keys->release();

    bool gpuChanged = false;
    bool cpuChanged = false;
    IOLockLock(lock);
    if (hasGpu && __atomic_load_n(&gpuPercent, __ATOMIC_RELAXED) != reqGpu) {
        __atomic_store_n(&gpuPercent, reqGpu, __ATOMIC_RELEASE);
        switch_gpu_cltm_ceiling_pct(reqGpu);
        gpuChanged = true;
    }
    if (hasCpu && __atomic_load_n(&cpuPercent, __ATOMIC_RELAXED) != reqCpu) {
        __atomic_store_n(&cpuPercent, reqCpu, __ATOMIC_RELEASE);
        const uint32_t share = reqCpu < 100u ? (reqCpu * 0x10000u) / 100u : 0x10000u;
        (void)switch_perf_cltm_ceiling(share);
        cpuChanged = true;
    }
    IOLockUnlock(lock);

    if (hasGpu)
        setProperty("GPUMaxPower", __atomic_load_n(&gpuPercent, __ATOMIC_ACQUIRE), 32);
    if (hasCpu)
        setProperty("CPUMaxPower", __atomic_load_n(&cpuPercent, __ATOMIC_ACQUIRE), 32);
    if (gpuChanged)
        os_log(OS_LOG_DEFAULT, "AppleDieTempController: thermalmonitord GPUMaxPower %u%%", reqGpu);
    if (cpuChanged)
        os_log(OS_LOG_DEFAULT, "AppleDieTempController: thermalmonitord CPUMaxPower %u%%", reqCpu);
    return result;
}

extern "C" int switch_cltm_bridge_start(void)
{
    static bool started;
    if (started)
        return 0;
    IOService *resources = IOService::getResourceService();
    AppleDieTempController *controller = OSTypeAlloc(AppleDieTempController);
    if (!resources || !controller || !controller->init() || !controller->attach(resources)) {
        OSSafeReleaseNULL(controller);
        IOLog("SwitchCltmBridge: AppleDieTempController not published\n");
        return -1;
    }
    if (!controller->start(resources)) {
        controller->detach(resources);
        controller->release();
        IOLog("SwitchCltmBridge: AppleDieTempController did not start\n");
        return -1;
    }
#if DEVELOPMENT || DEBUG
    __atomic_store_n(&gCltmController, controller, __ATOMIC_RELEASE);
#endif
    controller->release();
    started = true;
    return 0;
}

#if DEVELOPMENT || DEBUG
extern "C" bool switch_cltm_bridge_ready(uint32_t *gpu_pct, uint32_t *cpu_pct)
{
    const AppleDieTempController *controller = __atomic_load_n(&gCltmController, __ATOMIC_ACQUIRE);
    if (!controller)
        return false;
    controller->readPercent(gpu_pct, cpu_pct);
    return true;
}
#endif
