// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded 4 MiB physically contiguous DMA slab allocator for 4 MiB SMMU sections.
// Wraps IOBufferMemoryDescriptor::inTaskWithPhysicalMask via switch_dma_alloc; fallible everywhere so callers fall back
// cleanly to scattered 4 KiB pages when contiguous memory is fragmented.
#ifndef SWITCH_SLAB4M_H
#define SWITCH_SLAB4M_H

#include <stddef.h>
#include <stdint.h>
#include "SwitchDMABuffer.h"
#include "SwitchDMAPages.h"

constexpr size_t kSwitchSlab4MBytes = 4u << 20;
constexpr uint64_t kSwitchSlab4MMask = kSwitchSlab4MBytes - 1;
constexpr size_t kSwitchSlab4MGranule = 64u << 10;
constexpr uint32_t kSwitchSlab4MGranules = static_cast<uint32_t>(kSwitchSlab4MBytes / kSwitchSlab4MGranule);
constexpr size_t kSwitchSlab4MMaxContiguous = 16u << 20;

// Clear low 22 bits enforce 4 MiB physical alignment; highest set bit sets the address ceiling.
constexpr uint64_t kSwitchSlab4MBelow4G = 0x00000000ffc00000ULL;
constexpr uint64_t kSwitchSlab4M34Bit = 0x00000003ffc00000ULL;

struct SwitchSlab4M;

struct SwitchSlab4MSlice {
    SwitchSlab4M *slab;
    uint8_t *va;
    uint64_t pa;
    uint32_t offset;
    uint32_t size;
    uint32_t granule;
    uint32_t granules;
};

struct SwitchSlab4M {
    switch_dma_buffer buffer = {};
    uint64_t usedBitmap = 0;
    uint32_t refs = 0;
    uint32_t liveSlices = 0;
    bool ownerHeld = false;
    bool external = false;

    bool init(uint64_t physicalMask = kSwitchSlab4MBelow4G, IOOptionBits extraOptions = 0);
    bool initExternal(uint8_t *va, uint64_t pa, size_t size = kSwitchSlab4MBytes);

    bool valid() const
    {
        return buffer.va != nullptr && buffer.size == kSwitchSlab4MBytes && (buffer.pa & kSwitchSlab4MMask) == 0;
    }

    bool contains(uint64_t pa, size_t bytes) const
    {
        return valid() && bytes > 0 && pa >= buffer.pa && pa - buffer.pa <= kSwitchSlab4MBytes &&
               bytes <= kSwitchSlab4MBytes - (pa - buffer.pa);
    }

    bool allocSlice(size_t bytes, SwitchSlab4MSlice *out, size_t align = kSwitchSlab4MGranule);
    // Returns true if this dropped the final reference and released the backing buffer.
    bool freeSlice(SwitchSlab4MSlice *slice);
    void release();
    // Detaches the backing DMA buffer when idle (liveSlices == 0) so the caller can free it outside a lock.
    switch_dma_buffer detachIfIdle();

    uint32_t freeGranules() const
    {
        return valid() ? kSwitchSlab4MGranules - static_cast<uint32_t>(__builtin_popcountll(usedBitmap)) : 0;
    }

    size_t bytesFree() const
    {
        return static_cast<size_t>(freeGranules()) * kSwitchSlab4MGranule;
    }

    static constexpr uint32_t roundGranules(size_t bytes)
    {
        return bytes ? static_cast<uint32_t>((bytes + kSwitchSlab4MGranule - 1) / kSwitchSlab4MGranule) : 0;
    }
};

