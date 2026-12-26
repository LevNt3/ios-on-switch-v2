// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalPipeline.h"
#import "TegraGM20BMetalRangeEncode.h"
#include <CoreFoundation/CoreFoundation.h>

namespace {

// Tape commands recorded since the worker was last handed a command buffer before it is handed again: each hand-off may
// wake the worker, and what was not handed is left for the commit to encode. Fast CBs finishing below kHandOffDelayNs
// skip the worker handoff so the calling thread can encode directly at commit without a cross-thread hop. After the
// first hand-off the worker reads every published encoder while awake; kReHandOff batches re-wakes if it slept.
constexpr uint32_t kHandOff = 24;
constexpr uint32_t kReHandOff = 48;
constexpr uint64_t kHandOffDelayNs = 250000;
constexpr uint32_t kPrefixMinEncoders = 4;
constexpr uint8_t kMaxPrefixFlushes = 2;
constexpr uint64_t kPrefixMinDelayNs = 2000000;
constexpr uint64_t kPrefixRepeatDelayNs = 3000000;

uint64_t nsToTicks(uint64_t ns)
{
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t info{};
        mach_timebase_info(&info);
        return info;
    }();
    return tb.numer ? (ns * tb.denom + tb.numer - 1) / tb.numer : ns;
}

uint64_t handOffDelayTicks()
{
    static const uint64_t ticks = nsToTicks(kHandOffDelayNs);
    return ticks;
}

uint64_t prefixDelayTicks()
{
    static const uint64_t ticks = nsToTicks(kPrefixMinDelayNs);
    return ticks;
}

uint64_t prefixRepeatTicks()
{
    static const uint64_t ticks = nsToTicks(kPrefixRepeatDelayNs);
    return ticks;
}

// The command buffer encoded ahead (the worker's alone): handed and not begun, or open on the device. The worker gives it
// back or takes it before it finishes that command buffer (gm20bPipelineYield, gm20bPipelineFailed), and before it runs a move
// of a texture's memory (gm20bRunOnSubmitWorker), so no encode ahead spans one: once its completion is sent, nothing of it
// is the worker's, and the counts giveBack wrote on it are final.
constexpr size_t kMaxPendingAhead = 3;

struct Ahead {
    SwitchMetalCommandBuffer *cb = nil;
    std::vector<SwitchMetalCommandBuffer *> pending;
    bool open = false;
    const char *why = nullptr;
};

Ahead &ahead()
{
    static Ahead *a = new Ahead;
    return *a;
}

#if SWITCH_METAL_DIAGNOSTICS
uint32_t encodersBefore(SwitchMetalCommandBuffer *cb, size_t position)
{
    const SwitchMetalCommandPlan &plan = cb->_plan;
    uint32_t n = 0;
    for (size_t at = 0; at < position;) {
        if (SwitchMetalCommandPlan::isEncoderBegin(plan.operation(at).op)) {
            ++n;
            const size_t end = plan.encoderEnd(at);
            at = end > at ? end : at + 1;
        } else {
            ++at;
        }
    }
    return n;
}
#endif

// Debug builds: `cb`'s waiters for the worker (switchMetalWaitAhead) woken, after what they read was stored
void aheadChanged(SwitchMetalCommandBuffer *cb)
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    gm20bChanged(cb);
#else
    (void)cb;
#endif
}

void promotePending(Ahead &a)
{
    while (!a.cb && !a.pending.empty()) {
        SwitchMetalCommandBuffer *next = a.pending.front();
        a.pending.erase(a.pending.begin());
        if (!next->_pipelineDeclined.load(std::memory_order_relaxed) &&
            !next->_committed.load(std::memory_order_acquire))
            a.cb = next;
    }
}

void declineAllPending(Ahead &a)
{
    if (a.pending.empty())
        return;
    std::vector<SwitchMetalCommandBuffer *> dropped;
    dropped.swap(a.pending);
    for (SwitchMetalCommandBuffer *next : dropped) {
        next->_pipelineDeclined.store(true, std::memory_order_release);
        aheadChanged(next);
    }
}

