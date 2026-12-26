// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchTimedPresent.h: a swap flips at the frame end before its requested presentation, never earlier, and a swap
// stamped for the next vblank or with no target flips at once.
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "../SwitchTimedPresent.h"
#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using switch_timed_present::Clock;
using switch_timed_present::decide;
using switch_timed_present::Decision;

namespace {
constexpr uint64_t kPeriod = 16667, kHorizon = 1000000;  // microsecond ticks keep the arithmetic readable
constexpr uint64_t kFrameEnd = 1000000;

Clock at(uint64_t now, uint64_t asleep = 0, uint64_t lastFrameEnd = kFrameEnd, uint64_t accepted = 0,
         bool phasedOrdinary = false, bool periodCalibrated = true)
{
    return {now, now + asleep, lastFrameEnd, kPeriod, kHorizon, accepted, phasedOrdinary, periodCalibrated};
}

TEST(TimedPresent, NoTargetOrAPastOneIsDue)
{
    EXPECT_EQ(decide(0, at(kFrameEnd + 3000)), Decision::Due);
    EXPECT_EQ(decide(kFrameEnd - 5000, at(kFrameEnd + 3000)), Decision::Due);
}

// Core Animation stamps a frame with the vsync it rendered for: the next frame end (minus the vsync's lead).
TEST(TimedPresent, TheNextVblanksFrameFlipsAsBefore)
{
    for (uint64_t into : {0ULL, 2000ULL, 9000ULL, 16000ULL}) {
        const uint64_t now = kFrameEnd + into;
        EXPECT_EQ(decide(kFrameEnd + kPeriod, at(now)), Decision::Due) << into;
        EXPECT_EQ(decide(kFrameEnd + kPeriod - 1500, at(now)), Decision::Due) << into;
    }
}

// With the phase known the stamp alone decides, whatever the swap's acceptance time: a frame stamped for the second
// frame end ahead waits for the frame end before it, accepted early or late in the period.
TEST(TimedPresent, AcceptanceTimeDoesNotMoveAPhasedSwap)
{
    const uint64_t target = kFrameEnd + 2 * kPeriod;
    for (uint64_t into : {2000ULL, 9000ULL, 12000ULL, 16000ULL}) {
        const uint64_t now = kFrameEnd + into;
        EXPECT_EQ(decide(target, at(now, 0, kFrameEnd, now - 200)), Decision::Early) << into;
        EXPECT_EQ(decide(target, at(now)), Decision::Early) << into;
    }
}

// Decided without any phase (before the first frame end, after power-off/SC7, or past the extrapolation ceiling),
// a swap stamped for the next vsync goes at once (OrdinaryUnphased); otherwise it waits for a frame end.
TEST(TimedPresent, AnUnphasedOrdinaryFrameGoesAtOnce)
{
    EXPECT_FALSE(switch_timed_present::due(Decision::Early));
    EXPECT_FALSE(switch_timed_present::due(Decision::NeedsPhase));
    const uint64_t stale = kFrameEnd + switch_timed_present::kMaxPhaseAgePeriods * kPeriod + 1500;
    EXPECT_EQ(decide(stale + kPeriod, at(stale, 0, kFrameEnd, stale - 200)), Decision::OrdinaryUnphased);
    EXPECT_TRUE(switch_timed_present::due(Decision::OrdinaryUnphased));
    EXPECT_EQ(decide(stale + kPeriod, at(stale)), Decision::NeedsPhase);
    EXPECT_EQ(decide(stale + 3 * kPeriod, at(stale, 0, kFrameEnd, stale - 200)), Decision::NeedsPhase);
    EXPECT_EQ(decide(stale + kPeriod, at(stale, 0, 0, stale - 200)), Decision::OrdinaryUnphased);
    EXPECT_EQ(decide(stale + 3 * kPeriod, at(stale, 0, 0, stale - 200)), Decision::NeedsPhase);
}

// Wake from idle with FRAME_END masked: extrapolate the VSync grid from lastFrameEnd within the drift-safe window so
// an ordinary next-vsync swap flips immediately with no +16.67 ms NeedsPhase stall, while a lead-2 swap holds cleanly.
TEST(TimedPresent, WakeFromIdleExtrapolatesPhaseWithoutDroppingAFrame)
{
    for (uint64_t idlePeriods : {2ULL, 10ULL, 60ULL, switch_timed_present::kMaxPhaseAgePeriods - 1}) {
        const uint64_t tick = kFrameEnd + idlePeriods * kPeriod;
        // Early and late in the period (outside the small boundary uncertainty band), next-vsync is Due and lead-2 is Early.
        for (uint64_t into : {1000ULL, 3000ULL, 9000ULL, 12000ULL, 15500ULL}) {
            const uint64_t now = tick + into;
            EXPECT_EQ(decide(tick + kPeriod, at(now, 0, kFrameEnd)), Decision::Due) << idlePeriods << ":" << into;
            EXPECT_EQ(decide(tick + 2 * kPeriod, at(now, 0, kFrameEnd, now - 100)), Decision::Early)
                << idlePeriods << ":" << into;
        }
    }
}

// After extrapolating on wake from idle, the first unmasked FRAME_END (even slightly drifted) re-syncs smoothly.
TEST(TimedPresent, FirstUnmaskedFrameEndResyncsExtrapolatedPhaseSmoothly)
{
    const uint64_t tick = kFrameEnd + 100 * kPeriod;
    const uint64_t target = tick + 2 * kPeriod;
    // Accepted at tick + 3 ms: extrapolated nextFrameEnd is tick + kPeriod, so target (tick + 2*kPeriod) is Early.
    EXPECT_EQ(decide(target, at(tick + 3000, 0, kFrameEnd, tick + 2800)), Decision::Early);
    // First unmasked FRAME_END arrives 400 us late at tick + kPeriod + 400: re-synced phase makes target Due.
    const uint64_t realFrameEnd = tick + kPeriod + 400;
    EXPECT_EQ(decide(target, at(realFrameEnd + 80, 0, realFrameEnd)), Decision::Due);
    // And the next swap targeting tick + 3*kPeriod holds cleanly on the real grid.
    EXPECT_EQ(decide(tick + 3 * kPeriod, at(realFrameEnd + 2000, 0, realFrameEnd)), Decision::Early);
}

// A frame end the filter stamped after the clock was read (or a 650 us active-scanout phase lead) keeps the period grid.
TEST(TimedPresent, AFrameEndNewerThanNowIsNow)
{
    const uint64_t now = kFrameEnd + 3 * kPeriod + 12000;
    EXPECT_EQ(decide(now + 2 * kPeriod, at(now, 0, now + 40, now - 200)), Decision::Early);
    const uint64_t phaseLead = 650;
    const uint64_t fe = kFrameEnd + 4 * kPeriod;
    const uint64_t phaseBase = fe + phaseLead;
    // Inside the vertical blanking window (fe + 200 us < phaseBase): next active scanout is phaseBase + kPeriod.
    EXPECT_EQ(decide(phaseBase + kPeriod, at(fe + 200, 0, phaseBase, fe + 100)), Decision::Due);
    EXPECT_EQ(decide(phaseBase + 2 * kPeriod, at(fe + 200, 0, phaseBase, fe + 100)), Decision::Early);
    EXPECT_EQ(decide(phaseBase + 2 * kPeriod - kPeriod / 8, at(fe + 200, 0, phaseBase, fe + 100)), Decision::Due);
}

// Extrapolation holds up to kMaxPhaseAgePeriods and falls back to NeedsPhase past it (and inside the small boundary
// uncertainty guard) until the next real hardware frame end arrives.
TEST(TimedPresent, ExtrapolatedPhaseExpiresAtMaxAgeAndRegainsAtNextFrameEnd)
{
    EXPECT_LE(switch_timed_present::kMaxPhaseAgePeriods, 180u);
    const uint64_t limit = kFrameEnd + switch_timed_present::kMaxPhaseAgePeriods * kPeriod;
    const uint64_t target = limit + 2 * kPeriod;
    EXPECT_EQ(decide(target, at(limit - 2000)), Decision::Early);
    EXPECT_EQ(decide(target, at(limit - 1)), Decision::NeedsPhase);
    EXPECT_EQ(decide(target, at(limit)), Decision::NeedsPhase);
    EXPECT_EQ(decide(target, at(limit + kPeriod + 50, 0, limit + kPeriod)), Decision::Due);
}

TEST(TimedPresent, UncalibratedPeriodBoundsExtrapolationTightly)
{
    const uint64_t uncalLimit = kFrameEnd + switch_timed_present::kUncalibratedMaxPhaseAgePeriods * kPeriod;
    const uint64_t target = uncalLimit + 2 * kPeriod;
    EXPECT_EQ(decide(target, at(uncalLimit - 2000, 0, kFrameEnd, 0, false, false)), Decision::Early);
    EXPECT_EQ(decide(target, at(uncalLimit + 2000, 0, kFrameEnd, 0, false, false)), Decision::NeedsPhase);
    const uint64_t now = uncalLimit + 2000;
    EXPECT_EQ(decide(now + kPeriod, at(now, 0, kFrameEnd, now - 200, false, false)), Decision::OrdinaryUnphased);
}

TEST(TimedPresent, BoundaryUncertaintyGuardPreventsPrematurePresentAtTimeRelease)
{
    constexpr uint64_t kTruePeriod = 16683;
    constexpr uint64_t kEstPeriod = 16680;
    const uint64_t realFrameEnd = kFrameEnd + 100 * kTruePeriod;
    const uint64_t now = realFrameEnd - 150;
    const uint64_t explicitTarget = realFrameEnd + kTruePeriod + 2000;
    const Clock c = {now, now, kFrameEnd, kEstPeriod, kHorizon, now - 200, false, true};
    EXPECT_EQ(decide(explicitTarget, c), Decision::NeedsPhase);
    EXPECT_EQ(decide(realFrameEnd + kTruePeriod - 150, c), Decision::OrdinaryUnphased);
}

TEST(TimedPresent, PeriodEstimatorCancelsIrqJitterAndTracksTrueHardwareRate)
{
    constexpr uint64_t kNominal = 16667;
    constexpr uint64_t kTruePeriod = 16683;
    switch_timed_present::PeriodEstimator est;
    uint64_t last = 0;
    uint64_t base = 1000000;
    const uint64_t jitter[] = {10, 180, 45, 310, 20, 95, 260, 15, 400, 30, 140, 220};
    for (unsigned i = 0; i < 140; ++i) {
        const uint64_t now = base + i * kTruePeriod + jitter[i % (sizeof(jitter) / sizeof(jitter[0]))];
        est.observe(now, last, kNominal);
        last = now;
    }
    ASSERT_NE(est.measured, 0u);
    const uint64_t err = est.measured > kTruePeriod ? est.measured - kTruePeriod : kTruePeriod - est.measured;
    EXPECT_LE(err, 2u) << "measured=" << est.measured << " true=" << kTruePeriod;

    const uint64_t saved = est.measured;
    const uint64_t wake = last + 200 * kTruePeriod;
    EXPECT_FALSE(est.observe(wake, last, kNominal));
    EXPECT_EQ(est.measured, saved);
    EXPECT_EQ(est.spanCount, 0u);
}

TEST(TimedPresent, PeriodEstimatorBootstrapsWithinShortBurstAndRefinesAt64Frames)
{
    constexpr uint64_t kNominal = 16667;
    constexpr uint64_t kTruePeriod = 16684;
    switch_timed_present::PeriodEstimator est;
    uint64_t last = 0;
    uint64_t base = 500000;
    for (unsigned i = 0; i <= switch_timed_present::kInitialPeriodSpanFrames; ++i) {
        const uint64_t now = base + i * kTruePeriod + (i % 3) * 15;
        est.observe(now, last, kNominal);
        last = now;
    }
    ASSERT_NE(est.measured, 0u) << "must publish calibrated period within a 0.5 s burst";
    const uint64_t initialErr = est.measured > kTruePeriod ? est.measured - kTruePeriod : kTruePeriod - est.measured;
    EXPECT_LE(initialErr, 4u);
    EXPECT_FALSE(est.refined);

    for (unsigned i = switch_timed_present::kInitialPeriodSpanFrames + 1; i <= switch_timed_present::kPeriodSpanFrames;
         ++i) {
        const uint64_t now = base + i * kTruePeriod + (i % 3) * 15;
        est.observe(now, last, kNominal);
        last = now;
    }
    EXPECT_TRUE(est.refined);
    const uint64_t refinedErr = est.measured > kTruePeriod ? est.measured - kTruePeriod : kTruePeriod - est.measured;
    EXPECT_LE(refinedErr, 2u);
}

// 21H461 keeps the ordinary-frame clause (kPhasedOrdinary): a phased swap within 1.5 periods of its acceptance goes at
// once, and its unphased span stays 1.5 periods. 24B119's stamp alone decides.
TEST(TimedPresent, The21H461ClauseIsKeptWhereItIsAsked)
{
    const uint64_t tick = kFrameEnd + 10000, now = tick + 1500, accepted = now - 200;
    EXPECT_EQ(decide(tick + kPeriod, at(now, 0, kFrameEnd, accepted, true)), Decision::Ordinary);
    EXPECT_TRUE(switch_timed_present::due(Decision::Ordinary));
    EXPECT_EQ(decide(tick + kPeriod, at(now, 0, kFrameEnd, accepted, false)), Decision::Early);
    const uint64_t idle = kFrameEnd + switch_timed_present::kMaxPhaseAgePeriods * kPeriod, late = idle + 12000;
    EXPECT_EQ(decide(idle + 2 * kPeriod, at(late + 100, 0, kFrameEnd, late, true)), Decision::OrdinaryUnphased);
}

// One swap per period from a render thread woken at each frame end, stamped `lead` frame ends ahead and accepted at a
// phase that varies frame to frame (the 25 Nov captures: 2.5-15 ms after the frame end). The display asks the gate at
// acceptance and again at every frame end while it holds the swap (kickAtIdleFrameEnd, ~80 us after it); a flip armed
// at t latches at the first frame end after t. Every frame must latch one period after the one before.
std::vector<uint64_t> replay(unsigned lead)
{
    const uint64_t accepts[] = {2500, 9500, 3000, 12000, 4000, 15000, 8500, 8000, 2600, 11000, 5000, 14500};
    std::vector<uint64_t> latched;
    for (unsigned k = 0; k < sizeof(accepts) / sizeof(accepts[0]); ++k) {
        const uint64_t frameEnd = kFrameEnd + k * kPeriod;
        const uint64_t accepted = frameEnd + accepts[k];
        const uint64_t requested = frameEnd + lead * kPeriod;
        uint64_t asked = accepted, lastFrameEnd = frameEnd;
        while (!switch_timed_present::due(decide(requested, at(asked, 0, lastFrameEnd, accepted)))) {
            lastFrameEnd += kPeriod;
            asked = lastFrameEnd + 80;
        }
        latched.push_back(kFrameEnd + ((asked - kFrameEnd) / kPeriod + 1) * kPeriod);
    }
    return latched;
}

TEST(TimedPresent, ConsecutiveFramesLatchOnePeriodApartAtEitherLead)
{
    for (unsigned lead : {1U, 2U}) {
        const std::vector<uint64_t> latched = replay(lead);
        for (size_t i = 0; i < latched.size(); ++i)
            EXPECT_EQ(latched[i], kFrameEnd + (i + lead) * kPeriod) << "lead " << lead << " frame " << i;
    }
}

// 24B119 IOMFBDisplay::finish_update stamps F(k+2) - 0.125*P when free_pages == 1 (presentation_latency == 1*P).
// Flipping those stamps at F(k+1) breaks the 2-frame latch-up without disturbing explicit F(k+2)+ targets or 21H461.
TEST(TimedPresent, PresentationLatencyLeadTwoStampFlipsAtNextFrameEnd)
{
    const uint64_t accepts[] = {2500, 9500, 3000, 12000, 4000, 15000, 8500, 6800};
    for (unsigned k = 0; k < sizeof(accepts) / sizeof(accepts[0]); ++k) {
        const uint64_t frameEnd = kFrameEnd + k * kPeriod;
        const uint64_t now = frameEnd + accepts[k];
        const uint64_t latencyStamp = frameEnd + 2 * kPeriod - kPeriod / 8;
        EXPECT_EQ(decide(latencyStamp, at(now, 0, frameEnd, now - 200, false)), Decision::Due) << k;
        // Explicit CAMetalDisplayLink / presentAtTime: targets clamp to >= F(k+2) + 100 us and stay Early.
        const uint64_t explicitLead2 = frameEnd + 2 * kPeriod + 100;
        EXPECT_EQ(decide(explicitLead2, at(now, 0, frameEnd, now - 200, false)), Decision::Early) << k;
        const uint64_t explicitLead3 = frameEnd + 3 * kPeriod;
        EXPECT_EQ(decide(explicitLead3, at(now, 0, frameEnd, now - 200, false)), Decision::Early) << k;
    }
    // 21H461 (phasedOrdinary = true) keeps its acceptance-based Ordinary/Early behavior unchanged.
    const uint64_t earlyNow = kFrameEnd + 2000;
    const uint64_t latencyStamp = kFrameEnd + 2 * kPeriod - kPeriod / 8;
    EXPECT_EQ(decide(latencyStamp, at(earlyNow, 0, kFrameEnd, earlyNow - 200, true)), Decision::Early);
}

// The display counts a swap the unphased clause let go once (debug kernels), when the kick takes it: a kick that
// defers it for another reason asks the gate again, which must not count it twice.
// The gate's answer is what kickAtIdleFrameEnd reads (headHeldForTime), set from the decision before the due return,
// per kind as built, and cleared when the kick takes the head.
TEST(TimedPresentSource, TheGateRecordsItsAnswerForTheFrameEndKick)
{
    const std::string source = SourceText("../SwitchTimedPresentDisplay.h");
    const CodeText gate = Block(source, "bool presentNotDue(");
    EXPECT_TRUE(gate.before("headHeldForTime = !switch_timed_present::due(decision);",
                            "if (switch_timed_present::due(decision)) return false;"));
    EXPECT_TRUE(gate.before("const uint64_t lastFrameEnd = __atomic_load_n(&feStamp", "mach_absolute_time()"));
    EXPECT_TRUE(CodeText(source).has("static constexpr bool kPhasedOrdinary = false;"));
    EXPECT_TRUE(gate.has("measuredPeriod != 0"));
    EXPECT_TRUE(CodeText(SourceText("../SwitchFrameEndDisplay.h")).has("fePeriodEstimator.observe("));
    EXPECT_TRUE(
        Block(SourceText("../NativeLegacyDisplay.cpp"), "void noteFrameInfoTaken(").has("headHeldForTime = false;"));
}

TEST(TimedPresentSource, TheDisplayCountsAnUnphasedSwapOnceAtItsTake)
{
    const std::string source = SourceText("../SwitchTimedPresentDisplay.h");
    const CodeText gate = Block(source, "bool presentNotDue(");
    EXPECT_TRUE(
        gate.before("Decision::OrdinaryUnphased ? request : nullptr", "if (switch_timed_present::due(decision))"));
    EXPECT_FALSE(gate.has("timedUnphased"));
    EXPECT_TRUE(Block(source, "void noteUnphasedTaken(").has("++frameInfo->pending.timedUnphased;"));
    EXPECT_TRUE(Block(SourceText("../NativeLegacyDisplay.cpp"), "void noteFrameInfoTaken(")
                    .before("noteUnphasedTaken(request);", "frameInfo->pending.take("));
}

TEST(TimedPresent, ATargetTwoFramesOutWaitsForTheFrameEndBeforeIt)
{
    const uint64_t target = kFrameEnd + 2 * kPeriod;
    EXPECT_EQ(decide(target, at(kFrameEnd + 4000, 0, kFrameEnd, kFrameEnd + 3000)), Decision::Early);
    // at the next frame end the one after is the target's
    EXPECT_EQ(decide(target, at(kFrameEnd + kPeriod + 200, 0, kFrameEnd + kPeriod)), Decision::Due);
}

TEST(TimedPresent, HalfAPeriodDecidesWhichFrameEnd)
{
    const uint64_t now = kFrameEnd + 1000;
    EXPECT_EQ(decide(kFrameEnd + kPeriod + kPeriod / 2, at(now)), Decision::Due);
    EXPECT_EQ(decide(kFrameEnd + kPeriod + kPeriod / 2 + 1, at(now)), Decision::Early);
}

// With no lastFrameEnd (boot / post-SC7) or past kMaxPhaseAgePeriods, a future target waits for a fresh frame end.
TEST(TimedPresent, AStaleFrameEndAsksForTheNextOne)
{
    const uint64_t now = kFrameEnd + switch_timed_present::kMaxPhaseAgePeriods * kPeriod + 3000;
    EXPECT_EQ(decide(now + 3 * kPeriod, at(now)), Decision::NeedsPhase);
    EXPECT_EQ(decide(now + kPeriod / 2, at(now)), Decision::Due);
    EXPECT_EQ(decide(now + 3 * kPeriod, at(now, 0, 0)), Decision::NeedsPhase);
}

// The target is continuous time: after a system sleep it is ahead of absolute time by the time asleep.
TEST(TimedPresent, TheTargetIsInContinuousTime)
{
    const uint64_t asleep = 5000000, now = kFrameEnd + 2000;
    EXPECT_EQ(decide(kFrameEnd + kPeriod + asleep, at(now, asleep)), Decision::Due);
    EXPECT_EQ(decide(kFrameEnd + 3 * kPeriod + asleep, at(now, asleep)), Decision::Early);
    EXPECT_EQ(decide(asleep / 2, at(now, asleep)), Decision::Due);
}

TEST(TimedPresent, ATargetPastTheHorizonOrNoPeriodIsDue)
{
    const uint64_t now = kFrameEnd + 2000;
    EXPECT_EQ(decide(now + kHorizon + 1, at(now)), Decision::Due);
    Clock noPeriod = at(now);
    noPeriod.period = 0;
    EXPECT_EQ(decide(now + 5 * kPeriod, noPeriod), Decision::Due);
}

// The kick asks before it takes anything; a held swap sets kickDeferred, which keeps the frame-end interrupt routed and
// kicks it again at the next frame end (kickAtIdleFrameEnd).
TEST(TimedPresentSource, TheKickAsksFirstAndAFrameEndKicksAgain)
{
    const std::string display = SourceText("../NativeLegacyDisplay.cpp");
    const CodeText kick = Block(display, "void kickOnce()");
    EXPECT_TRUE(kick.before("if (presentNotDue(request))", "planeDecide(request, pd);"));
    EXPECT_TRUE(kick.before("if (!request || !isValidated(request))", "if (presentNotDue(request))"));
    EXPECT_TRUE(CodeText(SourceText("../SwitchTimedPresentDisplay.h")).has("kickDeferred = true;"));
    EXPECT_TRUE(Block(display, "switch_frame_end::Holder frameEndHolder()").has("kickDeferred"));
    EXPECT_TRUE(CodeText(SourceText("../SwitchRetireDisplay.h")).has("kickDeferred = false; kickSwapQueue();"));
}
}  // namespace
