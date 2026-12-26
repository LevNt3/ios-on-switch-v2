// SPDX-License-Identifier: MIT
// A raw command buffer's GPU time, Metal's GPUStartTime and GPUEndTime: two 16-byte 3D report semaphore releases
// (NVB197_SET_REPORT_SEMAPHORE_A..D, kDrawStampRelease), the first ahead of its prologue and the last after its final
// work, each writing the payload and PTIMER at the bottom of the 3D pipe without a host WFI. The host-WFI helper
// (emitStamp) stays for diagnostic probes that need a host semaphore release.
//
// PTIMER does not count nanoseconds here: its source is the 19.2 MHz oscillator and each tick adds 32, a step that assumes
// 31.25 MHz, so one unit is 31.25 / 19.2 = 625/384 ns. GK20A-family PTIMERs have no rate registers to set it right (nouveau's
// gk20a timer has no init; nvgpu scales by ptimer_src_freq), which is why the conversion lives with every reader.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "../../kits/SwitchGM20B/SwitchGM20B.h"
#include "push.h"

namespace gm20b {

enum : uint32_t {
    HOST_SEMAPHORE_A = NVB06F_SEMAPHOREA,
    HOST_SEMAPHORE_RELEASE_16_WFI = NVDEF(NVB06F, SEMAPHORED, OPERATION, RELEASE) |
        NVDEF(NVB06F, SEMAPHORED, RELEASE_WFI, EN) | NVDEF(NVB06F, SEMAPHORED, RELEASE_SIZE, 16BYTE),
};

constexpr uint32_t kStampWords = 5;
constexpr uint64_t kPtimerNsNum = 625, kPtimerNsDen = 384;

struct StampRelease {
    uint32_t payload, pad;
    uint64_t ptimer;
};

struct StampSlot {
    StampRelease start, end;
};

constexpr uint32_t kStampSlots = 0x1000 / sizeof(StampSlot);

// A command buffer's stamp: never 0 (none), and a slot's stamps differ for as long as kStampSlots command buffers are in flight
inline uint32_t stampOf(uint64_t commits)
{
    return uint32_t(commits % 0xffffffffu) + 1;
}

inline uint64_t stampOffset(uint32_t stamp)
{
    return uint64_t((stamp - 1) % kStampSlots) * sizeof(StampSlot);
}

inline void emitStamp(Push &p, uint64_t va, uint32_t stamp)
{
    p.inc(HOST_SEMAPHORE_A, {uint32_t(va >> 32) & 0xff, uint32_t(va), stamp, HOST_SEMAPHORE_RELEASE_16_WFI});
}

constexpr uint32_t kDrawStampWords = 5;
constexpr uint32_t kDrawStampRelease =
    NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, OPERATION, RELEASE) |
    NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, RELEASE, AFTER_ALL_PRECEEDING_WRITES_COMPLETE) |
    NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, PIPELINE_LOCATION, ALL) |
    NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE, FOUR_WORDS) |
    NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, FLUSH_DISABLE, TRUE);

// Both start and end release at the bottom of the 3D pipe (ordered behind prior work without stalling HOST/PBDMA).
inline void emitStartStamp(Push &p, uint64_t slots, uint32_t stamp)
{
    const uint64_t va = slots + stampOffset(stamp) + offsetof(StampSlot, start);
    p.inc(NVB197_SET_REPORT_SEMAPHORE_A, {uint32_t(va >> 32) & 0xff, uint32_t(va), stamp, kDrawStampRelease});
}

inline void emitEndStamp(Push &p, uint64_t slots, uint32_t stamp)
{
    const uint64_t va = slots + stampOffset(stamp) + offsetof(StampSlot, end);
    p.inc(NVB197_SET_REPORT_SEMAPHORE_A, {uint32_t(va >> 32) & 0xff, uint32_t(va), stamp, kDrawStampRelease});
}

