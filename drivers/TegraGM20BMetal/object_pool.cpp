// SPDX-License-Identifier: MIT
// C++ with no ARC: objc_constructInstance, objc_destructInstance and object_dispose are unavailable under ARC, and an
// ARC -dealloc always ends in NSObject's, which frees the instance (object_pool.h)
#include "object_pool.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "lock.h"
#include "take_pool.h"
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#endif

namespace {

constexpr uint32_t kPools = 8, kKeptMost = 256, kThreadSlots = 8;

// Under TSan no block is kept: its allocator ends an instance's access history at free and starts the next one's at
// calloc, and a block handed out again would carry the last instance's accesses into the next as races (the
// happens-before through the instance's last release is libobjc's, which TSan does not see)
#if __has_feature(thread_sanitizer)
constexpr bool kKeepsBlocks = false;
#else
constexpr bool kKeepsBlocks = true;
#endif

struct InstancePool {
    std::atomic<Class> cls{nullptr};
    size_t size = 0;
    void (*dropped)(void *) = nullptr;
    bool threadCache = false;
    gm20b::TakePool<void *, kKeptMost> blocks;
    std::atomic<uint64_t> made{0}, freed{0};
    // instances alive now, and the most alive at once: a dealloc keeps its block while fewer than that are kept
    std::atomic<uint32_t> alive{0}, most{0};
};

InstancePool gPools[kPools];
std::atomic<uint32_t> gPoolCount{0};

void returnToPool(InstancePool *pool, void *block);

struct ThreadPoolCache {
    Class cls[kPools] = {};
    void *slots[kPools][kThreadSlots] = {};
    uint8_t depth[kPools] = {};
    InstancePool *owner[kPools] = {};
    uint32_t count = 0;

    ~ThreadPoolCache()
    {
        for (uint32_t i = 0; i < count; i++) {
            while (depth[i] && owner[i]) {
                void *block = slots[i][--depth[i]];
                slots[i][depth[i]] = nullptr;
                returnToPool(owner[i], block);
            }
        }
    }
};

ThreadPoolCache &threadCache()
{
    static thread_local ThreadPoolCache cache;
    return cache;
}

InstancePool *poolOf(Class cls, uint32_t *indexOut = nullptr)
{
    const uint32_t n = gPoolCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; i++)
        if (gPools[i].cls.load(std::memory_order_relaxed) == cls) {
            if (indexOut)
                *indexOut = i;
            return &gPools[i];
        }
    return nullptr;
}

// A subclass's instance runs the pooled class's `dropped`, and is freed
InstancePool *ancestorPool(Class cls)
{
    for (Class c = cls; c; c = class_getSuperclass(c))
        if (InstancePool *pool = poolOf(c))
            return pool;
    return nullptr;
}

// Under ASan a kept block is poisoned: a pointer someone kept past the instance's dealloc faults there as it would after
// free
void hide(void *block, size_t size)
{
#if __has_feature(address_sanitizer)
    ASAN_POISON_MEMORY_REGION(block, size);
#else
    (void)block;
    (void)size;
#endif
}

void show(void *block, size_t size)
{
#if __has_feature(address_sanitizer)
    ASAN_UNPOISON_MEMORY_REGION(block, size);
#else
    (void)block;
    (void)size;
#endif
}

void returnToPool(InstancePool *pool, void *block)
{
    pool->alive.fetch_sub(1, std::memory_order_relaxed);
    uint32_t node = 0;
    void **slot = kKeepsBlocks && pool->blocks.kept() < pool->most.load(std::memory_order_relaxed)
                      ? pool->blocks.room(node)
                      : nullptr;
    if (!slot) {
        pool->freed.fetch_add(1, std::memory_order_relaxed);
        free(block);
        return;
    }
    *slot = block;
    hide(block, pool->size);
    pool->blocks.keep(node);
}

id pooledAlloc(id self, SEL, void *)
{
    Class cls = reinterpret_cast<Class>(self);
    if (kKeepsBlocks) {
        ThreadPoolCache &tc = threadCache();
        for (uint32_t i = 0; i < tc.count; i++) {
            if (tc.cls[i] == cls) {
                if (tc.depth[i]) {
                    void *block = tc.slots[i][--tc.depth[i]];
                    tc.slots[i][tc.depth[i]] = nullptr;
                    const size_t size = tc.owner[i]->size;
                    show(block, size);
                    memset(block, 0, size);
                    return objc_constructInstance(cls, block);
                }
                break;
            }
        }
    }
    uint32_t idx = 0;
    InstancePool *pool = poolOf(cls, &idx);
    if (!pool)
        return class_createInstance(cls, 0);
    uint32_t node;
    void *block;
    if (void **kept = pool->blocks.take(node)) {
        block = *kept;
        pool->blocks.giveBack(node);
        show(block, pool->size);
        memset(block, 0, pool->size);
    } else {
        block = calloc(1, pool->size);
        if (!block)
            return nullptr;
        pool->made.fetch_add(1, std::memory_order_relaxed);
    }
    const uint32_t alive = pool->alive.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t most = pool->most.load(std::memory_order_relaxed);
    while (alive > most && !pool->most.compare_exchange_weak(most, alive, std::memory_order_relaxed)) {
    }
    return objc_constructInstance(cls, block);
}