bool erasePending(Ahead &a, SwitchMetalCommandBuffer *cb, bool markLate)
{
    const auto it = std::find(a.pending.begin(), a.pending.end(), cb);
    if (it == a.pending.end())
        return false;
    a.pending.erase(it);
    if (markLate)
        SWITCH_METAL_STAT(
            cb->_scheduleNotes.aheadLost.store(uint8_t(gm20b::AheadLost::Late), std::memory_order_relaxed));
    cb->_pipelineDeclined.store(true, std::memory_order_release);
    aheadChanged(cb);
    return true;
}

bool aheadCanOpen(SwitchMetalCommandBuffer *cb)
{
    const uint32_t ownQueued = cb->_queuedCounted.load(std::memory_order_acquire) ? 1u : 0u;
    return cb->_queue->_queuedOnSubmit.load(std::memory_order_acquire) <= ownQueued;
}

// The encode ahead given back for `veto` (the first reason counted): the device's command buffer abandoned, and the
// command buffer encoded at its commit
void giveBack(uint32_t veto)
{
    Ahead &a = ahead();
    SwitchMetalCommandBuffer *cb = a.cb;
    if (!cb)
        return;
    if (a.open) {
        gm20bRangeEncode().reset();
        gRM->committed.fetch_sub(1, std::memory_order_release);
        cb->_pipelineAbandons++;
        cb->_pipelineGivenBack |= veto;
        SWITCH_METAL_DIAGNOSTIC(gRM->stats.pipelineAbandons[__builtin_ctz(veto ? veto : uint32_t(VetoFailed))]++);
    }
    cb->_pipelineDeclined.store(true, std::memory_order_release);
    a.cb = nil;
    a.open = false;
    aheadChanged(cb);
    promotePending(a);
}

// The first command the encode ahead of a.cb may not reach: the recording's stop or the one the worker halted at
size_t stopOf(const Ahead &a)
{
    size_t stop = a.cb->_aheadStop.load(std::memory_order_acquire) ?: SIZE_MAX;
    if (a.open)
        if (const size_t halt = gm20bRangeEncode().halted())
            stop = std::min(stop, halt);
    return stop;
}

}  // namespace

bool gm20bAheadReads(__unsafe_unretained SwitchMetalCommandBuffer *cb)
{
    const size_t stop = cb->_aheadStop.load(std::memory_order_relaxed);
    return cb->_handedOnce && !cb->_pipelineVeto.load(std::memory_order_relaxed) &&
           !cb->_pipelineDeclined.load(std::memory_order_relaxed) && (!stop || cb->_encAt < stop);
}

void gm20bPrepareEncoder(__unsafe_unretained SwitchMetalCommandBuffer *cb, size_t from, size_t to)
{
    cb->_plan.prepareRange(from, to);
    SWITCH_METAL_STAT(gm20b::frameCpuCounts().recordPrepares.fetch_add(1, std::memory_order_relaxed));
}

// Before the first hand-off: the encoders recorded so far, which the worker encodes from the tape's start
static void prepareEnded(__unsafe_unretained SwitchMetalCommandBuffer *cb, size_t length)
{
    if (const size_t stop = cb->_aheadStop.load(std::memory_order_relaxed))
        length = std::min(length, stop);
    for (size_t at = 0; at < length;) {
        if (!SwitchMetalCommandPlan::isEncoderBegin(cb->_plan.operation(at).op)) {
            ++at;
            continue;
        }
        const size_t end = cb->_plan.encoderEnd(at);
        if (end <= at || end > length)
            break;
        gm20bPrepareEncoder(cb, at, end);
        at = end;
    }
}