// A measured draw's stamps (band_rates.h), after the command buffers' slots in the same page set: 3D report semaphore
// releases at the end of the pipeline, after every earlier draw's writes, with PTIMER, so neither stalls the front end as a
// wait for idle would. The tiled cache is flushed ahead of each, or a binned draw's pixels could land after its stamp.
constexpr uint32_t kDrawStampSlots = 256;
constexpr uint64_t kDrawStampBase = kStampSlots * sizeof(StampSlot);
// After the measured draws' stamps, a record per command buffer slot: the stamp of the command buffer one of whose
// predicated loops would run past its copies, and that loop's tag (predication.h endLoop)
constexpr uint64_t kLoopWordsBase = kDrawStampBase + kDrawStampSlots * sizeof(StampSlot);
constexpr uint64_t kStampBytes = kLoopWordsBase + kStampSlots * 8;

inline uint64_t drawStampOffset(uint32_t slot, bool end)
{
    return kDrawStampBase + uint64_t(slot % kDrawStampSlots) * sizeof(StampSlot) +
           (end ? offsetof(StampSlot, end) : offsetof(StampSlot, start));
}

inline uint64_t loopRecordOffset(uint32_t stamp)
{
    return kLoopWordsBase + uint64_t((stamp - 1) % kStampSlots) * 8;
}

inline void emitDrawStamp(Push &p, uint64_t stampsVa, uint32_t slot, bool end, uint32_t payload)
{
    const uint64_t va = stampsVa + drawStampOffset(slot, end);
    p.inc(NVB197_SET_REPORT_SEMAPHORE_A, {uint32_t(va >> 32) & 0xff, uint32_t(va), payload, kDrawStampRelease});
}

inline uint64_t ptimerNanoseconds(uint64_t units)
{
    return units / kPtimerNsDen * kPtimerNsNum + units % kPtimerNsDen * kPtimerNsNum / kPtimerNsDen;
}

inline int64_t ptimerSignedNanoseconds(int64_t units)
{
    int64_t q = units / int64_t(kPtimerNsDen), r = units % int64_t(kPtimerNsDen);
    if (r < 0) {
        r += int64_t(kPtimerNsDen);
        q -= 1;
    }
    return q * int64_t(kPtimerNsNum) + r * int64_t(kPtimerNsNum) / int64_t(kPtimerNsDen);
}

struct StampUnits {
    uint64_t start = 0;
    uint64_t end = 0;
};

// Raw PTIMER endpoints when both releases belong to `stamp` (a later command buffer reusing the slot changes them)
inline bool stampedUnits(const volatile StampSlot &slot, uint32_t stamp, StampUnits &units)
{
    if (!stamp || slot.start.payload != stamp || slot.end.payload != stamp)
        return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t start = slot.start.ptimer, end = slot.end.ptimer;
    std::atomic_thread_fence(std::memory_order_acquire);
    // a later command buffer's release may land on the slot while its times are read
    if (slot.start.payload != stamp || slot.end.payload != stamp || end < start)
        return false;
    units = {start, end};
    return true;
}

// The GPU time between the slot's releases, when both are this stamp's (a later command buffer reusing the slot changes them)
inline bool stampedNanoseconds(const volatile StampSlot &slot, uint32_t stamp, uint64_t &ns)
{
    StampUnits units;
    if (!stampedUnits(slot, stamp, units))
        return false;
    ns = ptimerNanoseconds(units.end - units.start);
    return true;
}

struct ClockCalibration {
    uint64_t units = 0;
    uint64_t hostNs = 0;
    uint32_t epoch = 0;
    bool valid = false;
};

inline bool calibratedNanoseconds(const ClockCalibration &cal, uint64_t units, uint64_t &ns)
{
    if (!cal.valid)
        return false;
    if (units >= cal.units) {
        constexpr uint64_t kMaxForwardUnits = (~uint64_t(0) / kPtimerNsNum - 1u) * kPtimerNsDen;
        const uint64_t diff = units - cal.units;
        if (diff > kMaxForwardUnits)
            return false;
        const uint64_t add = ptimerNanoseconds(diff);
        if (add > ~uint64_t(0) - cal.hostNs)
            return false;
        ns = cal.hostNs + add;
        return true;
    }
    constexpr uint64_t kMaxBackwardUnits = uint64_t(INT64_MAX / int64_t(kPtimerNsNum) - 1) * kPtimerNsDen;
    const uint64_t back = cal.units - units;
    if (back > kMaxBackwardUnits)
        return false;
    const int64_t delta = ptimerSignedNanoseconds(-int64_t(back));
    const uint64_t mag = uint64_t(0) - uint64_t(delta);
    if (mag > cal.hostNs)
        return false;
    ns = cal.hostNs - mag;
    return true;
}

