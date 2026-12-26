// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Generic AArch64 Darwin platform expert for a supplied Apple-format device
// tree. It derives from XNU's real IODTPlatformExpert and relies on the
// platform's own DT root name ("device-tree") for matching. No board name,
// SoC address or vendor identity is compiled into this source.
//
// The DT must contain the nodes XNU's IODT platform path consumes:
//   /chosen with a CHRP NVRAM proxy (nvram-bank-size, nvram-proxy-data)
//   /options, /cpus, /arm-io and /defaults
// The NVRAM proxy is required so the real IODTNVRAM is published before any
// security initialization. This driver does not fabricate NVRAM or suppress
// a missing one; absent inputs make configure() fail.

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/rtc/IORTCController.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/pexpert.h>
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "SwitchNVRAM.h"

namespace {
IORTC *gCachedRtc = nullptr;
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class ArmDTPlatform : public IODTPlatformExpert {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
OSDeclareDefaultStructors(ArmDTPlatform) public : bool configure(IOService *provider) override;
    const char *deleteList() override;
    const char *excludeList() override;
    void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) override;
    void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) override;
    void PMRegisterDevice(IOService *theNub, IOService *theDevice) override;

private:
    static bool hasNVRAMProxy(IOService *provider);
    bool createDeviceNubs(IOService *provider);
};

OSDefineMetaClassAndStructors(ArmDTPlatform, IODTPlatformExpert)

    // Serialized empty name lists: XNU's processTopLevel() treats a null pointer
    // as "every entry" (remove every child), not as "nothing". An empty list
    // genuinely selects no entry, so the supplied device tree is preserved.
    const char *ArmDTPlatform::deleteList()
{
    return "()";
}

// Top-level nodes that get no IOPlatformDevice nub. "options" is IODTNVRAM already (publishNVRAM ran first, and
// IODTNVRAM::init took the node's place in the device-tree plane): a nub made from it would take that place in turn,
// so IODeviceTree:/options, where userland reads and writes NVRAM, would be an empty IOPlatformDevice: nothing to
// read, and every write refused (sandbox "iokit-set-properties iokit-class:IOPlatformDevice").
const char *ArmDTPlatform::excludeList()
{
    return "('options')";
}

// A driver joins the power tree under the nearest of its providers that is already in it, as AppleARMPE does; XNU's
// IOPlatformExpert puts every one under the root domain. Apple's USB root ports rely on it: a port that goes On must
// raise its host controller, which otherwise idles to Off and gates every port register access.
void ArmDTPlatform::PMRegisterDevice(IOService *theNub, IOService *theDevice)
{
    for (IOService *parent = theNub; parent != nullptr; parent = parent->getProvider()) {
        if (parent->inPlane(gIOPowerPlane)) {
            parent->addPowerChild(theDevice);
            return;
        }
    }
    IODTPlatformExpert::PMRegisterDevice(theNub, theDevice);
}

// The wall clock. XNU reads it in IOKitInitializeTime() -> clock_initialize_calendar() ->
// PEGetUTCTimeOfDay() and writes it on settimeofday() (PESetUTCTimeOfDay()); both land here. The
// board's RTC driver publishes itself as the "IORTC" resource (an IORTC, the class XNU defines for
// this), as IOKitInitializeTime() expects; without one the inherited stubs answer 0, the 1970 epoch.
static IORTC *publishedRTC()
{
    IORTC *cached = __atomic_load_n(&gCachedRtc, __ATOMIC_ACQUIRE);
    if (cached != nullptr) {
        return cached;
    }
    const IOService *resources = IOService::getResourceService();
    const OSObject *obj = resources ? resources->copyProperty("IORTC") : nullptr;
    // NOLINTNEXTLINE(misc-const-correctness): the compare-exchange below stores it
    IORTC *rtc = OSDynamicCast(IORTC, obj);
    if (rtc == nullptr) {
        OSSafeReleaseNULL(obj);
        return nullptr;
    }
    // NOLINTNEXTLINE(misc-const-correctness): the compare-exchange writes it
    IORTC *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gCachedRtc, &expected, rtc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        rtc->release();
        return expected;
    }
    // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): gCachedRtc keeps the retained RTC for good
    return __atomic_load_n(&gCachedRtc, __ATOMIC_ACQUIRE);
}

