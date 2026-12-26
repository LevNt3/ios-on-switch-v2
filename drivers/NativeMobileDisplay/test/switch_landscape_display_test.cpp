// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchLandscapeDisplay.h's change of mode against DC A's register file: held until a quiet frame end, then the UI's
// registers onto the other window and the overlays onto theirs in one request for all three windows; the latch
// verified on the UI window; the exits that cannot wait.
#include <gtest/gtest.h>
#include <array>
#include <stdexcept>
#include "../SwitchLandscape.h"
#include "display_overlay_test_base.h"

namespace {
int switch_emc_display_memory_ready()
{
    return 1;
}

int reserveError;

int switch_emc_display_memory_reserve(const switch_display_memory_head *)
{
    return reserveError;
}

void IOLog(const char *, ...)
{}

[[noreturn]] void panic(const char *, ...)
{
    throw std::runtime_error("display panic");
}

using SwitchMMIOWords = uint32_t *;
using namespace native_planes;

struct Display : display_test::OverlayDisplayBase {
    std::array<uint32_t, 4096> registers = {};
    uint32_t *dc = registers.data();

    struct Slot {
        uint64_t low = 0;
    } planeSlots[8];

    unsigned kicks = 0, mediaFromGate = 0;
    uint64_t retiredUnshown = 0;

    struct Ring {
        int front = 0, pending = kNoBuffer, drawing = kNoBuffer, held = kNoBuffer, superseded = kNoBuffer;
    } ring;

    struct Probe {
        bool on = false;

        bool active() const
        {
            return on;
        }
    } probe, planeProbe;

    struct Panic {
        bool panicking = false, landscape = false;
        uint32_t uiDepth = 0;
    } gPanicRestore;

    bool transferred = false, copyQueued = false, planeFencePending = false, probeRequest = false;
    bool tapeAttached = false, tapeSettle = false, hwSuspended = false, scanoutStopped = false, kickDeferred = false;

    static bool asyncPresentBusy()
    {
        return false;
    }

    Display()
    {
        landscapeState = {};
        reserveError = 0;
        planeBlendSaved[0] = 0x00ff0000u | 255;
        EXPECT_TRUE(displayMemory.configure(display_test::switchPanelMode(), 720, 1280, false));
        for (unsigned i = 0; i < 3; ++i)
            dc[kWinABase + kBlendLayer + i] = planeBlendSaved[i];
        ui(kWinABase);
    }

    void ui(uint32_t base)
    {
        dc[base + kColorDepth] = kDepthB8G8R8A8;
        dc[base + kSize] = 1280u << 16 | 720;
        dc[base + kPrescaled] = 1280u << 16 | 2880;
        dc[base + kDdaIncrement] = 0x10001000;
        dc[base + kLineStride] = 3072;
        dc[base + 0x40 + kStartAddr] = frontAddress;
        dc[base + 0x40 + kSurfaceKind] = 2 | 4 << 4;
        dc[base + kOptions] = kWinEnable;
    }

    static constexpr uint32_t frontAddress = 0xc0000000;

    uint32_t expectedStart() const
    {
        return frontAddress;
    }

    uint32_t uiActive(uint32_t index) const
    {
        const uint32_t base = landscapeOn() ? kWinBBase : kWinABase;
        return dc[index >= 0x800 ? base + 0x40 + (index - 0x800) : base + (index - 0x700)];
    }

    char uiName() const
    {
        return landscapeOn() ? 'B' : 'A';
    }

    static bool columnScanBusy()
    {
        return false;
    }

    static bool windowProbeHolds()
    {
        return false;
    }

    static bool host1xFlipBusy()
    {
        return false;
    }

    void withdrawCompletionFlip()
    {
        ++withdrawals;
    }

    void mediaFlipFromGate()
    {
        ++mediaFromGate;
    }

    bool failEnter = false;

    bool landscapeRunFailsEnter()
    {
        const bool fail = failEnter;
        failEnter = false;
        return fail;
    }

    static bool mediaFlipIdle()
    {
        return true;
    }

    void chainPanicHook()
    {}

    void kickSwapQueue()
    {
        ++kicks;
    }

    void retireUnshown(uint64_t seq)
    {
        retiredUnshown = seq;
    }