// Lock-free lookup of the newest kept power-up anchor at or below `units` in a TegraGM20BAbiClockAnchors ring.
template <typename AnchorTable>
inline ClockCalibration lookupClockAnchor(const volatile AnchorTable &live, uint64_t units)
{
    constexpr uint32_t kSlots = uint32_t(sizeof(live.slot) / sizeof(live.slot[0]));
    static_assert(kSlots >= 2, "anchor ring needs at least two slots");
    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint32_t published = __atomic_load_n(&live.published, __ATOMIC_ACQUIRE);
        if (!published)
            return {};
        const uint32_t kept = published < kSlots ? published : kSlots - 1u;
        bool wrapped = false;
        for (uint32_t i = 0; i < kept; ++i) {
            const uint32_t idx = (published - 1u - i) % kSlots;
            const uint64_t aUnits = live.slot[idx].units;
            const uint64_t aNs = live.slot[idx].ns;
            if (aUnits <= units) {
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t after = __atomic_load_n(&live.published, __ATOMIC_ACQUIRE);
                if (after - published < kSlots - 1u - i)
                    return {aUnits, aNs, published - i, true};
                wrapped = true;
                break;
            }
        }
        if (!wrapped && __atomic_load_n(&live.published, __ATOMIC_ACQUIRE) == published)
            return {};
    }
    return {};
}

template <typename AnchorTable>
inline bool calibrateStampUnits(const volatile AnchorTable *live, const StampUnits &units, uint64_t &startNs,
                                uint64_t &endNs)
{
    if (!live || units.end < units.start)
        return false;
    const ClockCalibration startCal = lookupClockAnchor(*live, units.start);
    const ClockCalibration endCal =
        startCal.valid && units.end == units.start ? startCal : lookupClockAnchor(*live, units.end);
    uint64_t s = 0, e = 0;
    if (!calibratedNanoseconds(startCal, units.start, s) || !calibratedNanoseconds(endCal, units.end, e) || e < s)
        return false;
    startNs = s;
    endNs = e;
    return true;
}

struct StampRange {
    uint32_t stamp = 0;
    uint64_t generation = 0;
    StampUnits units{};
    uint64_t startNs = 0;
    uint64_t endNs = 0;
    bool unitsValid = false;
    bool calibrated = false;
};

struct StampEnvelope {
    uint32_t rangeCount = 0;
    uint32_t lastStamp = 0;
    uint64_t firstGeneration = 0;
    uint64_t lastGeneration = 0;
    uint64_t firstStartUnits = 0;
    uint64_t lastEndUnits = 0;
    uint64_t firstStartNs = 0;
    uint64_t lastEndNs = 0;
    bool firstUnitsValid = false;
    bool lastUnitsValid = false;
    bool firstCalibrated = false;
    bool lastCalibrated = false;

    void record(const StampRange &range)
    {
        if (!range.stamp)
            return;
        if (rangeCount == 0) {
            firstGeneration = range.generation;
            firstStartUnits = range.units.start;
            firstStartNs = range.startNs;
            firstUnitsValid = range.unitsValid;
            firstCalibrated = range.calibrated;
        }
        ++rangeCount;
        lastStamp = range.stamp;
        lastGeneration = range.generation;
        lastEndUnits = range.units.end;
        lastEndNs = range.endNs;
        lastUnitsValid = range.unitsValid;
        lastCalibrated = range.calibrated;
    }

