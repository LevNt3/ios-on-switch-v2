// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <array>
#include <stdexcept>
#include <vector>
#include "display_overlay_test_base.h"

namespace {
uint64_t reserved, reserveLimit = UINT64_MAX;
uint32_t reserveBufferLimit = UINT32_MAX;
switch_display_memory_head reservedHead;
int reserveError;

int switch_emc_display_memory_ready()
{
    return 1;
}

int switch_emc_display_memory_reserve(const switch_display_memory_head *request)
{
    reserved = request->peak_bytes_per_second;
    reservedHead = *request;
    for (unsigned i = 0; i < 3; ++i)
        if (request->windows[i].active && request->windows[i].required_buffering_bytes > reserveBufferLimit)
            return -1;
    return request->peak_bytes_per_second > reserveLimit ? -1 : reserveError;
}

void IOLog(const char *, ...)
{}

[[noreturn]] void panic(const char *, ...)
{
    throw std::runtime_error("scanout remained active");
}

using SwitchMMIOWords = uint32_t *;

struct Display : display_test::OverlayDisplayBase {
    std::array<uint32_t, 4096> registers = {};
    uint32_t *dc = registers.data();

    struct Slot {
        uint64_t low = 0;
    } planeSlots[8];

    std::vector<uint64_t> unshown;

    void retireUnshown(uint64_t seq)
    {
        unshown.push_back(seq);
    }

    Display()
    {
        landscapeState = {};
        reserved = 0;
        reserveError = 0;
        reserveLimit = UINT64_MAX;
        reserveBufferLimit = UINT32_MAX;
        EXPECT_TRUE(displayMemory.configure(display_test::switchPanelMode(), 720, 1280, false));
    }

#include "../SwitchLandscapeState.h"

    bool landscapeHolds(PlaneSet &)
    {
        return false;
    }

    void landscapeLeaveNow(const char *)
    {}

    void landscapeAbandonWant()
    {}

    void withdrawCompletionFlip()
    {
        ++withdrawals;
    }

    void mediaFlipFromGate()
    {}

    bool allowPlaneReplace = true;

    bool planeMayReplace() const
    {
        return allowPlaneReplace;
    }

#include "../SwitchDisplayBandwidthDisplay.h"
#include "../SwitchOverlayRegisters.h"
#include "../SwitchPlaneAdmissionDrop.h"
#include "../SwitchCompositionRegisters.h"
#include "../SwitchOverlayRecovery.h"
#include "../SwitchPlanesResume.h"

    bool stage(const PlaneSet &p, uint32_t *updates = nullptr, uint32_t *requests = nullptr)
    {
        uint32_t update = 0, request = 0;
        const bool result = planeStage(p, update, request);
        if (updates)
            *updates = update;
        if (requests)
            *requests = request;
        return result;
    }

    void latch()
    {
        ASSERT_TRUE(planeLatch.latched(false, planeScannedSet()));
        planeRetireBandwidth();
    }
};

Display::LandscapeState Display::landscapeState;

Display::PlaneSet video(native_planes::Matrix matrix, int slot = 1)
{
    return display_test::makeVideoPlaneSet(matrix, slot);
}

TEST(OverlayRegisters, FirstYuvCommitProgramsCscBeforeItBecomesLive)
{
    Display display;
    const auto p = video(native_planes::kBt709);
    ASSERT_TRUE(display.stage(p));
    EXPECT_TRUE(display.planeLatch.requested());
    EXPECT_EQ(display.planeCsc[0][0], int(native_planes::kBt709));
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(display.dc[Display::kWincBBase + native_planes::kCscYof + i],
                  native_planes::kCsc[p.window[0].image.matrix][0][i]);
    EXPECT_EQ(display.sets[display.planeLatch.armed].pendingSeq, 1u);
}

TEST(OverlayRegisters, MatrixTransitionUsesIdleCWithoutRecoloringLiveB)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    display.latch();
    const auto oldCsc = display.dc[Display::kWincBBase + native_planes::kCscYof + 1];
    uint32_t updates, requests;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 2), &updates, &requests));
    EXPECT_TRUE(display.planeTarget.window[1].on);
    EXPECT_EQ(display.planeTarget.window[1].slot, 2);
    EXPECT_EQ(display.dc[Display::kWincBBase + native_planes::kCscYof + 1], oldCsc);
    EXPECT_EQ(display.planeCsc[1][0], int(native_planes::kBt709));
    EXPECT_EQ(updates & (Display::kWinBUpdate | Display::kWinCUpdate), Display::kWinBUpdate | Display::kWinCUpdate);
    EXPECT_EQ(requests & (Display::kWinBActReq | Display::kWinCActReq), Display::kWinBActReq | Display::kWinCActReq);
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], 0u);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kOptions], native_planes::kWinEnable);
}