void gm20bPublishEncoder(__unsafe_unretained SwitchMetalCommandBuffer *cb)
{
    const size_t length = cb->_plan.size();
    const uint64_t published = uint64_t(cb->_endedAt) << 32 | length;
    cb->_endedAt = cb->_encAt;
    cb->_handedCommands += uint32_t(length - cb->_encAt);
    const uint32_t threshold = cb->_handedOnce ? kReHandOff : kHandOff;
#if defined(__aarch64__)
    // Drain Normal-NC (setBytes / WC buffer) writes to outer-shareable DRAM before submitLoop can flush a prefix.
    if (gRM->raw->role() == gm20b::Device::Role::RenderServer)
        __asm__ volatile("dsb oshst" ::: "memory");
#endif
    if (cb->_handedCommands < threshold || cb->_pipelineVeto.load(std::memory_order_relaxed)) {
        cb->_published.store(published, std::memory_order_release);
        return;
    }
    if (!cb->_handedOnce) {
        const bool multiPass = cb->_passes.size() >= 5;
        const bool queueBusy = cb->_queue->_queuedOnSubmit.load(std::memory_order_relaxed) != 0 ||
                               gRM->waitingCommitted.load(std::memory_order_relaxed) != 0;
        if (!cb->_directIneligible && !multiPass && !queueBusy &&
            gRM->raw->role() != gm20b::Device::Role::RenderServer && cb->_recordStartTicks &&
            (mach_absolute_time() - cb->_recordStartTicks) < handOffDelayTicks()) {
            cb->_handedCommands = kHandOff;
            cb->_published.store(published, std::memory_order_release);
            return;
        }
        cb->_handedCommands = 0;
        SWITCH_METAL_DIAGNOSTIC(gRM->stats.handoffs.fetch_add(1, std::memory_order_relaxed));
        prepareEnded(cb, length);
        cb->_handedOnce = true;
        cb->_published.store(published, std::memory_order_release);
        SWITCH_METAL_DIAGNOSTIC(if (gRM->submitAsleep.load(std::memory_order_relaxed))
                                    gRM->stats.handoffWakes.fetch_add(1, std::memory_order_relaxed));
        gRM->schedule.push({SwitchMetalScheduleChange::Encoded, cb});
        return;
    }
    cb->_handedCommands = 0;
    SWITCH_METAL_DIAGNOSTIC(gRM->stats.handoffs.fetch_add(1, std::memory_order_relaxed));
    if (cb->_pipelineDeclined.load(std::memory_order_relaxed)) {
        cb->_published.store(published, std::memory_order_release);
        return;
    }
    // Dekker pair with submitLoop's submitAsleep.store(seq_cst) -> _published.load(seq_cst)
    cb->_published.store(published, std::memory_order_seq_cst);
    if (gRM->submitAsleep.load(std::memory_order_seq_cst)) {
        SWITCH_METAL_DIAGNOSTIC(gRM->stats.handoffWakes.fetch_add(1, std::memory_order_relaxed));
        gRM->schedule.wake();
    }
}

void gm20bFlushAhead(__unsafe_unretained SwitchMetalCommandBuffer *cb)
{
    if (cb->_handedOnce || cb->_committed.load(std::memory_order_acquire) ||
        cb->_pipelineDeclined.load(std::memory_order_acquire) || cb->_pipelineVeto.load(std::memory_order_acquire) ||
        cb->_handedCommands < kHandOff)
        return;
    const size_t length = cb->_plan.size();
    const uint64_t published = cb->_published.load(std::memory_order_relaxed);
    if (!(published >> 32))
        return;
    cb->_handedCommands = 0;
    SWITCH_METAL_DIAGNOSTIC(gRM->stats.handoffs.fetch_add(1, std::memory_order_relaxed));
    prepareEnded(cb, length);
    cb->_handedOnce = true;
    cb->_published.store(published, std::memory_order_release);
    SWITCH_METAL_DIAGNOSTIC(if (gRM->submitAsleep.load(std::memory_order_relaxed))
                                gRM->stats.handoffWakes.fetch_add(1, std::memory_order_relaxed));
    gRM->schedule.push({SwitchMetalScheduleChange::Encoded, cb});
}

