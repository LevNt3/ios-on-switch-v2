// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchScratch.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/task.h>
#include "../SwitchTime/SwitchTime.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

namespace {
constexpr uint64_t kPage = 4096, kGrain = 64 << 10;

IOLock *gLock;
switch_scratch *gKept;
uint64_t gKeptBytes, gHandouts;
#if DEVELOPMENT || DEBUG
uint64_t gHeld, gPeak;
#endif

IOLock *lock()
{
    return switch_lazy_lock(gLock);
}

// The one place a scratch's memory is charged: to `owner`'s graphics footprint. On a thread of a task without
// com.apple.private.memory.ownership_transfer XNU lets the memory be charged to that task alone
// (mach_memory_entry_ownership), and a purgeable object made there is that task's from the start: the kernel's charge
// then falls to the task, whose surface the scratch is held for.
IOReturn charge(IOBufferMemoryDescriptor *memory, task_t owner)
{
    const IOReturn ret = memory->setOwnership(owner, kIOMemoryLedgerTagGraphics, 0);
    if (ret == kIOReturnSuccess || owner == current_task())
        return ret;
    return memory->setOwnership(current_task(), kIOMemoryLedgerTagGraphics, 0);
}

bool fillPhysicalPages(switch_scratch *s)
{
    for (uint32_t i = 0; i < s->npages; i++) {
        const uint64_t pa =
            s->memory->getPhysicalSegment(static_cast<uint64_t>(i) * kPage, nullptr, kIOMemoryMapperNone);
        if (!pa)
            return false;
        s->pas[i] = pa;
    }
    return true;
}

void destroy(switch_scratch *s, bool prepared)
{
    if (s->releaseDeviceBacking)
        s->releaseDeviceBacking(s->deviceBacking);
    if (prepared)
        s->memory->complete();
    s->memory->release();
    IODelete(s->pas, uint64_t, s->npages);
    IODelete(s, switch_scratch, 1);
}

bool revive(switch_scratch *s, bool *intact)
{
    IOOptionBits was = 0;
    if (s->memory->setPurgeable(kIOMemoryPurgeableNonVolatile, &was) != kIOReturnSuccess)
        return false;
    if (s->memory->prepare() != kIOReturnSuccess)
        return false;
    if (!fillPhysicalPages(s)) {
        s->memory->complete();
        return false;
    }
    if (intact)
        *intact = was != kIOMemoryPurgeableEmpty;
    return true;
}

switch_scratch *create(uint64_t bytes)
{
    switch_scratch *s = IONew(switch_scratch, 1);
    if (!s)
        return nullptr;
    *s = {};
    // Its own VM object (pageable), tagged before any page of it is touched: XNU tags an object's pages for the ledger
    // only while it has none resident
    s->memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                                                            static_cast<IOOptionBits>(kIODirectionInOut) |
                                                                static_cast<IOOptionBits>(kIOMemoryPageable) |
                                                                static_cast<IOOptionBits>(kIOMemoryPurgeable),
                                                            bytes, kPage);
    s->npages = static_cast<uint32_t>(bytes / kPage);
    s->pas = s->memory ? IONew(uint64_t, s->npages) : nullptr;
    if (!s->pas || charge(s->memory, kernel_task) != kIOReturnSuccess || s->memory->prepare() != kIOReturnSuccess) {
        if (s->pas)
            IODelete(s->pas, uint64_t, s->npages);
        if (s->memory)
            s->memory->release();
        IODelete(s, switch_scratch, 1);
        return nullptr;
    }
    s->bytes = bytes;
    if (!fillPhysicalPages(s)) {
        destroy(s, true);
        return nullptr;
    }
    return s;
}

// lock held: the kept ones idle too long, then the oldest while too many bytes are kept; returned to free outside it
switch_scratch *trim(uint64_t now)
{
    switch_scratch *drop = nullptr;
    for (switch_scratch **p = &gKept; *p;) {
        switch_scratch *s = *p;
        if (now > s->idleSince && now - s->idleSince > kSwitchScratchIdleNs) {
            *p = s->next;
            gKeptBytes -= s->bytes;
            s->next = drop;
            drop = s;
            continue;
        }
        p = &s->next;
    }
    while (gKeptBytes > kSwitchScratchKeepBytes && gKept) {
        switch_scratch **tail = &gKept;
        while ((*tail)->next)
            tail = &(*tail)->next;
        switch_scratch *oldest = *tail;
        *tail = nullptr;
        gKeptBytes -= oldest->bytes;
        oldest->next = drop;
        drop = oldest;
    }
    return drop;
}
}  // namespace