TEST(OverlayRegisters, BothWindowLatchesAndIdentityAreRequiredBeforeOldMappingRetires)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    display.latch();
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 2)));
    EXPECT_FALSE(display.planeLatch.latched(true, display.planeScannedSet()));
    EXPECT_TRUE(display.planeLatch.uses(1));
    display.dc[Display::kWinBBase + native_planes::kOptions] = native_planes::kWinEnable;
    EXPECT_FALSE(display.planeLatch.latched(false, display.planeScannedSet()));
    EXPECT_TRUE(display.planeLatch.uses(1));
    display.dc[Display::kWinBBase + native_planes::kOptions] = 0;
    display.latch();
    EXPECT_FALSE(display.planeLatch.uses(1));
    EXPECT_TRUE(display.planeLatch.uses(2));
}

// DC_WIN is double-buffered (TRM 24.5.4, p.1910-1912): with window B's request out, a set that moves or resizes the
// overlay writes no word of window B (a boundary taking that request inside the stores would latch the new geometry
// with the old DC_WINBUF addresses); it waits for that latch and goes out after it, geometry and addresses in one
// request. A set with the same geometry still replaces the pending request's addresses at once.
TEST(OverlayRegisters, AGeometryChangeWaitsForThePendingLatch)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 1)));
    ASSERT_TRUE(display.planeLatch.requested());
    auto moved = video(native_planes::kBt709, 2);
    moved.seq = 2;
    moved.window[0].image.position = (100u << 16) | 40;
    moved.window[0].image.size = (640u << 16) | 360;
    const auto before = display.registers;
    EXPECT_FALSE(display.stage(moved));
    EXPECT_TRUE(display.planeHeldSet);
    for (uint32_t word = Display::kWinBBase; word < Display::kWinBBase + 0x70; ++word)
        EXPECT_EQ(display.registers[word], before[word]) << "window B word " << std::hex << word;

    display.latch();
    ASSERT_TRUE(display.planeHeldSet);
    display.planeHeldSet = false;
    ASSERT_TRUE(display.stage(display.planeHeld)) << "planeFrameEnd's restage after the latch";
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kPosition], (100u << 16) | 40);
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kSize], (640u << 16) | 360);
}

TEST(OverlayRegisters, ANewAddressWithTheSameGeometryReplacesThePendingRequest)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 1)));
    auto next = video(native_planes::kBt709, 2);
    next.seq = 2;
    EXPECT_TRUE(display.stage(next));
    EXPECT_FALSE(display.planeHeldSet);
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).window[0].slot, 2);
}

// The video column-scanned on window A behind the UI on B (SwitchLandscape.h): 1920x1080 turned onto the 720x1280 panel.
Display::PlaneSet landscapeVideo(int slot = 1)
{
    auto p = video(native_planes::kBt709, slot);
    p.landscape = true;
    p.window[0].depth = 1;
    p.window[0].image.options = native_planes::kWinEnable | native_planes::kCscEnable | switch_landscape::kScanColumn |
                                native_planes::kHFilterOn | native_planes::kVFilterOn;
    p.window[0].image.size = (1280u << 16) | 720;
    p.window[0].image.prescaled = (1920u << 16) | 1080;
    p.window[0].image.dda = (6144u << 16) | 6144;
    p.window[0].image.surfaceKind = 2 | 1 << 4;
    return p;
}

void enterLandscape(Display &display)
{
    display.sets[0] = {};
    display.sets[0].landscape = true;
    display.planeLatch.active = 0;
}

TEST(OverlayRegisters, LandscapeOverlayGoesToWindowAWithItsOwnCscAndLeavesTheUiOnB)
{
    Display display;
    enterLandscape(display);
    const uint32_t ui = native_planes::kWinEnable | 0x40;
    display.dc[Display::kWinBBase + native_planes::kOptions] = ui;
    uint32_t updates = 0, requests = 0;
    const auto p = landscapeVideo();
    ASSERT_TRUE(display.stage(p, &updates, &requests));
    EXPECT_EQ(updates, Display::kGeneralUpdate | Display::kWinAUpdate | Display::kWinCUpdate);
    EXPECT_EQ(requests, Display::kGeneralActReq | Display::kWinAActReq | Display::kWinCActReq);
    EXPECT_EQ(display.dc[Display::kWinABase + native_planes::kOptions], p.window[0].image.options);
    EXPECT_EQ(display.dc[Display::kWinABase + native_planes::kPrescaled], p.window[0].image.prescaled);
    EXPECT_EQ(display.dc[Display::kWinABase + native_planes::kBlendLayer], native_planes::kBlendBypass | 1u);
    EXPECT_EQ(display.dc[0xbc0 + native_planes::kSurfaceKind], p.window[0].image.surfaceKind);
    EXPECT_EQ(display.dc[0xbc0 + native_planes::kStartAddr], display.planeSlotIova(1));
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], ui);
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(display.dc[0xa00 + native_planes::kCscYof + i], native_planes::kCsc[native_planes::kBt709][0][i]);
    EXPECT_EQ(display.landscapeState.csc[0], int(native_planes::kBt709));
    EXPECT_TRUE(display.landscapeState.filtersWritten);
    EXPECT_EQ(display.planeCsc[0][0], -1);
    EXPECT_EQ(display.dc[Display::kWincBBase + native_planes::kCscYof], 0u);
    display.latch();
    EXPECT_TRUE(display.planeLatch.uses(1));
}