void gm20bPipelineHanded(SwitchMetalCommandBuffer *cb)
{
    Ahead &a = ahead();
    if (cb->_pipelineDeclined.load(std::memory_order_relaxed) || cb->_committed.load(std::memory_order_acquire))
        return;
    if (a.cb) {
        if (a.cb == cb || std::find(a.pending.begin(), a.pending.end(), cb) != a.pending.end())
            return;
        if (a.pending.size() < kMaxPendingAhead) {
            a.pending.push_back(cb);
            return;
        }
        SWITCH_METAL_STAT(
            cb->_scheduleNotes.aheadLost.store(uint8_t(gm20b::AheadLost::Busy), std::memory_order_relaxed));
        cb->_pipelineDeclined.store(true, std::memory_order_release);
        aheadChanged(cb);
        return;
    }
    a.cb = cb;
    a.open = false;
}

bool gm20bPipelinePublished()
{
    const Ahead &a = ahead();
    if (!a.cb || (!a.open && !aheadCanOpen(a.cb)))
        return false;
    const size_t published = size_t(a.cb->_published.load(std::memory_order_seq_cst) >> 32);
    const size_t until = std::min(published, stopOf(a));
    return until > (a.open ? gm20bRangeEncode().position() : a.cb->_flushedThrough);
}

static bool mayFlushAheadPrefix(SwitchMetalCommandBuffer *cb, const SwitchMetalRangeEncode &encode)
{
    if (gRM->raw->role() != gm20b::Device::Role::RenderServer)
        return false;
    if (cb->_flushedCount >= kMaxPrefixFlushes || encode.aheadEndedEncoders() < kPrefixMinEncoders)
        return false;
    if (!encode.canFlushPrefix() || encode.position() <= cb->_flushedThrough)
        return false;
    if (cb->_enqueueState.load(std::memory_order_acquire) != 2 || cb->_committed.load(std::memory_order_acquire) ||
        cb->_pipelineVeto.load(std::memory_order_acquire) || cb->_segError.set() ||
        cb->_hasResidencySets.load(std::memory_order_acquire) ||
        cb->_queue->_residencySetCount.load(std::memory_order_acquire) != 0 ||
        cb->_queue->_directActive.load(std::memory_order_acquire) || !aheadCanOpen(cb))
        return false;
    if (cb->_before && !cb->_before->_submittedAll.load(std::memory_order_acquire))
        return false;
    if (!cb->_recordStartTicks)
        return false;
    const uint64_t now = mach_absolute_time();
    if (cb->_flushedCount == 0)
        return (now - cb->_recordStartTicks) >= prefixDelayTicks();
    return (now - cb->_flushedTicks) >= prefixRepeatTicks();
}

