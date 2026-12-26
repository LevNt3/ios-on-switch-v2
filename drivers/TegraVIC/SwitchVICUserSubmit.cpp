// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>
#include "SwitchVICUserSubmit.h"
#include "SwitchVICUserPlan.h"
#include "SwitchVICJobs.h"
#include "SwitchVICMapping.h"
#include "TegraVIC.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchDMAPages.h"
#include "../TegraGM20B/SwitchGpuBacking.h"

namespace {

constexpr uint32_t kMaxUserUses = (TEGRA_VIC_COMPOSE_MAX_SLOTS + 1u) * TEGRA_VIC_MAX_PLANES;

IOReturn mapErrno(int err)
{
    switch (err) {
    case 0:
        return kIOReturnSuccess;
    case -12:
        return kIOReturnNoMemory;
    case -16:
        return kIOReturnBusy;
    case -19:
        return kIOReturnNotReady;
    case -22:
        return kIOReturnBadArgument;
    case -60:
        return kIOReturnTimeout;
    case -95:
        return kIOReturnUnsupported;
    case -116:
    case -125:
    case SWITCH_GPU_BACKING_WRITER_GONE:
    case SWITCH_GPU_BACKING_WRITER_FAILED:
    case SWITCH_GPU_BACKING_WRITE_REFUSED:
        return kIOReturnAborted;
    default:
        return kIOReturnIOError;
    }
}

struct UserPlaneOwner {
    IOMemoryDescriptor *memory;
    IODirection direction;
};

void releaseUserPlane(void *context)
{
    auto *owner = static_cast<UserPlaneOwner *>(context);
    if (!owner)
        return;
    if (owner->memory) {
        owner->memory->complete(owner->direction);
        owner->memory->release();
    }
    IODelete(owner, UserPlaneOwner, 1);
}

void maintainPagesRange(switch_dcache_op op, const uint64_t *pages, uint32_t pageCount, uint64_t offset,
                        uint64_t length)
{
    while (length) {
        const uint32_t idx = static_cast<uint32_t>(offset >> 12);
        if (idx >= pageCount)
            return;
        const uint64_t inPage = offset & 0xfffULL;
        const uint64_t avail = 4096ULL - inPage;
        uint64_t chunk = length < avail ? length : avail;
        if (!switch_dma_pa_managed(pages[idx])) {
            offset += chunk;
            length -= chunk;
            continue;
        }
        const uint64_t startPa = (pages[idx] & ~SWITCH_HW_PAGE_MASK) + inPage;
        uint32_t nextIdx = idx + 1;
        while (chunk < length && nextIdx < pageCount && switch_dma_pa_managed(pages[nextIdx]) &&
               (pages[nextIdx] & ~SWITCH_HW_PAGE_MASK) == ((startPa + chunk) & ~SWITCH_HW_PAGE_MASK) &&
               ((startPa + chunk) & SWITCH_HW_PAGE_MASK) == 0) {
            const uint64_t rem = length - chunk;
            const uint64_t take = rem < 4096ULL ? rem : 4096ULL;
            chunk += take;
            ++nextIdx;
        }
        switch_dcache_phys_lines(op, startPa, chunk);
        offset += chunk;
        length -= chunk;
    }
}

void maintainPlane(switch_dcache_op op, const uint64_t *pages, uint32_t pageCount, const SwitchVICUserPlaneWindow &win)
{
    const uint32_t lineAlignedRow = (win.rowBytes + SWITCH_DCACHE_LINE - 1u) & ~(SWITCH_DCACHE_LINE - 1u);
    if (win.pitch <= lineAlignedRow) {
        maintainPagesRange(op, pages, pageCount, win.pageOffset, win.userBytes);
        return;
    }
    // Strided ROI inside a wider canvas: maintain only active rows so adjacent columns are not invalidated.
    for (uint32_t y = 0; y < win.rows; ++y)
        maintainPagesRange(op, pages, pageCount, win.pageOffset + static_cast<uint64_t>(y) * win.pitch, win.rowBytes);
}

struct MappedPlane {
    switch_gpu_backing *backing = nullptr;
    SwitchVICMapping *mapping = nullptr;
    uint64_t *pages = nullptr;
    uint32_t pageCount = 0;
    uint64_t iova = 0;