// L4T t21x/bandwidth.c for a rotated semi-planar window: 16 lines of the source's height, 17 when it scales, 2 bytes
// each; the UI on B keeps the line its own window asks for.
TEST(OverlayRegisters, LandscapeReservesWindowARotatedAndTheUiOnB)
{
    Display display;
    enterLandscape(display);
    ASSERT_TRUE(display.stage(landscapeVideo()));
    EXPECT_EQ(reservedHead.windows[0].active, 1u);
    EXPECT_EQ(reservedHead.windows[0].required_buffering_bytes, 1080u * 17 * 2);
    EXPECT_EQ(reservedHead.windows[0].latency_buffering_bytes, 0u);
    EXPECT_EQ(reservedHead.windows[0].peak_bytes_per_second, 78000000ull * 2 * 1080 / 720 * 1920 / 1280);
    EXPECT_EQ(reservedHead.windows[1].active, 1u);
    EXPECT_EQ(reservedHead.windows[1].required_buffering_bytes, 720u * 4);
    EXPECT_EQ(reservedHead.windows[2].active, 0u);
}

TEST(OverlayRegisters, PortraitKeepsTheUiOnAInTheReservation)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    EXPECT_EQ(reservedHead.windows[0].required_buffering_bytes, 720u * 4);
    EXPECT_EQ(reservedHead.windows[1].active, 1u);
    EXPECT_EQ(reservedHead.windows[2].active, 0u);
}

TEST(OverlayRegisters, MixedTransitionReservesBothOldAndNewBeforeProgramming)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    display.latch();
    const auto single = display.displayBandwidth.bytes();
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 2)));
    EXPECT_GT(display.displayBandwidth.bytes(), single);
    const auto transition = display.displayBandwidth.bytes();
    display.planeRetireBandwidth();
    EXPECT_EQ(display.displayBandwidth.bytes(), transition);
    display.latch();
    EXPECT_EQ(display.displayBandwidth.bytes(), single);
}

TEST(OverlayRegisters, BandwidthRefusalWithNoLatchComingArmsTheOverlaysOffInsteadOfHolding)
{
    Display display;
    display.stats = true;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    display.latch();
    reserveError = -1;
    auto next = video(native_planes::kBt709, 2);
    next.seq = 2;
    ASSERT_TRUE(display.stage(next));
    EXPECT_FALSE(display.planeHeldSet);
    ASSERT_TRUE(display.planeLatch.requested());
    EXPECT_FALSE(display.planeSetOf(display.planeLatch.armed).on());
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).seq, 2u);
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], 0u);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kOptions], 0u);
    EXPECT_EQ(display.stPlaneDropped, 1u);
}

// Two overlays over the budget with no latch coming: the heavier goes, the lighter one stays on window B.
TEST(OverlayRegisters, BandwidthRefusalOfTwoOverlaysDropsOnlyTheHeavierWhenOneFits)
{
    Display display;
    display.stats = true;
    auto two = video(native_planes::kBt709, 1);
    two.window[1] = two.window[0];
    two.window[1].slot = 2;
    two.window[1].depth = 2;
    two.window[1].image.prescaled = (1280u << 17) | 2880;  // twice the lines and four times the bytes across
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 3)));
    display.latch();
    native_planes::Image light = two.window[0].image, heavy = two.window[1].image;
    const uint64_t lightBytes = display.planeAdmissionDemand(light), heavyBytes = display.planeAdmissionDemand(heavy);
    ASSERT_LT(lightBytes, heavyBytes);
    reserveLimit = 0;
    display.stage(two);
    reserveLimit = UINT64_MAX;
    EXPECT_EQ(display.stPlaneDropped, 2u);
    Display fits;
    fits.stats = true;
    ASSERT_TRUE(fits.stage(video(native_planes::kBt709, 3)));
    fits.latch();
    fits.stage(video(native_planes::kBt709, 1));
    const uint64_t oneReserved = reserved;
    fits.latch();
    reserveLimit = oneReserved + (heavyBytes - lightBytes) / 2;
    two.seq = 3;
    ASSERT_TRUE(fits.stage(two));
    EXPECT_EQ(fits.stPlaneDropped, 1u);
    const auto &armed = fits.planeSetOf(fits.planeLatch.armed);
    EXPECT_TRUE(armed.window[0].on);
    EXPECT_FALSE(armed.window[1].on);
}