switch_scratch *switch_scratch_get(uint64_t bytes, task_t owner)
{
    bytes = (bytes + kGrain - 1) & ~(kGrain - 1);
    if (!bytes)
        return nullptr;
    IOLock *l = lock();
    if (!l)
        return nullptr;
    IOLockLock(l);
    switch_scratch *found = nullptr;
    for (switch_scratch **p = &gKept; *p; p = &(*p)->next) {
        if ((*p)->bytes >= bytes && (*p)->bytes <= 2 * bytes) {
            found = *p;
            *p = found->next;
            gKeptBytes -= found->bytes;
#if DEVELOPMENT || DEBUG
            gHeld += found->bytes;
            gPeak = gHeld > gPeak ? gHeld : gPeak;
#endif
            break;
        }
    }
    switch_scratch *drop = trim(switch_now_ns());
    IOLockUnlock(l);
    while (drop) {
        switch_scratch *next = drop->next;
        destroy(drop, false);
        drop = next;
    }
    if (found) {
        found->next = nullptr;
        if (!revive(found, nullptr)) {
#if DEVELOPMENT || DEBUG
            IOLockLock(l);
            gHeld -= found->bytes;
            IOLockUnlock(l);
#endif
            destroy(found, false);
            found = nullptr;
        }
    }
    if (!found) {
        found = create(bytes);
        if (!found)
            return nullptr;
#if DEVELOPMENT || DEBUG
        IOLockLock(l);
        gHeld += found->bytes;
        gPeak = gHeld > gPeak ? gHeld : gPeak;
        IOLockUnlock(l);
#endif
    }
    charge(found->memory, owner);
    found->handout = __atomic_add_fetch(&gHandouts, 1, __ATOMIC_RELAXED);
    return found;
}

switch_scratch *switch_scratch_reclaim(switch_scratch *s, uint64_t handout, task_t owner, bool *intact)
{
    *intact = false;
    IOLock *l = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!s || !l)
        return nullptr;
    bool kept = false;
    IOLockLock(l);
    for (switch_scratch **p = &gKept; *p; p = &(*p)->next) {
        if (*p == s && s->handout == handout) {
            *p = s->next;
            gKeptBytes -= s->bytes;
#if DEVELOPMENT || DEBUG
            gHeld += s->bytes;
            gPeak = gHeld > gPeak ? gHeld : gPeak;
#endif
            kept = true;
            break;
        }
    }
    IOLockUnlock(l);
    if (!kept)
        return nullptr;
    s->next = nullptr;
    if (!revive(s, intact)) {
#if DEVELOPMENT || DEBUG
        IOLockLock(l);
        gHeld -= s->bytes;
        IOLockUnlock(l);
#endif
        destroy(s, false);
        return nullptr;
    }
    charge(s->memory, owner);
    s->handout = __atomic_add_fetch(&gHandouts, 1, __ATOMIC_RELAXED);
    return s;
}

void switch_scratch_put(switch_scratch *s)
{
    if (!s)
        return;
    charge(s->memory, kernel_task);
    s->memory->complete();
    IOOptionBits was = 0;
    (void)s->memory->setPurgeable(kIOMemoryPurgeableVolatile, &was);
    IOLock *l = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    IOLockLock(l);
#if DEVELOPMENT || DEBUG
    gHeld -= s->bytes;
#endif
    s->idleSince = switch_now_ns();
    s->next = gKept;
    gKept = s;
    gKeptBytes += s->bytes;
    switch_scratch *drop = trim(s->idleSince);
    IOLockUnlock(l);
    while (drop) {
        switch_scratch *next = drop->next;
        destroy(drop, false);
        drop = next;
    }
}

void switch_scratch_discard(switch_scratch *s)
{
    if (!s)
        return;
#if DEVELOPMENT || DEBUG
    IOLock *l = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    IOLockLock(l);
    gHeld -= s->bytes;
    IOLockUnlock(l);
#endif
    destroy(s, true);
}

void switch_scratch_stats(uint64_t *held, uint64_t *peak)
{
    *held = *peak = 0;
#if DEVELOPMENT || DEBUG
    IOLock *l = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!l)
        return;
    IOLockLock(l);
    *held = gHeld;
    *peak = gPeak;
    IOLockUnlock(l);
#endif
}
