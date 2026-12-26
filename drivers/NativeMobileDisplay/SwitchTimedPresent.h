// SPDX-License-Identifier: BSD-2-Clause-Patent
// When a swap's requested presentation lets it go. Core Animation stamps every swap with the vsync it rendered for
// (swapRequestedPresentation, mach continuous time); presentAtTime: and presentAfterMinimumDuration: move that later.
// DC A latches a flip only at a frame end, so a flip armed now shows from the next frame end at the earliest: a swap
// waits while that frame end is more than half a period before its target.
//
// The render server's frame clock is phased by frame info's Presentation_time (the frame end), so its stamp names a
// frame end and the stamp alone decides. In some windows it stamps the second frame end ahead: shown at once when
// accepted late in the period and held when accepted early, consecutive frames would latch two periods apart. With the
// frame ends masked there is no phase to judge the stamp by: a swap stamped no more than a period and a half after it
// was accepted is the render server's frame for its next vsync and goes at once (OrdinaryUnphased); a later target
// waits for the next frame end. The debug counters (kern.switch_frame_info_unphased, _early and the "SwitchDisplay
// requested" line) say how often.
#pragma once
#include <stdint.h>

namespace switch_timed_present {

struct Clock {
    uint64_t nowAbsolute, nowContinuous;
    uint64_t lastFrameEnd;  // mach absolute time of the last DC A frame end the filter saw
    uint64_t period;        // the frame period, mach absolute units
    uint64_t horizon;       // a target further out than this is not one the render server holds for: shown as now
    uint64_t accepted;      // mach absolute time the swap was accepted (0: unknown)
    // 21H461: a phased swap within 1.5 periods of its acceptance goes at once (Ordinary) whatever its stamp; no 21H461
    // capture shows its render server's timer phased to the frame end yet (devicerun display.timed-ordinary-17).
    bool phasedOrdinary;
    bool periodCalibrated = true;
};

enum class Decision {
    Due,
    Early,             // the next frame end is too early for it
    NeedsPhase,        // the frame ends were masked: the next one says which frame end is the target's
    Ordinary,          // phasedOrdinary: too early for the next frame end, and goes at once as an ordinary frame
    OrdinaryUnphased,  // the frame ends were masked, and it goes at once as the render server's ordinary frame
};

inline bool due(Decision d)
{
    return d == Decision::Due || d == Decision::Ordinary || d == Decision::OrdinaryUnphased;
}

constexpr uint64_t kMaxPhaseAgePeriods = 120;
constexpr uint64_t kUncalibratedMaxPhaseAgePeriods = 16;
constexpr unsigned kInitialPeriodSpanFrames = 16;
constexpr unsigned kPeriodSpanFrames = 64;

// Telescoping multi-frame span estimator: intermediate IRQ latencies cancel out so a 64-frame span estimates the true
// DC A period within ~2 us (single-frame EMA biases by 10-50 us on a late IRQ and drifts across long idle). An initial
// 16-frame bootstrap lets short scroll bursts calibrate before a 1.5 s pause without sacrificing 64-frame refinement.
struct PeriodEstimator {
    uint64_t spanStart = 0;
    uint32_t spanCount = 0;
    uint64_t measured = 0;
    bool refined = false;