void pooledDealloc(id self, SEL)
{
    Class cls = object_getClass(self);
    if (kKeepsBlocks) {
        ThreadPoolCache &tc = threadCache();
        for (uint32_t i = 0; i < tc.count; i++) {
            if (tc.cls[i] == cls) {
                InstancePool *pool = tc.owner[i];
                if (pool->dropped)
                    pool->dropped(self);
                objc_destructInstance(self);
                if (tc.depth[i] < kThreadSlots) {
                    hide(self, pool->size);
                    tc.slots[i][tc.depth[i]++] = self;
                    return;
                }
                returnToPool(pool, self);
                return;
            }
        }
    }
    uint32_t idx = 0;
    InstancePool *pool = poolOf(cls, &idx);
    if (!pool) {
        if (InstancePool *ancestor = ancestorPool(cls); ancestor && ancestor->dropped)
            ancestor->dropped(self);
        object_dispose(self);
        return;
    }
    if (pool->dropped)
        pool->dropped(self);
    objc_destructInstance(self);
    if (kKeepsBlocks && pool->threadCache) {
        ThreadPoolCache &tc = threadCache();
        if (tc.count < kPools) {
            const uint32_t at = tc.count++;
            tc.cls[at] = cls;
            tc.owner[at] = pool;
            hide(self, pool->size);
            tc.slots[at][0] = self;
            tc.depth[at] = 1;
            return;
        }
    }
    returnToPool(pool, self);
}

}  // namespace

bool gm20bPoolInstances(Class cls, void (*dropped)(void *object), bool threadCache)
{
    static gm20b::UnfairMutex lock;
    std::lock_guard<gm20b::UnfairMutex> l(lock);
    const uint32_t at = gPoolCount.load(std::memory_order_relaxed);
    if (!cls || poolOf(cls) || at == kPools)
        return false;
    InstancePool &pool = gPools[at];
    pool.size = class_getInstanceSize(cls);
    pool.dropped = dropped;
    pool.threadCache = threadCache;
    pool.cls.store(cls, std::memory_order_relaxed);
    gPoolCount.store(at + 1, std::memory_order_release);
    // the dealloc first: an instance NSObject's alloc made meanwhile is a block of the class's size too
    return class_addMethod(cls, sel_registerName("dealloc"), reinterpret_cast<IMP>(pooledDealloc), "v@:") &&
           class_addMethod(object_getClass(reinterpret_cast<id>(cls)), sel_registerName("allocWithZone:"),
                           reinterpret_cast<IMP>(pooledAlloc), "@@:^{_NSZone=}");
}

void *gm20bPoolNew(Class cls)
{
    return pooledAlloc(reinterpret_cast<id>(cls), nullptr, nullptr);
}

uint64_t gm20bPoolMade(Class cls)
{
    const InstancePool *pool = poolOf(cls);
    return pool ? pool->made.load(std::memory_order_relaxed) : 0;
}

uint64_t gm20bPoolFreed(Class cls)
{
    const InstancePool *pool = poolOf(cls);
    return pool ? pool->freed.load(std::memory_order_relaxed) : 0;
}

uint32_t gm20bPoolMost(Class cls)
{
    const InstancePool *pool = poolOf(cls);
    return pool ? pool->most.load(std::memory_order_relaxed) : 0;
}

uint32_t gm20bPoolKept(Class cls)
{
    InstancePool *pool = poolOf(cls);
    return pool ? pool->blocks.kept() : 0;
}

void gm20bDrainObjectPools()
{
    if (!kKeepsBlocks)
        return;
    ThreadPoolCache &tc = threadCache();
    for (uint32_t i = 0; i < tc.count; i++) {
        InstancePool *pool = tc.owner[i];
        while (tc.depth[i] && pool) {
            void *block = tc.slots[i][--tc.depth[i]];
            tc.slots[i][tc.depth[i]] = nullptr;
            pool->alive.fetch_sub(1, std::memory_order_relaxed);
            pool->freed.fetch_add(1, std::memory_order_relaxed);
            show(block, pool->size);
            free(block);
        }
    }
    const uint32_t n = gPoolCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; i++) {
        InstancePool &pool = gPools[i];
        uint32_t node = 0;
        while (void **kept = pool.blocks.take(node)) {
            void *block = *kept;
            pool.blocks.giveBack(node);
            pool.freed.fetch_add(1, std::memory_order_relaxed);
            show(block, pool.size);
            free(block);
        }
    }
}
