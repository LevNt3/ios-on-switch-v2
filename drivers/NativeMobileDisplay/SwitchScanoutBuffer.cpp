// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include "SwitchScanoutBuffer.h"
#include "../../kits/SwitchDMA/SwitchDMAPages.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchHwPage.h"
#include "../../kits/SwitchDMA/SwitchSlab4M.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

namespace {
constexpr uint32_t kScanoutSlabPoolCap = 4;

IOLock *gPoolLock;
SwitchSlab4MPool<kScanoutSlabPoolCap> gPool;

IOLock *poolLock()
{
    return switch_lazy_lock(gPoolLock);
}

struct SlabScanoutOwner {
    SwitchSlab4MSlice slice;
    uint64_t *pages;
    uint32_t count;
};

void releasePages(void *context)
{
    auto *pages = static_cast<switch_dma_pages *>(context);
    switch_dma_pages_free(pages);
    IODelete(pages, switch_dma_pages, 1);
}

void releaseSlabSlice(SwitchSlab4MSlice *slice)
{
    IOLock *lock = poolLock();
    if (!lock)
        return;
    switch_dma_buffer reclaimed = {};
    IOLockLock(lock);
    (void)gPool.free(slice, 1, &reclaimed);
    IOLockUnlock(lock);
    switch_dma_free(&reclaimed);
}

void releaseSlab(void *context)
{
    auto *owner = static_cast<SlabScanoutOwner *>(context);
    if (owner->pages)
        IODelete(owner->pages, uint64_t, owner->count);
    releaseSlabSlice(&owner->slice);
    IODelete(owner, SlabScanoutOwner, 1);
}

bool allocFromPool(size_t bytes, SwitchSlab4MSlice *out)
{
    IOLock *lock = poolLock();
    if (!lock)
        return false;
    IOLockLock(lock);
    if (gPool.allocExisting(bytes, out)) {
        IOLockUnlock(lock);
        return true;
    }
    const bool hasSlot = gPool.hasEmptySlot();
    IOLockUnlock(lock);
    if (!hasSlot)
        return false;
    SwitchSlab4M fresh = {};
    if (!fresh.init(kSwitchSlab4M34Bit))
        return false;
    IOLockLock(lock);
    const bool ok = gPool.allocExisting(bytes, out) || gPool.installAndAlloc(&fresh, bytes, out);
    IOLockUnlock(lock);
    if (fresh.valid())
        fresh.release();
    return ok;
}
}  // namespace

switch_gpu_backing *switch_display_scanout_buffer(size_t bytes)
{
    if (!bytes || bytes > (20u << 20))
        return nullptr;
    const uint64_t whole = (static_cast<uint64_t>(bytes) + SWITCH_HW_PAGE_MASK) & ~SWITCH_HW_PAGE_MASK;
    if (whole <= kSwitchSlab4MBytes) {
        SwitchSlab4MSlice slice = {};
        if (allocFromPool(static_cast<size_t>(whole), &slice)) {
            bzero(slice.va, slice.size);
            switch_dcache_clean_invalidate(slice.va, slice.size);
            const uint32_t count = static_cast<uint32_t>(whole / SWITCH_HW_PAGE_SIZE);
            auto *owner = IONewZero(SlabScanoutOwner, 1);
            uint64_t *pages = owner ? IONew(uint64_t, count) : nullptr;
            if (owner && pages) {
                for (uint32_t i = 0; i < count; ++i)
                    pages[i] = slice.pa + static_cast<uint64_t>(i) * SWITCH_HW_PAGE_SIZE;
                owner->slice = slice;
                owner->pages = pages;
                owner->count = count;
                auto *backing = switch_gpu_backing_register(pages, count, 0, owner, releaseSlab);
                if (!backing)
                    releaseSlab(owner);
                return backing;
            }
            if (pages)
                IODelete(pages, uint64_t, count);
            if (owner)
                IODelete(owner, SlabScanoutOwner, 1);
            releaseSlabSlice(&slice);
        }
    }
    auto *owner = IONewZero(switch_dma_pages, 1);
    if (!owner)
        return nullptr;
    const bool allocated = whole > kSwitchSlab4MBytes ? switch_slab4m_alloc_pages(owner, static_cast<size_t>(whole),
                                                                                  kSwitchSlab4M34Bit, 0, true)
                                                      : switch_dma_pages_alloc(owner, static_cast<size_t>(whole));
    if (!allocated) {
        IODelete(owner, switch_dma_pages, 1);
        return nullptr;
    }
    auto *backing = switch_gpu_backing_register(owner->pages, owner->count, 0, owner, releasePages);
    if (!backing)
        releasePages(owner);
    return backing;
}