    bool hasCalibrated() const
    {
        return rangeCount > 0 && firstCalibrated && lastCalibrated && lastEndNs >= firstStartNs;
    }

    bool hasDuration() const
    {
        return rangeCount > 0 && firstUnitsValid && lastUnitsValid && firstGeneration == lastGeneration &&
               lastEndUnits >= firstStartUnits;
    }

    uint64_t durationNs() const
    {
        return hasDuration() ? ptimerNanoseconds(lastEndUnits - firstStartUnits) : 0;
    }
};

// Metal's times of a command buffer, in its order: kernelStart <= kernelEnd <= GPUStart <= GPUEnd.
struct CommandBufferTimes {
    double kernelStart, kernelEnd, gpuStart, gpuEnd;
};

inline CommandBufferTimes orderedTimes(double committed, double submitted, double completed, bool stamped,
                                       uint64_t gpuNs)
{
    const double effSubmitted = std::max(committed, submitted);
    CommandBufferTimes t;
    t.gpuEnd = completed;
    t.gpuStart = stamped ? completed - double(gpuNs) * 1e-9 : std::min(effSubmitted, completed);
    t.kernelEnd = std::min(effSubmitted, t.gpuStart);
    t.kernelStart = std::min(committed, t.kernelEnd);
    return t;
}

constexpr double kCalibrationJitterLimitSec = 0.050;

inline bool calibratedWindowPlausible(double committed, double completed, double gpuStart, double gpuEnd)
{
    if (gpuStart < 0.0 || gpuEnd < gpuStart)
        return false;
    const double floor = committed > kCalibrationJitterLimitSec ? committed - kCalibrationJitterLimitSec : 0.0;
    const double ceiling = std::max(committed, completed) + kCalibrationJitterLimitSec;
    return gpuStart >= floor && gpuEnd <= ceiling;
}

inline CommandBufferTimes orderedCalibratedTimes(double committed, double submitted, double completed, double gpuStart,
                                                 double gpuEnd)
{
    const double effSubmitted = std::max(committed, submitted);
    const double effCompleted = std::max(effSubmitted, completed);
    CommandBufferTimes t;
    t.gpuEnd = std::min(gpuEnd, effCompleted);
    t.gpuStart = std::min(gpuStart, t.gpuEnd);
    t.kernelEnd = std::min(effSubmitted, t.gpuStart);
    t.kernelStart = std::min(committed, t.kernelEnd);
    return t;
}

struct ResolvedCommandBufferTimes {
    CommandBufferTimes times{};
    bool stamped = false;
    bool calibrated = false;
};

inline ResolvedCommandBufferTimes resolveCommandBufferTimes(double committed, double submitted, double completed,
                                                            const StampEnvelope &envelope)
{
    if (envelope.hasCalibrated()) {
        const double gpuStart = double(envelope.firstStartNs) * 1e-9;
        const double gpuEnd = double(envelope.lastEndNs) * 1e-9;
        if (calibratedWindowPlausible(committed, completed, gpuStart, gpuEnd))
            return {orderedCalibratedTimes(committed, submitted, completed, gpuStart, gpuEnd), true, true};
    }
    if (envelope.hasDuration())
        return {orderedTimes(committed, submitted, completed, true, envelope.durationNs()), true, false};
    return {orderedTimes(committed, submitted, completed, false, 0), false, false};
}

template <typename Status>
inline void publishCommandBufferCompletion(std::atomic<double> &kernelStart, std::atomic<double> &kernelEnd,
                                           std::atomic<double> &gpuStart, std::atomic<double> &gpuEnd,
                                           std::atomic<Status> &status, const CommandBufferTimes &times,
                                           Status finalStatus)
{
    kernelStart.store(times.kernelStart, std::memory_order_relaxed);
    kernelEnd.store(times.kernelEnd, std::memory_order_relaxed);
    gpuStart.store(times.gpuStart, std::memory_order_relaxed);
    gpuEnd.store(times.gpuEnd, std::memory_order_relaxed);
    status.store(finalStatus, std::memory_order_release);
}

}  // namespace gm20b
