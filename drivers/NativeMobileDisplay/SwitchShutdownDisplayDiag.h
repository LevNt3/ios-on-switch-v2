// SPDX-License-Identifier: BSD-2-Clause-Patent
// Debug-only one-shot shutdown display state & center-patch DRAM sampler.
// Included in NativeLegacyDisplay.cpp under DEVELOPMENT || DEBUG only; compiles completely out of release.
#pragma once
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
#include "../../diagnostics/switch/SwitchPowerTrail.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "../TegraGM20B/TegraGM20BLayout.h"

struct SwitchShutdownDisplayDiag {
    struct PatchStats {
        uint32_t crc;
        uint32_t lit;
        uint32_t sampled;
        uint32_t mod3[3];
        uint16_t minX, maxX, minY, maxY;
    };

    struct SnapshotRecord {
        bool valid;
        uint32_t startAddr, kind, stride, options;
        int entry;
        PatchStats dc;
        PatchStats alt;
    };

    static inline volatile uint32_t gBusy = 0;
    static inline SnapshotRecord gInitial = {};
    static inline uint64_t gCleanedPages[1024] = {};
    static inline uint32_t gCleanedCount = 0;

    static bool markPageCleaned(uint64_t pagePa)
    {
        for (uint32_t i = 0; i < gCleanedCount; ++i) {
            if (gCleanedPages[i] == pagePa)
                return false;
        }
        if (gCleanedCount < 1024u)
            gCleanedPages[gCleanedCount++] = pagePa;
        return true;
    }

    static bool readPixelAt(const NativeLegacyDisplay *display, int entry, uint64_t off, uint32_t *outPixel)
    {
        if (entry >= 0 && entry < NativeLegacyDisplay::kSlot0) {
            IOMemoryMap *const map = (entry == 0) ? display->blockMapping : display->scanMappings[entry];
            if (!map)
                return false;
            const uint64_t len = map->getLength();
            if (off + 4u > len)
                return false;
            const auto *base = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
            if (!base)
                return false;
            *outPixel = static_cast<uint32_t>(base[off]) | (static_cast<uint32_t>(base[off + 1]) << 8) |
                        (static_cast<uint32_t>(base[off + 2]) << 16) | (static_cast<uint32_t>(base[off + 3]) << 24);
            return true;
        }
        if (entry < NativeLegacyDisplay::kSlot0 ||
            entry >= NativeLegacyDisplay::kSlot0 + static_cast<int>(NativeLegacyDisplay::kSlots))
            return false;
        const auto &slot = display->slots[entry - NativeLegacyDisplay::kSlot0];
        const SwitchNativeScanout *const read = slot.read;
        if (!read || !read->allocation.pages || read->allocation.page_count == 0u ||
            read->allocation.page_count > 16384u)
            return false;
        const uint64_t totalOff = slot.sourceOffset + off;
        const uint64_t pageIdx = totalOff >> 12;
        if (pageIdx >= read->allocation.page_count)
            return false;
        const uint64_t pagePa = read->allocation.pages[pageIdx] & ~0xfffULL;
        if (!pagePa || !switch_dma_pa_managed(pagePa))
            return false;
        size_t avail = 4096;
        const uint64_t pageVa = phystokv_range(pagePa, &avail);
        if (!pageVa || avail < 4096)
            return false;
        if (markPageCleaned(pagePa))
            switch_dcache_clean_invalidate(reinterpret_cast<const void *>(pageVa), 4096);
        const auto *ptr = reinterpret_cast<const uint32_t *>(pageVa + (totalOff & 0xffcULL));
        *outPixel = *ptr;
        return true;
    }

