// SPDX-License-Identifier: BSD-2-Clause-Patent
// The slot entry holding memory (mapped now, into the least recently used slot neither scanned nor asked for, if not yet);
// kNoBuffer when every slot is in use or the pages cannot be had. A surface a slot already holds is snapshotted through
// the backing the slot holds scanned, not looked up in the IOSurface cache again (its lock, every swap).
int directSlotFor(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride, uint64_t allocation, bool tiled,
                  int *snapshotError = nullptr, bool allowMap = true, bool *mapNeeded = nullptr
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
                  ,
                  switch_gpu_scanout_look *lookOut = nullptr
#endif
)
{
    if (snapshotError)
        *snapshotError = 0;
    if (mapNeeded)
        *mapNeeded = false;
    SwitchNativeScanout snapshot = {};
    switch_gpu_backing *held = nullptr;
    int heldSlot = -1;
    for (unsigned k = 0; k < kSlots; ++k) {
        if (slots[k].memory == memory && slots[k].surface == surface) {
            held = scanoutHeld[k];
            heldSlot = static_cast<int>(k);
            break;
        }
    }
    int snap = 0;
    if ((!held || switch_native_scanout_pitch_held(surface, held, &snapshot)) &&
        (snap = switch_native_scanout_pitch(surface, &snapshot)) != 0) {
        if (snapshotError)
            *snapshotError = snap;
        return kNoBuffer;
    }
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    switch_gpu_cpu_lease_look(snapshot.lease.lease, lookOut ? lookOut : &directLook);
#endif
    const uint64_t offset = snapshot.pitchOffset;
    const uint32_t pages = static_cast<uint32_t>((allocation + 4095) / 4096);
    if ((offset & 4095) || offset / 4096 > snapshot.allocation.page_count ||
        pages > snapshot.allocation.page_count - offset / 4096) {
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    const auto reuseSlot = [&](unsigned k) -> int {
        auto &slot = slots[k];
        bool tookSnapshot = false;
        if (slot.read && slot.read->lease) {
            if (slot.read->allocation.content_generation != snapshot.allocation.content_generation ||
                (snapshot.promiseCount && !switch_native_scanout_same_promises(*slot.read, snapshot))) {
                if (!directSlotPinned(k)) {
                    switch_native_scanout_release(slot.read);
                    *slot.read = snapshot;
                    tookSnapshot = true;
                } else {
                    switch_native_scanout_release(&snapshot);
                    return kNoBuffer;
                }
            } else {
                switch_native_scanout_release(&snapshot);
            }
        } else {
            *slot.read = snapshot;
            tookSnapshot = true;
        }
        const int entry = kSlot0 + static_cast<int>(k);
        const bool pinned = directSlotPinned(k);
        const bool heldTiled = holdLayout(slot, tiled);
        const addr64_t firstPa = slot.firstPa ? slot.firstPa : preparedFirstPa(memory);
        slot.firstPa = firstPa;
        if ((pinned && heldTiled != slot.tiled) ||
            !updateSlotCde(k, heldTiled, pinned, allowMap, mapNeeded)) {
            if (!pinned && !(mapNeeded && *mapNeeded))
                dropSlot(k);
            else if (tookSnapshot && slot.read)
                switch_native_scanout_release(slot.read);
            return kNoBuffer;
        }
        slot.used = ++slotUses;
        slot.tiled = heldTiled;
        return entry;
    };
    if (heldSlot >= 0) {
        const auto &slot = slots[heldSlot];
        if (slot.memory == memory && slot.stride == stride && slot.pages == pages && slot.sourceOffset == offset &&
            slot.allocationId == snapshot.allocation.allocation_id &&
            slot.allocationGeneration == snapshot.allocation.allocation_generation)
            return reuseSlot(static_cast<unsigned>(heldSlot));
    }
    int victim = -1;
    for (unsigned k = 0; k < kSlots; ++k) {
        auto &slot = slots[k];
        if (slot.memory == memory && slot.stride == stride && slot.pages == pages && slot.sourceOffset == offset &&
            slot.allocationId == snapshot.allocation.allocation_id &&
            slot.allocationGeneration == snapshot.allocation.allocation_generation)
            return reuseSlot(k);
        if (!directSlotPinned(k) && (victim < 0 || slots[k].used < slots[victim].used))
            victim = static_cast<int>(k);
    }
    if (!allowMap) {
        if (mapNeeded)
            *mapNeeded = true;
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    if (victim < 0) {
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    auto &slot = slots[victim];
    if (!slot.read)
        slot.read = IONewZero(SwitchNativeScanout, 1);
    if (!slot.read) {
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    const bool hadPages = slot.pages != 0;
    EvictedDirectSlot evicted = detachSlot(static_cast<unsigned>(victim));
    const uint64_t iova = kProbeSlot + static_cast<uint64_t>(victim) * kSlotSpan;
    if (memory->prepare(kIODirectionOut) != kIOReturnSuccess) {
        if (hadPages) {
            lockDomain();
            cleanDomain();
            unlockDomain();
        }
        releaseEvictedDirectSlot(evicted);
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    lockDomain();
    const bool ok = probeDomain.map(iova, snapshot.allocation.pages + offset / 4096, pages, false);
    if (!ok) {
        probeDomain.unmap(iova, pages);
        cleanDomain();
        unlockDomain();
        releaseEvictedDirectSlot(evicted);
        memory->complete(kIODirectionOut);
        switch_native_scanout_release(&snapshot);
        return kNoBuffer;
    }
    unlockDomain();
    const addr64_t firstPa = preparedFirstPa(memory);
    memory->retain();
    surface->retain();
    auto *storage = slot.read;
    slot = {nullptr,
            surface,
            nullptr,
            stride,
            ++slotUses,
            pages,
            tiled,
            storage,
            snapshot.allocation.allocation_id,
            snapshot.allocation.allocation_generation,
            offset,
            firstPa};
    __atomic_store_n(&slot.memory, memory, __ATOMIC_RELEASE);
    *slot.read = snapshot;
    holdScanoutBacking(static_cast<unsigned>(victim));
    // Paired with TegraGM20BTiled decide()'s SEQ_CST fence before switch_gpu_backing_scanned().
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    slot.tiled = holdLayout(slot, tiled);
    lockDomain();
    if (hadPages)
        cleanDomain();
    else
        cleanDomainFresh();
    unlockDomain();
    releaseEvictedDirectSlot(evicted);
    if (!updateSlotCde(static_cast<unsigned>(victim), slot.tiled, false, true, nullptr)) {
        dropSlot(static_cast<unsigned>(victim));
        return kNoBuffer;
    }
    return kSlot0 + victim;
}

// The slot's layout held for as long as the slot lives, once its surface's GPU client has decided it; the layout the
// kick read until then.
static bool holdLayout(DirectSlot &slot, bool tiled)
{
    if (!slot.layout) {
        const addr64_t pa = slot.firstPa ? slot.firstPa : preparedFirstPa(slot.memory);
        int held = 0;
        slot.layout = pa ? tegra_gm20b_surface_hold(pa & ~0xfffULL, &held) : nullptr;
        if (slot.layout)
            return held != 0;
    }
    if (slot.layout) {
        const int live = tegra_gm20b_surface_held_info(slot.layout, nullptr, nullptr);
        if (live >= 0)
            return live != 0;
        return slot.tiled;
    }
    return tiled;
}

static addr64_t preparedFirstPa(IOMemoryDescriptor *memory)
{
    IOByteCount length = 0;
    return memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
}

addr64_t cachedFirstPa(const IOMemoryDescriptor *memory) const
{
    for (unsigned k = 0; k < kSlots; ++k) {
        if (slots[k].memory == memory && slots[k].firstPa)
            return slots[k].firstPa;
    }
    return 0;
}

addr64_t directFirstPa(IOMemoryDescriptor *memory) const
{
    if (const addr64_t pa = cachedFirstPa(memory))
        return pa;
    return surfaceFirstPa(memory);
}

// The GPU driver's word on the surface's pixels (by its first page): the block height of its block-linear layout, -1
// when they are rows.
static addr64_t surfaceFirstPa(IOMemoryDescriptor *memory)
{
    if (!memory || memory->prepare(kIODirectionOut) != kIOReturnSuccess)
        return 0;
    const addr64_t pa = preparedFirstPa(memory);
    memory->complete(kIODirectionOut);
    return pa;
}

static int surfaceBlockLog2Pa(addr64_t pa)
{
    tgm_layout layout = {};
    return (pa != 0u) && tegra_gm20b_surface_layout(pa & ~0xfffULL, &layout) == 1 ? layout.y_log2 : -1;
}

static bool surfaceCompressedPa(addr64_t pa)
{
    return (pa != 0u) && tegra_gm20b_surface_compressed(pa & ~0xfffULL) != 0;
}

static bool surfaceCdeAdmittedPa(addr64_t pa, uint32_t width, uint32_t height,
                                 switch_gpu_cde_info *infoOut = nullptr)
{
    if (!pa)
        return false;
    switch_gpu_cde_info info = {};
    if (tegra_gm20b_surface_cde_info(pa & ~0xfffULL, width, height, kScanCdeMode, &info) != 0)
        return false;
    if (infoOut)
        *infoOut = info;
    if (!info.compressed || !info.contiguous || info.multi_zbc || !info.compbits_pa || !info.compbits_pages ||
        info.compbits_pages > kSlotCdeMaxPages)
        return false;
    const switch_display_cde::CdeSurfaceMetadata meta = {true,
                                                         kProbeSlot + kSlotCdeOffset,
                                                         info.zbc_color,
                                                         0,
                                                         0,
                                                         0,
                                                         false,
                                                         switch_display_cde::kKindC32_2Cra};
    return switch_display_cde::buildWindowCdeForScanout(native_planes::kDepthB8G8R8A8, kBlockSurfaceKind, width, height,
                                                        &meta)
        .admitted;
}

static bool surfaceHeldUnscannable(const void *hold, addr64_t pa, bool heldTiled)
{
    if (hold) {
        tgm_layout layout = {};
        int compressed = 0;
        const int tiled = tegra_gm20b_surface_held_info(hold, &layout, &compressed);
        if (tiled >= 0) {
            if (((tiled == 1) != heldTiled) || (tiled == 1 && layout.y_log2 != kScanBlockLog2))
                return true;
            if (compressed)
                return !heldTiled || !surfaceCdeAdmittedPa(pa, kNativeBlockWidth, kNativeBlockHeight);
            return false;
        }
        return surfaceCompressedPa(pa) && (!heldTiled || !surfaceCdeAdmittedPa(pa, kNativeBlockWidth, kNativeBlockHeight));
    }
    if (heldTiled)
        return true;
    if (pa != 0u) {
        tgm_layout layout = {};
        int comp = 0;
        const int tiled = tegra_gm20b_surface_query(pa & ~0xfffULL, &layout, &comp);
        if (tiled >= 0)
            return tiled == 1 || comp != 0;
    }
    return surfaceCompressedPa(pa);
}

bool updateSlotCde(unsigned k, bool heldTiled, bool pinned, bool allowMap, bool *mapNeeded)
{
    DirectSlot &slot = slots[k];
    const addr64_t pa = slot.firstPa;
    if (surfaceHeldUnscannable(slot.layout, pa, heldTiled))
        return false;
    bool compressed = false;
    if (slot.layout) {
        tgm_layout layout = {};
        int comp = 0;
        if (tegra_gm20b_surface_held_info(slot.layout, &layout, &comp) >= 0)
            compressed = comp != 0;
        else
            compressed = surfaceCompressedPa(pa);
    } else {
        compressed = surfaceCompressedPa(pa);
    }
    if (!compressed) {
        if (slot.compressed && pinned)
            return false;
        slot.compressed = false;
        slot.cdePromised = false;
        slot.cde = {};
        return true;
    }
    if (!heldTiled || static_cast<uint64_t>(slot.pages) * 4096ULL > kSlotCdeOffset)
        return false;
    switch_gpu_cde_info info = {};
    if (!surfaceCdeAdmittedPa(pa, kNativeBlockWidth, kNativeBlockHeight, &info))
        return false;
    const uint64_t cdeIova = kProbeSlot + static_cast<uint64_t>(k) * kSlotSpan + kSlotCdeOffset;
    const switch_display_cde::CdeSurfaceMetadata meta = {true,
                                                         cdeIova,
                                                         info.zbc_color,
                                                         0,
                                                         0,
                                                         0,
                                                         false,
                                                         switch_display_cde::kKindC32_2Cra};
    const switch_display_cde::CdeDecision dec = switch_display_cde::buildWindowCdeForScanout(
        native_planes::kDepthB8G8R8A8, kBlockSurfaceKind, kNativeBlockWidth, kNativeBlockHeight, &meta);
    if (!dec.admitted)
        return false;
    const bool needRemap = slot.cdeIova != cdeIova || slot.cdeCompbitsPa != info.compbits_pa ||
                           slot.cdePages != info.compbits_pages;
    if (needRemap) {
        if (pinned)
            return false;
        if (!allowMap) {
            if (mapNeeded)
                *mapNeeded = true;
            return false;
        }
        uint64_t cdePageList[kSlotCdeMaxPages];
        for (uint32_t i = 0; i < info.compbits_pages; ++i)
            cdePageList[i] = info.compbits_pa + static_cast<uint64_t>(i) * 4096ULL;
        const bool hadCde = slot.cdePages != 0;
        lockDomain();
        if (hadCde)
            probeDomain.unmap(cdeIova, slot.cdePages);
        const bool ok = probeDomain.map(cdeIova, cdePageList, info.compbits_pages, false);
        if (!ok) {
            probeDomain.unmap(cdeIova, info.compbits_pages);
            cleanDomain();
            unlockDomain();
            slot.cdePages = 0;
            slot.cdeIova = 0;
            slot.cdeCompbitsPa = 0;
            slot.compressed = false;
            slot.cdePromised = false;
            slot.cde = {};
            return false;
        }
        if (hadCde)
            cleanDomain();
        else
            cleanDomainFresh();
        unlockDomain();
        slot.cdePages = info.compbits_pages;
        slot.cdeIova = cdeIova;
        slot.cdeCompbitsPa = info.compbits_pa;
    }
    slot.compressed = true;
    slot.cdePromised = info.promised != 0;
    slot.cde = dec.state;
    return true;
}

void refreshSlotCde(int entry)
{
    if (entry < kSlot0)
        return;
    DirectSlot &slot = slots[entry - kSlot0];
    if (!slot.compressed || !slot.firstPa || !slot.cdeIova)
        return;
    switch_gpu_cde_info info = {};
    if (tegra_gm20b_surface_cde_info(slot.firstPa & ~0xfffULL, kNativeBlockWidth, kNativeBlockHeight, kScanCdeMode,
                                     &info) != 0 ||
        !info.compressed || info.multi_zbc)
        return;
    const switch_display_cde::CdeSurfaceMetadata meta = {true,
                                                         slot.cdeIova,
                                                         info.zbc_color,
                                                         0,
                                                         0,
                                                         0,
                                                         false,
                                                         switch_display_cde::kKindC32_2Cra};
    const switch_display_cde::CdeDecision dec = switch_display_cde::buildWindowCdeForScanout(
        native_planes::kDepthB8G8R8A8, kBlockSurfaceKind, kNativeBlockWidth, kNativeBlockHeight, &meta);
    if (dec.admitted) {
        slot.cde = dec.state;
        slot.cdePromised = info.promised != 0;
    }
}

bool directSlotCdeReady(int entry) const
{
    const DirectSlot &slot = slots[entry - kSlot0];
    if (!slot.compressed)
        return true;
    if (!slot.cde.enabled() || !slot.firstPa || !slot.read || !slot.read->lease)
        return false;
    switch_gpu_cde_info info = {};
    if (tegra_gm20b_surface_cde_info(slot.firstPa & ~0xfffULL, kNativeBlockWidth, kNativeBlockHeight, kScanCdeMode,
                                     &info) != 0)
        return false;
    return info.compressed != 0 && info.contiguous != 0 && info.multi_zbc == 0 && info.promised == 0 &&
           info.zbc_color == slot.cde.zbcColor && info.valid_content == slot.read->allocation.content_generation &&
           (info.valid_mode & kScanCdeMode) != 0u;
}

static void surfaceInfoPa(addr64_t pa, const void *hold, int &blockLog2, bool &compressed)
{
    tgm_layout layout = {};
    int comp = 0;
    if (hold) {
        const int tiled = tegra_gm20b_surface_held_info(hold, &layout, &comp);
        if (tiled >= 0) {
            blockLog2 = tiled == 1 ? layout.y_log2 : -1;
            compressed = comp != 0;
            return;
        }
    }
    if (pa != 0u) {
        const int tiled = tegra_gm20b_surface_query(pa & ~0xfffULL, &layout, &comp);
        if (tiled >= 0) {
            blockLog2 = tiled == 1 ? layout.y_log2 : -1;
            compressed = comp != 0;
            return;
        }
    }
    blockLog2 = surfaceBlockLog2Pa(pa);
    compressed = blockLog2 >= 0 && surfaceCompressedPa(pa);
}

static int surfaceBlockLog2(IOMemoryDescriptor *memory)
{
    return surfaceBlockLog2Pa(surfaceFirstPa(memory));
}

static bool surfaceCompressed(IOMemoryDescriptor *memory)
{
    return surfaceCompressedPa(surfaceFirstPa(memory));
}

struct EvictedDirectSlot {
    IOMemoryDescriptor *memory = nullptr;
    OSObject *surface = nullptr;
    void *layout = nullptr;
    SwitchNativeScanout read = {};
};

static void releaseEvictedDirectSlot(EvictedDirectSlot &evicted)
{
    if (evicted.layout)
        tegra_gm20b_surface_unhold(evicted.layout);
    if (evicted.memory) {
        evicted.memory->complete(kIODirectionOut);
        evicted.memory->release();
    }
    OSSafeReleaseNULL(evicted.surface);
    switch_native_scanout_release(&evicted.read);
    evicted = {};
}

EvictedDirectSlot detachSlot(unsigned k)
{
    releaseScanoutBacking(k);
    DirectSlot &slot = slots[k];
    if (slot.pages || slot.cdePages) {
        lockDomain();
        if (slot.pages)
            probeDomain.unmap(kProbeSlot + static_cast<uint64_t>(k) * kSlotSpan, slot.pages);
        if (slot.cdePages)
            probeDomain.unmap(kProbeSlot + static_cast<uint64_t>(k) * kSlotSpan + kSlotCdeOffset, slot.cdePages);
        unlockDomain();
    }
    EvictedDirectSlot evicted = {slot.memory, slot.surface, slot.layout, {}};
    __atomic_store_n(&slot.memory, nullptr, __ATOMIC_RELEASE);
    auto *storage = slot.read;
    if (storage) {
        evicted.read = *storage;
        *storage = {};
    }
    slot = {};
    slot.read = storage;
    return evicted;
}

void dropSlotInternal(unsigned k, bool publish)
{
    const bool hadPages = slots[k].pages != 0 || slots[k].cdePages != 0;
    EvictedDirectSlot evicted = detachSlot(k);
    if (publish && hadPages) {
        lockDomain();
        cleanDomainGranules();
        unlockDomain();
    }
    releaseEvictedDirectSlot(evicted);
}

// A slot's mapping and its surface given back (it is neither scanned nor asked for).
void dropSlot(unsigned k)
{
    dropSlotInternal(k, true);
}

void releaseIdleDirectReadsWorker()
{
    for (unsigned k = 0; k < kSlots; ++k) {
        if (slots[k].read && !directSlotPinned(k))
            switch_native_scanout_release(slots[k].read);
    }
}

void releaseIdleDirectReads()
{
    scheduleIdleDirectReadRelease();
}