    bool planeMayReplace() const
    {
        return true;
    }

#include "../SwitchLandscapeState.h"
#include "../SwitchDisplayBandwidthDisplay.h"
#include "../SwitchOverlayRegisters.h"
#include "../SwitchPlaneAdmissionDrop.h"
#include "../SwitchCompositionRegisters.h"
#include "../SwitchOverlayRecovery.h"
#include "../SwitchLandscapeDisplay.h"

    bool stage(const PlaneSet &p)
    {
        uint32_t update = 0, request = 0;
        if (!planeStage(p, update, request))
            return false;
        dc[kDcStateControl] = update;
        dc[kDcStateControl] = request;
        return true;
    }

    // A frame boundary takes every request; the frame end's latch of the overlays (planeFrameEnd's).
    bool boundary()
    {
        dc[kDcStateControl] = 0;
        ++frameEnds;
        if (!planeLatch.requested() || !planeLatch.latched(false, planeScannedSet()))
            return false;
        landscapeLatched();
        return true;
    }
};

Display::LandscapeState Display::landscapeState;

Display::PlaneSet portraitVideo(uint64_t seq, int slot = 2)
{
    Display::PlaneSet p = {};
    p.seq = seq;
    p.window[0].on = true;
    p.window[0].slot = slot;
    p.window[0].depth = 1;
    p.window[0].image.visible = p.window[0].image.yuv = true;
    p.window[0].image.matrix = kBt709;
    p.window[0].image.colorDepth = kDepthYCbCr422SP;
    p.window[0].image.options = kWinEnable | kCscEnable;
    p.window[0].image.size = 1280u << 16 | 720;
    p.window[0].image.prescaled = 1280u << 16 | 720;
    p.window[0].image.dda = 0x10001000;
    p.window[0].image.lineStride = 768u << 16 | 768;
    return p;
}

Display::PlaneSet landscapeVideo(uint64_t seq, int slot = 1)
{
    auto p = portraitVideo(seq, slot);
    p.landscape = true;
    auto &m = p.window[0].image;
    m.colorDepth = kDepthYCbCr420SP;
    m.options = kWinEnable | kCscEnable | switch_landscape::kScanColumn | kHFilterOn | kVFilterOn;
    m.prescaled = 1920u << 16 | 1080;
    m.dda = 6144u << 16 | 6144;
    m.surfaceKind = 2 | 1 << 4;
    m.lineStride = 2048u << 16 | 2048;
    m.start[1] = 2048u * 1088;
    return p;
}

// The windows in portrait with the VIC-turned copy of the video on B, latched.
void portrait(Display &d)
{
    ASSERT_TRUE(d.stage(portraitVideo(1)));
    ASSERT_TRUE(d.boundary());
    ASSERT_FALSE(d.landscapeOn());
}

void landscape(Display &d)
{
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    ASSERT_TRUE(d.boundary());
    ASSERT_TRUE(d.landscapeOn());
}

TEST(LandscapeDisplay, ADifferentModeIsHeldAndTheKicksStop)
{
    Display d;
    portrait(d);
    const uint32_t bOptions = d.dc[Display::kWinBBase + kOptions];
    d.dc[Display::kDcStateControl] = 0;
    EXPECT_FALSE(d.stage(landscapeVideo(2)));
    EXPECT_TRUE(d.landscapeState.wanted);
    EXPECT_TRUE(d.landscapeHoldsKicks());
    EXPECT_TRUE(d.planeTarget.landscape);
    EXPECT_EQ(d.dc[Display::kDcStateControl], 0u);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], bOptions);
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], Display::kWinEnable);
}