bool gm20bPipelineStep()
{
    Ahead &a = ahead();
    SwitchMetalCommandBuffer *cb = a.cb;
    if (!cb)
        return false;
    const uint64_t published = cb->_published.load(std::memory_order_acquire);
    if (const uint32_t veto = cb->_pipelineVeto.load(std::memory_order_acquire)) {
        giveBack(veto);
        return true;
    }
    const size_t stop = stopOf(a);
    const size_t until = std::min(size_t(published >> 32), stop);
    SwitchMetalRangeEncode &encode = gm20bRangeEncode();
    if (a.open && encode.position() >= until)
        return false;
    if (!a.open && (until <= cb->_flushedThrough || !aheadCanOpen(cb)))
        return false;
    return gm20bSubmission([&] {
        if (!a.open) {
            gm20bMoveWanting();
            // counted as committed, no purge takes an arena it encodes (gpu.h purgeArenas)
            gRM->committed.fetch_add(1);
            if (gRM->raw->purgedArenas()) {
                encode.reset();
                gRM->committed.fetch_sub(1, std::memory_order_release);
                giveBack(VetoDevice);
                return true;
            }
            // an open() that stops (VetoChannel: the kernel gave it no channel) is given back as an encode that began,
            // its reason counted; the command buffer's own encode at its turn asks for the channel again
            a.open = true;
            if (!encode.open(cb, cb->_flushedThrough, SIZE_MAX, false, &a.why)) {
                giveBack(encode.vetoed());
                return true;
            }
        }
        encode.limit(stop, size_t(uint32_t(published)));
        if (!encode.step(until)) {
            giveBack(encode.vetoed());
            return true;
        }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        cb->_aheadHalt.store(encode.halted(), std::memory_order_release);
        cb->_aheadAt.store(encode.position(), std::memory_order_release);
        aheadChanged(cb);
#endif
        if (mayFlushAheadPrefix(cb, encode)) {
            const size_t flushedFrom = cb->_flushedThrough;
            const size_t flushTo = encode.position();
            const uint32_t chunkEncoders = encode.aheadEndedEncoders();
            if (encode.sealPrefix(flushTo)) {
                retirePrefixRange(cb, flushedFrom, flushTo);
                cb->_flushedThrough = flushTo;
                cb->_flushedEncoders += chunkEncoders;
                cb->_flushedGeneration = encode.generation();
                cb->_flushedTicks = mach_absolute_time();
                ++cb->_flushedCount;
                SWITCH_METAL_DIAGNOSTIC(gRM->stats.raw.fetch_add(1, std::memory_order_relaxed));
#if SWITCH_METAL_STATS
                if (!cb->_kickedTicks)
                    cb->_kickedTicks = cb->_flushedTicks;
#endif
                encode.reset();
                gRM->committed.fetch_sub(1, std::memory_order_release);
                a.open = false;
            } else if (encode.abandoned()) {
                giveBack(VetoDevice);
            }
        }
        return true;
    });
}

void gm20bPipelineYield(SwitchMetalCommandBuffer *cb, size_t from, bool nativeRange)
{
    Ahead &a = ahead();
    if (!cb) {
        declineAllPending(a);
        if (a.cb)
            giveBack(VetoOtherWork);
        return;
    }
    erasePending(a, cb, true);
    if (!a.cb || (a.cb == cb && nativeRange && from == cb->_flushedThrough))
        return;
    if (!a.open && a.cb != cb)
        return;
    giveBack(VetoOtherWork);
}

bool gm20bPipelineOpen()
{
    return ahead().open;
}

bool gm20bPipelineHasOpenAhead(SwitchMetalCommandBuffer *cb)
{
    const Ahead &a = ahead();
    return a.cb == cb && a.open;
}

void gm20bPipelineFailed(SwitchMetalCommandBuffer *cb)
{
    Ahead &a = ahead();
    erasePending(a, cb, false);
    if (a.cb == cb)
        giveBack(cb->_pipelineVeto.load(std::memory_order_acquire) ?: uint32_t(VetoFailed));
}

void gm20bPipelineCommit(SwitchMetalCommandBuffer *cb)
{
    const size_t flushed = cb->_flushedThrough;
    if (!flushed || cb->_segs.empty())
        return;
    size_t drop = 0;
    while (drop < cb->_segs.size() && cb->_segs[drop].to <= flushed)
        ++drop;
    if (drop)
        cb->_segs.erase(cb->_segs.begin(), cb->_segs.begin() + ptrdiff_t(drop));
    if (!cb->_segs.empty()) {
        SwitchMetalSegment &first = cb->_segs[0];
        if (!first.event && !first.held && first.from <= flushed) {
            first.from = uint32_t(flushed);
            first.afterAhead = true;
        }
    }
}

