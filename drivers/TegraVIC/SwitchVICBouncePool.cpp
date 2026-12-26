// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include "SwitchVICBouncePool.h"
#include "TegraVIC.h"
#include "../../kits/SwitchDMA/SwitchDMAPages.h"

namespace {
constexpr uint64_t kBudget = 256ull << 20;
SwitchVICBounceSlot gSlots[4];
IOLock *gLock;
uint64_t gBytes;

struct Storage {
    switch_dma_pages pages;
};

void freeStorage(void *context)
{
    auto *storage = static_cast<Storage *>(context);
    switch_dma_pages_free(&storage->pages);
    IODelete(storage, Storage, 1);
}

void releaseBuffer(const SwitchVICBounceBuffer &buffer)
{
    switch_vic_mapping_release(buffer.mapping);
    if (buffer.backing)
        switch_gpu_backing_release(buffer.backing);
}

struct Evicted {
    SwitchVICBounceBuffer buffers[8];
    uint32_t count = 0;

    void take(SwitchVICBounceBuffer &buffer)
    {
        if (!buffer.capacity && !buffer.mapping && !buffer.backing)
            return;
        gBytes -= buffer.capacity;
        buffers[count++] = buffer;
        buffer = {};
    }

    void release() const
    {
        for (uint32_t i = 0; i < count; ++i)
            releaseBuffer(buffers[i]);
    }
};

bool initialize()
{
    if (__atomic_load_n(&gLock, __ATOMIC_ACQUIRE))
        return true;
    auto *made = IOLockAlloc();
    if (!made)
        return false;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gLock, &expected, made, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        IOLockFree(made);
    return true;
}

uint64_t targetCapacity(uint64_t length)
{
    if (!length)
        return 0;
    constexpr uint64_t kMinRounded = 64ull << 10;
    constexpr uint64_t kMaxRounded = 8ull << 20;
    if (length >= kMaxRounded)
        return length;
    uint64_t cap = kMinRounded;
    while (cap < length)
        cap <<= 1;
    return cap;
}

int allocateBuffer(SwitchVICBounceBuffer &buffer, const TegraVICSurfaceDesc &desc, uint64_t capacity)
{
    auto *owner = IONewZero(Storage, 1);
    if (!owner)
        return -12;
    if (!switch_dma_pages_alloc(&owner->pages, static_cast<size_t>(capacity))) {
        IODelete(owner, Storage, 1);
        return -12;
    }
    auto *backing = switch_gpu_backing_register(owner->pages.pages, owner->pages.count, 0, owner, freeStorage);
    if (!backing) {
        freeStorage(owner);
        return -12;
    }
    auto *mapping = switch_vic_mapping_acquire(backing, true);
    if (!mapping) {
        switch_gpu_backing_release(backing);
        return -12;
    }
    buffer = {owner->pages.memory, backing, mapping, desc, owner->pages.size};
    return 0;
}
}

int switch_vic_bounce_acquire(const TegraVICSurfaceDesc *source, const TegraVICSurfaceDesc *destination,
                              SwitchVICBounceSlot **out)
{
    *out = nullptr;
    TegraVICSurfaceDesc requested[2] = {};
    const TegraVICTraits *traits = tegra_vic_traits();
    if (source)
        tegra_vic_bounce_desc(source, tegra_vic_pitch_align(traits, true), &requested[0]);
    if (destination)
        tegra_vic_bounce_desc(destination, tegra_vic_pitch_align(traits, false), &requested[1]);
    if (requested[0].length > kBudget || requested[1].length > kBudget - requested[0].length)
        return -12;
    uint64_t planned[2] = {targetCapacity(requested[0].length), targetCapacity(requested[1].length)};
    if (planned[0] > kBudget || planned[1] > kBudget - planned[0]) {
        planned[0] = requested[0].length;
        planned[1] = requested[1].length;
    }
    if (!initialize())
        return -12;
    Evicted evicted;
    uint64_t reserved[2] = {};
    IOLockLock(gLock);
    SwitchVICBounceSlot *slot = nullptr;
    for (;;) {
        uint64_t bestGrowth = UINT64_MAX;
        for (auto &candidate : gSlots) {
            if (candidate.busy)
                continue;
            uint64_t growth = 0;
            for (unsigned i = 0; i < 2; ++i)
                if (requested[i].length > candidate.buffers[i].capacity)
                    growth += planned[i] - candidate.buffers[i].capacity;
            if (growth < bestGrowth) {
                slot = &candidate;
                bestGrowth = growth;
            }
        }
        if (slot) {
            for (unsigned i = 0; i < 2; ++i)
                if (!requested[i].length && gBytes + bestGrowth > kBudget)
                    evicted.take(slot->buffers[i]);
            for (auto &candidate : gSlots) {
                if (&candidate == slot || candidate.busy)
                    continue;
                for (auto &buffer : candidate.buffers)
                    if (gBytes + bestGrowth > kBudget)
                        evicted.take(buffer);
            }
            if (gBytes + bestGrowth <= kBudget)
                break;
            slot = nullptr;
        }
        if (evicted.count) {
            IOLockUnlock(gLock);
            evicted.release();
            evicted.count = 0;
            IOLockLock(gLock);
            continue;
        }
        IOLockSleep(gLock, gSlots, THREAD_UNINT);
    }
    slot->busy = true;
    for (unsigned i = 0; i < 2; ++i) {
        if (!requested[i].length)
            continue;
        if (slot->buffers[i].capacity >= requested[i].length) {
            slot->buffers[i].desc = requested[i];
        } else {
            evicted.take(slot->buffers[i]);
            reserved[i] = planned[i];
            gBytes += planned[i];
        }
    }
    IOLockUnlock(gLock);

    // Release evicted mappings/backings and allocate/map new DMA storage outside gLock.
    evicted.release();
    if (!reserved[0] && !reserved[1]) {
        *out = slot;
        return 0;
    }
    SwitchVICBounceBuffer built[2] = {};
    int error = 0;
    for (unsigned i = 0; i < 2 && !error; ++i) {
        if (reserved[i])
            error = allocateBuffer(built[i], requested[i], reserved[i]);
    }
    IOLockLock(gLock);
    if (!error) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!reserved[i])
                continue;
            slot->buffers[i] = built[i];
            gBytes = gBytes - reserved[i] + built[i].capacity;
        }
        *out = slot;
    } else {
        gBytes -= reserved[0] + reserved[1];
        slot->busy = false;
        IOLockWakeup(gLock, gSlots, false);
    }
    IOLockUnlock(gLock);
    if (error) {
        for (unsigned i = 0; i < 2; ++i)
            releaseBuffer(built[i]);
    }
    return error;
}

void switch_vic_bounce_release(SwitchVICBounceSlot *slot)
{
    if (!slot)
        return;
    IOLockLock(gLock);
    slot->busy = false;
    IOLockWakeup(gLock, gSlots, false);
    IOLockUnlock(gLock);
}