TEST(LandscapeDisplay, EnterWaitsForAQuietFrameEndThenMovesBothWindowsInOneRequest)
{
    Display d;
    portrait(d);
    const auto uiA = d.registers;
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.ring.pending = 1;
    d.landscapeFrameEnd();
    EXPECT_TRUE(d.landscapeState.wanted);
    EXPECT_FALSE(d.planeLatch.requested());
    d.ring.pending = Display::kNoBuffer;
    const unsigned withdrawals = d.withdrawals;
    d.landscapeFrameEnd();
    EXPECT_GT(d.withdrawals, withdrawals) << "window A's assembly copy changes: no completion flip may promote it";
    EXPECT_GT(d.mediaFromGate, 0u) << "windows B and C change: no media flip may be left armed";
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_TRUE(d.landscapeState.switching);
    EXPECT_TRUE(d.landscapeHoldsKicks());
    EXPECT_EQ(d.dc[Display::kDcStateControl],
              Display::kGeneralActReq | Display::kWinAActReq | Display::kWinBActReq | Display::kWinCActReq);
    for (const uint32_t word : {kColorDepth, kSize, kPrescaled, kDdaIncrement, kLineStride, kOptions})
        EXPECT_EQ(d.dc[Display::kWinBBase + word], uiA[Display::kWinABase + word]) << word;
    for (const uint32_t word : {kStartAddr, kSurfaceKind})
        EXPECT_EQ(d.dc[Display::kWinBBase + 0x40 + word], uiA[Display::kWinABase + 0x40 + word]) << word;
    EXPECT_EQ(d.dc[Display::kWinBBase + kBlendLayer], kBlendPremultiplied);
    EXPECT_EQ(d.dc[Display::kWinBBase + kBlendMatch], kBlendOver);
    const auto &video = landscapeVideo(2).window[0].image;
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], video.options);
    EXPECT_EQ(d.dc[Display::kWinABase + kBlendLayer], kBlendBypass | 1u);
    EXPECT_EQ(d.dc[Display::kWinABase + 0x40 + kStartAddrU], d.planeSlotIova(1) + video.start[1]);
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(d.dc[0xa00 + kCscYof + i], kCsc[kBt709][0][i]);
    EXPECT_EQ(d.dc[0xa00 + kHFilter0 + 1], kHFilterTaps[1]);
    EXPECT_EQ(d.dc[Display::kWinCBase + kOptions], 0u);
    EXPECT_TRUE(d.gPanicRestore.landscape);
    EXPECT_EQ(d.gPanicRestore.uiDepth, kDepthB8G8R8A8);
    EXPECT_FALSE(d.landscapeOn());
    ASSERT_TRUE(d.boundary());
    EXPECT_TRUE(d.landscapeOn());
    EXPECT_FALSE(d.landscapeState.switching);
    EXPECT_FALSE(d.landscapeHoldsKicks());
}

TEST(LandscapeDisplay, ANewerCompositionInTheCurrentModeCancelsTheChangeAndKeepsItsSwaps)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    ASSERT_TRUE(d.stage(portraitVideo(3, 3)));
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_EQ(d.planeSetOf(d.planeLatch.armed).pendingSeq, 2u);
    EXPECT_EQ(d.planeSetOf(d.planeLatch.armed).seq, 3u);
}

TEST(LandscapeDisplay, AnOlderCompositionHeldForALatchNeverCancelsANewerChange)
{
    Display d;
    portrait(d);
    d.planeHeld = portraitVideo(2, 3);
    d.planeHeldSet = true;
    ASSERT_FALSE(d.stage(landscapeVideo(3)));
    EXPECT_FALSE(d.planeHeldSet);
    EXPECT_EQ(d.landscapeState.held.pendingSeq, 2u);
    EXPECT_FALSE(d.stage(portraitVideo(2, 3)));
    EXPECT_TRUE(d.landscapeState.wanted);
    EXPECT_EQ(d.landscapeState.held.seq, 3u);
    d.landscapeFrameEnd();
    ASSERT_TRUE(d.boundary());
    EXPECT_TRUE(d.landscapeOn());
}

TEST(LandscapeDisplay, CompositionsDuringTheChangeWaitForItsLatch)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    EXPECT_FALSE(d.stage(landscapeVideo(3, 3)));
    EXPECT_TRUE(d.planeHeldSet);
    EXPECT_EQ(d.planeHeld.seq, 3u);
}

TEST(LandscapeDisplay, LandscapeVideoFramesGoToWindowAAlone)
{
    Display d;
    landscape(d);
    const auto before = d.registers;
    ASSERT_TRUE(d.stage(landscapeVideo(3, 3)));
    EXPECT_EQ(d.dc[Display::kDcStateControl], Display::kGeneralActReq | Display::kWinAActReq | Display::kWinCActReq);
    EXPECT_EQ(d.dc[Display::kWinABase + 0x40 + kStartAddr], d.planeSlotIova(3));
    for (const uint32_t word : {kOptions, kBlendLayer, kColorDepth})
        EXPECT_EQ(d.dc[Display::kWinBBase + word], before[Display::kWinBBase + word]);
    ASSERT_TRUE(d.boundary());
    EXPECT_TRUE(d.landscapeOn());
}