TEST(OverlayRegisters, BandwidthRefusalRanksByScanoutDemandNotDoubledYuvAdmission)
{
    Display display;
    display.stats = true;
    // Window 0: 1.5x downscaled NV12 (scanout 3 B/px = 234 MB/s; doubled admission 468 MB/s).
    // Window 1: 1:1 BGRA (scanout 4 B/px = 312 MB/s; admission 312 MB/s).
    auto both = video(native_planes::kBt709, 1);
    both.window[0].image.prescaled = (1280u << 16) | 1080u;
    both.window[1] = video(native_planes::kBt709, 2).window[0];
    both.window[1].depth = 2;
    both.window[1].image.yuv = false;
    both.window[1].image.colorDepth = native_planes::kDepthB8G8R8A8;
    both.window[1].image.prescaled = (1280u << 16) | (720u * 4u);

    const uint64_t yuvScanout = display.planeDemand(both.window[0].image).bytesPerSecond;
    const uint64_t rgbScanout = display.planeDemand(both.window[1].image).bytesPerSecond;
    ASSERT_LT(yuvScanout, rgbScanout);
    ASSERT_GT(display.planeAdmissionDemand(both.window[0].image), display.planeAdmissionDemand(both.window[1].image));

    Display probe;
    Display::PlaneSet yuvOnly = {};
    yuvOnly.window[0] = both.window[0];
    ASSERT_TRUE(probe.planeReserveBandwidth(yuvOnly));
    const uint64_t yuvBudget = reserved;

    reserveLimit = yuvBudget;
    ASSERT_TRUE(display.stage(both));
    EXPECT_EQ(display.stPlaneDropped, 1u);
    const auto &armed = display.planeSetOf(display.planeLatch.armed);
    EXPECT_TRUE(armed.window[0].on) << "lighter YUV video must stay when heavier RGB overlay is dropped";
    EXPECT_FALSE(armed.window[1].on);
}

TEST(OverlayRegisters, BandwidthRefusalTriesKeepingHeavierOverlayWhenLighterAloneFails)
{
    Display display;
    display.stats = true;
    auto both = video(native_planes::kBt709, 1);
    both.window[0].image.options |= switch_landscape::kScanColumn;
    both.window[0].image.size = (640u << 16) | 360u;
    both.window[0].image.prescaled = (640u << 16) | 360u;
    both.window[0].image.surfaceKind = 2 | (1u << 4);

    both.window[1] = video(native_planes::kBt601, 2).window[0];
    both.window[1].depth = 2;
    both.window[1].image.prescaled = (1280u << 16) | 1440u;
    ASSERT_GT(display.planeDemand(both.window[1].image).bytesPerSecond,
              display.planeDemand(both.window[0].image).bytesPerSecond);

    // Rotated window 0 needs 16 lines of buffering (> 4 KiB) while unrotated UI + window 1 stay under 4 KiB.
    reserveBufferLimit = 4096;
    ASSERT_TRUE(display.stage(both));
    reserveBufferLimit = UINT32_MAX;
    EXPECT_EQ(display.stPlaneDropped, 1u) << "failed probe of heavier drop must not double-count stPlaneDropped";
    const auto &armed = display.planeSetOf(display.planeLatch.armed);
    EXPECT_FALSE(armed.window[0].on);
    EXPECT_TRUE(armed.window[1].on) << "heavier overlay must be kept when dropping it leaves an un-admissible lighter "
                                       "overlay";
}

TEST(OverlayRegisters, BandwidthRefusalWithALatchComingWaitsForItThenGoes)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    reserveError = -1;
    const auto before = display.registers;
    EXPECT_FALSE(display.stage(video(native_planes::kBt709, 2)));
    EXPECT_EQ(display.registers, before);
    EXPECT_TRUE(display.planeHeldSet);
    reserveError = 0;
    display.latch();
    display.planeHeldSet = false;
    ASSERT_TRUE(display.stage(display.planeHeld));
    EXPECT_TRUE(display.planeSetOf(display.planeLatch.armed).on());
}

TEST(OverlayRegisters, ConversionNeededWithNoLatchComingDropsThatOverlayInsteadOfHolding)
{
    Display display;
    display.stats = true;
    auto both = video(native_planes::kBt601, 1);
    both.window[1] = video(native_planes::kBt709, 2).window[0];
    ASSERT_TRUE(display.stage(both));
    display.latch();
    ASSERT_TRUE(display.stage(video(native_planes::kBt2020, 3)));
    EXPECT_FALSE(display.planeHeldSet);
    EXPECT_FALSE(display.planeSetOf(display.planeLatch.armed).on());
    EXPECT_EQ(display.stPlaneDropped, 1u);
}

