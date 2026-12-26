// SPDX-License-Identifier: MIT
// Board-side original PMGR ABI qualification. Default off. Modes: 1 releases
// unpublished objects, 2 publishes the original nub, 3 tests power refusal.
// No clocks, sleep, reset or secondary-CPU success is advertised.
#include "OriginalApplePMGR.h"
#include "OriginalApplePMGRNub.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSNumber.h>
#include <os/log.h>
#include "../../drivers/SwitchPower/SwitchPower.h"
#include "../../drivers/SwitchPower/SwitchSensors.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

extern "C" {
OSReturn switch_kernel_classes(void (*initialize)());
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void sheng_pmgr_static_init(void) __asm__("__GLOBAL__sub_I_ShengPlatformPower.cpp");
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
// stage,status,parent-size,own-size,provider,nub,bound-provider,read-before,
// read-after,own-before,own-after,nub-before,nub-after,attached,registered,mode.
volatile uint64_t sheng_pmgr_observation[16];

__attribute__((noinline)) void sheng_pmgr_checkpoint(void)
{
    __asm__ volatile("" ::: "memory");
}
#endif
}

static inline void pmgrObserve(unsigned slot, uint64_t value)
{
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    sheng_pmgr_observation[slot] = value;
#else
    (void)slot, (void)value;
#endif
}

static inline void pmgrCheckpoint()
{
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    sheng_pmgr_checkpoint();
#endif
}

static IOLock *propertiesLock()
{
    static IOLock *lock = nullptr;
    return switch_lazy_lock(lock);
}