TEST(LandscapeDisplay, LeaveMovesTheUiBackOntoAAndTheOverlayOntoB)
{
    Display d;
    landscape(d);
    const auto uiB = d.registers;
    ASSERT_FALSE(d.stage(portraitVideo(3)));
    d.landscapeFrameEnd();
    EXPECT_EQ(d.dc[Display::kDcStateControl],
              Display::kGeneralActReq | Display::kWinAActReq | Display::kWinBActReq | Display::kWinCActReq);
    for (const uint32_t word : {kColorDepth, kSize, kPrescaled, kDdaIncrement, kLineStride, kOptions})
        EXPECT_EQ(d.dc[Display::kWinABase + word], uiB[Display::kWinBBase + word]) << word;
    EXPECT_EQ(d.dc[Display::kWinABase + kBlendLayer], kBlendPremultiplied);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], portraitVideo(3).window[0].image.options);
    EXPECT_EQ(d.dc[Display::kWinBBase + kBlendLayer], kBlendBypass | 1u);
    ASSERT_TRUE(d.boundary());
    EXPECT_FALSE(d.landscapeOn());
    EXPECT_FALSE(d.gPanicRestore.landscape);
}

TEST(LandscapeDisplay, LeavingWithNoOverlayPutsHekatesBlendBack)
{
    Display d;
    landscape(d);
    Display::PlaneSet none = {};
    none.seq = 3;
    ASSERT_FALSE(d.stage(none));
    d.landscapeFrameEnd();
    EXPECT_EQ(d.dc[Display::kWinABase + kBlendLayer], d.planeBlendSaved[0]);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], 0u);
    ASSERT_TRUE(d.boundary());
    EXPECT_FALSE(d.landscapeOn());
}

TEST(LandscapeDisplay, TheUiWindowMustShowTheFrontFrameAtTheLatch)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    d.dc[Display::kWinBBase + 0x40 + kStartAddr] = 0xdead0000;
    EXPECT_THROW(d.boundary(), std::runtime_error);
}

TEST(LandscapeDisplay, NoQuietFrameEndAbandonsTheChangeAndHoldsTheModeOff)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.transferred = true;
    for (unsigned i = 0; i < Display::kLandscapeQuietFrames; ++i) {
        ++d.frameEnds;
        d.landscapeFrameEnd();
    }
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_EQ(d.landscapeState.failures, 1u);
    EXPECT_EQ(d.retiredUnshown, 2u);
    EXPECT_FALSE(d.landscapeHoldsKicks());
    EXPECT_FALSE(d.landscapeOn());
}

TEST(LandscapeDisplay, AFailedRotatedReservationStaysPortrait)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    reserveError = -1;
    d.landscapeFrameEnd();
    EXPECT_EQ(d.landscapeState.failures, 1u);
    EXPECT_FALSE(d.landscapeState.switching);
    EXPECT_FALSE(d.planeLatch.requested());
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], Display::kWinEnable);
    EXPECT_EQ(d.retiredUnshown, 2u);
}

TEST(LandscapeDisplay, LeaveNowPutsThePortraitWindowsIntoTheAssemblyAtOnce)
{
    Display d;
    landscape(d);
    const auto uiB = d.registers;
    d.withdrawals = 0;
    d.landscapeLeaveNow("test");
    EXPECT_GT(d.withdrawals, 0u);
    EXPECT_FALSE(d.landscapeOn());
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], uiB[Display::kWinBBase + kOptions]);
    EXPECT_EQ(d.dc[Display::kWinABase + 0x40 + kStartAddr], Display::frontAddress);
    EXPECT_EQ(d.dc[Display::kWinABase + kBlendLayer], d.planeBlendSaved[0]);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], 0u);
    EXPECT_EQ(d.dc[Display::kWinCBase + kOptions], 0u);
    EXPECT_FALSE(d.planeSetOf(d.planeLatch.active).on());
    EXPECT_FALSE(d.gPanicRestore.landscape);
    EXPECT_EQ(d.dc[Display::kDcStateControl],
              Display::kGeneralActReq | Display::kWinAActReq | Display::kWinBActReq | Display::kWinCActReq);
}

TEST(LandscapeDisplay, LeaveNowDuringAnEnterTakesTheUiBackFromB)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    d.landscapeLeaveNow("test");
    EXPECT_FALSE(d.landscapeState.switching);
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], Display::kWinEnable);
    EXPECT_EQ(d.dc[Display::kWinABase + kColorDepth], kDepthB8G8R8A8);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], 0u);
    ASSERT_TRUE(d.boundary());
    EXPECT_FALSE(d.landscapeOn());
}

