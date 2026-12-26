// SPDX-License-Identifier: BSD-2-Clause-Patent
// See UsbSmmuSpace.h.
#include "UsbSmmuSpace.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../TegraSMMU/TegraSMMUPublish.h"

bool UsbSmmuSpace::ram(UsbRam *out, char *why, size_t whySize)
{
    const IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    const OSData *ledger = chosen ? switch_osdata(chosen->getProperty("switch-ram-ledger")) : nullptr;
    const bool read = ledger != nullptr && UsbRam::fromLedger(ledger->getBytesNoCopy(), ledger->getLength(), out);
    OSSafeReleaseNULL(chosen);
    if (!read)
        snprintf(why, whySize, "no committed RAM ledger in /chosen");
    return read;
}

bool UsbSmmuSpace::init(uint32_t asid, const UsbStaticMap &layout, char *why, size_t whySize)
{
    if (!layout.fits()) {
        snprintf(why, whySize, "RAM %#llx-%#llx and %#llx-%#llx does not fit one 32-bit space beside the window",
                 layout.ram.lowStart, layout.ram.lowEnd, layout.ram.highStart, layout.ram.highEnd);
        return false;
    }
    const uint32_t tablePages = 1 + layout.tables();
    const auto windowPages = static_cast<uint32_t>(layout.windowBytes / UsbIovaWindow::kPage);
    const uint32_t usedCount = windowPages ? windowPages : 1;
    lock_ = IOLockAlloc();
    uint8_t *used = IONewZero(uint8_t, usedCount);
    if (!lock_ || !used || !tables_.allocate(tablePages * static_cast<uint32_t>(TegraSMMUDomain::kPage)) ||
        !domain_.init(tables_.va, tables_.pa, tablePages)) {
        if (used)
            IODeleteData(used, uint8_t, usedCount);
        tables_.release();
        if (lock_) {
            IOLockFree(lock_);
            lock_ = nullptr;
        }
        domain_ = {};
        snprintf(why, whySize, "no memory for the SMMU tables");
        return false;
    }
    asid_ = asid;
    if (!layout.install(domain_)) {
        IODeleteData(used, uint8_t, usedCount);
        tables_.release();
        IOLockFree(lock_);
        lock_ = nullptr;
        domain_ = {};
        asid_ = 0;
        snprintf(why, whySize, "the SMMU tables cannot hold RAM's map");
        return false;
    }
    usedCount_ = usedCount;
    window_.init(used, windowPages, layout.windowBase);
    map_ = layout;
    return true;
}

bool UsbSmmuSpace::attach(uint32_t asidReg, uint32_t translationReg, uint32_t translationBits, char *why,
                          size_t whySize)
{
    switch_dcache_clean_invalidate(tables_.va, tables_.size);
    uintptr_t low = 0;
    uintptr_t high = 0;
    (void)domain_.takeDirty(&low, &high);
    if (tegra_smmu_attach_wide(asid_, domain_.ptb(), asidReg, translationReg, translationBits, why, whySize))
        return false;
    asidReg_ = asidReg;
    attached_ = true;
    return true;
}

void UsbSmmuSpace::destroy()
{
    if (attached_) {
        tegra_smmu_detach(asid_, asidReg_);
        attached_ = false;
    }
    if (window_.used) {
        IODeleteData(window_.used, uint8_t, usedCount_);
        window_.used = nullptr;
    }
    window_ = {};
    usedCount_ = 0;
    domain_ = {};
    tables_.release();
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    map_ = {};
    asid_ = 0;
    asidReg_ = 0;
}

void UsbSmmuSpace::unmapUnlocked(uint32_t index, uint32_t pages)
{
    const uint32_t reserved = (pages + kGranulePages - 1) & ~(kGranulePages - 1);
    domain_.unmap(window_.iova(index), pages);
    publishUnmap();
    window_.give(index, reserved);
}

void UsbSmmuSpace::unmap(uint32_t index, uint32_t pages)
{
    lock();
    unmapUnlocked(index, pages);
    unlock();
}

uint64_t UsbSmmuSpace::translate(uint64_t address)
{
    if (!window_.contains(address))
        return map_.pa(address);
    IOLockLock(lock_);
    const uint64_t pa = domain_.translate(address);
    IOLockUnlock(lock_);
    return pa;
}

void UsbSmmuSpace::publishFresh()
{
#if SWITCH_STATS_IO
    const uint64_t entered = mach_absolute_time();
#endif
    switch_smmu_publish_fresh(domain_, asid_, SWITCH_DCACHE_CLEAN);
#if SWITCH_STATS_IO
    ++cost_.flushes;
    cost_.flushTicks += mach_absolute_time() - entered;
#endif
}

void UsbSmmuSpace::publishUnmap()
{
#if SWITCH_STATS_IO
    const uint64_t entered = mach_absolute_time();
#endif
    switch_smmu_publish_granules(domain_, asid_, SWITCH_DCACHE_CLEAN);
#if SWITCH_STATS_IO
    ++cost_.flushes;
    cost_.flushTicks += mach_absolute_time() - entered;
#endif
}
