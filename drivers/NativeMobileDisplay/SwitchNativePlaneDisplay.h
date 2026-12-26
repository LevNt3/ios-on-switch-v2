// SPDX-License-Identifier: BSD-2-Clause-Patent
int planeNativeSlotFor(OSObject *surface, const native_planes::Layer &layer, uint32_t width, uint32_t height,
                       native_planes::Image &image, bool &resolved)
{
    SwitchNativeScanout scanout = {};
    int error = switch_native_scanout_acquire(surface, &scanout);
    resolved = true;
    // Only a surface with no native picture, one the window cannot take, or a retired one falls back to its pitch
    // representation; a busy one (-16) keeps the frame on screen rather than read the representation being replaced.
    if (error && error != -2 && error != -95 && error != SWITCH_GPU_BACKING_STALE) {
        switch_native_scanout_release(&scanout);
        return error;
    }
    const bool native =
        !error && switch_native_plane_image(layer, width, height, scanout.view.layout, scanout.view.crop.x,
                                            scanout.view.crop.y, image, switch_display_traits());
    if (!native) {
        switch_native_scanout_release(&scanout);
        error = switch_native_scanout_pitch(surface, &scanout);
        tgm_layout block = {};
        if (!error && !native_planes::imageOf(layer, width, height, image, surfaceLayout(surface, block, &scanout)))
            error = -95;
        if (!error && scanout.pitchOffset) {
            const uint64_t offset = scanout.pitchOffset;
            if (offset > UINT64_MAX - image.readHigh - 4095) {
                error = -22;
            } else {
                image.start[0] += offset;
                image.start[1] += offset;
                image.readLow = (image.readLow + offset) & ~4095ULL;
                image.readHigh = (image.readHigh + offset + 4095) & ~4095ULL;
            }
        }
    }
    if (error) {
        switch_native_scanout_release(&scanout);
        return error;
    }
    const int slot = planeUseNoted(planeMapSnapshot(scanout, image), surface);
    if (native && slot >= 0 && stats)
        ++stPlaneNative;
    return slot;
}

static bool planeSlotMatchesRange(const PlaneSlot &slot, const SwitchNativeScanout &scanout,
                                  const native_planes::Image &image)
{
    return slot.native && slot.mappedAllocation == scanout.allocation.allocation_id &&
           slot.mappedGeneration == scanout.allocation.allocation_generation && slot.low == image.readLow &&
           slot.high == image.readHigh;
}

static bool planeSlotMatchesContent(const PlaneSlot &slot, const SwitchNativeScanout &scanout)
{
    return slot.native->lease && slot.native->allocation.content_generation == scanout.allocation.content_generation &&
           (!scanout.promiseCount || switch_native_scanout_same_promises(*slot.native, scanout));
}

