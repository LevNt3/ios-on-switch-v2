// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "TegraVICSurface.h"
#include "TegraVIC.h"
#include "SwitchVICSurfaceRange.h"
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../TegraGM20B/TegraGM20BViews.h"

namespace {
constexpr uint32_t kSurfaceCacheCount = 32;
constexpr uint64_t kSurfaceCacheBytes = 128ULL << 20;

struct CachedSurface {
    OSObject *surface = nullptr;
    IOMemoryDescriptor *memory = nullptr;
    switch_gpu_backing *backing = nullptr;
    uint64_t base = 0, length = 0, used = 0;
};

CachedSurface gSurfaces[kSurfaceCacheCount];
IOLock *gLock;
uint64_t gClock, gBytes;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
uint64_t gLockTakes;  // debug kernels: written under gLock
#endif

void noteLock()
{
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    __atomic_store_n(&gLockTakes, __atomic_load_n(&gLockTakes, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
#endif
}

bool initialize()
{
    if (__atomic_load_n(&gLock, __ATOMIC_ACQUIRE))
        return true;
    auto *made = IOLockAlloc();
    IOLock *expected = nullptr;
    if (!made)
        return false;
    if (!__atomic_compare_exchange_n(&gLock, &expected, made, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        IOLockFree(made);
    return true;
}

struct EvictedSurface {
    switch_gpu_backing *backing;
    OSObject *surface;
};

void detachEntry(CachedSurface &item, EvictedSurface *out, uint32_t &count)
{
    if (!item.surface)
        return;
    gBytes -= (item.length + 4095) & ~4095ULL;
    out[count++] = {item.backing, item.surface};
    item = {};
}

void releaseEvicted(const EvictedSurface *evicted, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        switch_gpu_backing_release(evicted[i].backing);
        evicted[i].surface->release();
    }
}

CachedSurface *oldest()
{
    CachedSurface *candidate = &gSurfaces[0];
    for (auto &item : gSurfaces) {
        if (!item.surface)
            return &item;
        if (item.used < candidate->used)
            candidate = &item;
    }
    return candidate;
}

void releaseSurface(void *context)
{
    auto *surface = static_cast<TegraVICSurface *>(context);
    tegra_vic_surface_release(surface);
    IODelete(surface, TegraVICSurface, 1);
}

switch_gpu_backing *adopt(const TegraVICSurface *surface, switch_gpu_backing *backing)
{
    if (backing && switch_gpu_surface_adopt(surface->memory, backing)) {
        switch_gpu_backing_release(backing);
        return nullptr;
    }
    return backing;
}

uint64_t registrationLength(const TegraVICSurface *surface)
{
    const uint64_t length = surface->desc.length;
    if (!length || length > (256ULL << 20))
        return 0;
    // Register the whole VM-page-rounded descriptor when this surface owns it so a later GPU BoImport matches page count.
    if (surface->memory) {
        const uint64_t memoryLength = surface->memory->getLength();
        if (memoryLength <= (256ULL << 20) &&
            switch_vic_surface_owns_descriptor(memoryLength, surface->baseOffset, length, PAGE_SIZE))
            return memoryLength;
    }
    return length;
}

switch_gpu_backing *cached(const TegraVICSurface *surface, uint64_t length)
{
    for (auto &item : gSurfaces) {
        if (item.surface == surface->surface && item.memory == surface->memory && item.base == surface->baseOffset &&
            item.length == length) {
            item.used = ++gClock;
            switch_gpu_backing_retain(item.backing);
            return item.backing;
        }
    }
    return nullptr;
}
}  // namespace

switch_gpu_backing *switch_vic_surface_backing(const TegraVICSurface *surface)
{
    const uint64_t length = registrationLength(surface);
    if (!length || !initialize())
        return nullptr;
    IOLockLock(gLock);
    noteLock();
    auto *backing = cached(surface, length);
    IOLockUnlock(gLock);
    if (backing)
        return adopt(surface, backing);
    const uint32_t count = static_cast<uint32_t>((length + 4095) >> 12);
    auto *owner = IONew(TegraVICSurface, 1);
    uint64_t *pages = IONew(uint64_t, count);
    if (!owner || !pages) {
        if (owner)
            IODelete(owner, TegraVICSurface, 1);
        if (pages)
            IODelete(pages, uint64_t, count);
        return nullptr;
    }
    *owner = *surface;
    owner->desc.length = length;
    owner->prepared = false;
    owner->surface->retain();
    uint32_t actual = 0;
    if (tegra_vic_surface_prepare(owner, length, pages, count, &actual) == kIOReturnSuccess && actual == count)
        backing = switch_gpu_backing_register(pages, count, owner->id, owner, releaseSurface);
    IODelete(pages, uint64_t, count);
    if (!backing) {
        releaseSurface(owner);
        return nullptr;
    }
    if (length > kSurfaceCacheBytes)
        return adopt(surface, backing);
    EvictedSurface evicted[kSurfaceCacheCount + 1];
    uint32_t evictedCount = 0;
    IOLockLock(gLock);
    noteLock();
    auto *existing = cached(surface, length);
    if (!existing) {
        while (gBytes + ((length + 4095) & ~4095ULL) > kSurfaceCacheBytes) {
            CachedSurface *victim = nullptr;
            for (auto &item : gSurfaces) {
                if (item.surface && (!victim || item.used < victim->used))
                    victim = &item;
            }
            if (!victim)
                break;
            detachEntry(*victim, evicted, evictedCount);
        }
        auto *slot = oldest();
        detachEntry(*slot, evicted, evictedCount);
        switch_gpu_backing_retain(backing);
        surface->surface->retain();
        *slot = {surface->surface, surface->memory, backing, surface->baseOffset, length, ++gClock};
        gBytes += (length + 4095) & ~4095ULL;
    }
    IOLockUnlock(gLock);
    releaseEvicted(evicted, evictedCount);
    if (existing) {
        switch_gpu_backing_release(backing);
        backing = existing;
    }
    return adopt(surface, backing);
}

switch_gpu_backing *switch_vic_surface_backing_held(const TegraVICSurface *surface, switch_gpu_backing *held)
{
    switch_gpu_backing_retain(held);
    return adopt(surface, held);
}

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
extern "C" uint64_t switch_vic_surface_cache_locks(void)
{
    return __atomic_load_n(&gLockTakes, __ATOMIC_RELAXED);
}
#endif