template <uint32_t MaxSlabs> struct SwitchSlab4MPool {
    static_assert(MaxSlabs > 0 && MaxSlabs <= 16, "bounded slab pool");
    SwitchSlab4M slabs[MaxSlabs] = {};
    uint64_t physicalMask = kSwitchSlab4M34Bit;
    IOOptionBits extraOptions = 0;

    void configure(uint64_t mask, IOOptionBits options = 0)
    {
        physicalMask = mask;
        extraOptions = options;
    }

    bool allocExisting(size_t bytes, SwitchSlab4MSlice *out, size_t align = kSwitchSlab4MGranule)
    {
        if (!out)
            return false;
        *out = {};
        if (!bytes || bytes > kSwitchSlab4MBytes)
            return false;
        for (uint32_t i = 0; i < MaxSlabs; ++i) {
            if (slabs[i].valid() && slabs[i].allocSlice(bytes, out, align))
                return true;
        }
        return false;
    }

    bool hasEmptySlot() const
    {
        for (uint32_t i = 0; i < MaxSlabs; ++i) {
            if (!slabs[i].valid() && slabs[i].refs == 0)
                return true;
        }
        return false;
    }

    bool installAndAlloc(SwitchSlab4M *fresh, size_t bytes, SwitchSlab4MSlice *out, size_t align = kSwitchSlab4MGranule)
    {
        if (!fresh || !out || !fresh->valid() || !fresh->ownerHeld || fresh->liveSlices != 0 || fresh->refs != 1)
            return false;
        *out = {};
        if (!bytes || bytes > kSwitchSlab4MBytes)
            return false;
        for (uint32_t i = 0; i < MaxSlabs; ++i) {
            if (!slabs[i].valid() && slabs[i].refs == 0) {
                slabs[i] = *fresh;
                *fresh = {};
                if (slabs[i].allocSlice(bytes, out, align))
                    return true;
                *fresh = slabs[i];
                slabs[i] = {};
                return false;
            }
        }
        return false;
    }

    bool alloc(size_t bytes, SwitchSlab4MSlice *out, size_t align = kSwitchSlab4MGranule)
    {
        if (allocExisting(bytes, out, align))
            return true;
        if (!hasEmptySlot() || !bytes || bytes > kSwitchSlab4MBytes)
            return false;
        SwitchSlab4M fresh = {};
        if (!fresh.init(physicalMask, extraOptions))
            return false;
        if (installAndAlloc(&fresh, bytes, out, align))
            return true;
        fresh.release();
        return false;
    }

    bool free(SwitchSlab4MSlice *slice, uint32_t keepIdle = 1, switch_dma_buffer *reclaimed = nullptr)
    {
        if (reclaimed)
            *reclaimed = {};
        if (!slice || !slice->slab)
            return false;
        SwitchSlab4M *owner = slice->slab;
        if (owner < &slabs[0] || owner >= &slabs[MaxSlabs])
            return false;
        const bool wasLastRef = owner->freeSlice(slice);
        if (!wasLastRef && owner->valid() && owner->liveSlices == 0) {
            uint32_t idle = 0;
            for (uint32_t i = 0; i < MaxSlabs; ++i) {
                if (slabs[i].valid() && slabs[i].liveSlices == 0)
                    ++idle;
            }
            if (idle > keepIdle) {
                if (reclaimed)
                    *reclaimed = owner->detachIfIdle();
                else
                    owner->release();
            }
        }
        return true;
    }

    void releaseAll()
    {
        for (uint32_t i = 0; i < MaxSlabs; ++i)
            slabs[i].release();
    }

    uint32_t activeSlabs() const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < MaxSlabs; ++i) {
            if (slabs[i].valid())
                ++n;
        }
        return n;
    }
};

// Allocates a 4 MiB-aligned physically contiguous DMA buffer (multiple of 4 MiB). Fallible; no Z_NOFAIL.
bool switch_slab4m_alloc(switch_dma_buffer *out, size_t size = kSwitchSlab4MBytes,
                         uint64_t physicalMask = kSwitchSlab4MBelow4G, IOOptionBits extraOptions = 0);

// Allocates a 4 MiB-aligned physically contiguous DMA buffer as switch_dma_pages when size is within
// [4 MiB, kSwitchSlab4MMaxContiguous], falling back to switch_dma_pages_alloc when fallback is true.
bool switch_slab4m_alloc_pages(switch_dma_pages *out, size_t size, uint64_t physicalMask = kSwitchSlab4M34Bit,
                               IOOptionBits extraOptions = 0, bool fallback = true);

#endif
