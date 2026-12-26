// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <stdint.h>

template <typename Space, typename Pages> struct SwitchEngineBufferPool {
    struct Allocation {
        SwitchEngineBufferPool *pool;
        Pages pages;
        uint64_t iova, bytes;
        void (*freePages)(Pages *);
    };

    Space *space = nullptr;
    uint64_t wiredLimit = 0;
    uint64_t wired = 0;

    static void releaseAllocation(void *context)
    {
        auto *a = static_cast<Allocation *>(context);
        a->pool->space->unmap(a->iova, a->pages.count);
        a->freePages(&a->pages);
        __atomic_sub_fetch(&a->pool->wired, a->bytes, __ATOMIC_RELAXED);
        IODelete(a, Allocation, 1);
    }

    template <typename Block, typename AllocPagesFn, typename RegisterFn>
    int alloc(uint64_t size, Block *block, uint64_t (*roundBytes)(uint64_t), AllocPagesFn allocPages,
              void (*freePages)(Pages *), RegisterFn registerBacking)
    {
        *block = {};
        const uint64_t bytes = roundBytes(size);
        if (!size || !space || !space->lock)
            return -12;
        if (__atomic_add_fetch(&wired, bytes, __ATOMIC_RELAXED) > wiredLimit) {
            __atomic_sub_fetch(&wired, bytes, __ATOMIC_RELAXED);
            return -12;
        }
        if (!allocPages(&block->pages, static_cast<size_t>(bytes))) {
            __atomic_sub_fetch(&wired, bytes, __ATOMIC_RELAXED);
            return -12;
        }
        block->iova = space->map(block->pages.pages, block->pages.count, true);
        if (!block->iova) {
            freePages(&block->pages);
            __atomic_sub_fetch(&wired, bytes, __ATOMIC_RELAXED);
            return -12;
        }
        block->size = bytes;
        block->va = block->pages.va;
        auto *allocation = IONew(Allocation, 1);
        if (allocation) {
            *allocation = {this, block->pages, block->iova, bytes, freePages};
            block->backing = registerBacking(block->pages.pages, block->pages.count, 0, allocation, releaseAllocation);
        }
        if (!block->backing) {
            if (allocation) {
                releaseAllocation(allocation);
            } else {
                space->unmap(block->iova, block->pages.count);
                freePages(&block->pages);
                __atomic_sub_fetch(&wired, bytes, __ATOMIC_RELAXED);
            }
            *block = {};
            return -12;
        }
        return 0;
    }

    template <typename Block, typename ReleaseFn> static void free(Block *block, ReleaseFn releaseBacking)
    {
        if (!block->iova)
            return;
        releaseBacking(block->backing);
        *block = {};
    }

    void usage(uint64_t *limit, uint64_t *freeBytes) const
    {
        const uint64_t cur = __atomic_load_n(&wired, __ATOMIC_RELAXED);
        *limit = wiredLimit;
        *freeBytes = cur < wiredLimit ? wiredLimit - cur : 0;
    }
};