TEST(OverlayRegisters, TwoPossiblyLiveMatricesCannotBeChangedBeforeRetirement)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt601)));
    display.latch();
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 2)));
    const auto before = display.registers;
    EXPECT_FALSE(display.stage(video(native_planes::kBt2020, 3)));
    EXPECT_EQ(display.registers, before);
    EXPECT_TRUE(display.planeHeldSet);
}

TEST(OverlayRegisters, MatchingWindowAndStaticContentDoNotTouchCsc)
{
    Display display;
    const auto p = video(native_planes::kBt709);
    ASSERT_TRUE(display.stage(p));
    display.latch();
    display.dc[Display::kWincBBase + native_planes::kCscYof] = 1234;
    ASSERT_TRUE(display.stage(p));
    EXPECT_TRUE(display.planeTarget.window[0].on);
    EXPECT_EQ(display.planeTarget.window[0].slot, 1);
    EXPECT_EQ(display.dc[Display::kWincBBase + native_planes::kCscYof], 1234u);
}

TEST(OverlayRegisters, InitializationSetsBothFiltersAndFrameBoundaryModes)
{
    Display display;
    display.dc[Display::kDcRegActControl] = UINT32_MAX;
    display.planeStartRegisters();
    EXPECT_EQ(display.dc[Display::kDcRegActControl] & (Display::kWinBActHcntrSel | Display::kWinCActHcntrSel), 0u);
    EXPECT_TRUE(display.planeFiltersWritten[0]);
    EXPECT_TRUE(display.planeFiltersWritten[1]);
    EXPECT_EQ(display.dc[Display::kDcIntEnable], Display::kWinBUnderflowInt | Display::kWinCUnderflowInt);
    for (unsigned i = 0; i < 16; ++i)
        EXPECT_EQ(display.dc[Display::kWincBBase + native_planes::kHFilter0 + i],
                  display.dc[Display::kWincCBase + native_planes::kHFilter0 + i]);
}

TEST(OverlayRegisters, TwoNativeVideosKeepIndependentCscAndDepthAcrossBankPermutation)
{
    Display display;
    auto both = video(native_planes::kBt601, 1);
    both.window[0].depth = 2;
    both.window[1] = video(native_planes::kBt709, 2).window[0];
    both.window[1].depth = 1;
    ASSERT_TRUE(display.stage(both));
    display.latch();
    EXPECT_EQ(display.planeCsc[0][0], int(native_planes::kBt601));
    EXPECT_EQ(display.planeCsc[1][0], int(native_planes::kBt709));
    EXPECT_TRUE(display.planeLatch.uses(1));
    EXPECT_TRUE(display.planeLatch.uses(2));
    auto next = both;
    next.window[0] = both.window[1];
    next.window[0].depth = 2;
    next.window[1] = both.window[0];
    next.window[1].depth = 1;
    ASSERT_TRUE(display.stage(next));
    EXPECT_EQ(display.planeTarget.window[0].slot, 1);
    EXPECT_EQ(display.planeTarget.window[0].depth, 1u);
    EXPECT_EQ(display.planeTarget.window[1].slot, 2);
    EXPECT_EQ(display.planeTarget.window[1].depth, 2u);
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kBlendLayer], native_planes::kBlendBypass | 1u);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kBlendLayer], native_planes::kBlendBypass | 2u);
}

TEST(OverlayRegisters, RgbOverlayUsesPremultipliedBlendOverLowerVideo)
{
    Display display;
    auto both = video(native_planes::kBt709, 1);
    both.window[0].depth = 2;
    both.window[1] = video(native_planes::kBt709, 2).window[0];
    both.window[1].depth = 1;
    both.window[1].image.yuv = false;
    ASSERT_TRUE(display.stage(both));
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kBlendLayer], native_planes::kBlendPremultiplied | 1u);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kBlendMatch], native_planes::kBlendOver);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kBlendNomatch], native_planes::kBlendOver);
    EXPECT_EQ(display.dc[Display::kWinABase + native_planes::kBlendLayer], native_planes::kBlendPremultiplied);
    // Window A's assembly copy changes: a completion flip armed for window A must not promote it early.
    EXPECT_EQ(display.withdrawals, 1u);
    display.latch();
}

