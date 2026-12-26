// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchDMAPages.h"
#include <IOKit/IOLib.h>
#include "SwitchDMAOrder.h"
#include "SwitchDcache.h"
#include "SwitchHwPage.h"

bool switch_dma_page_list(IOMemoryDescriptor *memory, uint64_t offset, uint64_t bytes, uint64_t *pages, uint32_t max,
                          uint32_t *count)
{
    *count = 0;
    if (!memory || !bytes || bytes > UINT64_MAX - offset || offset + bytes > UINT64_MAX - SWITCH_HW_PAGE_MASK)
        return false;
    const uint64_t first = offset & ~SWITCH_HW_PAGE_MASK;
    const uint64_t end = offset + bytes;
    const uint64_t whole = (end + SWITCH_HW_PAGE_MASK) & ~SWITCH_HW_PAGE_MASK;
    if ((whole - first) / SWITCH_HW_PAGE_SIZE > max)
        return false;
    uint32_t n = 0;
    for (offset = first; offset < whole;) {
        IOByteCount length = 0;
        const addr64_t pa = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!pa || !length || (pa & SWITCH_HW_PAGE_MASK))
            return false;
        if ((length & SWITCH_HW_PAGE_MASK) && length < end - offset)
            return false;
        for (uint64_t at = 0; at < length && offset < whole; at += SWITCH_HW_PAGE_SIZE, offset += SWITCH_HW_PAGE_SIZE)
            pages[n++] = pa + at;
    }
    *count = n;
    return true;
}

// No physical mask: one would send IOBufferMemoryDescriptor to its contiguous allocator. Every RAM page is reachable
// through the SMMU (34-bit page frames), which the SMMU's user checks per page.
bool switch_dma_pages_alloc(switch_dma_pages *out, size_t size, IOOptionBits extraOptions)
{
    *out = {};
    if (!size || static_cast<uint64_t>(size) > UINT64_MAX - SWITCH_HW_PAGE_MASK)
        return false;
    const uint64_t whole = (static_cast<uint64_t>(size) + SWITCH_HW_PAGE_MASK) & ~SWITCH_HW_PAGE_MASK;
    if (whole / SWITCH_HW_PAGE_SIZE > UINT32_MAX)
        return false;
    const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) | extraOptions;
    IOBufferMemoryDescriptor *memory =
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, static_cast<vm_size_t>(whole), PAGE_SIZE);
    if (!memory)
        return false;
    if (memory->prepare() != kIOReturnSuccess) {
        memory->release();
        return false;
    }
    const uint32_t count = static_cast<uint32_t>(whole / SWITCH_HW_PAGE_SIZE);
    uint64_t *pages = IONew(uint64_t, count);
    auto *va = static_cast<uint8_t *>(memory->getBytesNoCopy());
    uint32_t listed = 0;
    if (!pages || !va || !switch_dma_page_list(memory, 0, whole, pages, count, &listed) || listed != count) {
        if (pages)
            IODelete(pages, uint64_t, count);
        memory->complete();
        memory->release();
        return false;
    }
    const size_t capacity = memory->getCapacity();
    const size_t clearBytes = capacity > whole ? capacity : static_cast<size_t>(whole);
    bzero(va, clearBytes);
    const IOOptionBits cacheMode = extraOptions & static_cast<IOOptionBits>(kIOMapCacheMask);
    if (cacheMode == static_cast<IOOptionBits>(kIOMapWriteCombineCache) ||
        cacheMode == static_cast<IOOptionBits>(kIOMapInhibitCache)) {
        switch_dma_publish();
    } else {
        switch_dcache_clean_invalidate(va, clearBytes);
    }
    *out = {memory, va, pages, count, static_cast<size_t>(whole)};
    return true;
}

void switch_dma_pages_free(switch_dma_pages *buffer)
{
    if (buffer->pages)
        IODelete(buffer->pages, uint64_t, buffer->count);
    if (buffer->memory) {
        buffer->memory->complete();
        buffer->memory->release();
    }
    *buffer = {};
}
