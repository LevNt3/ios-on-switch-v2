// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleVTempDispatcher, the service thermalmonitord hands its virtual temperatures to (J120: AppleEmbeddedTempSensor's,
// on /arm-io/vtempctl0). Every 5 s CLTM computes SoC skin, ambient and centre skin (TSBH, TS0A, TSFD: CONTRACT.md) and
// sets each on this service with IORegistryEntrySetCFProperty, named by its sensor, valued in 16.16 fixed-point degrees
// C (thermalmonitord 0x10000f688). The service keeps the last value of each in "VirtualTemperatures" for the board's
// own thermal decisions; a value of another kind is refused with one line per process.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "SwitchPower.h"

namespace {
constexpr const char *kAllowedKeys[] = {
    "TSBH", "TS0A", "TSFD", "SS0F", "SS0C", "TK0F", "TK0C", "TK1C", "TK2C",
};
constexpr unsigned kAllowedCount = sizeof(kAllowedKeys) / sizeof(kAllowedKeys[0]);

int keyIndex(const OSSymbol *key)
{
    for (unsigned i = 0; i < kAllowedCount; ++i) {
        if (key->isEqualTo(kAllowedKeys[i]))
            return static_cast<int>(i);
    }
    return -1;
}
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class AppleVTempDispatcher : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(AppleVTempDispatcher);
    IOLock *lock = nullptr;
    uint32_t values[kAllowedCount] = {};
    uint32_t validMask = 0;
    uint64_t publishSeq = 0;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(AppleVTempDispatcher, IOService);

bool AppleVTempDispatcher::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    lock = IOLockAlloc();
    OSDictionary *initial = lock ? OSDictionary::withCapacity(kAllowedCount) : nullptr;
    if (!lock || !initial) {
        OSSafeReleaseNULL(initial);
        IOService::stop(provider);
        return false;
    }
    setProperty("VirtualTemperatures", initial);
    initial->release();
    registerService();
    return true;
}

void AppleVTempDispatcher::stop(IOService *provider)
{
    IOService::stop(provider);
}

void AppleVTempDispatcher::free()
{
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    IOService::free();
}

IOReturn AppleVTempDispatcher::setProperties(OSObject *properties)
{
    const OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || !dict->getCount()) {
        switch_refusal("AppleVTempDispatcher", "not a dictionary", "setProperties without sensor values");
        return kIOReturnBadArgument;
    }
    OSCollectionIterator *keys = OSCollectionIterator::withCollection(dict);
    if (!keys)
        return kIOReturnNoMemory;
    uint32_t pendingMask = 0;
    uint32_t pendingValues[kAllowedCount] = {};
    IOReturn result = kIOReturnSuccess;
    while (const OSSymbol *key = OSDynamicCast(OSSymbol, keys->getNextObject())) {
        const int idx = keyIndex(key);
        if (idx < 0) {
            switch_refusal("AppleVTempDispatcher", "unknown sensor", "%s is not an allowed virtual temperature key",
                           key->getCStringNoCopy());
            result = kIOReturnBadArgument;
            continue;
        }
        const OSNumber *value = OSDynamicCast(OSNumber, dict->getObject(key));
        if (!value) {
            switch_refusal("AppleVTempDispatcher", "not a number", "%s is not a fixed-point temperature",
                           key->getCStringNoCopy());
            result = kIOReturnBadArgument;
            continue;
        }
        pendingMask |= 1u << static_cast<unsigned>(idx);
        pendingValues[idx] = value->unsigned32BitValue();
    }
    keys->release();
    if (!pendingMask)
        return result;

    uint32_t snapMask = 0;
    uint32_t snapValues[kAllowedCount] = {};
    uint64_t seq = 0;
    IOLockLock(lock);
    for (unsigned i = 0; i < kAllowedCount; ++i) {
        if (pendingMask & (1u << i)) {
            values[i] = pendingValues[i];
            validMask |= 1u << i;
        }
        snapValues[i] = values[i];
    }
    snapMask = validMask;
    seq = __atomic_add_fetch(&publishSeq, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(lock);

    OSDictionary *next = OSDictionary::withCapacity(kAllowedCount);
    if (!next)
        return kIOReturnNoMemory;
    for (unsigned i = 0; i < kAllowedCount; ++i) {
        if (!(snapMask & (1u << i)))
            continue;
        if (OSNumber *n = OSNumber::withNumber(snapValues[i], 32)) {
            next->setObject(kAllowedKeys[i], n);
            n->release();
        }
    }
    if (seq == __atomic_load_n(&publishSeq, __ATOMIC_ACQUIRE))
        setProperty("VirtualTemperatures", next);
    next->release();
    return result;
}

extern "C" int switch_virtual_temps_start(void)
{
    static bool started;
    if (started)
        return 0;
    IOService *resources = IOService::getResourceService();
    AppleVTempDispatcher *dispatcher = OSTypeAlloc(AppleVTempDispatcher);
    if (!resources || !dispatcher || !dispatcher->init() || !dispatcher->attach(resources)) {
        OSSafeReleaseNULL(dispatcher);
        IOLog("SwitchVirtualTemps: AppleVTempDispatcher not published\n");
        return -1;
    }
    if (!dispatcher->start(resources)) {
        dispatcher->detach(resources);
        dispatcher->release();
        IOLog("SwitchVirtualTemps: AppleVTempDispatcher did not start\n");
        return -1;
    }
    dispatcher->release();
    started = true;
    return 0;
}