    MappedPlane() = default;
    MappedPlane(const MappedPlane &) = delete;
    MappedPlane &operator=(const MappedPlane &) = delete;

    void reset()
    {
        if (mapping) {
            switch_vic_mapping_release(mapping);
            mapping = nullptr;
        }
        if (backing) {
            switch_gpu_backing_release(backing);
            backing = nullptr;
        }
        if (pages) {
            IODelete(pages, uint64_t, pageCount);
            pages = nullptr;
            pageCount = 0;
        }
        iova = 0;
    }

    ~MappedPlane()
    {
        reset();
    }

    IOReturn acquire(const SwitchVICUserPlaneWindow &win, task_t task)
    {
        const bool writable = win.writable != 0;
        const IODirection dir = writable ? kIODirectionInOut : kIODirectionOut;
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(win.alignedAddr, win.alignedBytes, dir, task);
        if (!memory)
            return kIOReturnNoMemory;
        if (memory->prepare(dir) != kIOReturnSuccess) {
            memory->release();
            return kIOReturnBadArgument;
        }
        uint64_t *pageBuf = IONew(uint64_t, win.pageCount);
        auto *owner = IONew(UserPlaneOwner, 1);
        if (!pageBuf || !owner) {
            if (pageBuf)
                IODelete(pageBuf, uint64_t, win.pageCount);
            if (owner)
                IODelete(owner, UserPlaneOwner, 1);
            memory->complete(dir);
            memory->release();
            return kIOReturnNoMemory;
        }
        uint32_t actual = 0;
        if (!switch_dma_page_list(memory, 0, win.alignedBytes, pageBuf, win.pageCount, &actual) ||
            actual != win.pageCount) {
            IODelete(pageBuf, uint64_t, win.pageCount);
            IODelete(owner, UserPlaneOwner, 1);
            memory->complete(dir);
            memory->release();
            return kIOReturnBadArgument;
        }
        owner->memory = memory;
        owner->direction = dir;

        switch_gpu_backing *reg = switch_gpu_backing_register(pageBuf, win.pageCount, 0, owner, releaseUserPlane);
        if (!reg) {
            releaseUserPlane(owner);
            IODelete(pageBuf, uint64_t, win.pageCount);
            return kIOReturnUnsupported;
        }

        uint32_t engines = 0;
        uint32_t cpuOwners = 0;
        const uint32_t access = writable ? SWITCH_GPU_BACKING_WRITE : SWITCH_GPU_BACKING_READ;
        if (switch_gpu_backing_pending(reg, access, &engines, &cpuOwners) != 0 || engines != 0 ||
            (writable && cpuOwners != 0)) {
            switch_gpu_backing_release(reg);
            IODelete(pageBuf, uint64_t, win.pageCount);
            return kIOReturnBusy;
        }

        SwitchVICMapping *map = switch_vic_mapping_acquire(reg, writable);
        if (!map) {
            switch_gpu_backing_release(reg);
            IODelete(pageBuf, uint64_t, win.pageCount);
            return kIOReturnNoResources;
        }

        backing = reg;
        mapping = map;
        pages = pageBuf;
        pageCount = win.pageCount;
        iova = switch_vic_mapping_address(map);
        return kIOReturnSuccess;
    }
};

struct JobBox {
    TegraVICJob *job = nullptr;

    JobBox() : job(IONew(TegraVICJob, 1))
    {}

    JobBox(const JobBox &) = delete;
    JobBox &operator=(const JobBox &) = delete;

    ~JobBox()
    {
        if (job)
            IODelete(job, TegraVICJob, 1);
    }
};

IOReturn addBackingUse(switch_gpu_backing_use *uses, uint32_t *count, switch_gpu_backing *backing, uint32_t access)
{
    for (uint32_t i = 0; i < *count; ++i) {
        if (uses[i].backing != backing)
            continue;
        if ((uses[i].access & SWITCH_GPU_BACKING_WRITE) && (access & SWITCH_GPU_BACKING_READ))
            return kIOReturnUnsupported;
        uses[i].access |= access;
        return kIOReturnSuccess;
    }
    if (*count >= kMaxUserUses)
        return kIOReturnNoResources;
    uses[*count].backing = backing;
    uses[*count].access = access;
    uses[*count].reserved = 0;
    ++(*count);
    return kIOReturnSuccess;
}

}  // namespace

