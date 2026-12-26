// SPDX-License-Identifier: BSD-2-Clause-Patent
// See TegraSMMUEngine.h.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include "TegraSMMU.h"
#include "TegraSMMUEngine.h"
#include "TegraSMMUPublish.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchHwPage.h"

namespace {
constexpr uint64_t kWindowLimit = 2ULL << 30;

// The table entries written since the last call, to memory: the SMMU does not snoop the CPU's caches.
void cleanDirty(TegraSMMUDomain &domain)
{
    uintptr_t low = 0;
    uintptr_t high = 0;
    if (domain.takeDirty(&low, &high))
        switch_dcache_clean(reinterpret_cast<const void *>(low), high - low);
}
}  // namespace

bool TegraSMMUEngine::init(uint32_t engineAsid, uint64_t windowBase, uint64_t windowBytes, uint32_t identityTables)
{
    if (!windowBase || (windowBase | windowBytes) % TegraSMMUDomain::kSpan || windowBase + windowBytes > kWindowLimit)
        return false;
    const uint32_t count = 1 + static_cast<uint32_t>(windowBytes / TegraSMMUDomain::kSpan) + identityTables;
    bitmapWords = TegraSMMUSpace::bitmapWords(windowBytes);
    bitmap = IONew(uint32_t, bitmapWords);
    lock = IOLockAlloc();
    if (!bitmap || !lock || !switch_dma_alloc(&tables, static_cast<size_t>(count) * SWITCH_HW_PAGE_SIZE) ||
        !domain.init(tables.va, tables.pa, count) || !domain.reserve(windowBase, windowBytes) ||
        !space.init(windowBase, windowBytes, bitmap, bitmapWords)) {
        release();
        return false;
    }
    asid = engineAsid;
    switch_dcache_clean(tables.va, tables.size);
    uintptr_t low = 0;
    uintptr_t high = 0;
    domain.takeDirty(&low, &high);
    return true;
}

void TegraSMMUEngine::release()
{
    if (groups && groupCount)
        detach();
    switch_dma_free(&tables);
    if (bitmap)
        IODelete(bitmap, uint32_t, bitmapWords);
    if (lock)
        IOLockFree(lock);
    *this = TegraSMMUEngine{};
}

bool TegraSMMUEngine::identity(uint64_t pa, uint64_t bytes, bool writable)
{
    const bool ok = pa >= space.base + space.bytesTotal() && domain.identity(pa, bytes, writable);
    cleanDirty(domain);
    return ok;
}

int TegraSMMUEngine::attach(const TegraSMMUSwgroup *engineGroups, uint32_t count, char *line, size_t size)
{
    groups = engineGroups;
    groupCount = count;
    for (uint32_t i = 0; i < count; i++) {
        if (tegra_smmu_attach(asid, domain.ptb(), groups[i].asidReg, groups[i].translationReg,
                              groups[i].translationBits, line, size)) {
            for (uint32_t j = 0; j < i; j++) {
                bool seen = false;
                for (uint32_t k = 0; k < j; k++)
                    seen = seen || groups[k].asidReg == groups[j].asidReg;
                if (!seen)
                    tegra_smmu_detach(asid, groups[j].asidReg);
            }
            groups = nullptr;
            groupCount = 0;
            return -1;
        }
    }
    return 0;
}

void TegraSMMUEngine::detach()
{
    for (uint32_t i = 0; i < groupCount; i++) {
        bool seen = false;
        for (uint32_t j = 0; j < i; j++) {
            if (groups[j].asidReg == groups[i].asidReg)
                seen = true;
        }
        if (!seen)
            tegra_smmu_detach(asid, groups[i].asidReg);
    }
    groups = nullptr;
    groupCount = 0;
}

uint64_t TegraSMMUEngine::map(const uint64_t *pages, uint32_t count, bool writable, uint64_t reserveBytes)
{
    if (!count || !pages)
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (pages[i] >= kPageLimit || (pages[i] & SWITCH_HW_PAGE_MASK))
            return 0;
    }
    const uint64_t bytes = static_cast<uint64_t>(count) * SWITCH_HW_PAGE_SIZE;
    const bool sectionEligible = TegraSMMUDomain::hasAlignedSectionSpan(pages, count);
    IOLockLock(lock);
    uint64_t iova = sectionEligible ? space.alloc(bytes, reserveBytes, TegraSMMUSpace::kSection) : 0;
    if (!iova)
        iova = space.alloc(bytes, reserveBytes);
    if (iova) {
        if (domain.map(iova, pages, count, writable)) {
            switch_smmu_publish_fresh(domain, asid, SWITCH_DCACHE_CLEAN);
        } else {
            (void)space.release(iova, bytes);
            iova = 0;
        }
    }
    IOLockUnlock(lock);
    return iova;
}

void TegraSMMUEngine::unmap(uint64_t iova, uint32_t count)
{
    if (!iova || !count)
        return;
    IOLockLock(lock);
    const bool released = space.release(iova, static_cast<uint64_t>(count) * SWITCH_HW_PAGE_SIZE);
    if (released) {
        domain.unmap(iova, count);
        switch_smmu_publish_granules(domain, asid, SWITCH_DCACHE_CLEAN);
    }
    IOLockUnlock(lock);
    if (!released) {
        IOLog("TegraSMMU: ASID %u unmap of %#llx (%u pages) rejected: not allocated\n", asid,
              static_cast<unsigned long long>(iova), count);
    }
}

void TegraSMMUEngine::usage(uint64_t *total, uint64_t *free) const
{
    IOLockLock(lock);
    *total = space.bytesTotal();
    *free = space.bytesFree();
    IOLockUnlock(lock);
}