TEST(LandscapeDisplay, AStoppedScanoutLeavesAtOnceInsteadOfHolding)
{
    Display d;
    landscape(d);
    d.scanoutStopped = true;
    EXPECT_TRUE(d.stage(portraitVideo(3)));
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_FALSE(d.landscapeHoldsKicks());
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], Display::kWinEnable);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], portraitVideo(3).window[0].image.options);
    ASSERT_TRUE(d.boundary());
    EXPECT_FALSE(d.landscapeOn());
}

TEST(LandscapeDisplay, AHeldEnterIsDroppedWhenTheScanoutStops)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.scanoutStopped = true;
    d.landscapeScanoutStopped();
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_EQ(d.landscapeState.failures, 0u);
    EXPECT_EQ(d.retiredUnshown, 2u);
    EXPECT_FALSE(d.landscapeHoldsKicks());
}

TEST(LandscapeDisplay, APortraitRecoveryDropsAHeldChangeAndKeepsLandscapeOn)
{
    Display d;
    portrait(d);
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.beginPlaneRecovery("test");
    EXPECT_FALSE(d.landscapeState.wanted);
    EXPECT_EQ(d.landscapeState.failures, 0u);
}

TEST(LandscapeDisplay, AnOverlayRecoveryLeavesLandscapeFirst)
{
    Display d;
    landscape(d);
    d.beginPlaneRecovery("test");
    EXPECT_EQ(d.landscapeState.failures, 1u);
    EXPECT_FALSE(d.landscapeOn());
    EXPECT_FALSE(d.planeRecoveryTarget.landscape);
    EXPECT_FALSE(d.planeRecoveryTarget.on());
    EXPECT_EQ(d.dc[Display::kWinABase + kOptions], Display::kWinEnable);
    EXPECT_EQ(d.dc[Display::kWinBBase + kOptions], 0u);
}

// A change into landscape that fails (FAIL's forced arm: the reservation) drops that change with one line and holds
// nothing: the next landscape composition goes landscape at once.
TEST(LandscapeDisplay, AFailedChangeIsDroppedAndTheNextOneGoesLandscape)
{
    Display d;
    portrait(d);
    d.failEnter = true;
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    EXPECT_FALSE(d.landscapeOn());
    EXPECT_FALSE(d.landscapeState.switching);
    EXPECT_EQ(d.landscapeState.failures, 1u);
    ASSERT_FALSE(d.stage(landscapeVideo(4)));
    d.landscapeFrameEnd();
    EXPECT_TRUE(d.landscapeState.switching);
    ASSERT_TRUE(d.boundary());
    EXPECT_TRUE(d.landscapeOn());
}

// L4T window.c writes MEMFETCH_RESET before every T21x update (TRM 24.11.27); window A moving between the UI and a
// column-scanned planar picture is the update whose fetch must not start on the other mode's FIFO state.
uint32_t memfetchResets(Display &d)
{
    uint32_t windows = 0;
    for (unsigned w = 0; w < 3; ++w) {
        const uint32_t word = switch_landscape::bufferBase(Display::Window(w)) + kMemfetchControl;
        windows |= (d.dc[word] & kMemfetchReset) << w;
        d.dc[word] = 0;
    }
    return windows;
}

TEST(LandscapeDisplay, EveryChangeOfModeResetsTheWindowsMemfetchWithItsRequest)
{
    Display d;
    portrait(d);
    EXPECT_EQ(memfetchResets(d), 0u) << "a portrait overlay set is no change of mode";
    ASSERT_FALSE(d.stage(landscapeVideo(2)));
    d.landscapeFrameEnd();
    EXPECT_EQ(memfetchResets(d), 7u) << "entering landscape";
    ASSERT_TRUE(d.boundary());
    ASSERT_FALSE(d.stage(portraitVideo(3)));
    d.landscapeFrameEnd();
    EXPECT_EQ(memfetchResets(d), 7u) << "leaving at a quiet frame end";
    ASSERT_TRUE(d.boundary());
    ASSERT_FALSE(d.stage(landscapeVideo(4)));
    d.landscapeFrameEnd();
    ASSERT_TRUE(d.boundary());
    memfetchResets(d);
    d.landscapeLeaveNow("test");
    EXPECT_EQ(memfetchResets(d), 7u) << "leaving at once (an overlay recovery)";
}
}  // namespace