bool gm20bPipelineTake(SwitchMetalCommandBuffer *cb, size_t from, size_t to)
{
    Ahead &a = ahead();
    erasePending(a, cb, true);
    if (a.cb != cb || from != cb->_flushedThrough) {
#if SWITCH_METAL_DIAGNOSTICS
        if (cb->_flushedEncoders && !cb->_pipelinedEncoders)
            cb->_pipelinedEncoders = cb->_flushedEncoders;
#endif
        return false;
    }
    if (!a.open) {
#if SWITCH_METAL_DIAGNOSTICS
        if (cb->_flushedEncoders)
            cb->_pipelinedEncoders = cb->_flushedEncoders;
#endif
        if (!cb->_flushedThrough)
            SWITCH_METAL_STAT(
                cb->_scheduleNotes.aheadLost.store(uint8_t(gm20b::AheadLost::Late), std::memory_order_relaxed));
        giveBack(0);
        return false;
    }
    SwitchMetalRangeEncode &encode = gm20bRangeEncode();
    if (const uint32_t veto = cb->_pipelineVeto.load(std::memory_order_acquire)) {
        giveBack(veto);
        return false;
    }
    if (!gRM->raw->channelCurrent(encode.generation())) {
        giveBack(VetoDevice);
        return false;
    }
    if (encode.position() > to) {
        giveBack(VetoOps);
        return false;
    }
#if SWITCH_METAL_DIAGNOSTICS
    cb->_pipelinedEncoders = encodersBefore(cb, encode.position());
#endif
    gRM->committed.fetch_sub(1, std::memory_order_release);
    a.cb = nil;
    a.open = false;
    promotePending(a);
    return true;
}

void gm20bPipelineAbandoned(SwitchMetalCommandBuffer *cb, uint32_t veto)
{
    cb->_pipelinedEncoders = cb->_flushedEncoders;
    if (!veto)
        return;
    cb->_pipelineAbandons++;
    cb->_pipelineGivenBack |= veto;
    SWITCH_METAL_DIAGNOSTIC(gRM->stats.pipelineAbandons[__builtin_ctz(veto)]++);
}

void gm20bPipelineOrphans(bool yieldOpen)
{
    Ahead &a = ahead();
    for (auto it = a.pending.begin(); it != a.pending.end();) {
        SwitchMetalCommandBuffer *next = *it;
        if (!next->_committed.load(std::memory_order_acquire) && CFGetRetainCount((__bridge CFTypeRef)next) == 1) {
            it = a.pending.erase(it);
            next->_pipelineDeclined.store(true, std::memory_order_release);
            aheadChanged(next);
        } else {
            ++it;
        }
    }
    if (!a.cb || a.cb->_committed.load(std::memory_order_acquire))
        return;
    if (CFGetRetainCount((__bridge CFTypeRef)a.cb) == 1)
        giveBack(VetoOtherWork);
    else if (yieldOpen && a.open)
        giveBack(VetoDevice);
}

static bool sharesRenderTarget(SwitchMetalCommandBuffer *cb, size_t first, size_t second)
{
    if (cb->_plan.operation(first).op != OpRender || cb->_plan.operation(second).op != OpRender)
        return false;
    const SwitchMetalPass &a = cb->_passes[cb->_plan.legacy(first).x];
    const SwitchMetalPass &b = cb->_passes[cb->_plan.legacy(second).x];
    return a.color[0].texture && a.color[0].texture == b.color[0].texture && b.color[0].load == MTLLoadActionLoad;
}

