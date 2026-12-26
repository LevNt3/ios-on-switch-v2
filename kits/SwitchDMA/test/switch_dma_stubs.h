// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stand-ins for kits/SwitchDMA/{SwitchDMABuffer,SwitchDMAPages,SwitchSlab4M}.cpp.
#ifndef SWITCH_TEST_SWITCH_DMA_STUBS_H
#define SWITCH_TEST_SWITCH_DMA_STUBS_H

#include "dcache_recorder.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

#include <cstring>
#include <vector>

using mach_vm_size_t = uint64_t;
constexpr IOOptionBits kIODirectionInOut = kIODirectionOutIn;
constexpr IOOptionBits kIOMemoryPhysicallyContiguous = 0x10;
constexpr IOOptionBits kIOMemoryKernelUserShared = 0x2000;
constexpr IOOptionBits kIOMapCacheMask = 0x700;
constexpr IOOptionBits kIOMapInhibitCache = 0x100;
constexpr IOOptionBits kIOMapWriteCombineCache = 0x400;
constexpr uint64_t PAGE_SIZE = 16384;
inline task_t kernel_task = nullptr;

inline void bzero(void *p, size_t n)
{
    std::memset(p, 0, n);
}

struct SwitchDmaSegment {
    uint64_t pa, length;
};

struct SwitchDmaModel {
    bool failContiguous = false;
    bool failScattered = false;
    bool failPrepare = false;
    uint64_t nextContigPa = 0x80000000ULL;
    uint64_t contigStep = 4ULL << 20;
    uint64_t contiguousLength = ~0ULL;
    uint64_t extraCapacity = 0;
    std::vector<SwitchDmaSegment> scatteredSegments;
    IOOptionBits lastContigOptions = 0;
    uint64_t lastContigMask = 0;
    IOOptionBits lastScatteredOptions = 0;
    uint64_t lastAlignment = 0;
    unsigned contigCalls = 0, scatteredCalls = 0;
    int live = 0, prepared = 0;
};

inline SwitchDmaModel gDma;

class IOMemoryDescriptor {
public:
    virtual ~IOMemoryDescriptor() = default;

    virtual uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits)
    {
        uint64_t at = 0;
        for (const SwitchDmaSegment &s : segments_) {
            if (offset < at + s.length) {
                *length = s.length - (offset - at);
                return s.pa + (offset - at);
            }
            at += s.length;
        }
        *length = 0;
        return 0;
    }

    std::vector<SwitchDmaSegment> segments_;
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits options, mach_vm_size_t capacity,
                                                            mach_vm_address_t mask)
    {
        ++gDma.contigCalls;
        gDma.lastContigOptions = options;
        gDma.lastContigMask = mask;
        if (gDma.failContiguous)
            return nullptr;
        const size_t total = static_cast<size_t>(capacity + gDma.extraCapacity);
        auto *md = new IOBufferMemoryDescriptor;
        md->bytes_ = static_cast<uint8_t *>(std::malloc(total));
        std::memset(md->bytes_, 0xa5, total);
        md->capacity_ = total;
        md->requested_ = capacity;
        md->contiguous_ = true;
        md->pa_ = gDma.nextContigPa;
        md->contigLen_ = gDma.contiguousLength;
        gDma.nextContigPa += gDma.contigStep;
        ++gDma.live;
        return md;
    }

    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits options, vm_size_t capacity,
                                                       vm_offset_t alignment)
    {
        ++gDma.scatteredCalls;
        gDma.lastScatteredOptions = options;
        gDma.lastAlignment = alignment;
        if (gDma.failScattered)
            return nullptr;
        const vm_size_t allocCapacity = alignment ? ((capacity + alignment - 1) & ~(alignment - 1)) : capacity;
        auto *md = new IOBufferMemoryDescriptor;
        md->bytes_ = static_cast<uint8_t *>(std::malloc(allocCapacity));
        std::memset(md->bytes_, 0xa5, allocCapacity);
        md->capacity_ = allocCapacity;
        md->requested_ = allocCapacity;
        md->contiguous_ = false;
        md->segments_ = gDma.scatteredSegments.empty() ? std::vector<SwitchDmaSegment>{{0x91001000ULL, allocCapacity}}
                                                       : gDma.scatteredSegments;
        ++gDma.live;
        return md;
    }

    vm_size_t getCapacity() const
    {
        return capacity_;
    }

    IOReturn prepare()
    {
        if (gDma.failPrepare)
            return kIOReturnNoResources;
        ++gDma.prepared;
        return kIOReturnSuccess;
    }

    IOReturn complete()
    {
        --gDma.prepared;
        return kIOReturnSuccess;
    }

    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options) override
    {
        if (contiguous_) {
            *length = contigLen_ < requested_ ? contigLen_ : requested_ - offset;
            return pa_ + offset;
        }
        return IOMemoryDescriptor::getPhysicalSegment(offset, length, options);
    }

    void *getBytesNoCopy()
    {
        return bytes_;
    }

    void release()
    {
        --gDma.live;
        std::free(bytes_);
        delete this;
    }

private:
    uint8_t *bytes_ = nullptr;
    vm_size_t capacity_ = 0, requested_ = 0;
    bool contiguous_ = false;
    uint64_t pa_ = 0, contigLen_ = 0;
};

#endif
