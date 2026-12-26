// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>

#include "../../SwitchPower/SwitchDisplayMemory.h"
#include "../SwitchDisplayCde.h"
#include "../SwitchDisplayComposition.h"
#include "../SwitchDisplayMemoryEnvelope.h"
#include "../SwitchLandscapeWindows.h"
#include "display_dc_test_model.h"

namespace display_test {

inline switch_display_memory_head switchPanelMode()
{
    switch_display_memory_head mode{};
    mode.pixel_clock_hz = 78000000;
    mode.active_width = 720;
    mode.active_height = 1280;
    mode.total_width = 1000;
    mode.total_height = 1300;
    return mode;
}

inline switch_display::Composition makeVideoPlaneSet(native_planes::Matrix matrix, int slot = 1, uint64_t seq = 1,
                                                     uint32_t size = (1280u << 16) | 720, uint32_t stride = 768,
                                                     uint64_t startU = 0)
{
    switch_display::Composition p = {};
    p.window[0].on = true;
    p.window[0].slot = slot;
    p.seq = seq;
    p.window[0].image.visible = p.window[0].image.yuv = true;
    p.window[0].image.matrix = matrix;
    p.window[0].image.options = native_planes::kWinEnable;
    p.window[0].image.size = size;
    p.window[0].image.prescaled = size;
    p.window[0].image.lineStride = stride;
    p.window[0].image.start[1] = startU;
    return p;
}

struct OverlayDisplayBase : DcRegConstants {
    using PlaneSet = switch_display::Composition;
    using Window = switch_landscape::Window;
    using PlaneCommits = switch_display::Compositions<PlaneSet>;
    using Commits = PlaneCommits;
    static constexpr int kNoBuffer = -1;

    bool entryPlaneSet[4] = {};
    PlaneSet sets[Commits::kSlots + 1] = {};
    Commits planeLatch;
    PlaneSet planeTarget = {}, planeHeld = {};
    bool planeHeldSet = false, planeBlending = false, planeFiltersWritten[2] = {};
    bool stats = false, gpuScanout = false, planesOn = true;
    int planeCsc[2][2] = {{-1, -1}, {-1, -1}};
    uint32_t planeBlendSaved[3] = {}, pitchActControl = UINT32_MAX;
    uint64_t planeRequestedAt = 0, frameEnds = 10;
    unsigned stPlaneFlips = 0, stPlaneDropped = 0, deadlines = 0, withdrawals = 0, releases = 0, planeUnderflowRun = 0;

    OverlayDisplayBase()
    {
        planeLatch.values = sets;
    }

    void scanoutMemoryBarrier()
    {}

    void planeReleaseIdle()
    {
        ++releases;
    }

    const void *firstUntaken() const
    {
        return nullptr;
    }

    bool planeWindowIdle() const
    {
        return false;
    }

    void getDisplayDimensions(uint32_t *width, uint32_t *height)
    {
        *width = 720;
        *height = 1280;
    }

    uint32_t planeSlotIova(int slot) const
    {
        return 0x10000000 + uint32_t(slot) * 0x100000;
    }

    const PlaneSet &planeSetOf(int id) const
    {
        return sets[id >= 0 ? id : Commits::kSlots];
    }

    PlaneSet &planeSetOf(int id)
    {
        return sets[id >= 0 ? id : Commits::kSlots];
    }

    void armFlipDeadline()
    {
        ++deadlines;
    }
};

inline native_planes::Layer makeBgraLayer(uint32_t width, uint32_t height)
{
    native_planes::Layer layer;
    layer.kind = native_planes::kKindBgra;
    layer.surface.width = width;
    layer.surface.height = height;
    layer.surface.stride[0] = width * 4;
    layer.surface.allocation = layer.surface.descriptorBytes = uint64_t(width) * height * 4;
    layer.src = {0, 0, int32_t(width), int32_t(height)};
    layer.dst = {0, 0, 720, 1280};
    return layer;
}

struct BandwidthDisplayBase {
    using PlaneSet = switch_display::Composition;
    using Window = switch_landscape::Window;

    bool planeRecovering = false;
    bool entryPlaneSet[4] = {};
    PlaneSet active = {};

    struct Latch {
        bool pending = false;
        int active = 0, armed = -1, superseded = -1;

        bool requested() const
        {
            return pending;
        }
    } planeLatch;

    bool planeHeldSet = false, gpuScanout = false, overlaysIdle = true;

    bool planeWindowIdle() const
    {
        return overlaysIdle;
    }

    void getDisplayDimensions(uint32_t *width, uint32_t *height)
    {
        *width = 720;
        *height = 1280;
    }

    const PlaneSet &planeSetOf(int) const
    {
        return active;
    }

    static Window planeWindowOf(const PlaneSet &set, unsigned index)
    {
        return switch_landscape::windowsOf(set.landscape).overlay[index];
    }

    bool landscapeOn() const
    {
        return active.landscape;
    }
};

}  // namespace display_test