    static PatchStats sampleCenterPatch(const NativeLegacyDisplay *display, int entry, uint32_t bufW, uint32_t bufH,
                                        uint32_t rowBytes, bool tiled, uint8_t yLog2)
    {
        PatchStats out = {};
        out.crc = 2166136261u;
        out.minX = 0xffffu;
        out.minY = 0xffffu;
        if (rowBytes < 64u || rowBytes > 16384u)
            return out;
        if (tiled && (rowBytes & 63u) != 0u)
            return out;
        const uint32_t patchW = bufW > 608u ? 608u : bufW;
        const uint32_t patchH = bufH > 384u ? 384u : bufH;
        const uint32_t x0 = (bufW - patchW) / 2u;
        const uint32_t y0 = (bufH - patchH) / 2u;
        const uint32_t x1 = x0 + patchW;
        const uint32_t y1 = y0 + patchH;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                const uint64_t off = tiled ? tgm_layout_offset_of(rowBytes, yLog2, x * 4u, y)
                                           : (static_cast<uint64_t>(y) * rowBytes + static_cast<uint64_t>(x) * 4u);
                uint32_t px = 0;
                if (!readPixelAt(display, entry, off, &px))
                    continue;
                ++out.sampled;
                out.crc = (out.crc ^ (px & 0x00ffffffu)) * 16777619u;
                const uint32_t b = px & 0xffu;
                const uint32_t g = (px >> 8) & 0xffu;
                const uint32_t r = (px >> 16) & 0xffu;
                if (r > 24u || g > 24u || b > 24u) {
                    ++out.lit;
                    ++out.mod3[((x >> 4) + 3u - ((y >> 4) % 3u)) % 3u];
                    if (x < out.minX)
                        out.minX = static_cast<uint16_t>(x);
                    if (x > out.maxX)
                        out.maxX = static_cast<uint16_t>(x);
                    if (y < out.minY)
                        out.minY = static_cast<uint16_t>(y);
                    if (y > out.maxY)
                        out.maxY = static_cast<uint16_t>(y);
                }
            }
        }
        if (!out.lit) {
            out.minX = out.maxX = out.minY = out.maxY = 0;
        }
        return out;
    }

    static void capture(const char *stage, char *summary, size_t size)
    {
        if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL)) {
            if (summary && size)
                (void)snprintf(summary, size, "; disp:busy");
            return;
        }
        const char *const tag = stage ? stage : "?";
        NativeLegacyDisplay *const display = __atomic_load_n(&NativeLegacyDisplay::primaryDisplay, __ATOMIC_ACQUIRE);
        const bool clocked = __atomic_load_n(&gPanicRestore.hwClocked, __ATOMIC_ACQUIRE);
        const bool hwSusp = __atomic_load_n(&gPanicRestore.hwSuspended, __ATOMIC_ACQUIRE);
        if (!display || !clocked || hwSusp || !display->dc) {
            switch_power_trail("disp[%s]: off(d=%d clk=%d susp=%d)", tag, display != nullptr, clocked, hwSusp);
            if (summary && size)
                (void)snprintf(summary, size, "; disp:off(clk=%d,susp=%d)", clocked, hwSusp);
            __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
            return;
        }

        uint32_t winAOpt = 0, winAStart = 0, winAKind = 0, winAStride = 0;
        uint32_t winBOpt = 0, winBStart = 0, winBKind = 0;
        uint32_t winCOpt = 0, winCStart = 0, winCKind = 0;
        uint32_t stateCtrl = 0;
        {
            const boolean_t irq = ml_set_interrupts_enabled(FALSE);
            const SwitchMMIOWords dc = display->dc;
            const uint32_t prevAccess = dc[kDcStateAccess];
            const uint32_t baseAccess = prevAccess & ~(kReadMuxActive | kWriteMuxActive);
            dc[kDcStateAccess] = baseAccess | kReadMuxActive;
            winAOpt = dc[switch_landscape::windowBase(switch_landscape::kA) + 0x00u];
            winAStride = dc[switch_landscape::windowBase(switch_landscape::kA) + 0x0au];
            winAStart = dc[switch_landscape::bufferBase(switch_landscape::kA) + 0x00u];
            winAKind = dc[switch_landscape::bufferBase(switch_landscape::kA) + 0x0bu];
            winBOpt = dc[switch_landscape::windowBase(switch_landscape::kB) + 0x00u];
            winBStart = dc[switch_landscape::bufferBase(switch_landscape::kB) + 0x00u];
            winBKind = dc[switch_landscape::bufferBase(switch_landscape::kB) + 0x0bu];
            winCOpt = dc[switch_landscape::windowBase(switch_landscape::kC) + 0x00u];
            winCStart = dc[switch_landscape::bufferBase(switch_landscape::kC) + 0x00u];
            winCKind = dc[switch_landscape::bufferBase(switch_landscape::kC) + 0x0bu];
            stateCtrl = dc[kDcStateControl];
            dc[kDcStateAccess] = prevAccess;
            ml_set_interrupts_enabled(irq);
        }

        const int entry = display->surfaceIndex(winAStart);
        int slotTiled = -1, slotLayout = -1, gpuTiled = -1, gpuComp = -1;
        uint32_t gpuYLog2 = 0, slotStride = 0;
        if (entry >= NativeLegacyDisplay::kSlot0 &&
            entry < NativeLegacyDisplay::kSlot0 + static_cast<int>(NativeLegacyDisplay::kSlots)) {
            const auto &slot = display->slots[entry - NativeLegacyDisplay::kSlot0];
            slotTiled = slot.tiled ? 1 : 0;
            slotLayout = slot.layout != nullptr ? 1 : 0;
            slotStride = static_cast<uint32_t>(slot.stride);
            if (slot.layout) {
                tgm_layout gl = {};
                int comp = 0;
                gpuTiled = tegra_gm20b_surface_held_info(slot.layout, &gl, &comp);
                gpuComp = comp;
                gpuYLog2 = gl.y_log2;
            } else if (slot.firstPa && strcmp(tag, "stalled") != 0) {
                tgm_layout gl = {};
                int comp = 0;
                gpuTiled = tegra_gm20b_surface_query(slot.firstPa & ~0xfffULL, &gl, &comp);
                gpuComp = comp;
                gpuYLog2 = gl.y_log2;
            }
        }

        const bool scanCol = (winAOpt & kScanColumn) != 0u;
        const uint32_t bufW = scanCol ? 1280u : 720u;
        const uint32_t bufH = scanCol ? 720u : 1280u;
        const uint32_t rowBytes = winAStride & 0xffffu;
        const bool dcTiled = (winAKind & 3u) == 2u;
        const uint8_t dcYLog2 = static_cast<uint8_t>((winAKind >> 4) & 7u);
        const uint32_t altRow =
            dcTiled ? (slotStride >= 64u ? slotStride : ((bufW * 4u + 255u) & ~255u)) : ((rowBytes + 63u) & ~63u);

        gCleanedCount = 0;
        const auto dcPatch = sampleCenterPatch(display, entry, bufW, bufH, rowBytes, dcTiled, dcYLog2);
        const auto altPatch = sampleCenterPatch(display, entry, bufW, bufH, altRow, !dcTiled, 4u);

        const bool winBOn = (winBOpt & kWinEnable) != 0u;
        const bool winCOn = (winCOpt & kWinEnable) != 0u;
        const char *delta = "T0";
        if (!gInitial.valid) {
            gInitial = {true, winAStart, winAKind, winAStride, winAOpt, entry, dcPatch, altPatch};
        } else {
            const bool same = gInitial.startAddr == winAStart && gInitial.kind == winAKind &&
                              gInitial.stride == winAStride && gInitial.dc.crc == dcPatch.crc &&
                              gInitial.dc.lit == dcPatch.lit;
            delta = same ? "SAME" : "DIFF";
        }

        switch_power_trail("disp[%s]: A=%#x k=%#x s=%u opt=%#x sc=%#x", tag, winAStart, winAKind, rowBytes, winAOpt,
                           stateCtrl);
        switch_power_trail("disp[%s]: ent=%d f=%d p=%d sT=%d L=%d gT=%d/%u c=%d", tag, entry, display->ring.front,
                           display->ring.pending, slotTiled, slotLayout, gpuTiled, gpuYLog2, gpuComp);
        if (winBOn || winCOn) {
            switch_power_trail("disp[%s]: B=%d(%#x,%#x) C=%d(%#x,%#x)", tag, winBOn, winBStart, winBKind, winCOn,
                               winCStart, winCKind);
        }
        switch_power_trail("disp[%s]: dc=%08x(%s) lit=%u m3=%u/%u/%u", tag, dcPatch.crc, delta, dcPatch.lit,
                           dcPatch.mod3[0], dcPatch.mod3[1], dcPatch.mod3[2]);
        switch_power_trail("disp[%s]: box=%u,%u-%u,%u alt=%u m3=%u/%u/%u", tag, dcPatch.minX, dcPatch.minY,
                           dcPatch.maxX, dcPatch.maxY, altPatch.lit, altPatch.mod3[0], altPatch.mod3[1],
                           altPatch.mod3[2]);
        if (strcmp(tag, "stalled") != 0) {
            switch_power_journal("disp[%s]: A=%#x k=%#x s=%u opt=%#x ent=%d sT=%d L=%d gT=%d/%u c=%d B=%d C=%d", tag,
                                 winAStart, winAKind, rowBytes, winAOpt, entry, slotTiled, slotLayout, gpuTiled,
                                 gpuYLog2, gpuComp, winBOn, winCOn);
            switch_power_journal("disp[%s]: dc=%08x(%s) lit=%u m3=%u/%u/%u box=%u,%u-%u,%u alt=%u(%u/%u/%u)", tag,
                                 dcPatch.crc, delta, dcPatch.lit, dcPatch.mod3[0], dcPatch.mod3[1], dcPatch.mod3[2],
                                 dcPatch.minX, dcPatch.minY, dcPatch.maxX, dcPatch.maxY, altPatch.lit, altPatch.mod3[0],
                                 altPatch.mod3[1], altPatch.mod3[2]);
        }
        if (summary && size) {
            (void)snprintf(summary, size,
                           "; disp A:k=%#x s=%u e=%d gT=%d(%u) B=%d C=%d %s=%08x lit=%u m3=%u/%u/%u alt=%u(%u/%u/%u)",
                           winAKind, rowBytes, entry, gpuTiled, gpuYLog2, winBOn, winCOn, delta, dcPatch.crc,
                           dcPatch.lit, dcPatch.mod3[0], dcPatch.mod3[1], dcPatch.mod3[2], altPatch.lit,
                           altPatch.mod3[0], altPatch.mod3[1], altPatch.mod3[2]);
        }
        __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    }
};

extern "C" void switch_display_shutdown_snapshot(const char *stage, char *summary, size_t size)
{
    SwitchShutdownDisplayDiag::capture(stage, summary, size);
}
#endif