TEST(OverlayRegisters, PartialDualLatchCannotRetireEitherOldBacking)
{
    Display display;
    auto both = video(native_planes::kBt709, 1);
    both.window[1] = video(native_planes::kBt601, 2).window[0];
    ASSERT_TRUE(display.stage(both));
    display.latch();
    const auto oldC = display.dc[Display::kWinbufCBase + native_planes::kStartAddr];
    both.window[0].slot = 3;
    both.window[1].slot = 4;
    ASSERT_TRUE(display.stage(both));
    const auto newC = display.dc[Display::kWinbufCBase + native_planes::kStartAddr];
    display.dc[Display::kWinbufCBase + native_planes::kStartAddr] = oldC;
    EXPECT_FALSE(display.planeLatch.latched(false, display.planeScannedSet()));
    for (int slot = 1; slot <= 4; ++slot)
        EXPECT_TRUE(display.planeLatch.uses(slot));
    display.dc[Display::kWinbufCBase + native_planes::kStartAddr] = newC;
    display.latch();
    EXPECT_FALSE(display.planeLatch.uses(1));
    EXPECT_FALSE(display.planeLatch.uses(2));
    EXPECT_TRUE(display.planeLatch.uses(3));
    EXPECT_TRUE(display.planeLatch.uses(4));
}
}  // namespace

namespace {
TEST(OverlayRecovery, StartingRecoveryKeepsEveryOldCommitAndProducerSnapshot)
{
    Display d;
    auto old = video(native_planes::kBt601, 1);
    ASSERT_TRUE(d.stage(old));
    d.latch();
    auto next = video(native_planes::kBt709, 2);
    next.seq = 2;
    ASSERT_TRUE(d.stage(next));
    d.beginPlaneRecovery("test");
    EXPECT_TRUE(d.planeRecovering);
    EXPECT_TRUE(d.planeLatch.uses(1));
    EXPECT_TRUE(d.planeLatch.uses(2));
    EXPECT_TRUE(d.planeRecoveryTarget.uses(2));
    EXPECT_EQ(d.releases, 0u);
    EXPECT_EQ(d.dc[Display::kDcStateControl], Display::kGeneralActReq | Display::kWinBActReq | Display::kWinCActReq);
}

TEST(OverlayRecovery, NeitherRequestClearNorOneDisabledWindowIsEnough)
{
    Display d;
    ASSERT_TRUE(d.stage(video(native_planes::kBt601)));
    d.latch();
    d.beginPlaneRecovery("test");
    d.dc[Display::kDcStateControl] = 0;
    for (unsigned bank : {Display::kWinBBase, Display::kWinCBase}) {
        d.dc[bank + native_planes::kOptions] = native_planes::kWinEnable;
        EXPECT_TRUE(d.planeRecoveryFrameEnd());
        EXPECT_TRUE(d.planeRecovering);
        EXPECT_EQ(d.releases, 0u);
        d.dc[bank + native_planes::kOptions] = 0;
    }
    d.dc[Display::kDcStateControl] = Display::kWinCActReq;
    EXPECT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_TRUE(d.planeRecovering);
    EXPECT_EQ(d.releases, 0u);
}

TEST(OverlayRecovery, ObservedOffReinitializesLiveStateAndArmsNewestReadySet)
{
    Display d;
    ASSERT_TRUE(d.stage(video(native_planes::kBt601)));
    d.latch();
    d.beginPlaneRecovery("test");
    auto newest = video(native_planes::kBt709, 3);
    newest.seq = 9;
    EXPECT_FALSE(d.stage(newest));
    EXPECT_TRUE(d.planeRecoveryTarget.uses(3));
    EXPECT_EQ(d.planeRecoveryTarget.pendingSeq, 1u);
    d.dc[Display::kDcStateControl] = 0;
    d.dc[Display::kDcStateAccess] = 0x80;
    ASSERT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_FALSE(d.planeRecovering);
    EXPECT_EQ(d.dc[Display::kDcStateAccess], 0x80u);
    EXPECT_EQ(d.planeCsc[0][0], int(native_planes::kBt709));
    EXPECT_TRUE(d.planeFiltersWritten[0]);
    EXPECT_TRUE(d.planeLatch.requested());
    EXPECT_TRUE(d.planeLatch.uses(3));
    EXPECT_FALSE(d.planeLatch.uses(1));
    EXPECT_EQ(d.sets[d.planeLatch.armed].seq, 9u);
    EXPECT_EQ(d.sets[d.planeLatch.armed].pendingSeq, 1u);
    EXPECT_EQ(d.releases, 1u);
}

TEST(OverlayRecovery, LateOlderReadyCompositionCannotReplaceNewerOne)
{
    Display d;
    auto p = video(native_planes::kBt601, 3);
    p.seq = 9;
    ASSERT_TRUE(d.stage(p));
    d.beginPlaneRecovery("test");
    auto earlier = video(native_planes::kBt601, 1);
    earlier.seq = 4;
    EXPECT_FALSE(d.stage(earlier));
    EXPECT_TRUE(d.planeRecoveryTarget.uses(3));
    EXPECT_EQ(d.planeRecoveryTarget.seq, 9u);
    EXPECT_EQ(d.planeRecoveryTarget.pendingSeq, 4u);
}

// Windows B and C that do not read off within the readback's bound keep their memory, with one line and no request
// written again; the swaps their sets carried and the ones staged meanwhile retire unshown; once a frame end reads both
// off, the slots go back and overlays are on again.
TEST(OverlayRecovery, WindowsThatDoNotReadOffAreOneLineAndOverlaysResumeOnceTheyDo)
{
    Display d;
    ASSERT_TRUE(d.stage(video(native_planes::kBt601)));
    d.latch();
    auto held = video(native_planes::kBt709, 2);
    held.seq = 5;
    ASSERT_TRUE(d.stage(held));
    d.beginPlaneRecovery("test");
    d.frameEnds += Display::kLatchFrames;
    EXPECT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_FALSE(d.planesOn);
    EXPECT_TRUE(d.planeRecovering);
    EXPECT_TRUE(d.planeLatch.uses(1));
    EXPECT_EQ(d.releases, 0u);
    EXPECT_EQ(d.unshown, (std::vector<uint64_t>{5}));
    auto staged = video(native_planes::kBt709, 3);
    staged.seq = 6;
    const auto before = d.registers;
    EXPECT_FALSE(d.stage(staged));
    EXPECT_EQ(d.registers, before);
    EXPECT_EQ(d.unshown, (std::vector<uint64_t>{5, 6}));
    d.frameEnds += Display::kLatchFrames;
    d.dc[Display::kWinBBase + native_planes::kOptions] = native_planes::kWinEnable;
    EXPECT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_EQ(d.dc[Display::kWinBBase + native_planes::kOptions], native_planes::kWinEnable)
        << "no off request is written again";
    d.dc[Display::kWinBBase + native_planes::kOptions] = 0;
    d.dc[Display::kDcStateControl] = 0;
    EXPECT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_FALSE(d.planeRecovering);
    EXPECT_TRUE(d.planesOn);
    EXPECT_FALSE(d.planeLatch.uses(1));
    EXPECT_EQ(d.releases, 1u);
    EXPECT_FALSE(d.stage(video(native_planes::kBt601, 4))) << "another matrix waits for the restored set's latch";
    d.latch();
    d.planeHeldSet = false;
    EXPECT_TRUE(d.stage(d.planeHeld));
}

TEST(OverlayRecovery, UnderflowOnTheFirstOverlayRecoversItAndKeepsOverlaysOn)
{
    Display d;
    ASSERT_TRUE(d.stage(video(native_planes::kBt601)));
    d.latch();
    d.beginPlaneRecovery("overlay underflowed 3 frames in a row");
    EXPECT_TRUE(d.planesOn);
    EXPECT_TRUE(d.planeRecovering);
    d.dc[Display::kDcStateControl] = 0;
    ASSERT_TRUE(d.planeRecoveryFrameEnd());
    EXPECT_TRUE(d.planeSetOf(d.planeLatch.armed).on());
}

TEST(OverlayRecovery, ResumeRestartsBoundFromTheFreshOffRequest)
{
    Display d;
    ASSERT_TRUE(d.stage(video(native_planes::kBt601)));
    d.latch();
    d.beginPlaneRecovery("test");
    d.frameEnds += 100;
    d.writePlaneRecoveryOff();
    EXPECT_EQ(d.planeRecoveryAt, d.frameEnds);
    EXPECT_NO_THROW(d.planeRecoveryFrameEnd());
    EXPECT_TRUE(d.planeRecovering);
}
}