IOReturn switch_vic_user_transform(const SwitchVICUserTransformRequest *request, task_t task)
{
    if (!request || !task)
        return kIOReturnBadArgument;
    if (!tegra_vic_ready())
        return kIOReturnNotReady;

    const TegraVICTraits *traits = tegra_vic_traits();
    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t srcPlanes = 0;
    uint32_t dstPlanes = 0;
    uint32_t totalPages = 0;
    if (switch_vic_user_transform_validate(request, traits, srcWin, &srcPlanes, dstWin, &dstPlanes, &totalPages))
        return kIOReturnUnsupported;

    JobBox box;
    if (!box.job)
        return kIOReturnNoMemory;

    const uint64_t dummyIova[TEGRA_VIC_MAX_PLANES] = {kTegraVICWindowBase, kTegraVICWindowBase, kTegraVICWindowBase};
    if (switch_vic_user_transform_build(request, traits, dummyIova, srcWin, dummyIova, dstWin,
                                        tegra_vic_config_address(), tegra_vic_filter_address(), box.job))
        return kIOReturnUnsupported;

    MappedPlane dstMapped[TEGRA_VIC_MAX_PLANES];
    MappedPlane srcMapped[TEGRA_VIC_MAX_PLANES];
    uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {};
    uint64_t srcIova[TEGRA_VIC_MAX_PLANES] = {};
    switch_gpu_backing_use uses[kMaxUserUses] = {};
    uint32_t useCount = 0;

    for (uint32_t p = 0; p < dstPlanes; ++p) {
        const IOReturn ret = dstMapped[p].acquire(dstWin[p], task);
        if (ret != kIOReturnSuccess)
            return ret;
        dstIova[p] = dstMapped[p].iova;
        const IOReturn useRet = addBackingUse(uses, &useCount, dstMapped[p].backing, SWITCH_GPU_BACKING_WRITE);
        if (useRet != kIOReturnSuccess)
            return useRet;
    }
    for (uint32_t p = 0; p < srcPlanes; ++p) {
        const IOReturn ret = srcMapped[p].acquire(srcWin[p], task);
        if (ret != kIOReturnSuccess)
            return ret;
        srcIova[p] = srcMapped[p].iova;
        const IOReturn useRet = addBackingUse(uses, &useCount, srcMapped[p].backing, SWITCH_GPU_BACKING_READ);
        if (useRet != kIOReturnSuccess)
            return useRet;
    }

    if (switch_vic_user_transform_build(request, traits, srcIova, srcWin, dstIova, dstWin, tegra_vic_config_address(),
                                        tegra_vic_filter_address(), box.job))
        return kIOReturnUnsupported;

    for (uint32_t p = 0; p < srcPlanes; ++p)
        maintainPlane(SWITCH_DCACHE_CLEAN, srcMapped[p].pages, srcMapped[p].pageCount, srcWin[p]);
    for (uint32_t p = 0; p < dstPlanes; ++p)
        maintainPlane(SWITCH_DCACHE_CLEAN_INVALIDATE, dstMapped[p].pages, dstMapped[p].pageCount, dstWin[p]);
    switch_dcache_sync();

    const SwitchVICOwnership ownership = {uses, useCount, nullptr, 0, nullptr, 0};
    uint32_t fence = 0;
    int err = switch_vic_submit_checked(box.job, 1, nullptr, ownership, nullptr, nullptr, &fence);
    if (err < 0)
        return mapErrno(err);

    err = switch_vic_wait(fence);
    for (uint32_t p = 0; p < dstPlanes; ++p)
        maintainPlane(SWITCH_DCACHE_INVALIDATE, dstMapped[p].pages, dstMapped[p].pageCount, dstWin[p]);
    switch_dcache_sync();
    return mapErrno(err);
}