    bool observe(uint64_t now, uint64_t last, uint64_t nominal)
    {
        if (!last || now <= last || !nominal) {
            spanStart = now;
            spanCount = 0;
            return false;
        }
        const uint64_t delta = now - last;
        if (delta < nominal - nominal / 8 || delta > nominal + nominal / 8) {
            spanStart = now;
            spanCount = 0;
            return false;
        }
        if (spanCount == 0) {
            spanStart = last;
            spanCount = 1;
            return false;
        }
        ++spanCount;
        if (!measured && spanCount == kInitialPeriodSpanFrames) {
            measured = (now - spanStart + spanCount / 2) / spanCount;
            return true;
        }
        if (spanCount < kPeriodSpanFrames)
            return false;
        const uint64_t spanAvg = (now - spanStart + spanCount / 2) / spanCount;
        measured = refined ? (measured * 3 + spanAvg + 2) / 4 : spanAvg;
        refined = true;
        spanStart = now;
        spanCount = 0;
        return true;
    }
};

inline Decision decide(uint64_t requestedContinuous, const Clock &c)
{
    if (!requestedContinuous || !c.period || c.nowContinuous < c.nowAbsolute)
        return Decision::Due;
    const uint64_t asleep = c.nowContinuous - c.nowAbsolute;
    if (requestedContinuous <= asleep)
        return Decision::Due;
    const uint64_t requested = requestedContinuous - asleep;
    if (requested <= c.nowAbsolute + c.period / 2 || requested - c.nowAbsolute > c.horizon)
        return Decision::Due;
    // A phase base within half a period ahead of nowAbsolute (blanking lead to active scanout, or a frame end stamped
    // after nowAbsolute was read) keeps the current period's grid intact; anything further ahead clamps to nowAbsolute.
    const uint64_t lastFrameEnd = c.lastFrameEnd > c.nowAbsolute && c.lastFrameEnd - c.nowAbsolute > c.period / 2
                                      ? c.nowAbsolute
                                      : c.lastFrameEnd;
    // Unphased (24B119), only a stamp for the next vsync counts as ordinary: a period, and the render thread's wake
    // jitter (250 us, under P/16). A second-ahead stamp waits a frame end for the phase, at no cost to it.
    const uint64_t span = c.period + (c.phasedOrdinary ? c.period / 2 : c.period / 16);
    const bool ordinary = c.accepted && requested <= c.accepted + span;
    const uint64_t maxAge = c.periodCalibrated ? kMaxPhaseAgePeriods : kUncalibratedMaxPhaseAgePeriods;
    const uint64_t elapsed = lastFrameEnd && c.nowAbsolute > lastFrameEnd ? c.nowAbsolute - lastFrameEnd : 0;
    const uint64_t agePeriods = elapsed / c.period;
    if (!lastFrameEnd || agePeriods >= maxAge)
        return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
    uint64_t nextFrameEnd = lastFrameEnd + c.period;
    if (agePeriods > 0) {
        // Extrapolating across masked FRAME_END idle accumulates bounded period error (<= P/4096 calibrated,
        // <= P/512 nominal per frame). Near an extrapolated boundary where that error could flip the frame index,
        // fall back to unphased/NeedsPhase instead of releasing a timed swap one frame early or late.
        const uint64_t nearest = lastFrameEnd + ((elapsed + c.period / 2) / c.period) * c.period;
        const uint64_t dist = nearest > c.nowAbsolute ? nearest - c.nowAbsolute : c.nowAbsolute - nearest;
        const uint64_t uncertainty = agePeriods * (c.periodCalibrated ? (c.period / 4096) : (c.period / 512));
        if (dist <= uncertainty)
            return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
        nextFrameEnd = nearest > c.nowAbsolute ? nearest : nearest + c.period;
    }
    if (requested <= nextFrameEnd + c.period / 2)
        return Decision::Due;
    // 24B119 IOMFBDisplay::finish_update adds presentation_latency (1*P) to (frame_time - 0.125*P) when free_pages == 1,
    // stamping F(k+2) - 0.125*P (nextFrameEnd + 0.875*P). Holding that stamp keeps two pages occupied so free_pages
    // stays 1 indefinitely (2-frame / 32.8 ms latch-up). Explicit presentAtTime:/CAMetalDisplayLink targets clamp to
    // >= F(k+2) + 100 us (at or past nextFrameEnd + P).
    if (!c.phasedOrdinary && requested > nextFrameEnd + (c.period * 3) / 4 &&
        requested < nextFrameEnd + c.period - c.period / 32)
        return Decision::Due;
    return ordinary && c.phasedOrdinary ? Decision::Ordinary : Decision::Early;
}

}  // namespace switch_timed_present
