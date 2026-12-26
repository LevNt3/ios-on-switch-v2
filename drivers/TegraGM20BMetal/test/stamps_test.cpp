// SPDX-License-Identifier: MIT
// stamps.h: a raw command buffer's GPU time from the two 16-byte semaphore releases its push writes, in nanoseconds of a
// PTIMER that counts 32 a tick of the 19.2 MHz oscillator; and the guards that keep its last release from waiting longer than
// the kernel's own end of the submission does.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"
#include "drivers/TegraGM20BMetal/stamps.h"

namespace {
using namespace gm20b;
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;

TEST(GM20BStamps, TheReleaseIsTheKernelsStatsStamp)
{
    uint32_t words[kStampWords];
    Push p{words, words + kStampWords};
    emitStamp(p, 0x12'3456'7890ull, 77);
    ASSERT_EQ(p.at, words + kStampWords);
    EXPECT_EQ(words[0], Push::hdr(1, 0, NV906F_SEMAPHOREA, 4));
    EXPECT_EQ(words[1], 0x12u);
    EXPECT_EQ(words[2], 0x34567890u);
    EXPECT_EQ(words[3], 77u);
    // SEMAPHORED: OPERATION 3:0, RELEASE_WFI 20:20, RELEASE_SIZE 24:24 (cl906f.h)
    EXPECT_EQ(words[4], NV906F_SEMAPHORED_OPERATION_RELEASE | NV906F_SEMAPHORED_RELEASE_WFI_EN << 20 |
                            NV906F_SEMAPHORED_RELEASE_SIZE_16BYTE << 24);
}

// What the GPU does with one release: payload and PTIMER at the semaphore's address, here a page standing in for the stamps
void release(const uint32_t (&words)[kStampWords], uint64_t pageVa, uint8_t *page, uint64_t ptimer)
{
    const uint64_t at = (uint64_t(words[1]) << 32 | words[2]) - pageVa;
    ASSERT_LE(at + sizeof(StampRelease), 0x1000u);
    const StampRelease r{words[3], 0, ptimer};
    memcpy(page + at, &r, sizeof r);
}

// A command buffer's start and end releases, as begin() and commit() emit them, time it: both on the slot's start would
// leave its end unwritten and every command buffer unstamped
TEST(GM20BStamps, ACommandBuffersTwoReleasesTimeIt)
{
    const uint64_t pageVa = 0xc0'0000'0000ull;
    alignas(StampSlot) uint8_t page[0x1000] = {};
    for (const uint32_t stamp : {1u, 2u, kStampSlots, kStampSlots + 5}) {
        uint32_t start[kStampWords], end[kStampWords];
        Push ps{start, start + kStampWords}, pe{end, end + kStampWords};
        emitStartStamp(ps, pageVa, stamp);
        emitEndStamp(pe, pageVa, stamp);
        release(start, pageVa, page, 1'000'000);
        release(end, pageVa, page, 1'000'000 + 614'400);
        const auto &slot = *reinterpret_cast<const StampSlot *>(page + stampOffset(stamp));
        uint64_t ns = 0;
        ASSERT_TRUE(stampedNanoseconds(slot, stamp, ns)) << stamp;
        EXPECT_EQ(ns, 1'000'000u) << stamp;
    }
    const std::string raw = SourceText("../command_buffer.cpp");
    EXPECT_THAT(Body(raw, "CommandBuffer *Device::begin()"), HasSubstr("emitStartStamp(p, stamps_.va, cb.stamp);"));
    EXPECT_THAT(Body(raw, "bool CommandBuffer::commit(uint32_t &seqno)"),
                HasSubstr("emitEndStamp(p, d.stamps_.va, stamp);"));
}

TEST(GM20BStamps, CommandBufferStartAndEndStampsAvoidHostWfi)
{
    uint32_t start[kStampWords], end[kStampWords];
    Push ps{start, start + kStampWords}, pe{end, end + kStampWords};
    const uint64_t pageVa = 0xc0'0000'0000ull;
    emitStartStamp(ps, pageVa, 9);
    emitEndStamp(pe, pageVa, 9);
    ASSERT_EQ(ps.at, start + kStampWords);
    ASSERT_EQ(pe.at, end + kStampWords);
    EXPECT_EQ(start[0], Push::hdr(1, 0, NVB197_SET_REPORT_SEMAPHORE_A, 4));
    EXPECT_EQ(uint64_t(start[1]) << 32 | start[2], pageVa + stampOffset(9) + offsetof(StampSlot, start));
    EXPECT_EQ(start[3], 9u);
    EXPECT_EQ(start[4], kDrawStampRelease);
    EXPECT_EQ(end[0], Push::hdr(1, 0, NVB197_SET_REPORT_SEMAPHORE_A, 4));
    EXPECT_EQ(uint64_t(end[1]) << 32 | end[2], pageVa + stampOffset(9) + offsetof(StampSlot, end));
    EXPECT_EQ(end[3], 9u);
    EXPECT_EQ(end[4], kDrawStampRelease);
}

// A measured draw's two releases (band_rates.h): 3D report semaphores at the end of the pipeline, after the earlier
// draws' writes, writing PTIMER, never stalling the front end; each in its own slot past the command buffers' page
TEST(GM20BStamps, AMeasuredDrawsReleasesTimeIt)
{
    uint32_t start[kDrawStampWords], end[kDrawStampWords];
    Push ps{start, start + kDrawStampWords}, pe{end, end + kDrawStampWords};
    const uint64_t pageVa = 0xc0'0000'0000ull;
    emitDrawStamp(ps, pageVa, kDrawStampSlots + 3, false, 41);
    emitDrawStamp(pe, pageVa, kDrawStampSlots + 3, true, 41);
    ASSERT_EQ(ps.at, start + kDrawStampWords);
    EXPECT_EQ(start[0], Push::hdr(1, 0, NVB197_SET_REPORT_SEMAPHORE_A, 4));
    EXPECT_EQ(uint64_t(start[1]) << 32 | start[2], pageVa + kStampSlots * sizeof(StampSlot) + 3 * sizeof(StampSlot));
    EXPECT_EQ(uint64_t(end[1]) << 32 | end[2], pageVa + kStampSlots * sizeof(StampSlot) + 3 * sizeof(StampSlot) + 16);
    EXPECT_EQ(start[3], 41u);
    // OPERATION 1:0 RELEASE, RELEASE 4:4 after writes, FLUSH_DISABLE 2:2, PIPELINE_LOCATION 15:12 ALL, FOUR_WORDS 28:28
    EXPECT_EQ(start[4], 1u << 4 | 1u << 2 | 0xfu << 12);
    EXPECT_EQ(end[4], start[4]);
    alignas(StampSlot) uint8_t page[kStampBytes] = {};
    const StampRelease a{41, 0, 5'000}, b{41, 0, 5'000 + 6'144};
    memcpy(page + drawStampOffset(3, false), &a, sizeof a);
    memcpy(page + drawStampOffset(3, true), &b, sizeof b);
    uint64_t ns = 0;
    ASSERT_TRUE(stampedNanoseconds(*reinterpret_cast<const StampSlot *>(page + drawStampOffset(3, false)), 41, ns));
    EXPECT_EQ(ns, 10'000u);
    EXPECT_FALSE(stampedNanoseconds(*reinterpret_cast<const StampSlot *>(page + drawStampOffset(3, false)), 40, ns));
}

TEST(GM20BStamps, OneSecondOfTheOscillatorIsOneSecond)
{
    EXPECT_EQ(31'250'000ull * kPtimerNsDen, 19'200'000ull * kPtimerNsNum);
    EXPECT_EQ(ptimerNanoseconds(19'200'000ull * 32), 1'000'000'000ull);
    EXPECT_EQ(ptimerNanoseconds(384), 625u);
    EXPECT_EQ(ptimerNanoseconds(1), 1u);
    // a day of PTIMER, far past any command buffer, without overflow
    const uint64_t day = 86'400ull * 19'200'000 * 32;
    EXPECT_EQ(ptimerNanoseconds(day), 86'400'000'000'000ull);
}

TEST(GM20BStamps, AStampedSlotGivesItsGpuTime)
{
    StampSlot slot{{9, 0, 1'000'000}, {9, 0, 1'000'000 + 614'400}};
    uint64_t ns = 0;
    ASSERT_TRUE(stampedNanoseconds(slot, 9, ns));
    EXPECT_EQ(ns, 1'000'000u);
}

TEST(GM20BStamps, ASlotAnotherCommandBufferWroteGivesNone)
{
    uint64_t ns = 7;
    const StampSlot later{{9 + kStampSlots, 0, 10}, {9 + kStampSlots, 0, 20}};
    EXPECT_FALSE(stampedNanoseconds(later, 9, ns));
    const StampSlot startedOver{{9 + kStampSlots, 0, 10}, {9, 0, 20}};
    EXPECT_FALSE(stampedNanoseconds(startedOver, 9, ns));
    const StampSlot unwritten{};
    EXPECT_FALSE(stampedNanoseconds(unwritten, 0, ns));
    EXPECT_FALSE(stampedNanoseconds(unwritten, 9, ns));
    EXPECT_EQ(ns, 7u);
}

TEST(GM20BStamps, StampsAreNeverZeroAndShareNoSlotInFlight)
{
    EXPECT_EQ(stampOf(0), 1u);
    EXPECT_EQ(stampOf(0xfffffffeull), 0xffffffffu);
    EXPECT_EQ(stampOf(0xffffffffull), 1u);
    for (uint64_t c = 0; c < kStampSlots; c++)
        for (uint64_t d = c + 1; d < kStampSlots; d++)
            ASSERT_NE(stampOffset(stampOf(c)), stampOffset(stampOf(d)));
    EXPECT_LE(stampOffset(stampOf(kStampSlots - 1)) + sizeof(StampSlot), 0x1000u);
}

void expectMetalsOrder(const CommandBufferTimes &t)
{
    EXPECT_LE(t.kernelStart, t.kernelEnd);
    EXPECT_LE(t.kernelEnd, t.gpuStart);
    EXPECT_LE(t.gpuStart, t.gpuEnd);
}

TEST(GM20BStamps, TimesKeepMetalsOrderAndTheGpusDuration)
{
    const CommandBufferTimes inside = orderedTimes(1.0, 1.001, 1.010, true, 5'000'000);
    expectMetalsOrder(inside);
    EXPECT_DOUBLE_EQ(inside.kernelStart, 1.0);
    EXPECT_DOUBLE_EQ(inside.kernelEnd, 1.001);
    EXPECT_NEAR(inside.gpuEnd - inside.gpuStart, 0.005, 1e-12);
    // the GPU started before the submitting thread saw its submission return, or (late completion) before the commit
    for (const uint64_t ns : {9'500'000ull, 20'000'000ull}) {
        const CommandBufferTimes early = orderedTimes(1.0, 1.002, 1.010, true, ns);
        expectMetalsOrder(early);
        EXPECT_NEAR(early.gpuEnd - early.gpuStart, double(ns) * 1e-9, 1e-12);
    }
}

TEST(GM20BStamps, UnstampedTimesAreTheHostsWindow)
{
    const CommandBufferTimes window = orderedTimes(1.0, 1.001, 1.010, false, 0);
    expectMetalsOrder(window);
    EXPECT_DOUBLE_EQ(window.gpuStart, 1.001);
    EXPECT_DOUBLE_EQ(window.gpuEnd, 1.010);
    // scheduled by its completion (its fence passed first, or it never reached a GPU)
    expectMetalsOrder(orderedTimes(1.0, 1.010, 1.010, false, 0));
}

// Start and end stamps release via 3D report semaphores (no host WFI); the end release follows the tiled cache's flush
// and precedes the kernel's fence release, which waits for idle.
TEST(GM20BStamps, TheEndReleaseWaitsNoLongerThanTheKernelsFence)
{
    const std::string gpu = SourceText("../../TegraGM20B/gpu_inline.h") + SourceText("../../TegraGM20B/gpu_exec.c");
    EXPECT_THAT(Body(gpu, "static inline int l2_on(void)"), HasSubstr("return 1;"));
    // A submission without explicit visibility (every one this runtime makes) ends with the external fence.
    EXPECT_THAT(Body(gpu, "static inline u32 chan_fence(struct tgm_chan *chan)"),
                HasSubstr("return chan_fence_visibility(chan, 1);"));
    EXPECT_THAT(gpu, HasSubstr("int external = !(visibility & SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT) ||"));
    const std::string fence =
        Body(gpu, "static u32 chan_fence_job(struct tgm_chan *chan, int external, u32 first, u32 next, int quiet");
    EXPECT_THAT(fence, HasSubstr("PUSH_NVSQ(push, NV906F, NVB06F_WFI, 0);"));
    EXPECT_THAT(fence, HasSubstr("NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN)"));
    const std::string raw = SourceText("../command_buffer.cpp");
    const std::string commit = Body(raw, "bool CommandBuffer::commit(uint32_t &seqno)");
    const size_t flush = commit.find("tiledCacheFlush(p.at)"), stamp = commit.find("emitEndStamp(");
    ASSERT_NE(flush, std::string::npos);
    ASSERT_NE(stamp, std::string::npos);
    EXPECT_LT(flush, stamp);
    EXPECT_THAT(Body(raw, "CommandBuffer *Device::begin()"), HasSubstr("emitStartStamp(p, stamps_.va, cb.stamp)"));
}

struct MockClockAnchor {
    uint64_t units = 0;
    uint64_t ns = 0;
};

struct MockClockAnchors {
    uint32_t published = 0;
    uint32_t reserved[3] = {};
    MockClockAnchor slot[63] = {};

    void publish(uint64_t units, uint64_t ns)
    {
        slot[published % 63u] = {units, ns};
        __atomic_store_n(&published, published + 1u, __ATOMIC_RELEASE);
    }
};

constexpr uint64_t ptimerUnitsForMs(uint64_t ms)
{
    return ms * 614'400ull;  // 19.2 MHz * 32 / 1000 = 614,400 units/ms
}

TEST(GM20BStamps, StampedUnitsValidatesBothPayloadsAndRejectsReuse)
{
    StampUnits units{11, 22};
    const StampSlot valid{{9, 0, 1'000'000}, {9, 0, 1'000'000 + ptimerUnitsForMs(2)}};
    ASSERT_TRUE(stampedUnits(valid, 9, units));
    EXPECT_EQ(units.start, 1'000'000u);
    EXPECT_EQ(units.end, 1'000'000u + ptimerUnitsForMs(2));

    StampUnits untouched{11, 22};
    const StampSlot startReused{{9 + kStampSlots, 0, 10}, {9, 0, 20}};
    EXPECT_FALSE(stampedUnits(startReused, 9, untouched));
    const StampSlot endReused{{9, 0, 10}, {9 + kStampSlots, 0, 20}};
    EXPECT_FALSE(stampedUnits(endReused, 9, untouched));
    const StampSlot backwards{{9, 0, 50}, {9, 0, 40}};
    EXPECT_FALSE(stampedUnits(backwards, 9, untouched));
    EXPECT_FALSE(stampedUnits(valid, 0, untouched));
    EXPECT_EQ(untouched.start, 11u);
    EXPECT_EQ(untouched.end, 22u);
}

TEST(GM20BStamps, LookupClockAnchorTracksPowerUpEpochsAndRingWrap)
{
    MockClockAnchors table;
    EXPECT_FALSE(lookupClockAnchor(table, 1000).valid);

    table.publish(1000, 5'000'000);
    table.publish(9000, 20'000'000);
    table.publish(9500, 90'000'000);
    EXPECT_FALSE(lookupClockAnchor(table, 999).valid);

    const ClockCalibration e1 = lookupClockAnchor(table, 8999);
    ASSERT_TRUE(e1.valid);
    EXPECT_EQ(e1.epoch, 1u);
    EXPECT_EQ(e1.hostNs, 5'000'000u);

    const ClockCalibration e2 = lookupClockAnchor(table, 9000);
    ASSERT_TRUE(e2.valid);
    EXPECT_EQ(e2.epoch, 2u);
    EXPECT_EQ(e2.hostNs, 20'000'000u);

    const ClockCalibration e3 = lookupClockAnchor(table, 9500 + 384);
    ASSERT_TRUE(e3.valid);
    EXPECT_EQ(e3.epoch, 3u);
    uint64_t hostNs = 0;
    ASSERT_TRUE(calibratedNanoseconds(e3, 9500 + 384, hostNs));
    EXPECT_EQ(hostNs, 90'000'625u);

    MockClockAnchors wrapped;
    for (uint64_t n = 0; n < 200; ++n)
        wrapped.publish(1000 * (n + 1), 7'000 * (n + 1));
    EXPECT_EQ(lookupClockAnchor(wrapped, 1000 * 200 + 5).hostNs, 7'000u * 200);
    EXPECT_EQ(lookupClockAnchor(wrapped, 1000 * 139).hostNs, 7'000u * 139);
    EXPECT_FALSE(lookupClockAnchor(wrapped, 1000 * 139 - 1).valid);
}

TEST(GM20BStamps, CalibratedTimestampsIgnoreCompletionWakeupDelay)
{
    MockClockAnchors anchors;
    constexpr uint64_t kAnchorUnits = 1'000'000'000ull;
    constexpr uint64_t kAnchorNs = 10'000'000'000ull;  // 10.000 s
    anchors.publish(kAnchorUnits, kAnchorNs);

    const StampSlot slot{
        {5, 0, kAnchorUnits + ptimerUnitsForMs(2)},  // 10.002 s
        {5, 0, kAnchorUnits + ptimerUnitsForMs(5)},  // 10.005 s
    };
    StampRange range;
    range.stamp = 5;
    range.generation = 1;
    ASSERT_TRUE(stampedUnits(slot, 5, range.units));
    range.unitsValid = true;
    ASSERT_TRUE(calibrateStampUnits(&anchors, range.units, range.startNs, range.endNs));
    range.calibrated = true;

    StampEnvelope env;
    env.record(range);

    const ResolvedCommandBufferTimes prompt = resolveCommandBufferTimes(10.000, 10.001, 10.005, env);
    const ResolvedCommandBufferTimes delayed15ms = resolveCommandBufferTimes(10.000, 10.001, 10.020, env);
    const ResolvedCommandBufferTimes delayed50ms = resolveCommandBufferTimes(10.000, 10.001, 10.055, env);

    for (const ResolvedCommandBufferTimes &r : {prompt, delayed15ms, delayed50ms}) {
        EXPECT_TRUE(r.stamped);
        EXPECT_TRUE(r.calibrated);
        expectMetalsOrder(r.times);
        EXPECT_DOUBLE_EQ(r.times.kernelStart, 10.000);
        EXPECT_DOUBLE_EQ(r.times.kernelEnd, 10.001);
        EXPECT_NEAR(r.times.gpuStart, 10.002, 1e-12);
        EXPECT_NEAR(r.times.gpuEnd, 10.005, 1e-12);
    }
}

TEST(GM20BStamps, CalibratedTimestampsClampJitterAndKeepKernelDistinct)
{
    // Jitter puts gpuEnd 20 us after completed: gpuEnd clamps cleanly to completed without moving gpuStart.
    const CommandBufferTimes lateEnd = orderedCalibratedTimes(10.000, 10.001, 10.005000, 10.002000, 10.005020);
    expectMetalsOrder(lateEnd);
    EXPECT_DOUBLE_EQ(lateEnd.kernelStart, 10.000);
    EXPECT_DOUBLE_EQ(lateEnd.kernelEnd, 10.001);
    EXPECT_DOUBLE_EQ(lateEnd.gpuStart, 10.002000);
    EXPECT_DOUBLE_EQ(lateEnd.gpuEnd, 10.005000);

    // GPU started slightly before host scheduled() recorded kernelEnd: kernelEnd yields to gpuStart, keeping
    // kernelStart < kernelEnd and exact GPU duration.
    const CommandBufferTimes earlyGpu = orderedCalibratedTimes(10.000, 10.001000, 10.020000, 10.000950, 10.004950);
    expectMetalsOrder(earlyGpu);
    EXPECT_DOUBLE_EQ(earlyGpu.kernelStart, 10.000);
    EXPECT_DOUBLE_EQ(earlyGpu.kernelEnd, 10.000950);
    EXPECT_LT(earlyGpu.kernelStart, earlyGpu.kernelEnd);
    EXPECT_DOUBLE_EQ(earlyGpu.gpuStart, 10.000950);
    EXPECT_DOUBLE_EQ(earlyGpu.gpuEnd, 10.004950);
    EXPECT_NEAR(earlyGpu.gpuEnd - earlyGpu.gpuStart, 0.004, 1e-12);

    // Jitter puts gpuStart 10 us before committed: monotonic order and GPU duration still hold.
    const CommandBufferTimes beforeCommit =
        orderedCalibratedTimes(10.000000, 10.001000, 10.020000, 9.999990, 10.003990);
    expectMetalsOrder(beforeCommit);
    EXPECT_DOUBLE_EQ(beforeCommit.kernelStart, 9.999990);
    EXPECT_DOUBLE_EQ(beforeCommit.gpuStart, 9.999990);
    EXPECT_NEAR(beforeCommit.gpuEnd - beforeCommit.gpuStart, 0.004, 1e-12);

    // Implausible calibration (different clock epoch) falls back cleanly to duration-only stamped fallback.
    StampEnvelope mismatched;
    mismatched.record({3, 1, {1000, 1000 + ptimerUnitsForMs(4)}, 1'000'000'000ull, 1'004'000'000ull, true, true});
    const ResolvedCommandBufferTimes fallback = resolveCommandBufferTimes(500.000, 500.001, 500.010, mismatched);
    EXPECT_TRUE(fallback.stamped);
    EXPECT_FALSE(fallback.calibrated);
    expectMetalsOrder(fallback.times);
    EXPECT_DOUBLE_EQ(fallback.times.gpuEnd, 500.010);
    EXPECT_NEAR(fallback.times.gpuEnd - fallback.times.gpuStart, 0.004, 1e-12);
}

TEST(GM20BStamps, MultiRangeAndEventGatedCommandBufferEnvelopes)
{
    MockClockAnchors anchors;
    constexpr uint64_t kAnchor1Units = 5'000'000'000ull;
    constexpr uint64_t kAnchor1Ns = 20'000'000'000ull;  // 20.000 s
    anchors.publish(kAnchor1Units, kAnchor1Ns);

    auto makeRange = [&](uint32_t stamp, uint64_t gen, uint64_t startUnits, uint64_t endUnits) {
        StampRange r;
        r.stamp = stamp;
        r.generation = gen;
        r.units = {startUnits, endUnits};
        r.unitsValid = true;
        r.calibrated = calibrateStampUnits(&anchors, r.units, r.startNs, r.endNs);
        return r;
    };

    // Multi-range with an 8 ms inter-range gap and 15 ms completion wakeup delay.
    StampEnvelope multi;
    multi.record(makeRange(10, 1, kAnchor1Units + ptimerUnitsForMs(2), kAnchor1Units + ptimerUnitsForMs(4)));
    multi.record(StampRange{});  // push-less MTLEvent segment (stamp == 0) is ignored
    multi.record(makeRange(11, 1, kAnchor1Units + ptimerUnitsForMs(12), kAnchor1Units + ptimerUnitsForMs(15)));
    EXPECT_EQ(multi.rangeCount, 2u);
    EXPECT_EQ(multi.lastStamp, 11u);
    const ResolvedCommandBufferTimes multiRes = resolveCommandBufferTimes(20.000, 20.001, 20.030, multi);
    EXPECT_TRUE(multiRes.stamped);
    EXPECT_TRUE(multiRes.calibrated);
    expectMetalsOrder(multiRes.times);
    EXPECT_DOUBLE_EQ(multiRes.times.kernelStart, 20.000);
    EXPECT_DOUBLE_EQ(multiRes.times.kernelEnd, 20.001);
    EXPECT_NEAR(multiRes.times.gpuStart, 20.002, 1e-12);
    EXPECT_NEAR(multiRes.times.gpuEnd, 20.015, 1e-12);

    // Event-gated single raw range: [WaitEvent(stamp=0), RawRange(stamp=12), SignalEvent(stamp=0)].
    StampEnvelope eventGated;
    eventGated.record(StampRange{});
    eventGated.record(makeRange(12, 1, kAnchor1Units + ptimerUnitsForMs(6), kAnchor1Units + ptimerUnitsForMs(9)));
    eventGated.record(StampRange{});
    EXPECT_EQ(eventGated.rangeCount, 1u);
    const ResolvedCommandBufferTimes gatedRes = resolveCommandBufferTimes(20.000, 20.005, 20.025, eventGated);
    EXPECT_TRUE(gatedRes.stamped);
    EXPECT_TRUE(gatedRes.calibrated);
    expectMetalsOrder(gatedRes.times);
    EXPECT_NEAR(gatedRes.times.gpuStart, 20.006, 1e-12);
    EXPECT_NEAR(gatedRes.times.gpuEnd, 20.009, 1e-12);

    // Event-only command buffer (no raw GPU ranges) falls back to the host window.
    StampEnvelope eventOnly;
    eventOnly.record(StampRange{});
    const ResolvedCommandBufferTimes eventOnlyRes = resolveCommandBufferTimes(20.000, 20.001, 20.010, eventOnly);
    EXPECT_FALSE(eventOnlyRes.stamped);
    EXPECT_FALSE(eventOnlyRes.calibrated);
    expectMetalsOrder(eventOnlyRes.times);
    EXPECT_DOUBLE_EQ(eventOnlyRes.times.gpuStart, 20.001);
    EXPECT_DOUBLE_EQ(eventOnlyRes.times.gpuEnd, 20.010);

    // Multi-range spanning a GPU power-up / clock epoch boundary.
    StampEnvelope acrossPower;
    acrossPower.record(makeRange(20, 1, kAnchor1Units + ptimerUnitsForMs(2), kAnchor1Units + ptimerUnitsForMs(4)));
    constexpr uint64_t kAnchor2Units = kAnchor1Units + ptimerUnitsForMs(500);
    constexpr uint64_t kAnchor2Ns = 20'025'000'000ull;  // 20.025 s (reseeded past sleep)
    anchors.publish(kAnchor2Units, kAnchor2Ns);
    acrossPower.record(makeRange(21, 2, kAnchor2Units + ptimerUnitsForMs(1), kAnchor2Units + ptimerUnitsForMs(3)));
    const ResolvedCommandBufferTimes powerRes = resolveCommandBufferTimes(20.000, 20.001, 20.045, acrossPower);
    EXPECT_TRUE(powerRes.stamped);
    EXPECT_TRUE(powerRes.calibrated);
    expectMetalsOrder(powerRes.times);
    EXPECT_NEAR(powerRes.times.gpuStart, 20.002, 1e-12);
    EXPECT_NEAR(powerRes.times.gpuEnd, 20.028, 1e-12);
}

TEST(GM20BStamps, EnvelopeCapturesBeforeSlotReuseAndRejectsLostOrCrossGenerationFallback)
{
    MockClockAnchors anchors;
    constexpr uint64_t kAnchorUnits = 1'000'000ull;
    constexpr uint64_t kAnchorNs = 5'000'000'000ull;  // 5.000 s
    anchors.publish(kAnchorUnits, kAnchorNs);

    // Range 0 retired and captured before 128+ later command buffers overwrite its slot.
    alignas(StampSlot) uint8_t page[0x1000] = {};
    auto writeSlot = [&](uint32_t stamp, uint64_t startU, uint64_t endU) {
        auto *slot = reinterpret_cast<StampSlot *>(page + stampOffset(stamp));
        *slot = {{stamp, 0, startU}, {stamp, 0, endU}};
    };
    auto readRange = [&](uint32_t stamp, uint64_t gen, bool useAnchors) {
        StampRange r;
        r.stamp = stamp;
        r.generation = gen;
        const auto *slot = reinterpret_cast<const volatile StampSlot *>(page + stampOffset(stamp));
        if (stampedUnits(*slot, stamp, r.units)) {
            r.unitsValid = true;
            if (useAnchors)
                r.calibrated = calibrateStampUnits(&anchors, r.units, r.startNs, r.endNs);
        }
        return r;
    };

    writeSlot(7, kAnchorUnits + ptimerUnitsForMs(1), kAnchorUnits + ptimerUnitsForMs(3));
    StampEnvelope eager;
    eager.record(readRange(7, 1, true));
    // Overwrite slot 7 with a later command buffer before range 1 runs.
    writeSlot(7 + kStampSlots, kAnchorUnits + ptimerUnitsForMs(50), kAnchorUnits + ptimerUnitsForMs(55));
    writeSlot(8, kAnchorUnits + ptimerUnitsForMs(10), kAnchorUnits + ptimerUnitsForMs(14));
    eager.record(readRange(8, 1, true));
    const ResolvedCommandBufferTimes eagerRes = resolveCommandBufferTimes(5.000, 5.0005, 5.030, eager);
    EXPECT_TRUE(eagerRes.calibrated);
    EXPECT_NEAR(eagerRes.times.gpuStart, 5.001, 1e-12);
    EXPECT_NEAR(eagerRes.times.gpuEnd, 5.014, 1e-12);

    // First range slot lost before read -> envelope rejects partial start and falls back to host window.
    StampEnvelope firstLost;
    firstLost.record(readRange(7, 1, true));  // slot 7 currently holds 7 + kStampSlots
    firstLost.record(readRange(8, 1, true));
    const ResolvedCommandBufferTimes firstLostRes = resolveCommandBufferTimes(5.000, 5.001, 5.030, firstLost);
    EXPECT_FALSE(firstLostRes.stamped);
    EXPECT_DOUBLE_EQ(firstLostRes.times.gpuStart, 5.001);
    EXPECT_DOUBLE_EQ(firstLostRes.times.gpuEnd, 5.030);

    // Last range slot lost before read -> envelope rejects truncated end and falls back to host window.
    writeSlot(9, kAnchorUnits + ptimerUnitsForMs(1), kAnchorUnits + ptimerUnitsForMs(3));
    writeSlot(10 + kStampSlots, kAnchorUnits + ptimerUnitsForMs(20), kAnchorUnits + ptimerUnitsForMs(22));
    StampEnvelope lastLost;
    lastLost.record(readRange(9, 1, true));
    lastLost.record(readRange(10, 1, true));
    const ResolvedCommandBufferTimes lastLostRes = resolveCommandBufferTimes(5.000, 5.001, 5.030, lastLost);
    EXPECT_FALSE(lastLostRes.stamped);
    EXPECT_DOUBLE_EQ(lastLostRes.times.gpuStart, 5.001);
    EXPECT_DOUBLE_EQ(lastLostRes.times.gpuEnd, 5.030);

    // Uncalibrated multi-range: same generation uses duration fallback; different generations reject raw subtraction.
    writeSlot(11, kAnchorUnits + ptimerUnitsForMs(1), kAnchorUnits + ptimerUnitsForMs(3));
    writeSlot(12, kAnchorUnits + ptimerUnitsForMs(6), kAnchorUnits + ptimerUnitsForMs(9));
    StampEnvelope sameGenUncal;
    sameGenUncal.record(readRange(11, 4, false));
    sameGenUncal.record(readRange(12, 4, false));
    const ResolvedCommandBufferTimes sameGenRes = resolveCommandBufferTimes(5.000, 5.0005, 5.020, sameGenUncal);
    EXPECT_TRUE(sameGenRes.stamped);
    EXPECT_FALSE(sameGenRes.calibrated);
    EXPECT_NEAR(sameGenRes.times.gpuEnd - sameGenRes.times.gpuStart, 0.008, 1e-12);

    StampEnvelope crossGenUncal;
    crossGenUncal.record(readRange(11, 4, false));
    crossGenUncal.record(readRange(12, 5, false));
    const ResolvedCommandBufferTimes crossGenRes = resolveCommandBufferTimes(5.000, 5.0005, 5.020, crossGenUncal);
    EXPECT_FALSE(crossGenRes.stamped);
    EXPECT_FALSE(crossGenRes.calibrated);
}

TEST(GM20BStamps, CompletionPublicationMakesTimestampsVisibleBeforeStatus)
{
    enum Status : uint32_t {
        kCommitted = 2,
        kCompleted = 4,
        kError = 5,
    };

    constexpr int kRounds = 2000;

    struct Shared {
        std::atomic<double> kernelStart{0.0};
        std::atomic<double> kernelEnd{0.0};
        std::atomic<double> gpuStart{0.0};
        std::atomic<double> gpuEnd{0.0};
        std::atomic<Status> status{kCommitted};
        std::atomic<int> round{0};
        std::atomic<int> ack{0};
    } shared;

    std::thread observer([&] {
        for (int r = 1; r <= kRounds; ++r) {
            while (shared.round.load(std::memory_order_acquire) < r) {
            }
            Status s = kCommitted;
            while ((s = shared.status.load(std::memory_order_acquire)) == kCommitted) {
            }
            const Status expected = (r % 5 == 0) ? kError : kCompleted;
            EXPECT_EQ(s, expected);
            const double ks = shared.kernelStart.load(std::memory_order_relaxed);
            const double ke = shared.kernelEnd.load(std::memory_order_relaxed);
            const double gs = shared.gpuStart.load(std::memory_order_relaxed);
            const double ge = shared.gpuEnd.load(std::memory_order_relaxed);
            const double base = double(r);
            EXPECT_DOUBLE_EQ(ks, base + 0.001);
            EXPECT_DOUBLE_EQ(ke, base + 0.002);
            EXPECT_DOUBLE_EQ(gs, base + 0.003);
            EXPECT_DOUBLE_EQ(ge, base + 0.007);
            EXPECT_LE(ks, ke);
            EXPECT_LE(ke, gs);
            EXPECT_LE(gs, ge);
            shared.ack.store(r, std::memory_order_release);
        }
    });

    for (int r = 1; r <= kRounds; ++r) {
        shared.kernelStart.store(0.0, std::memory_order_relaxed);
        shared.kernelEnd.store(0.0, std::memory_order_relaxed);
        shared.gpuStart.store(0.0, std::memory_order_relaxed);
        shared.gpuEnd.store(0.0, std::memory_order_relaxed);
        shared.status.store(kCommitted, std::memory_order_release);
        shared.round.store(r, std::memory_order_release);

        const double base = double(r);
        const CommandBufferTimes times{base + 0.001, base + 0.002, base + 0.003, base + 0.007};
        publishCommandBufferCompletion(shared.kernelStart, shared.kernelEnd, shared.gpuStart, shared.gpuEnd,
                                       shared.status, times, (r % 5 == 0) ? kError : kCompleted);
        while (shared.ack.load(std::memory_order_acquire) < r) {
        }
    }
    observer.join();
}

}  // namespace
