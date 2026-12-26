// SPDX-License-Identifier: BSD-2-Clause-Patent
// Per-connection buffer table, active-submit backing snapshot, and fence quiesce helpers.
#pragma once
#include <stdint.h>

struct switch_gpu_backing;

template <class Buffer, class Block, uint32_t Capacity, uint32_t HandleLimit = 0> class SwitchEngineBufferTable {
    Buffer buffers_[Capacity] = {};
    uint32_t nextHandle_ = 1;

    uint32_t advanceHandle()
    {
        uint32_t h = nextHandle_++;
        if (!nextHandle_ || (HandleLimit && nextHandle_ >= HandleLimit))
            nextHandle_ = 1;
        return h;
    }

public:
    Buffer *find(uint32_t handle)
    {
        for (uint32_t i = 0; handle && i < Capacity; ++i) {
            if (buffers_[i].handle == handle)
                return &buffers_[i];
        }
        return nullptr;
    }

    const Buffer *find(uint32_t handle) const
    {
        for (uint32_t i = 0; handle && i < Capacity; ++i) {
            if (buffers_[i].handle == handle)
                return &buffers_[i];
        }
        return nullptr;
    }

    Buffer *findFree()
    {
        for (uint32_t i = 0; i < Capacity; ++i) {
            if (!buffers_[i].handle)
                return &buffers_[i];
        }
        return nullptr;
    }

    bool hasFree() const
    {
        for (uint32_t i = 0; i < Capacity; ++i) {
            if (!buffers_[i].handle)
                return true;
        }
        return false;
    }

    uint32_t allocateHandle()
    {
        uint32_t h = advanceHandle();
        while (!h || find(h))
            h = advanceHandle();
        return h;
    }

    template <class FreeBlockFn> static void drop(Buffer *b, bool returnMemory, FreeBlockFn &&freeBlock)
    {
        if (b->map) {
            b->map->unmap();
            b->map->release();
        }
        if (returnMemory)
            freeBlock(&b->block);
        *b = {};
    }

    template <class FreeBlockFn> void dropAll(bool returnMemory, FreeBlockFn &&freeBlock)
    {
        for (Buffer &b : buffers_) {
            if (b.handle)
                drop(&b, returnMemory, freeBlock);
        }
    }
};

template <class Block, uint32_t Capacity> struct SwitchEngineSubmitSnapshot {
    struct Entry {
        uint32_t handle;
        Block block;
    };

    Entry entries[Capacity];
    uint32_t count;

    void clear()
    {
        count = 0;
    }

    bool containsBacking(const switch_gpu_backing *backing) const
    {
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].block.backing == backing)
                return true;
        }
        return false;
    }

    template <class Table, class RetainFn> void addHandle(const Table &table, uint32_t handle, RetainFn &&retain)
    {
        if (!handle)
            return;
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].handle == handle)
                return;
        }
        const auto *b = table.find(handle);
        if (!b || count >= Capacity)
            return;
        if (b->block.backing)
            retain(b->block.backing);
        entries[count++] = {handle, b->block};
    }

    bool resolve(uint32_t handle, Block *out) const
    {
        for (uint32_t i = 0; handle && i < count; ++i) {
            if (entries[i].handle == handle) {
                *out = entries[i].block;
                return true;
            }
        }
        return false;
    }

    uint32_t takeBackings(switch_gpu_backing **out)
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].block.backing)
                out[n++] = entries[i].block.backing;
        }
        count = 0;
        return n;
    }
};

template <class WaitFn, class WedgedFn>
inline bool switch_engine_quiesce_fence(bool submitted, uint32_t fence, WaitFn &&wait, WedgedFn &&wedged)
{
    if (!submitted)
        return true;
    const int ret = wait(fence);
    return ret == 0 || ret == -5 || wedged();
}