static void splitCommittedRange(SwitchMetalCommandBuffer *cb)
{
    const bool compositor = gRM->raw->role() == gm20b::Device::Role::RenderServer;
    const size_t maxKickRanges = compositor ? 6u : 3u;
    const size_t minSplitEncoders = compositor ? 12u : 10u;
    const size_t targetChunkMin = compositor ? 8u : 5u;
    const size_t chunkDivisor = compositor ? 9u : 6u;
    if (cb->_segs.size() >= maxKickRanges || cb->_predicates.recorded() || !cb->_counterMarks.empty() ||
        !cb->_inlineSignals.empty())
        return;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (!cb->_probeOps.empty() || (cb->_pipelineVeto.load(std::memory_order_acquire) & VetoProbes))
        return;
#endif
    SwitchMetalSegment &range = cb->_segs[cb->_segNext];
    if (range.afterAhead)
        return;
    const SwitchMetalCommandPlan &plan = cb->_plan;
    size_t count = 0;
    for (size_t at = range.from; at < range.to;) {
        if (!SwitchMetalCommandPlan::isEncoderBegin(plan.operation(at).op))
            return;
        const size_t end = plan.encoderEnd(at);
        if (end <= at || end > range.to)
            return;
        ++count;
        at = end;
    }
    if (count < minSplitEncoders)
        return;
    const size_t room = maxKickRanges - cb->_segs.size();
    const size_t parts = std::min(1 + room, std::max<size_t>(2, count / chunkDivisor));
    const size_t target = std::max(targetChunkMin, count / parts);
    const size_t low = targetChunkMin / 2, high = count - 2;
    size_t picked = 0, pickedDist = SIZE_MAX, anyCut = 0, anyDist = SIZE_MAX;
    size_t prev = 0, idx = 0;
    for (size_t at = range.from; at < range.to; ++idx) {
        if (idx >= low && idx <= high && !gm20bContinuesPass(cb, at)) {
            const size_t dist = idx >= target ? idx - target : target - idx;
            if (dist <= anyDist) {
                anyCut = at;
                anyDist = dist;
            }
            if (dist <= pickedDist && !sharesRenderTarget(cb, prev, at)) {
                picked = at;
                pickedDist = dist;
            }
        }
        prev = at;
        at = plan.encoderEnd(at);
    }
    const size_t at = picked ? picked : anyCut;
    if (at <= range.from || at >= range.to)
        return;
    SwitchMetalSegment rest = range;
    rest.from = range.to = uint32_t(at);
    rest.gpuWait = false;
    cb->_segs.insert(cb->_segs.begin() + ptrdiff_t(cb->_segNext) + 1, rest);
    SWITCH_METAL_STAT(gm20b::frameCpuCounts().splits.fetch_add(1, std::memory_order_relaxed));
    SWITCH_METAL_STAT(gm20b::frameCpuCounts().rangeSplits.fetch_add(1, std::memory_order_relaxed));
}

static bool mayFusePasses(SwitchMetalCommandBuffer *cb, size_t first, size_t second)
{
    if (cb->_plan.operation(first).op != OpRender || cb->_plan.operation(second).op != OpRender)
        return false;
    const SwitchMetalPass &a = cb->_passes[cb->_plan.legacy(first).x];
    const SwitchMetalPass &b = cb->_passes[cb->_plan.legacy(second).x];
    if (a.color[0].texture != b.color[0].texture)
        return false;
    return a.color[0].texture != nil || (a.zeta[0].texture != nil && a.zeta[0].texture == b.zeta[0].texture);
}

static size_t aheadSplitPoint(SwitchMetalCommandBuffer *cb, const SwitchMetalSegment &range)
{
    const Ahead &a = ahead();
    if (a.cb != cb || !a.open || range.from != cb->_flushedThrough || range.event || range.held ||
        range.from >= range.to)
        return 0;
    const SwitchMetalRangeEncode &encode = gm20bRangeEncode();
    if (cb->_pipelineVeto.load(std::memory_order_acquire) || !gRM->raw->channelCurrent(encode.generation()))
        return 0;
    const size_t stop = stopOf(a);
    if (stop != SIZE_MAX)
        return stop > range.from && stop < range.to ? stop : 0;
    if (encode.betweenEncoders()) {
        const size_t at = encode.position();
        if (at <= range.from || at >= range.to)
            return 0;
        // When a pre-commit prefix already started GPU execution, finish a short tail into the open range in one job.
        if (cb->_flushedThrough) {
            const SwitchMetalCommandPlan &plan = cb->_plan;
            size_t tailEncoders = 0;
            for (size_t cur = at; cur < range.to && tailEncoders <= 4;) {
                if (!SwitchMetalCommandPlan::isEncoderBegin(plan.operation(cur).op)) {
                    ++cur;
                    continue;
                }
                ++tailEncoders;
                const size_t end = plan.encoderEnd(cur);
                cur = end > cur ? end : cur + 1;
            }
            if (tailEncoders <= 4)
                return 0;
        }
        return at;
    }
    const SwitchMetalCommandPlan &plan = cb->_plan;
    size_t cur = encode.position();
    while (cur > range.from && cur < range.to && SwitchMetalCommandPlan::isEncoderBegin(plan.operation(cur).op)) {
        const size_t end = plan.encoderEnd(cur);
        if (end <= cur || end >= range.to)
            return 0;
        if (!gm20bContinuesPass(cb, end) && !mayFusePasses(cb, cur, end))
            return end;
        cur = end;
    }
    return 0;
}