TEST(OverlayRegisters, ResumeRewritesBothAcceptedWindowsBeforeRestart)
{
    Display display;
    auto p = video(native_planes::kBt709);
    p.window[1] = video(native_planes::kBt601, 2).window[0];
    p.window[1].depth = 2;
    ASSERT_TRUE(display.stage(p));
    display.latch();
    display.registers.fill(0);
    display.planeCsc[0][0] = display.planeCsc[0][1] = -1;
    display.planeCsc[1][0] = display.planeCsc[1][1] = -1;
    display.planesResume();
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], native_planes::kWinEnable);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kOptions], native_planes::kWinEnable);
    EXPECT_EQ(display.dc[Display::kDcStateControl],
              Display::kGeneralActReq | Display::kWinAActReq | Display::kWinBActReq | Display::kWinCActReq);
    EXPECT_TRUE(display.planeRegistersMatch(display.planeSetOf(display.planeLatch.active)));
}

TEST(OverlayRegisters, ResumeReservationFailureResumesTheOverlaysOffAndTheUiAlone)
{
    Display display;
    auto p = video(native_planes::kBt709);
    p.seq = 5;
    ASSERT_TRUE(display.stage(p));
    display.latch();
    display.registers.fill(0);
    display.displayMemory.invalidate();
    const unsigned deadlinesBefore = display.deadlines;
    EXPECT_NO_THROW(display.planesResume());
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], 0u);
    EXPECT_EQ(display.dc[Display::kWinCBase + native_planes::kOptions], 0u);
    ASSERT_TRUE(display.planeLatch.requested());
    EXPECT_GT(display.deadlines, deadlinesBefore) << "dark wake must arm flip deadline so planeLatch settles";
    EXPECT_FALSE(display.planeSetOf(display.planeLatch.armed).on());
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).seq, 5u);
    EXPECT_FALSE(display.planeRecovering);
    display.latch();
    EXPECT_FALSE(display.planeLatch.uses(1));
}