int planeMapSnapshot(SwitchNativeScanout &scanout, const native_planes::Image &image, int avoid = -1)
{
    const auto &allocation = scanout.allocation;
    if (!image.visible) {
        switch_native_scanout_release(&scanout);
        return -2;
    }
    if (!allocation.pages || image.readHigh <= image.readLow || image.readHigh - image.readLow > kPlaneSlotSpan ||
        image.readHigh > (uint64_t(allocation.page_count) << 12)) {
        switch_native_scanout_release(&scanout);
        return -95;
    }
    const bool wantTiled = image.surfaceKind != 0;
    const uint64_t basePage = scanout.pitchOffset >> 12;
    const uint64_t firstPa = basePage < allocation.page_count ? (allocation.pages[basePage] & ~0xfffULL) : 0;
    switch_gpu_backing *const backing = scanout.view.native;
    for (unsigned k = 0; k < kPlaneSlots; ++k) {
        auto &slot = planeSlots[k];
        if (int(k) == avoid || slot.tiled != wantTiled || !planeSlotMatchesRange(slot, scanout, image))
            continue;
        if (planeSlotMatchesContent(slot, scanout) && (!backing || slot.scanoutBacking == backing)) {
            if (firstPa && !slot.layout) {
                int held = 0;
                void *heldLayout = tegra_gm20b_surface_hold(firstPa, &held);
                if (heldLayout && (held != 0) != wantTiled) {
                    tegra_gm20b_surface_unhold(heldLayout);
                    switch_native_scanout_release(&scanout);
                    return -95;
                }
                slot.layout = heldLayout;
                slot.firstPa = firstPa;
            }
            if (firstPa && planeSlotCompressed(slot.layout, firstPa)) {
                if (!planeSlotBusy(int(k)))
                    planeDropSlot(k);
                switch_native_scanout_release(&scanout);
                return -95;
            }
            slot.used = ++planeSlotUses;
            switch_native_scanout_release(&scanout);
            return int(k);
        }
    }
    switch_gpu_backing *heldBacking = backing;
    if (heldBacking) {
        switch_gpu_backing_retain(heldBacking);
        switch_gpu_backing_scanout(heldBacking, 1);
    }
    int held = 0;
    void *layout = firstPa ? tegra_gm20b_surface_hold(firstPa, &held) : nullptr;
    const auto releaseLocal = [&] {
        if (layout) {
            tegra_gm20b_surface_unhold(layout);
            layout = nullptr;
        }
        if (heldBacking) {
            switch_gpu_backing_scanout(heldBacking, 0);
            switch_gpu_backing_release(heldBacking);
            heldBacking = nullptr;
        }
    };
    if ((layout && (held != 0) != wantTiled) || (firstPa && planeSlotCompressed(layout, firstPa))) {
        releaseLocal();
        switch_native_scanout_release(&scanout);
        return -95;
    }
    int mapped = -1;
    for (unsigned k = 0; k < kPlaneSlots; ++k) {
        auto &slot = planeSlots[k];
        if (int(k) == avoid || !planeSlotMatchesRange(slot, scanout, image))
            continue;
        if (slot.tiled == wantTiled && planeSlotMatchesContent(slot, scanout)) {
            if (!slot.scanoutBacking && heldBacking) {
                slot.scanoutBacking = heldBacking;
                heldBacking = nullptr;
            }
            if (!slot.layout && layout) {
                slot.layout = layout;
                slot.firstPa = firstPa;
                layout = nullptr;
            }
            slot.used = ++planeSlotUses;
            releaseLocal();
            switch_native_scanout_release(&scanout);
            return int(k);
        }
        if (mapped < 0 && !planeSlotBusy(int(k)))
            mapped = int(k);
    }
    if (mapped >= 0) {
        auto &slot = planeSlots[mapped];
        planeUseRelease(unsigned(mapped));
        switch_native_scanout_deliver(slot.native);
        switch_native_scanout_release(slot.native);
        planeReleaseScanoutBacking(unsigned(mapped));
        planeReleaseLayout(unsigned(mapped));
        slot.scanoutBacking = heldBacking;
        slot.layout = layout;
        slot.firstPa = firstPa;
        *slot.native = scanout;
        scanout = {};
        slot.tiled = wantTiled;
        slot.used = ++planeSlotUses;
        return mapped;
    }
    const int placed = planeSlotPlace(image.readLow, image.readHigh, avoid);
    if (placed < 0) {
        releaseLocal();
        switch_native_scanout_release(&scanout);
        return placed;
    }
    auto &slot = planeSlots[placed];
    if (!slot.native)
        slot.native = IONewZero(SwitchNativeScanout, 1);
    const uint32_t first = uint32_t(image.readLow >> 12), count = uint32_t((image.readHigh - image.readLow) >> 12);
    lockDomain();
    const bool mappedOk = slot.native && probeDomain.map(slot.iova, allocation.pages + first, count, false);
    if (mappedOk)
        cleanDomainFresh();
    unlockDomain();
    if (!mappedOk) {
        releaseLocal();
        planeDropSlot(unsigned(placed));
        switch_native_scanout_release(&scanout);
        return -1;
    }
    slot.mappedAllocation = allocation.allocation_id;
    slot.mappedGeneration = allocation.allocation_generation;
    planeForgets.publish(unsigned(placed), slot.mappedAllocation);
    switch_gpu_backing_note_mapped(scanout.view.native, SWITCH_GPU_ENGINE_DISPLAY);
    slot.scanoutBacking = heldBacking;
    slot.layout = layout;
    slot.firstPa = firstPa;
    *slot.native = scanout;
    scanout = {};
    slot.tiled = wantTiled;
    slot.used = ++planeSlotUses;
    planeNoteMapped(slot.mappedAllocation, slot.mappedGeneration);
    if (stats)
        ++stPlaneMaps;
    return placed;
}

// What the overlay's scanout is ordered after: its picture's (switch_native_scanout_dependencies), then its surface's
// writer promises (SwitchGpuWriterPromise.h), which the set's GPU fence acquires.
static uint32_t planeOverlayDependencies(const SwitchNativeScanout &native, switch_gpu_backing_token *tokens)
{
    return switch_native_scanout_dependencies(native, tokens, kPlaneOverlayDependencies);
}

// A picture's producer, a recorded turn's request wait or a writer promise not complete yet: the set goes out once the
// GPU has seen them complete (planeFence), never before.
static bool planeOverlayWaits(const SwitchNativeScanout &native)
{
    switch_gpu_backing_token tokens[kPlaneOverlayDependencies];
    const uint32_t count = planeOverlayDependencies(native, tokens);
    for (uint32_t i = 0; i < count; ++i)
        if (switch_gpu_backing_token_external_status(&tokens[i]) != 1)
            return true;
    return false;
}

unsigned planeDependencies(const PlaneSet &set, switch_gpu_backing_token tokens[kPlaneDependencies]) const
{
    unsigned count = 0;
    for (const auto &overlay : set.window) {
        if (!overlay.on)
            continue;
        const auto *native = planeSlots[overlay.slot].native;
        if (native && native->lease)
            count += planeOverlayDependencies(*native, tokens + count);
    }
    return count;
}

// A set's frames are on the panel (or will never be): recorded turns' request signals go.
void planeDeliver(const PlaneSet &set)
{
    for (const auto &overlay : set.window)
        if (overlay.on && planeSlots[overlay.slot].native)
            switch_native_scanout_deliver(planeSlots[overlay.slot].native);
}

void planeNextDependencies(TegraScanoutCopy &copy, switch_gpu_backing_token tokens[kPlaneDependencies]) const
{
    if (!planeNextSet)
        return;
    copy.dependencyCount = planeDependencies(planeNext, tokens);
    copy.dependencies = copy.dependencyCount ? tokens : nullptr;
}
