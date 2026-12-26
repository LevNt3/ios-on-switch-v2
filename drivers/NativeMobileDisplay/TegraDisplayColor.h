// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOMobileFramebuffer's colour contract, as J120AP's AppleCLCD keeps it, on DC A's colour management unit: True Tone and
// Night Shift (CoreBrightness through QuartzCore: SetMatrix location 9, SetBrightnessCorrection), the accessibility
// filters (SwapSetColorMatrix location 2, SetParameter 3 for Reduce White Point, SetColorRemapMode for Classic Invert and
// Grayscale), SetContrast and the gamma table. The CMU sits after window blending, so window B's video gets the same
// transform. Only DC A's volatile registers change: CMU LUT1/LUT2/CSC and DISP_COLOR_CONTROL's CMU_ENABLE. With nothing
// asked for the CMU is bypassed and the picture is the one hekate set up.
//
// The IOMobileFramebuffer calls come from any thread and serialize on their own lock, which nothing at a frame end takes.
// Whole-table LUT and window palette writes run on the work loop (the action) while the CMU is bypassed and latched off,
// and only <=9-word CSC-only updates while the CMU is live run in the primary frame-end filter during vertical blanking.
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include "TegraDisplayColorMath.h"
#include "TegraDisplayColorPublish.h"
#include "TegraDisplayPalette.h"
#include "../../kits/SwitchMMIO/SwitchMMIOWords.h"

class TegraDisplayColor {
public:
    bool init();
    void free();

    // Under the work-loop gate, with DC A's interrupt not yet attached, then disabled (no filter runs): DC A mapped,
    // then unmapped.
    void attach(SwitchMMIOWords registers);
    void detach();

    IOReturn getGammaTable(void *table);
    IOReturn setGammaTable(const void *table);
    IOReturn getMatrix(uint32_t location, void *matrix);
    IOReturn setMatrix(uint32_t location, const void *matrix);
    IOReturn setContrast(const void *contrast);
    IOReturn setColorRemapMode(uint32_t mode);
    IOReturn getColorRemapMode(uint32_t *mode);
    IOReturn setBrightnessCorrection(uint32_t correction);
    IOReturn swapSetColorMatrix(const void *matrix, uint32_t location, uint32_t flags);
    IOReturn setAccessibilityScale(uint32_t scale);
    // The family's SetParameter 6 (EDRDisplayFactor.h): the whole output times `factor` from the next frame end.
    void setEdrFactor(float factor);

    // CP_ENABLE once a per-channel gamma table is in the windows' palettes (TegraDisplayPalette.h), else 0. No lock.
    uint32_t windowOptions();

    // Debug kernels: the setters' lock's takes since init (counted under it), for the display's stats line.
    uint32_t lockTakes() const
    {
        return __atomic_load_n(&takes, __ATOMIC_RELAXED);
    }

    // Under the gate: a blank swap's black, from the next frame on, and its end at the first flip latched after it.
    void setBlank(bool blank);

    // Under the gate: the newest generation published, and whether the frame-end action has settled it.
    uint32_t generation() const
    {
        return unit.publishedGeneration();
    }

    bool settledThrough(uint32_t generation) const
    {
        return unit.settledThrough(generation);
    }

    // DC A's frame end: the filter (primary interrupt context) writes changed tables, the action (work-loop gate) moves
    // the enable bit. Each change holds the frame end (native_legacy_frame_end_hold) until both are done. Neither locks.
    void frameEndFilter();
    void frameEndAction(bool mayRequest);

    // Under the gate, after tegra_display_power_up() reset DC A, before the resume's GENERAL_ACT_REQ: the tables and the
    // enable bit back, latching with that request.
    void restoreAfterPowerUp();

    // A panic's screen without the transform (a colour filter or a low white point could hide its text): the CMU bypassed
    // with the caller's next GENERAL_ACT_REQ. Stores only, from any context, the controller clocked.
    static void bypassForPanic(SwitchMMIOWords registers);

private:
    struct Platform {
        static void hold();
        static void release();
        static void deviceWritesDone();
    };

    bool stageGammaTable(const void *table);
    void publishPending();
    template <typename Change> IOReturn change(Change body);
    IOReturn applyMatrix(const char *caller, uint32_t location, switch_color::Matrix &target,
                         const switch_color::Matrix &value);
    IOReturn updateCachedU32(uint32_t &field, uint32_t &cached, uint32_t value, uint32_t *previousOut = nullptr,
                             bool *changedOut = nullptr);
    void noteLock();

    // Short spinlock protecting inputs, gammaTable, palette staging, and publication handoff;
    // never held during LUT/CSC build(), IOLog(), or DC A MMIO.
    IOSimpleLock *stateLock = nullptr;
    uint32_t takes = 0;
    uint32_t edrScaleCached = 0;
    uint32_t correctionCached = 0;
    uint32_t accessibilityScaleCached = 0;
    uint32_t remapModeCached = 0;
    uint32_t contrastCached = 0;
    uint8_t blankCached = 0;
    bool attached = false;
    uint32_t inputSeq = 0;
    uint32_t publishedSeq = 0;
    uint32_t paletteSeq = 0;
    uint32_t publishedPaletteSeq = 0;
    SwitchMMIOWords dc;
    switch_color::ColourPublication<Platform> unit;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    bool announced = false;  // the last enable was logged (a blank alone is not); the action's
#endif
    switch_color::Inputs inputs;
    uint32_t gammaTable[switch_color::kGammaWords];
    bool paletteOn = false;
    uint32_t paletteWords[switch_color::kPaletteWords];
#if ((defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)) && defined(SWITCH_STATS_FRAME) && \
    SWITCH_STATS_FRAME
    uint16_t loggedCsc[switch_color::kCscWords];
#endif
};