TEST(OverlayRegisters, SuspendDuringRecoveryRestoresTargetWithoutAnOffOnlyFirstFrame)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709)));
    display.latch();
    display.beginPlaneRecovery("test");
    display.planeRecoveryTarget.pendingSeq = 7;
    display.planeRecoveryTarget.seq = 9;
    display.registers.fill(0);
    display.planeCsc[0][0] = display.planeCsc[0][1] = -1;
    const unsigned deadlinesBefore = display.deadlines;
    display.planesResume();
    EXPECT_FALSE(display.planeRecovering);
    EXPECT_TRUE(display.planeLatch.requested());
    EXPECT_GT(display.deadlines, deadlinesBefore);
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).pendingSeq, 7u);
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).seq, 9u);
    EXPECT_TRUE(display.planeLatch.uses(1));
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], native_planes::kWinEnable);
    display.latch();
    EXPECT_TRUE(display.planeLatch.uses(1));
}

TEST(OverlayRegisters, ResumeFailureDuringRecoveryKeepsItsSwapsAndArmsTheOffTarget)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709)));
    display.latch();
    display.beginPlaneRecovery("test");
    display.planeRecoveryTarget.pendingSeq = 7;
    display.registers.fill(0);
    display.displayMemory.invalidate();
    EXPECT_NO_THROW(display.planesResume());
    EXPECT_FALSE(display.planeRecovering);
    ASSERT_TRUE(display.planeLatch.requested());
    EXPECT_FALSE(display.planeSetOf(display.planeLatch.armed).on());
    EXPECT_EQ(display.planeSetOf(display.planeLatch.armed).pendingSeq, 7u);
    EXPECT_EQ(display.dc[Display::kWinBBase + native_planes::kOptions], 0u);
}

TEST(OverlayRegisters, RepeatedHoldsPreserveEarliestPendingSequence)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 1)));
    auto moved1 = video(native_planes::kBt709, 2);
    moved1.seq = 2;
    moved1.window[0].image.position = (100u << 16) | 40;
    moved1.window[0].image.size = (640u << 16) | 360;
    EXPECT_FALSE(display.stage(moved1));
    ASSERT_TRUE(display.planeHeldSet);
    EXPECT_EQ(display.planeHeld.pendingSeq, 2u);
    EXPECT_EQ(display.planeHeld.seq, 2u);

    auto moved2 = moved1;
    moved2.window[0].slot = 3;
    moved2.seq = 3;
    EXPECT_FALSE(display.stage(moved2));
    ASSERT_TRUE(display.planeHeldSet);
    EXPECT_EQ(display.planeHeld.pendingSeq, 2u);
    EXPECT_EQ(display.planeHeld.seq, 3u);
    EXPECT_EQ(display.planeHeld.window[0].slot, 3);
}

TEST(OverlayRegisters, MergedArmedOverlayHoldsNextSetInsteadOfSuperseding)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 1)));
    ASSERT_EQ(display.sets[display.planeLatch.armed].pendingSeq, 1u);
    display.sets[display.planeLatch.armed].seq = 2;

    auto next = video(native_planes::kBt709, 2);
    next.seq = 3;
    EXPECT_FALSE(display.stage(next));
    EXPECT_TRUE(display.planeHeldSet);
    EXPECT_EQ(display.planeLatch.superseded, Display::Commits::kNone);
    EXPECT_EQ(display.planeHeld.pendingSeq, 3u);
    EXPECT_EQ(display.planeHeld.seq, 3u);
}

TEST(OverlayRegisters, UiSupersessionBlocksOverlayReplacement)
{
    Display display;
    ASSERT_TRUE(display.stage(video(native_planes::kBt709, 1)));
    display.allowPlaneReplace = false;

    auto next = video(native_planes::kBt709, 2);
    next.seq = 2;
    EXPECT_FALSE(display.stage(next));
    EXPECT_TRUE(display.planeHeldSet);
    EXPECT_EQ(display.planeLatch.superseded, Display::Commits::kNone);
    EXPECT_EQ(display.planeHeld.pendingSeq, 2u);
}
