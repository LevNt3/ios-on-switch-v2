// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchSlab4M.h"
#include <IOKit/IOLib.h>
#include "SwitchDMAOrder.h"
#include "SwitchDcache.h"
#include "SwitchHwPage.h"

bool switch_slab4m_alloc(switch_dma_buffer *out, size_t size, uint64_t physicalMask, IOOptionBits extraOptions)
{
    *out = {};
    if (!size || (size & kSwitchSlab4MMask) != 0 || !physicalMask || (physicalMask & kSwitchSlab4MMask) != 0)
        return false;
    if (!switch_dma_alloc(out, size, physicalMask, extraOptions))
        return false;
    if ((out->pa & kSwitchSlab4MMask) != 0) {
        switch_dma_free(out);
        return false;
    }
    return true;
}

bool switch_slab4m_alloc_pages(switch_dma_pages *out, size_t size, uint64_t physicalMask, IOOptionBits extraOptions,
                               bool fallback)
{
    *out = {};
    if (!size || static_cast<uint64_t>(size) > UINT64_MAX - SWITCH_HW_PAGE_MASK)
        return false;
    const uint64_t whole = (static_cast<uint64_t>(size) + SWITCH_HW_PAGE_MASK) & ~SWITCH_HW_PAGE_MASK;
    if (whole / SWITCH_HW_PAGE_SIZE > UINT32_MAX)
        return false;
    if (whole >= kSwitchSlab4MBytes && whole <= kSwitchSlab4MMaxContiguous && physicalMask &&
        (physicalMask & kSwitchSlab4MMask) == 0) {
        switch_dma_buffer contig = {};
        if (switch_dma_alloc(&contig, static_cast<size_t>(whole), physicalMask, extraOptions)) {
            if ((contig.pa & kSwitchSlab4MMask) == 0) {
                const uint32_t count = static_cast<uint32_t>(whole / SWITCH_HW_PAGE_SIZE);
                uint64_t *pages = IONew(uint64_t, count);
                if (pages) {
                    const size_t capacity = contig.memory ? contig.memory->getCapacity() : static_cast<size_t>(whole);
                    if (capacity > whole) {
                        const size_t tail = capacity - static_cast<size_t>(whole);
                        bzero(contig.va + whole, tail);
                        const IOOptionBits cacheMode = extraOptions & static_cast<IOOptionBits>(kIOMapCacheMask);
                        if (cacheMode == static_cast<IOOptionBits>(kIOMapWriteCombineCache) ||
                            cacheMode == static_cast<IOOptionBits>(kIOMapInhibitCache)) {
                            switch_dma_publish();
                        } else {
                            switch_dcache_clean_invalidate(contig.va + whole, tail);
                        }
                    }
                    for (uint32_t i = 0; i < count; ++i)
                        pages[i] = contig.pa + static_cast<uint64_t>(i) * SWITCH_HW_PAGE_SIZE;
                    *out = {contig.memory, contig.va, pages, count, static_cast<size_t>(whole)};
                    return true;
                }
            }
            switch_dma_free(&contig);
        }
    }
    return fallback && switch_dma_pages_alloc(out, static_cast<size_t>(whole), extraOptions);
}

bool SwitchSlab4M::init(uint64_t physicalMask, IOOptionBits extraOptions)
{
    if (valid() || refs != 0)
        return false;
    switch_dma_buffer fresh = {};
    if (!switch_slab4m_alloc(&fresh, kSwitchSlab4MBytes, physicalMask, extraOptions))
        return false;
    buffer = fresh;
    usedBitmap = 0;
    refs = 1;
    liveSlices = 0;
    ownerHeld = true;
    external = false;
    return true;
}

bool SwitchSlab4M::initExternal(uint8_t *va, uint64_t pa, size_t size)
{
    if (valid() || refs != 0 || !va || size != kSwitchSlab4MBytes || (pa & kSwitchSlab4MMask) != 0)
        return false;
    buffer = {nullptr, va, pa, size};
    usedBitmap = 0;
    refs = 1;
    liveSlices = 0;
    ownerHeld = true;
    external = true;
    return true;
}

bool SwitchSlab4M::allocSlice(size_t bytes, SwitchSlab4MSlice *out, size_t align)
{
    if (!out)
        return false;
    *out = {};
    if (!valid() || !ownerHeld || !bytes || bytes > kSwitchSlab4MBytes)
        return false;
    if (align < kSwitchSlab4MGranule || align > kSwitchSlab4MBytes || (align & (align - 1)) != 0)
        return false;
    const uint32_t count = roundGranules(bytes);
    if (!count || count > kSwitchSlab4MGranules)
        return false;
    const uint32_t step = static_cast<uint32_t>(align / kSwitchSlab4MGranule);
    const uint64_t mask = count == kSwitchSlab4MGranules ? ~0ULL : ((1ULL << count) - 1ULL);
    for (uint32_t g = 0; g + count <= kSwitchSlab4MGranules; g += step) {
        if ((usedBitmap & (mask << g)) == 0) {
            usedBitmap |= (mask << g);
            ++refs;
            ++liveSlices;
            const uint32_t off = g * static_cast<uint32_t>(kSwitchSlab4MGranule);
            const uint32_t sz = count * static_cast<uint32_t>(kSwitchSlab4MGranule);
            *out = {this, buffer.va + off, buffer.pa + off, off, sz, g, count};
            return true;
        }
    }
    return false;
}

bool SwitchSlab4M::freeSlice(SwitchSlab4MSlice *slice)
{
    if (!slice || slice->slab != this || !slice->granules || slice->granules > kSwitchSlab4MGranules ||
        slice->granule > kSwitchSlab4MGranules - slice->granules || !liveSlices || !refs)
        return false;
    const uint64_t mask = slice->granules == kSwitchSlab4MGranules ? ~0ULL : ((1ULL << slice->granules) - 1ULL);
    const uint64_t bits = mask << slice->granule;
    if ((usedBitmap & bits) != bits)
        return false;
    usedBitmap &= ~bits;
    --liveSlices;
    --refs;
    *slice = {};
    if (refs == 0) {
        if (!external)
            switch_dma_free(&buffer);
        *this = {};
        return true;
    }
    return false;
}

void SwitchSlab4M::release()
{
    if (!ownerHeld)
        return;
    ownerHeld = false;
    --refs;
    if (refs == 0) {
        if (!external)
            switch_dma_free(&buffer);
        *this = {};
    }
}

switch_dma_buffer SwitchSlab4M::detachIfIdle()
{
    if (!valid() || !ownerHeld || liveSlices != 0 || refs != 1)
        return {};
    const switch_dma_buffer detached = external ? switch_dma_buffer{} : buffer;
    *this = {};
    return detached;
}