void ArmDTPlatform::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
    IORTC *rtc = publishedRTC();
    if (rtc != nullptr) {
        rtc->getUTCTimeOfDay(secs, nsecs);
    } else {
        IODTPlatformExpert::getUTCTimeOfDay(secs, nsecs);
    }
}

void ArmDTPlatform::setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs)
{
    IORTC *rtc = publishedRTC();
    if (rtc != nullptr) {
        rtc->setUTCTimeOfDay(secs, nsecs);
    } else {
        IODTPlatformExpert::setUTCTimeOfDay(secs, nsecs);
    }
}

bool ArmDTPlatform::hasNVRAMProxy(IOService *provider)
{
    return switch_platform_nvram_ready(provider);
}

bool ArmDTPlatform::createDeviceNubs(IOService *provider)
{
    const IORegistryEntry *bus = provider->childFromPath("arm-io", gIODTPlane);
    if (bus == nullptr) {
        return false;
    }
    // IODTPlatformExpert's IOPlatformDevice nubs resolve resources through
    // their provider's IOPlatformExpert::getNubResources. They must therefore
    // be attached to this platform expert, not to the arm-io IOPlatformDevice
    // (ArmVirtPlatform uses the same parent relationship). The device-tree
    // parent remains arm-io, so reg/ranges resolution still follows the bus.
    // Publish every real arm-io child, not only the first pattern match. The
    // GIC lives here, and the UFS host/PHY nodes must be visible to their native
    // drivers too. processTopLevel() still uses deleteList()/excludeList().
    OSIterator *iterator = bus->getChildIterator(gIODTPlane);
    bus->release();
    if (iterator == nullptr) {
        return false;
    }
    IORegistryEntry *entry = nullptr;
    while ((entry = OSDynamicCast(IORegistryEntry, iterator->getNextObject())) != nullptr) {
        IOService *nub = createNub(entry);
        if (nub == nullptr) {
            continue;
        }
        if (!nub->attach(this)) {
            nub->release();
            continue;
        }
        nub->registerService();
        nub->release();
    }
    iterator->release();
    return true;
}

bool ArmDTPlatform::configure(IOService *provider)
{
    const IORegistryEntry *cpus = provider->childFromPath("cpus", gIODTPlane);
    const IORegistryEntry *bus = provider->childFromPath("arm-io", gIODTPlane);
    const IORegistryEntry *defaults = provider->childFromPath("defaults", gIODTPlane);
    const IORegistryEntry *options = provider->childFromPath("options", gIODTPlane);
    const bool structure = (cpus != nullptr) && (bus != nullptr) && (defaults != nullptr) && (options != nullptr);
    if (cpus != nullptr) {
        cpus->release();
    }
    if (bus != nullptr) {
        bus->release();
    }
    if (defaults != nullptr) {
        defaults->release();
    }
    if (options != nullptr) {
        options->release();
    }
    if (!structure) {
        IOLog("ArmDTPlatform: required /cpus, /arm-io, /defaults or /options node is absent\n");
        return false;
    }
    if (!hasNVRAMProxy(provider)) {
        IOLog("ArmDTPlatform: /chosen does not supply a usable CHRP NVRAM proxy\n");
        return false;
    }

    // The inherited implementation publishes real IODTNVRAM from /chosen,
    // then attaches the CPU and top-level nubs. No identity or resource is
    // invented here; failure is returned instead of replaced with a stub.
    if (!IODTPlatformExpert::configure(provider)) {
        return false;
    }
    // Publish the bus child devices (interrupt controller, VirtIO MMIO, ...)
    // as real IOPlatformDevice nubs. No driver is started here.
    if (!createDeviceNubs(provider)) {
        return false;
    }
    registerService();
    return true;
}