IOReturn switch_vic_user_compose(const SwitchVICUserComposeRequest *request, task_t task)
{
    if (!request || !task)
        return kIOReturnBadArgument;
    if (!tegra_vic_ready())
        return kIOReturnNotReady;

    const TegraVICTraits *traits = tegra_vic_traits();
    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES] = {};
    uint32_t srcPlanes[TEGRA_VIC_COMPOSE_MAX_SLOTS] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t dstPlanes = 0;
    uint32_t totalPages = 0;
    if (switch_vic_user_compose_validate(request, traits, srcWin, srcPlanes, dstWin, &dstPlanes, &totalPages))
        return kIOReturnUnsupported;

    JobBox box;
    if (!box.job)
        return kIOReturnNoMemory;

    uint64_t dummySrcIova[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES] = {};
    for (uint32_t i = 0; i < request->layerCount; ++i) {
        for (uint32_t p = 0; p < srcPlanes[i]; ++p)
            dummySrcIova[i][p] = kTegraVICWindowBase;
    }
    const uint64_t dummyDstIova[TEGRA_VIC_MAX_PLANES] = {kTegraVICWindowBase, kTegraVICWindowBase, kTegraVICWindowBase};
    if (switch_vic_user_compose_build(request, traits, dummySrcIova, srcWin, dummyDstIova, dstWin,
                                      tegra_vic_config_address(), tegra_vic_filter_address(), box.job))
        return kIOReturnUnsupported;

    MappedPlane dstMapped[TEGRA_VIC_MAX_PLANES];
    MappedPlane srcMapped[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES];
    uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {};
    uint64_t srcIova[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES] = {};
    switch_gpu_backing_use uses[kMaxUserUses] = {};
    uint32_t useCount = 0;

    for (uint32_t p = 0; p < dstPlanes; ++p) {
        const IOReturn ret = dstMapped[p].acquire(dstWin[p], task);
        if (ret != kIOReturnSuccess)
            return ret;
        dstIova[p] = dstMapped[p].iova;
        const IOReturn useRet = addBackingUse(uses, &useCount, dstMapped[p].backing, SWITCH_GPU_BACKING_WRITE);
        if (useRet != kIOReturnSuccess)
            return useRet;
    }
    for (uint32_t i = 0; i < request->layerCount; ++i) {
        for (uint32_t p = 0; p < srcPlanes[i]; ++p) {
            const IOReturn ret = srcMapped[i][p].acquire(srcWin[i][p], task);
            if (ret != kIOReturnSuccess)
                return ret;
            srcIova[i][p] = srcMapped[i][p].iova;
            const IOReturn useRet = addBackingUse(uses, &useCount, srcMapped[i][p].backing, SWITCH_GPU_BACKING_READ);
            if (useRet != kIOReturnSuccess)
                return useRet;
        }
    }

    if (switch_vic_user_compose_build(request, traits, srcIova, srcWin, dstIova, dstWin, tegra_vic_config_address(),
                                      tegra_vic_filter_address(), box.job))
        return kIOReturnUnsupported;

    for (uint32_t i = 0; i < request->layerCount; ++i) {
        for (uint32_t p = 0; p < srcPlanes[i]; ++p)
            maintainPlane(SWITCH_DCACHE_CLEAN, srcMapped[i][p].pages, srcMapped[i][p].pageCount, srcWin[i][p]);
    }
    for (uint32_t p = 0; p < dstPlanes; ++p)
        maintainPlane(SWITCH_DCACHE_CLEAN_INVALIDATE, dstMapped[p].pages, dstMapped[p].pageCount, dstWin[p]);
    switch_dcache_sync();

    const SwitchVICOwnership ownership = {uses, useCount, nullptr, 0, nullptr, 0};
    uint32_t fence = 0;
    int err = switch_vic_submit_checked(box.job, 1, nullptr, ownership, nullptr, nullptr, &fence);
    if (err < 0)
        return mapErrno(err);

    err = switch_vic_wait(fence);
    for (uint32_t p = 0; p < dstPlanes; ++p)
        maintainPlane(SWITCH_DCACHE_INVALIDATE, dstMapped[p].pages, dstMapped[p].pageCount, dstWin[p]);
    switch_dcache_sync();
    return mapErrno(err);
}