void gm20bPipelineSplit(SwitchMetalCommandBuffer *cb)
{
    if (cb->_segNext >= cb->_segs.size())
        return;
    SwitchMetalSegment &range = cb->_segs[cb->_segNext];
    if (range.event || range.held || range.from >= range.to)
        return;
    const Ahead &a = ahead();
    if (a.cb == cb && a.open && range.from == cb->_flushedThrough) {
        const SwitchMetalRangeEncode &encode = gm20bRangeEncode();
        if (!cb->_pipelineVeto.load(std::memory_order_acquire) && gRM->raw->channelCurrent(encode.generation())) {
            if (const size_t at = aheadSplitPoint(cb, range)) {
                SwitchMetalSegment rest = range;
                rest.from = range.to = uint32_t(at);
                rest.gpuWait = false;
                rest.afterAhead = true;
                cb->_segs.insert(cb->_segs.begin() + ptrdiff_t(cb->_segNext) + 1, rest);
                SWITCH_METAL_STAT(gm20b::frameCpuCounts().splits.fetch_add(1, std::memory_order_relaxed));
            }
            return;
        }
    }
    splitCommittedRange(cb);
}

void gm20bPipelineEarlyWork(SwitchMetalCommandBuffer *cb, uint32_t cap, uint32_t &remaining, bool &multiRange)
{
    multiRange = cb->_segs.size() > 1 || cb->_flushedThrough != 0;
    if (cb->_segNext < cb->_segs.size() && aheadSplitPoint(cb, cb->_segs[cb->_segNext]))
        multiRange = true;
    remaining = 0;
    const SwitchMetalCommandPlan &plan = cb->_plan;
    const Ahead &a = ahead();
    const SwitchMetalRangeEncode &encode = gm20bRangeEncode();
    const bool aheadReady = a.cb == cb && a.open && !cb->_pipelineVeto.load(std::memory_order_acquire) &&
                            gRM->raw->channelCurrent(encode.generation()) && stopOf(a) == SIZE_MAX &&
                            encode.betweenEncoders();
    for (size_t s = cb->_segNext; s < cb->_segs.size() && remaining < cap; ++s) {
        const SwitchMetalSegment &seg = cb->_segs[s];
        if (seg.event || seg.held)
            continue;
        size_t at = seg.from;
        if (s == cb->_segNext && seg.from == cb->_flushedThrough && aheadReady)
            at = std::min<size_t>(encode.position(), seg.to);
        for (; at < seg.to && remaining < cap;) {
            if (!SwitchMetalCommandPlan::isEncoderBegin(plan.operation(at).op)) {
                ++at;
                continue;
            }
            ++remaining;
            const size_t end = plan.encoderEnd(at);
            at = end > at ? end : at + 1;
        }
    }
}

void gm20bPipelineSealed(SwitchMetalCommandBuffer *cb, size_t to)
{
#if SWITCH_METAL_DIAGNOSTICS
    // each raw range of it sealed: the counts are the command buffer's
    const uint32_t encoders = encodersBefore(cb, to);
    if (!cb->_pipelineEncoders && cb->_pipelinedEncoders)
        gRM->stats.pipelinedEncoders.fetch_add(cb->_pipelinedEncoders, std::memory_order_relaxed);
    if (const uint32_t newlySealed = encoders - std::min(encoders, cb->_pipelineEncoders))
        gRM->stats.sealedEncoders.fetch_add(newlySealed, std::memory_order_relaxed);
    cb->_pipelineEncoders = encoders;
#else
    (void)cb;
    (void)to;
#endif
}