__attribute__((noreturn)) static void unavailable(unsigned slot)
{
    pmgrObserve(0, 0x100 + slot);
    pmgrObserve(1, static_cast<uint32_t>(kIOReturnUnsupported));
    pmgrCheckpoint();
    panic("ShengPlatformPower: unimplemented operation %u", slot);
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class ShengPlatformPower : public ApplePMGR {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
OSDeclareDefaultStructors(ShengPlatformPower) public : void enableCPUCore(unsigned, uint64_t) override
    {
        unavailable(168);
    }

    void enableCPUCore(unsigned) override
    {
        unavailable(169);
    }

    void disableCPUCore(unsigned) override
    {
        unavailable(170);
    }

    void enableCPUCluster(unsigned) override
    {
        unavailable(171);
    }

    void disableCPUCluster(unsigned) override
    {
        unavailable(172);
    }

    void initCPUIdle(ml_processor_info_t *) override
    {
        unavailable(173);
    }

    void enterCPUIdle(UInt64 *) override
    {
        unavailable(174);
    }

    void exitCPUIdle(UInt64 *) override
    {
        unavailable(175);
    }

    void updateCPUIdle(UInt64 *) override
    {
        unavailable(176);
    }

    SWITCH_ABI_GUARDS(unavailable)
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassWithInit(ShengPlatformPower, ApplePMGR, ) OSMetaClassConstructorInit(ShengPlatformPower, ApplePMGR, )
    OSDefineBasicStructors(ShengPlatformPower, ApplePMGR)
    // The original object's storage exceeds kalloc_type's 16 KiB size limit.
    // Use XNU's existing zeroed, size-aware OSObject heap allocation pair.
    void *ShengPlatformPower::operator new(size_t size)
{
    return OSObject::operator new(size);
}

void ShengPlatformPower::operator delete(void *memory, size_t size)
{
    OSObject::operator delete(memory, size);
}

static_assert(sizeof(ShengPlatformPower) == sizeof(ApplePMGR), "Exact original provider storage");

// iPadOS's CPU ceiling. thermalmonitord (CLTM, 21H461 -[MitigationController updateCPU], CONTRACT.md) writes its
// decisions as IORegistryEntrySetCFProperty on IOServiceMatching("ApplePMGR"), this service: four DVD factor
// contributors, AppleARMPerformanceControllerDVDFactor1-{slowloop,hip,upo,lpm}, each a 16.16 share of the CPU's top
// performance (CLTM sends value < 100 ? value * 65536 / 100 : 0x10000). On an iPad, ApplePMGR passes them to the
// performance controller; here the lowest of the four becomes the CPU governor's ceiling (switch_perf_cltm_ceiling,
// drivers/SwitchPower/SwitchPerfGovernor.cpp). Each value is also published, so ioreg shows what CLTM asks for; one
// os_log line per change of the ceiling. Other properties are refused as IOService's setProperties does.
IOReturn ShengPlatformPower::setProperties(OSObject *properties)
{
    static uint32_t fraction[SWITCH_CLTM_CONTRIBUTORS] = {0x10000u, 0x10000u, 0x10000u, 0x10000u};
    static uint32_t ceiling = 0x10000u;
    static bool lpmActive;
    const OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict)
        return kIOReturnBadArgument;
    IOLock *lock = propertiesLock();
    if (!lock)
        return kIOReturnNoMemory;
    IOLockLock(lock);
    unsigned taken = 0;
    for (unsigned i = 0; i < SWITCH_CLTM_CONTRIBUTORS; ++i) {
        OSNumber *value = OSDynamicCast(OSNumber, dict->getObject(switch_cltm_keys[i]));
        if (!value)
            continue;
        const uint64_t v = value->unsigned64BitValue();
        fraction[i] = v > 0x10000u ? 0x10000u : static_cast<uint32_t>(v);
        setProperty(switch_cltm_keys[i], value);
        ++taken;
    }
    if (!taken) {
        IOLockUnlock(lock);
        return kIOReturnUnsupported;
    }
    uint32_t now[SWITCH_CLTM_CONTRIBUTORS];
    for (unsigned i = 0; i < SWITCH_CLTM_CONTRIBUTORS; ++i)
        now[i] = fraction[i];
    const bool nextLpm = now[3] < 0x10000u;
    if (lpmActive != nextLpm) {
        lpmActive = nextLpm;
        switch_perf_set_low_power_mode(nextLpm);
    }
    const uint32_t next = switch_cltm_ceiling(now);
    const bool ceilingChanged = ceiling != next;
    unsigned khz = 0;
    if (ceilingChanged) {
        ceiling = next;
        khz = switch_perf_cltm_ceiling(next);
    }
    const unsigned dictCount = dict->getCount();
    IOLockUnlock(lock);
    if (ceilingChanged) {
        os_log(OS_LOG_DEFAULT,
               "ShengPlatformPower: thermalmonitord CPU ceiling %u.%u%% (slowloop %u, hip %u, upo %u, lpm %u /65536): "
               "%s %u MHz",
               next * 1000 / 0x10000 / 10, next * 1000 / 0x10000 % 10, now[0], now[1], now[2], now[3],
               khz ? "governor top" : "CPU not governed, no effect;", khz / 1000);
    }
    return taken == dictCount ? kIOReturnSuccess : kIOReturnUnsupported;
}

static const OSMetaClass *lookup(const char *text)
{
    const OSSymbol *name = OSSymbol::withCString(text);
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    return meta;
}

extern "C" void sheng_pmgr_run(void)
{
    static uint32_t pmgrStarted;
    pmgrObserve(15, 2);
    pmgrObserve(1, static_cast<uint32_t>(kIOReturnError));
    if (__atomic_exchange_n(&pmgrStarted, 1u, __ATOMIC_ACQ_REL)) {
        pmgrCheckpoint();
        return;
    }
    pmgrObserve(0, 1);
    kern_return_t result = OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR");
    if (result) {
        pmgrObserve(1, static_cast<uint32_t>(result));
        pmgrCheckpoint();
        return;
    }
    const OSMetaClass *parent = lookup("ApplePMGR");
    const OSMetaClass *nubMeta = lookup("ApplePMGRNub");
    if (!parent || parent != &ApplePMGR::gMetaClass || parent->getClassSize() != sizeof(ApplePMGR) || !nubMeta ||
        nubMeta->getClassSize() != sizeof(ApplePMGRNub)) {
        pmgrCheckpoint();
        return;
    }
    pmgrObserve(2, parent->getClassSize());
    result = switch_kernel_classes(sheng_pmgr_static_init);
    if (result) {
        pmgrObserve(1, static_cast<uint32_t>(result));
        pmgrCheckpoint();
        return;
    }
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    const uint64_t ownBefore = ShengPlatformPower::gMetaClass.getInstanceCount();
    const uint64_t nubBefore = nubMeta->getInstanceCount();
    pmgrObserve(9, ownBefore);
    pmgrObserve(11, nubBefore);
#endif
    ShengPlatformPower *provider = new ShengPlatformPower;
    IORegistryEntry *description = new IORegistryEntry;
    ApplePMGRNub *nub = nullptr;
    do {
        if (!provider || !description || !provider->init() || !description->init())
            break;
        pmgrObserve(0, 2);
        pmgrObserve(3, provider->getMetaClass()->getClassSize());
        pmgrObserve(4, reinterpret_cast<uintptr_t>(provider));
        // Empty resource description: no Apple register map or device capabilities.
        description->setName("sheng-platform-power");
        nub = sheng_original_pmgr_nub_create(description, provider);
        pmgrObserve(5, reinterpret_cast<uintptr_t>(nub));
        if (!nub || nub->getMetaClass() != nubMeta || !provider->metaCast("ApplePMGR"))
            break;
        const uintptr_t bound = reinterpret_cast<uintptr_t>(nub->pmgr());
        pmgrObserve(6, bound);
        if (bound != reinterpret_cast<uintptr_t>(provider))
            break;
        pmgrObserve(0, 3);
        const uint32_t value = sheng_original_pmgr_nub_read(nub);
        pmgrObserve(7, value);
        sheng_original_pmgr_nub_write(nub, uint64_t(value | 4));
        const uint32_t readAfter = sheng_original_pmgr_nub_read(nub);
        const uint64_t preAttached =
            static_cast<uint64_t>(nub->getProvider() != nullptr || provider->getProvider() != nullptr);
        const uint64_t preRegistered = (nub->getState() | provider->getState()) & kIOServiceRegisteredState;
        pmgrObserve(8, readAfter);
        pmgrObserve(13, preAttached);
        pmgrObserve(14, preRegistered);
        if (value != 0xffffffff || readAfter != 0xffffffff || preAttached || preRegistered)
            break;
        {
            IOService *platform = IOService::getPlatform();
            if (!platform || !provider->attach(platform))
                break;
            if (!provider->start(platform)) {
                provider->detach(platform);
                break;
            }
            if (!nub->attach(provider)) {
                provider->stop(platform);
                provider->detach(platform);
                break;
            }
            if (!nub->start(provider)) {
                nub->detach(provider);
                provider->stop(platform);
                provider->detach(platform);
                break;
            }
            // thermalmonitord's DVD factor writes (setProperties below): the original sandbox profiles name only the
            // original classes, as for SwitchBacklight's brightness writes (XNU native_sandbox_grant).
            provider->setProperty("NativeSandboxGrantProcess", "thermalmonitord,ReportCrashService");
            provider->registerService(kIOServiceSynchronous);
            nub->registerService(kIOServiceSynchronous);
            const uint64_t attached =
                static_cast<uint64_t>(nub->getProvider() == provider && provider->getProvider() == platform);
            const uint64_t registered = (nub->getState() & provider->getState()) & kIOServiceRegisteredState;
            pmgrObserve(0, 5);
            pmgrObserve(13, attached);
            pmgrObserve(14, registered);
            auto *matching = IOService::serviceMatching("ApplePMGRNub");
            const IOService *matched = matching ? IOService::waitForMatchingService(matching, 1000000) : nullptr;
            OSSafeReleaseNULL(matching);
            if (matched != nub || matched->getMetaClass() != nubMeta || !attached || !registered) {
                pmgrCheckpoint();
                panic("ShengPlatformPower: original nub publication failed");
            }
            OSSafeReleaseNULL(matched);
            OSSafeReleaseNULL(description);
            OSSafeReleaseNULL(nub);
            OSSafeReleaseNULL(provider);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
            pmgrObserve(10, ShengPlatformPower::gMetaClass.getInstanceCount());
            pmgrObserve(12, nubMeta->getInstanceCount());
            pmgrObserve(1, kIOReturnSuccess);
            pmgrCheckpoint();
#endif
            return;
        }
    } while (false);
    OSSafeReleaseNULL(nub);
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks): OSObject's release() frees what new made
    OSSafeReleaseNULL(description);
    OSSafeReleaseNULL(provider);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    const uint64_t ownAfter = ShengPlatformPower::gMetaClass.getInstanceCount();
    const uint64_t nubAfter = nubMeta->getInstanceCount();
    pmgrObserve(10, ownAfter);
    pmgrObserve(12, nubAfter);
    if (ownBefore != ownAfter || nubBefore != nubAfter)
        pmgrObserve(1, static_cast<uint32_t>(kIOReturnError));
    pmgrObserve(0, 4);
    pmgrCheckpoint();
#endif
}
