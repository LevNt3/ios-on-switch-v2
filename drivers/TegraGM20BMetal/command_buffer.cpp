// SPDX-License-Identifier: MIT
// See gpu.h and command_buffer.h (CommandBuffer begin to commit).
#include "lock.h"
#include "event_release.h"
#include "gpu.h"
#include "TegraGM20BJobABI.h"
#include "slm.h"
#include "stamps.h"
#include "native_surface.h"
#include "refusal_text.h"
#include "tiled_cache.h"

#include <mach/mach.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "gm20b_gpu_internal.h"
#include "gm20b_log.h"

namespace gm20b {

// ---- command buffer ----

// Between command buffers: a ring that made an allocation wait for the GPU doubles (to `most`), the old one freed once the work
// that used it completed, so a client's rings follow what its command buffers use.
void Device::growRing(Ring &r, uint64_t most)
{
    const bool grow = r.waited && r.bo.bytes < most;
    r.waited = false;
    Bo larger;
    if (!grow || !k_.allocControl(std::min(r.bo.bytes * 2, most), larger, ControlUse::Ring))
        return;
    set_.add(k_, larger, &r == &upload_ ? TegraGM20BSurfaceWrite : TegraGM20BSurfaceRead);
    grownOut_.push_back({r.bo, lastSubmitted(), channelGeneration()});
    r.bo = larger;
    r.head = r.since = r.clear = 0;
    r.inflight.clear();
}

void Device::shrinkIdleRings()
{
    if (!channel_.load(std::memory_order_relaxed))
        return;
    learnCompleted();
    for (auto it = grownOut_.begin(); it != grownOut_.end();)
        if (it->unused(channelGeneration(), [this](uint32_t seqno) {
                return done(seqno);
            })) {
            k_.free(it->bo);
            it = grownOut_.erase(it);
        } else {
            ++it;
        }
    if (!movedPlain_.empty())
        freeMovedPlain();
    if (role_ != Role::Client)
        return;
    auto shrink = [&](Ring &r, uint64_t baseline, uint32_t access) {
        if (!r.bo.handle || r.bo.bytes <= baseline || !r.outgrown.empty() || r.head != r.since)
            return;
        while (!r.inflight.empty() && r.inflight.front().submitted && done(r.inflight.front().seqno))
            r.inflight.pop_front();
        if (!r.inflight.empty())
            return;
        Bo smaller;
        if (!k_.allocControl(baseline, smaller, ControlUse::Ring))
            return;
        set_.add(k_, smaller, access);
        k_.free(r.bo);
        r.bo = smaller;
        r.head = r.since = 0;
        r.clear = smaller.bytes;
        r.waited = false;
    };
    shrink(push_, sizes_.push, TegraGM20BSurfaceRead);
    shrink(upload_, sizes_.upload, TegraGM20BSurfaceWrite);
    if (!cbOpen_)
        cb_.scratch_.reset();
}

void Device::reapAtBegin()
{
    if (!trimmedPending_.load(std::memory_order_acquire) && !nativeStale_.load(std::memory_order_acquire) &&
        !retiredTextureDirtyPending_.load(std::memory_order_acquire))
        return;
    DeferredFrees deferred(*this);
    std::vector<Backing *> trimmed;
    std::vector<uint64_t> retiredDirtyIds;
    {
        SWITCH_METAL_ENCODE_LOCK(l, lock_);
        std::vector<Bo> nativeBos;
        reapNativeSurfaces(nativeBos);
        for (const Bo &bo : nativeBos)
            deferred.add({bo});
        nativeStale_.store(std::any_of(nativeSurfaces_.begin(), nativeSurfaces_.end(),
                                       [](const std::unique_ptr<NativeSurface> &s) {
                                           return !s->cached;
                                       }),
                           std::memory_order_relaxed);
        trimmed.swap(trimmedBackings_);
        trimmedPending_.store(false, std::memory_order_relaxed);
        retiredDirtyIds.swap(retiredTextureDirtyIds_);
        retiredTextureDirtyPending_.store(false, std::memory_order_relaxed);
    }
    for (uint64_t id : retiredDirtyIds)
        textureCpuSeen_.erase(id);
    for (Backing *b : trimmed)
        delete b;
}

CommandBuffer *Device::begin()
{
    if (!ensureChannel())
        return nullptr;
    learnCompleted();
    set_.addPending(k_);
    if (zcullOn_) {
        zcullCarry_.drainRetired(channelGeneration(), [this](int slot) {
            zcullSlots_.release(slot);
        });
        const uint64_t reserved = zcullCarry_.live(channelGeneration(), lastSubmitted()) ? zcullCarry_.owner : 0;
        zcullSlots_.makeAhead(reserved, ZcullSlots::slotBytes(zcullInfo_), [this](Bo &bo, uint64_t n) {
            return makeZcullSlot(bo, n);
        });
    }
    Killed live = {};
    if ((contextless_ || k_.lost(channel_) || liveKill(live)) && !reopen())
        return nullptr;
    for (auto it = grownOut_.begin(); it != grownOut_.end();)
        if (it->unused(channelGeneration(), [this](uint32_t seqno) {
                return done(seqno);
            })) {
            k_.free(it->bo);
            it = grownOut_.erase(it);
        } else {
            ++it;
        }
    if (!movedPlain_.empty())
        freeMovedPlain();
    growRing(push_, kSizes[0].push);
    growRing(upload_, kSizes[0].upload);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    rawOpened();
#endif
    cbOpen_ = true;
    CommandBuffer &cb = cb_;
    if (__builtin_expect(!cb.scratch_, 0))
        cb.scratch_ = std::make_unique<CommandBufferScratch>();
    cb.dev_ = this;
    clearCommandBufferZbc(&cb);
    cb.segments_.clear();
    cb.batchWork_ = {};
    cb.scratch_->dirty.clear();
    cb.backings_.clear();
    cb.heaps_.clear();
    cb.scratch_->surfaces.clear();
    cb.scratch_->zcullPlanes.clear();
    cb.scratch_->splitPlan.clear();
    cb.scratch_->splitPlanScannedTo = 0;
    if (cb.zcullChannelGen_ != channelGeneration()) {
        cb.zcullChannelGen_ = channelGeneration();
        cb.zcullRegionCommitted_ = 0;
        for (uint32_t &f : cb.zcullSlotZFormatCommitted_)
            f = ~0u;
    }
    cb.zcullRegion_ = cb.zcullRegionCommitted_;
    memcpy(cb.scratch_->zcullSlotZFormat, cb.zcullSlotZFormatCommitted_, sizeof cb.scratch_->zcullSlotZFormat);
    cb.zcullOwner_ = ++zcullOwners_;
    cb.zcullTo_ = nullptr;
    cb.zcullKept_ = 0;
    cb.zcullResumed_ = false;
    set_.view(setView_);
    cb.memberUses_.clear();
    cb.memberRemovals_ = setView_.removals;
    cb.memberHostWritten_ = false;
    cb.dirtyBuffers_.clear();
    cb.dirtyTextures_.clear();
    cb.dirtyImports_.clear();
    cb.dirtyHeaps_.clear();
    cb.arenaKindInvalidate_ = false;
    cb.pendingKindSwitch_ = false;
    cb.kindSwitchGen_ = 0;
    cb.encodersOpened_ = 0;
    cb.activeBlit_ = nullptr;
    cb.inRender_ = false;
    cb.passBufferWrites_ = false;
    cb.prevBufferWrites_ = false;
    cb.passShaderFlushed_ = false;
    cb.pendingShaderFlush_ = false;
    cb.computeReleased_ = false;
    cb.tiledCacheDirty_ = false;
    cb.computeHeaderUpdated_ = false;
#if !SWITCH_METAL_DIAGNOSTICS
    cb.releaseRate_ = nullptr;
    cb.releaseUnits_ = 0;
    cb.releaseBands_ = 0;
    cb.releaseOtherKnownNs_ = 0;
    cb.releaseAmbiguous_ = false;
#endif
    cb.cbArenaKinds_.clear();
    cb.cbCrossSeen_.clear();
    cb.named_.clear();
    cb.sharedWaits_.clear();
    cb.sharedSignals_.clear();
    cb.sharedReleases_.clear();
    cb.predication_.endUnit();
    cb.loops_ = {};
    cb.visibility_ = JobVisibility::Legacy;
    cb.externalWrites_ = false;
    cb.volatileWrites_ = false;
    cb.volatileShaderInput_ = false;
    cb.volatileTexInput_ = false;
    cb.publication_ = {};
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    cb.forceWholePrograms_ = cb.inlineStates_ = false;
    cb.splitProbe_ = SplitProbe::Twin;
    cb.splitForced_ = false;
    cb.splitCapturing_ = splitCaptureLeft.load(std::memory_order_relaxed) != 0;
    cb.splitCaptures_.clear();
#endif
    SWITCH_METAL_DIAGNOSTIC(cb.foldCounts());
    cb.draws = cb.passes = cb.blits = cb.bands = 0;
    cb.refusal = {};
    cb.skipped = {};
    cb.skips = 0;
    cb.partial = false;
    cb.admissionBlocked = false;
    cb.quietEnd = false;
    cb.promises.clear();
    cb.promisesKept = false;
    cb.nativeError = 0;
    cb.kernelResult = 0;
    cb.notSubmitted = nullptr;
    cb.setRefused.clear();
    cb.nativeReads_.clear();
    cb.nativeWrites_.clear();
    cb.nativeSurfaces_.clear();
    cb.pitchImports_.clear();
    overflowing_ = false;
    wouldBlock_ = false;
    overflow_.clear();
    cb.pushStart_ = push_.head;
    cb.uploadStart_ = upload_.head;
    memcpy(cb.rootPush_, rootPush_, sizeof rootPush_);
    cb.restart_ = restart_;
    cb.rtLayer_ = rtLayer_;
    cb.alphaHeld_ = alphaHeld_;
    cb.sampleMaskHeld_ = sampleMaskHeld_;
    cb.clampRangeHeld_ = clampRangeHeld_;
    cb.dsDefaultOff_ = dsDefaultOff_;
    memcpy(cb.clampRange_, clampRange_, sizeof clampRange_);
    cb.tiledCacheSize_ = tiledCacheSize_;
    cb.ds_ = ds_;
    cb.rasterHeld_ = rasterHeld_;
    cb.extrasLive_ = extrasLive_;
    cb.heldSegment_ = heldSegment_;
    cb.scratch_->heldSegmentAtBegin = heldSegment_;
    cb.scratch_->scrubBlits = 0;
    cb.segmentBinds_ = 0;
    cb.drawn_ = false;
    reapAtBegin();
    // a trim's lock once in 64 command buffers, never waited for: the compressed-memory thread holding it trims too
    if (commits() % 64 == 0) {
        DeferredFrees deferred(*this);
        std::unique_lock<gm20b::Mutex> l(lock_, std::try_to_lock);
        if (l.owns_lock()) {
            SWITCH_METAL_ENCODE_COUNT(Locks);
            trimBackings(deferred);
        }
    }
    cb.stamp = stampOf(commits());
    cb.serial = ++begun_;
    SWITCH_METAL_PROFD(spans_.begin(cb.stamp));
    cb.timings.clear();
    cb.loopsLaid = false;
    // submission prologue, as NVK opens each submission: header/sampler caches (headers written since), constant, shader data and
    // texture caches, and the instruction caches where commit finds the heap grew
    uint64_t va;
    uint32_t *start = reinterpret_cast<uint32_t *>(alloc(push_, 64 * 4, 256, va));
    Push p{start, start + 64};
    emitStartStamp(p, stamps_.va, cb.stamp);
    cb.lastEngine_ = BarrierEngine::None;
    cb.scratch_->chain.reset();
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    cb.forms_ = nextForms;
    nextForms = {};
    cb.taken_ = {};
    cb.pixelOpenings_ = 0;
    cb.zcullCounts_ = {};
#endif
    cb.samplerInvalidate_ = nullptr;
    cb.headerInvalidate_ = nullptr;
    cb.texDataInvalidate_ = nullptr;
    const EntryForm askedEntry = cb.barrierForms().entry;
    if (const EntryForm entry = entryFormFor(askedEntry); relaxed(entry)) {
        const bool gateEntry = askedEntry == EntryForm::Rule;
        cb.shaderInvalidate_ =
            entryOpening(p, entry, gateEntry ? &cb.samplerInvalidate_ : nullptr,
                         gateEntry ? &cb.headerInvalidate_ : nullptr, gateEntry ? &cb.texDataInvalidate_ : nullptr);
        SWITCH_METAL_DIAGNOSTIC(cb.taken_.entries++);
    } else {
        p.m(INVALIDATE_SAMPLER_CACHE_NO_WFI, 0);
        p.m(INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, 0);
        p.inc(INVALIDATE_SHADER_CACHES_NO_WFI, {kInvalidateConstant});
        cb.shaderInvalidate_ = p.at - 1;
        p.m(INVALIDATE_SHADER_CACHES, kFlushData | kInvalidateData);
        p.m(INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
    }
    SWITCH_METAL_DIAGNOSTIC(beginDrawTimes(cb, p));
    checkRoom(p, "a submission prologue");
    cb.segment(start, p.at);
    cb.prologueDwords_ = uint32_t(p.at - start);
    cb.splits_.clear();
    cb.splitRecords_.clear();
    cb.scratch_->splitReuse.clear();
    cb.scratch_->bufferWrites.clear();
    cb.scratch_->textureWrites.clear();
    cb.geometryBudget_ = {};
    cb.scratch_->geometryPool.clear();
    cb.geometryRevision_ = 0;
    const HeldSegment heldBeforeScrub = cb.heldSegment_;
    const uint32_t blitsBeforeScrub = cb.blits;
    scrubInto(cb);
    cb.scratch_->scrubBlits = cb.blits - blitsBeforeScrub;
    cb.heldSegment_ = heldBeforeScrub;
    return &cb;
}

LoopStream CommandBuffer::loopStream(Push &p, uint32_t *&start)
{
    return {p, start, segments_, dev_->push_.bo.cpu, dev_->push_.bo.va};
}

void CommandBuffer::timestamps(const counters::Stamp *stamps, size_t count)
{
    if (!count)
        return;
    const uint32_t words = uint32_t(count) * counters::kTimestampWords;
    uint64_t va;
    uint32_t *start = reinterpret_cast<uint32_t *>(dev_->alloc(dev_->push_, words * 4, 256, va));
    Push p{start, start + words};
    for (size_t i = 0; i < count; i++) {
        useAddress(stamps[i].va, counters::kRecordBytes, true);
        counters::emit(p, stamps[i]);
    }
    checkRoom(p, "counter samples");
    segment(start, p.at);
    dev_->push_.head = uint64_t(reinterpret_cast<uint8_t *>(p.at) - dev_->push_.bo.cpu);
}

void CommandBuffer::releaseEvent(uint64_t va, uint32_t payload)
{
    uint64_t pushVa;
    const bool flushTiled = tiledCache(dev_->k_.info()) && tiledCacheDirty_;
    const bool flushShader = pendingShaderFlush_;
    const uint32_t wordsNeeded = kEventReleaseWords + (flushTiled ? kTiledCacheFlushWords : 0) + (flushShader ? 2 : 0);
    auto *words = reinterpret_cast<uint32_t *>(dev_->alloc(dev_->push_, wordsNeeded * 4, 4, pushVa));
    Push p{words, words + wordsNeeded};
    if (flushTiled) {
        p.at = tiledCacheFlush(p.at);
        tiledCacheDirty_ = false;
    }
    if (flushShader) {
        p.m(INVALIDATE_SHADER_CACHES, kFlushData | kInvalidateData);
        pendingShaderFlush_ = false;
    }
    // a kernel without addressed jobs publishes DRAM at every job end, so its mid-job releases do as well
    const bool publish = publication_.take() || !dev_->k_.exactJobs();
    emitEventRelease(p, va, payload, publish);
    segment(words, p.at);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (!publish)
        dev_->unflushed_.fetch_add(1, std::memory_order_relaxed);
#endif
}

uint64_t CommandBuffer::transient(uint32_t bytes)
{
    uint64_t va = 0;
    dev_->alloc(dev_->upload_, std::max(bytes, 16u), 256, va);
    return va;
}

Texture *CommandBuffer::copyScratch(uint64_t bytes)
{
    Device::DeferredFrees deferred(*dev_);
    std::unique_lock<gm20b::Mutex> l(dev_->lock_);
    Texture *b = dev_->copyScratch(l, deferred, bytes, kCopyOverlapTag);
    l.unlock();
    if (!b)
        return nullptr;
    if (std::find(backings_.begin(), backings_.end(), b) == backings_.end())
        backings_.push_back(b);
    use(*b, true);
    return b;
}

std::shared_ptr<ResourceReadyCompletion> CommandBuffer::resourceReadiness(std::function<void()> ready, int &result)
{
    auto events = dev_->k_.sharedEvents();
    result = kIOReturnUnsupported;
    return events ? events->resources(scratch_->surfaces.uses(), std::move(ready), result) : nullptr;
}

#if SWITCH_METAL_DIAGNOSTICS
void CommandBuffer::foldCounts()
{
    const auto add = [](std::atomic<uint64_t> &dst, uint64_t v) {
        if (v)
            dst.fetch_add(v, std::memory_order_relaxed);
    };
    Device::Stats &stats = dev_->stats;
    add(stats.uploadBytes, counts_.uploadBytes);
    add(stats.pushBytes, counts_.pushBytes);
    add(stats.segmentBinds, counts_.segmentBinds);
    add(stats.segmentWords, counts_.segmentWords);
    add(stats.segmentSkips, counts_.segmentSkips);
    add(stats.segmentCopies, counts_.segmentCopies);
    add(stats.blendKillBinds, counts_.blendKillBinds);
    add(stats.interlockDraws, counts_.interlockDraws);
    add(stats.rasterOrderedDraws, counts_.rasterOrderedDraws);
    add(stats.amplifiedDraws, counts_.amplifiedDraws);
    add(stats.guestHoleWrites, counts_.guestHoleWrites);
    add(stats.fetch.interlocked, counts_.interlocked);
    add(stats.fetch.interlockedBlends, counts_.interlockedBlends);
    add(stats.fetch.twinRule, counts_.twinRule);
    add(stats.fetchBarriers, counts_.fetchBarriers);
    add(stats.fetchBarriersElided, counts_.fetchBarriersElided);
    add(stats.storageBarriers, counts_.storageBarriers);
    add(stats.fetchBarriersAnyColor, counts_.fetchBarriersAnyColor);
    add(stats.fetchBarriersInterlocked, counts_.fetchBarriersInterlocked);
    add(stats.pricedStatic, counts_.pricedStatic);
    add(stats.pricedLearned, counts_.pricedLearned);
    add(stats.unpricedLarge, counts_.unpricedLarge);
    add(stats.clears, counts_.clears);
    add(stats.clearsElided, counts_.clearsElided);
    add(stats.clearsNarrowed, counts_.clearsNarrowed);
    add(stats.clearPixelsLeft, counts_.clearPixelsLeft);
    add(stats.fusedPasses, counts_.fusedPasses);
    add(stats.mixedCovering, counts_.mixedCovering);
    add(stats.mixedStageOff, counts_.mixedStageOff);
    add(stats.xrPairBinds, counts_.xrPairBinds);
    add(stats.zcullInvalidations, counts_.zcullInvalidations);
    add(stats.nvnBoundsOpened, counts_.nvnBoundsOpened);
    add(stats.bandedDraws, counts_.bandedDraws);
    add(stats.bands, counts_.bands);
    add(stats.splitTwins, counts_.splitTwins);
    for (size_t k = 0; k < size_t(SplitWhole::Count); k++)
        add(stats.splitWhole[k], counts_.splitWhole[k]);
    counts_ = {};
}
#endif

static NotSubmitted refusalOf(const CommandBuffer &cb)
{
    return {cb.setRefused.c_str(), unsigned(cb.kernelResult), unsigned(cb.nativeError), cb.notSubmitted};
}

void CommandBuffer::describeRefusal(char *line, size_t size) const
{
    gm20b::describeRefusal(refusalOf(*this), line, size);
}

// One error line a commit that submits nothing more for a reason its caller does not take up again (refusal_text.h)
static void logNotSubmitted(const CommandBuffer &cb)
{
    static std::atomic<uint32_t> lines{0};
    if (takenUpAgain(refusalOf(cb), unsigned(kIOReturnCannotLock)))
        return;
    const uint32_t n = lines.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!notSubmittedLineDue(n))
        return;
    char why[192];
    cb.describeRefusal(why, sizeof why);
    os_log_error(gm20b::log(), "SwitchMetal: a command buffer not submitted: %{public}s (#%u)", why, n);
}

bool CommandBuffer::commit(uint32_t &seqno)
{
    struct NotSubmittedLine {
        const CommandBuffer &cb;
        bool submitted = false;

        ~NotSubmittedLine()
        {
            if (!submitted && (cb.kernelResult || cb.notSubmitted || !cb.setRefused.empty()))
                logNotSubmitted(cb);
        }
    } notSubmittedLine{*this};

    SWITCH_METAL_ENCODE_SPAN(Commit);
    SWITCH_METAL_ENCODE_COUNT(GeometryVertices, GeometryBudget().vertices - geometryBudget_.vertices);
    if (nativeError)
        return false;

    Device &d = *dev_;
    SWITCH_METAL_DIAGNOSTIC(foldCounts());
    settleZcull();
    // a commit that fails after some of its jobs ran leaves the channel holding a segment the device cannot name
    d.heldSegment_.lose();
    launchPrologues();
    if (d.overflowing_) {
        notSubmitted = "a command buffer larger than its ring, with no memory for a larger one";
        return false;
    }
    bool invalidates = false, published = false;
    uint64_t invalidatedBefore = 0;
    bool tablesInvalidate = false;
    uint64_t tablesBefore = 0;
    bool ticInvalidate = false, tscInvalidate = false;
    uint64_t ticBefore = 0, tscBefore = 0;
    bool ticL2Invalidate = false, tscL2Invalidate = false, segL2Invalidate = false, setHostL2Invalidate = false;
    uint64_t ticL2Before = 0, tscL2Before = 0, segL2Before = 0, setHostL2Before = 0;

    struct RollbackInvalidation {
        Device &device;
        CommandBuffer &cb;
        bool &invalidates, &published;
        uint64_t &before;
        bool &tables;
        uint64_t &tablesBefore;
        bool &tic, &tsc;
        uint64_t &ticBefore, &tscBefore;
        bool &ticL2, &tscL2, &segL2, &setHostL2;
        uint64_t &ticL2Before, &tscL2Before, &segL2Before, &setHostL2Before;

        ~RollbackInvalidation()
        {
            if (invalidates && !published)
                device.heapInvalidated_ = before;
            if (tables && !published)
                device.tablesInvalidated_ = tablesBefore;
            if (tic && !published)
                device.ticInvalidated_ = ticBefore;
            if (tsc && !published)
                device.tscInvalidated_ = tscBefore;
            if (ticL2 && !published)
                device.ticL2Invalidated_ = ticL2Before;
            if (tscL2 && !published)
                device.tscL2Invalidated_ = tscL2Before;
            if (segL2 && !published)
                device.segmentsL2Invalidated_ = segL2Before;
            if (setHostL2 && !published)
                device.setHostWriteInvalidated_ = setHostL2Before;
            if (cb.computeHeaderUpdated_ && !published) {
                cb.computeTicInvalidated_ = cb.computeTicBefore_;
                cb.computeTscInvalidated_ = cb.computeTscBefore_;
                cb.computeHeaderGen_ = cb.computeHeaderGenBefore_;
                cb.computeHeaderUpdated_ = false;
            }
        }
    } rollback{d,
               *this,
               invalidates,
               published,
               invalidatedBefore,
               tablesInvalidate,
               tablesBefore,
               ticInvalidate,
               tscInvalidate,
               ticBefore,
               tscBefore,
               ticL2Invalidate,
               tscL2Invalidate,
               segL2Invalidate,
               setHostL2Invalidate,
               ticL2Before,
               tscL2Before,
               segL2Before,
               setHostL2Before};

    uint64_t slmGiven = 0, slmVa = 0;
    const uint64_t placed = d.heapEpoch_.load(std::memory_order_acquire);
    if (shaderInvalidate_ && placed != d.heapInvalidated_) {
        *shaderInvalidate_ |= kInvalidateInstruction;
        invalidates = true;
        invalidatedBefore = d.heapInvalidated_;
        d.heapInvalidated_ = placed;
    }
    const uint64_t tscGen = d.tscWritten_.load(std::memory_order_acquire);
    if (tscGen != d.tscL2Invalidated_) {
        tscL2Invalidate = true;
        tscL2Before = d.tscL2Invalidated_;
        d.tscL2Invalidated_ = tscGen;
    }
    if (samplerInvalidate_ && tscGen != d.tscInvalidated_) {
        *samplerInvalidate_ = Push::hdr(4, SUBC_3D, NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI, 0);
        tscInvalidate = true;
        tscBefore = d.tscInvalidated_;
        d.tscInvalidated_ = tscGen;
    }
    const uint64_t ticGen = d.ticWritten_.load(std::memory_order_acquire);
    if (ticGen != d.ticL2Invalidated_) {
        ticL2Invalidate = true;
        ticL2Before = d.ticL2Invalidated_;
        d.ticL2Invalidated_ = ticGen;
    }
    if (headerInvalidate_ && ticGen != d.ticInvalidated_) {
        *headerInvalidate_ = Push::hdr(4, SUBC_3D, NVB197_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, 0);
        ticInvalidate = true;
        ticBefore = d.ticInvalidated_;
        d.ticInvalidated_ = ticGen;
    }
    const uint64_t segGen = d.segmentHeap_.writes();
    if (segGen != d.segmentsL2Invalidated_) {
        segL2Invalidate = true;
        segL2Before = d.segmentsL2Invalidated_;
        d.segmentsL2Invalidated_ = segGen;
    }
    const uint64_t setHostGen = d.set_.hostWriteGen();
    if (setHostGen != d.setHostWriteInvalidated_) {
        setHostL2Invalidate = true;
        setHostL2Before = d.setHostWriteInvalidated_;
        d.setHostWriteInvalidated_ = setHostGen;
    }
    const bool controlL2Invalidate = ticL2Invalidate || tscL2Invalidate || segL2Invalidate || setHostL2Invalidate;
    if (texDataInvalidate_) {
        constexpr uint32_t kEntryShaderData =
            uint32_t(NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE) |
                     NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE));
        const bool newChannel = d.channelGeneration() != entryChannelGen_;
        const bool tablesDirty =
            d.k_.exactJobs() && d.tablesWritten_.load(std::memory_order_acquire) != d.tablesInvalidated_;
        const bool hostDirty = invalidates || memberHostWritten_ || tablesDirty || controlL2Invalidate ||
                               arenaKindInvalidate_ || !scratch_->dirty.merged().empty() || !heaps_.empty();
        const bool externalSurface = !scratch_->surfaces.uses().empty();
        // VOL=1 bypasses L2 only, never the SM's constant (IMC) or L1 caches; recycled setBytes chunks,
        // upload_ ring writes, and VOL=1 Shared buffers must invalidate SM caches even when L2 MEM_OP is skipped.
        const bool uploadUsed = d.upload_.head != uploadStart_ || !d.upload_.outgrown.empty();
        const bool smShaderData = volatileShaderInput_ || uploadUsed;
        if (shaderInvalidate_ && (newChannel || entryNeedsShaderData_ || hostDirty || externalSurface || smShaderData))
            *shaderInvalidate_ |= kEntryShaderData;
        if (newChannel || entryNeedsTexData_ || hostDirty || externalSurface || volatileTexInput_)
            *texDataInvalidate_ = Push::hdr(4, SUBC_3D, NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
    }
    if (const uint64_t perWarp = d.slmPerWarp_.load(std::memory_order_acquire); perWarp != d.slmChannel_) {
        slmGiven = perWarp;
        slmVa = d.slmVa_.load(std::memory_order_relaxed);
    }
    // ahead of everything in it: a program placed after begin() may ask for more than the channel has
    if (slmGiven && !segments_.empty()) {
        uint64_t va;
        auto *head = reinterpret_cast<uint32_t *>(d.alloc(d.push_, kSlmWords * 4, 4, va));
        Push p{head, head + kSlmWords};
        emitSlm(p, slmVa, slmArea(slmGiven, d.k_.info().tpc_count));
        segments_.insert(0, {va, uint32_t(p.at - head), 0});
    }
    const bool hadPendingShaderFlush = pendingShaderFlush_;
    if (!segments_.empty()) {
        uint64_t va;
        const uint32_t tailWords = kTiledCacheFlushWords + 2 + kStampWords;
        auto *tail = reinterpret_cast<uint32_t *>(d.alloc(d.push_, tailWords * 4, 4, va));
        Push p{tail, tail + tailWords};
        if (tiledCache(d.k_.info()) && tiledCacheDirty_) {
            p.at = tiledCacheFlush(p.at);
            tiledCacheDirty_ = false;
        }
        if (pendingShaderFlush_) {
            p.m(INVALIDATE_SHADER_CACHES, kFlushData | kInvalidateData);
            pendingShaderFlush_ = false;
        }
        emitEndStamp(p, d.stamps_.va, stamp);
        segment(tail, p.at);
    }
    for (const auto &range : scratch_->dirty.merged()) {
#if defined(__aarch64__)
        if (range.invalidate) {
            for (uintptr_t address = range.begin; address < range.end; address += 64)
                __asm__ volatile("dc civac, %0" ::"r"(address) : "memory");
        } else {
            for (uintptr_t address = range.begin; address < range.end; address += 64)
                __asm__ volatile("dc cvac, %0" ::"r"(address) : "memory");
        }
#endif
        SWITCH_METAL_DIAGNOSTIC(d.stats.cleanBytes += range.end - range.begin);
    }
#if defined(__aarch64__)
    // The cleans and WC ring writes complete before the kernel rings GP_PUT.
    __asm__ volatile("dsb osh" ::: "memory");
#endif
    // A loop's copies end with the GPU's writes into the push ring (loop_copies.h): the ring is a member the set
    // otherwise names read-only
    if (loopsLaid) {
        useAddress(d.push_.bo.va, d.push_.bo.bytes, true);
        for (const Bo &bo : d.push_.outgrown)
            useAddress(bo.va, bo.bytes, true);
    }
    if (d.k_.exactJobs()) {
        // the handle tables and heap sets the CPU wrote since the last submission that invalidated the L2 for them, set
        // members the job's flag names host-written
        const uint64_t written = d.tablesWritten_.load(std::memory_order_acquire);
        if (written != d.tablesInvalidated_) {
            tablesInvalidate = true;
            tablesBefore = d.tablesInvalidated_;
            d.tablesInvalidated_ = written;
        }
        if (!heaps_.empty()) {
            std::unique_lock<gm20b::Mutex> lock(d.lock_);
            SWITCH_METAL_ENCODE_COUNT(Locks);
            nameHeaps(lock);
        }
    }
    if (!batchWork_.operations)
        segments_.includeTail();
    const uint32_t maxPushes = d.k_.maxPushes(), maxFences = d.k_.maxFences();
    if (!segments_.valid(maxPushes)) {
        notSubmitted = "a continuation group past the pushes one job takes";
        return false;  // validate all indivisible continuation groups before publishing any prefix
    }
    // A command buffer of several jobs holds its shared uses' CPU-lock admission from its first job to its last
    const bool multiple = (!segments_.empty() && segments_.submission(0, maxPushes, maxFences) < segments_.size()) ||
                          sharedWaits_.size() + sharedSignals_.size() > TegraGM20BMaxJobEvents;
    const uint64_t admission = multiple ? d.k_.nextAdmission() : 0;
    bool admissionHeld = false;
    uint32_t seq = 0;
    TegraGM20BAbiJobZbcEntry zbcEntries[TegraGM20BMaxJobZbc];
    uint32_t zbcCount = 0;
    const bool zbcTracked =
        d.k_.supportsJobZbc() && takeCommandBufferZbc(this, zbcEntries, TegraGM20BMaxJobZbc, zbcCount);
    auto submit = [&](const TegraGM20BAbiPush *pushes, uint32_t count, SurfaceList &resources, JobVisibility visibility,
                      const JobEvents &events, bool last, bool attachZbc = false) {
        int result = KERN_SUCCESS;
        SurfaceList &uses = admission ? scratch_->surfaces : resources;
        const uint32_t admissionFlags =
            admission ? (published ? uint32_t(TegraGM20BJobAdmissionContinue) : uint32_t(TegraGM20BJobAdmissionBegin)) |
                            (last ? uint32_t(TegraGM20BJobAdmissionEnd) : 0u)
                      : 0u;
        SWITCH_METAL_PROFD(noteExecUses(uses.uses().size()));
        SWITCH_METAL_PROFD(noteExecPushes(count));
        SWITCH_METAL_ENCODE_BEGIN(execSpan, Exec);
        const bool executed = [&] {
            ScopedJobZbc zbcScope(count > 0 && zbcTracked, attachZbc ? zbcEntries : nullptr,
                                  attachZbc ? zbcCount : 0u);
            return d.job(d.setView_, d.channel_, pushes, count, uses, visibility, seq, &result, events, &memberUses_,
                         memberRemovals_,
                         invalidates || memberHostWritten_ || tablesInvalidate || controlL2Invalidate ||
                             arenaKindInvalidate_,
                         admission, admissionFlags, !last || quietEnd, last && !promises.empty() ? &promises : nullptr);
        }();
        SWITCH_METAL_ENCODE_END(execSpan);
        if (executed && last && quietEnd && gm20b::jobKeptLoud())
            quietEnd = false;
        if (!executed) {
            if (!uses.valid())
                notSubmitted = "a job's uses past what one job names, or a use of no backing";
            else
                kernelResult = result;
            admissionBlocked = !published && result == kIOReturnCannotLock;
            setRefused = d.setView_.refused;
            if (admissionHeld) {
                SurfaceList none;
                uint32_t cancelled = 0;
                (void)d.job(d.setView_, d.channel_, nullptr, 0, none, JobVisibility::Internal, cancelled, nullptr, {},
                            nullptr, 0, false, admission, TegraGM20BJobAdmissionCancel);
                admissionHeld = false;
            }
            if ((!nativeSurfaces_.empty() || !sharedWaits_.empty() || !sharedSignals_.empty()) &&
                (result == kIOReturnNotReady || result == kIOReturnAborted))
                nativeError = result;
            if (published) {
                partial = true;
                d.wait(d.lastSubmitted());
                d.contextless_ = true;
            }
            return false;
        }
        published = true;
        d.setHostWriteInvalidated_ = d.set_.hostWriteGen();
        promisesKept |= last && !promises.empty();
        admissionHeld = admission && !last;
        d.submittedThrough(seq);
        return true;
    };
    SurfaceList eventResources;
    size_t waited = 0, signaled = 0;
    // Capacity is an ABI bound, not permission to truncate dependencies. Prefix joins use the same channel's order.
    while (sharedWaits_.size() - waited + std::min<size_t>(sharedSignals_.size(), TegraGM20BMaxJobEvents) >
           TegraGM20BMaxJobEvents) {
        const uint32_t count = uint32_t(std::min<size_t>(sharedWaits_.size() - waited, TegraGM20BMaxJobEvents));
        const JobEvents events{sharedWaits_.data() + waited, nullptr, count, 0};
        if (!submit(nullptr, 0, eventResources, JobVisibility::Internal, events, false))
            return false;
        waited += count;
    }
    const bool pushed = segments_.submit(maxPushes, maxFences, [&](size_t at, size_t n) {
        const bool closing = at + n == segments_.size();
        const JobVisibility volatileVis = d.k_.volatileWrites() ? JobVisibility::Volatile : JobVisibility::External;
        const JobVisibility visibility = visibility_ == JobVisibility::Legacy ? JobVisibility::Legacy
                                         : externalWrites_ && closing         ? JobVisibility::External
                                         : volatileWrites_ && closing         ? volatileVis
                                                                              : JobVisibility::Internal;
        const uint32_t waitCount = uint32_t(sharedWaits_.size() - waited);
        const uint32_t signalCount =
            closing ? uint32_t(std::min<size_t>(sharedSignals_.size(), TegraGM20BMaxJobEvents - waitCount)) : 0;
        const JobEvents events{waitCount ? sharedWaits_.data() + waited : nullptr,
                               signalCount ? sharedSignals_.data() : nullptr, waitCount, signalCount,
                               signalCount ? sharedReleases_.data() : nullptr};
        const bool last =
            closing && waited + waitCount == sharedWaits_.size() && signaled + signalCount == sharedSignals_.size();
        if (!submit(segments_.data() + at, uint32_t(n), scratch_->surfaces, visibility, events, last, closing))
            return false;
        waited += waitCount;
        signaled += signalCount;
        for (NativeSurface *surface : nativeSurfaces_) {
            surface->lastUse = seq;
            surface->channelGeneration = d.channelGeneration();
        }
        return true;
    });
    if (!pushed)
        return false;
    while (waited < sharedWaits_.size() || signaled < sharedSignals_.size()) {
        const uint32_t waitCount = uint32_t(std::min<size_t>(sharedWaits_.size() - waited, TegraGM20BMaxJobEvents));
        const uint32_t signalCount =
            uint32_t(std::min<size_t>(sharedSignals_.size() - signaled, TegraGM20BMaxJobEvents - waitCount));
        const JobEvents events{waitCount ? sharedWaits_.data() + waited : nullptr,
                               signalCount ? sharedSignals_.data() + signaled : nullptr, waitCount, signalCount,
                               signalCount ? sharedReleases_.data() + signaled : nullptr};
        const bool last = waited + waitCount == sharedWaits_.size() && signaled + signalCount == sharedSignals_.size();
        if (!submit(nullptr, 0, eventResources, JobVisibility::External, events, last))
            return false;
        waited += waitCount;
        signaled += signalCount;
    }
    seqno = d.lastSubmitted();
    for (const DirtyBuffer &entry : dirtyBuffers_) {
        uint64_t seen = __atomic_load_n(&entry.buffer->cpuSeenGen, __ATOMIC_RELAXED);
        while (seen < entry.gen && !__atomic_compare_exchange_n(&entry.buffer->cpuSeenGen, &seen, entry.gen, true,
                                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        }
    }
    dirtyBuffers_.clear();
    for (const DirtyTexture &entry : dirtyTextures_) {
        uint64_t &seen = d.textureCpuSeen_[entry.id];
        if (entry.gen > seen)
            seen = entry.gen;
    }
    dirtyTextures_.clear();
    for (const DirtyImport &entry : dirtyImports_) {
        uint64_t seen = __atomic_load_n(&entry.import->cpuSeenGen, __ATOMIC_RELAXED);
        while (seen < entry.gen && !__atomic_compare_exchange_n(&entry.import->cpuSeenGen, &seen, entry.gen, true,
                                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        }
        if (entry.updateSeed)
            __atomic_store_n(&entry.import->lastSeed, entry.seed, __ATOMIC_RELEASE);
    }
    dirtyImports_.clear();
    for (const DirtyHeap &entry : dirtyHeaps_)
        entry.heap->markCpuSeen(entry.gen);
    dirtyHeaps_.clear();
    d.scrubsSubmitted(*this, seqno);
    parkZcull();
    if (texDataInvalidate_) {
        entryChannelGen_ = d.channelGeneration();
        entryNeedsShaderData_ = hadPendingShaderFlush || scratch_->bufferWrites.meets(0, ~uint64_t(0)) ||
                                prevBufferWrites_ || lastEngine_ == BarrierEngine::Compute;
        entryNeedsTexData_ = scratch_->textureWrites.meets(0, ~uint64_t(0)) || blits > 0 ||
                             lastEngine_ == BarrierEngine::Compute || hadPendingShaderFlush;
    } else if (d.channelGeneration() != entryChannelGen_) {
        entryNeedsShaderData_ = true;
        entryNeedsTexData_ = true;
    }
    const bool ranCompute = computeHeaderUpdated_;
    computeHeaderUpdated_ = false;
    if (slmGiven)
        d.slmChannel_ = slmGiven;
    d.retire(d.push_, seq);
    d.retire(d.upload_, seq);
    memcpy(d.rootPush_, rootPush_, sizeof rootPush_);
    d.restart_ = restart_;
    d.rtLayer_ = rtLayer_;
    d.alphaHeld_ = alphaHeld_;
    d.sampleMaskHeld_ = sampleMaskHeld_;
    d.clampRangeHeld_ = clampRangeHeld_;
    d.dsDefaultOff_ = dsDefaultOff_;
    memcpy(d.clampRange_, clampRange_, sizeof clampRange_);
    d.tiledCacheSize_ = tiledCacheSize_;
    d.ds_ = ds_;
    d.rasterHeld_ = rasterHeld_;
    d.extrasLive_ = extrasLive_;
    // Pure copy-engine submissions (e.g. private compressed moves, fresh fills, CE readbacks) touch only SUBC_COPY and
    // never alter 3D state registers, so the channel keeps its held state segment across them.
    const bool pureCopyBlit = !passes && !ranCompute && blits > 0 && encodersOpened_ == blits &&
                              lastEngine_ == BarrierEngine::Copy && (blits <= scratch_->scrubBlits + 1) &&
                              !scratch_->blit.usedTwoD_;
    d.heldSegment_ = pureCopyBlit ? scratch_->heldSegmentAtBegin : heldSegment_;
    zcullChannelGen_ = d.channelGeneration();
    zcullRegionCommitted_ = zcullRegion_;
    memcpy(zcullSlotZFormatCommitted_, scratch_->zcullSlotZFormat, sizeof zcullSlotZFormatCommitted_);
    const uint64_t now = backings_.empty() ? 0 : compClock();
    for (Texture *b : backings_) {
        Device::Backing &k = Device::backingOf(*b);
        k.lastUse.store(seq, std::memory_order_relaxed);
        k.submitted.store(true, std::memory_order_relaxed);
        k.usedNs.store(now, std::memory_order_relaxed);
    }
    d.commitCount_.store(d.commitCount_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    d.rawClosing();
#endif
    d.cbOpen_ = false;
    d.closedCount_.store(d.closedCount_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    for (const auto &[id, gen] : cbCrossSeen_) {
        uint64_t &seen = d.arenaCrossSeen_[id];
        if (gen > seen)
            seen = gen;
    }
    cbCrossSeen_.clear();
    if (invalidates || memberHostWritten_ || tablesInvalidate || controlL2Invalidate || arenaKindInvalidate_ ||
        kindSwitchGen_) {
        d.l2InvalidatedBeforeCb_ = serial;
        for (auto it = d.arenaKindUses_.begin(); it != d.arenaKindUses_.end();) {
            it->second.pruneBefore(d.l2InvalidatedBeforeCb_);
            it = it->second.empty() ? d.arenaKindUses_.erase(it) : std::next(it);
        }
    }
    for (const auto &entry : cbArenaKinds_) {
        const uint64_t id = entry.first;
        entry.second.each([&](uint64_t offset, uint64_t bytes, uint32_t kind, uint64_t gen) {
            if (gen == kindSwitchGen_)
                d.arenaKindUses_[id].record(offset, bytes, kind, serial);
        });
    }
    cbArenaKinds_.clear();
    d.noteCommittedTimings(timings);
    SWITCH_METAL_DIAGNOSTIC(if (drawTimes_) d.committedDrawTimes(*this, seq));
    releaseNativeReads();
    SWITCH_METAL_DIAGNOSTIC(d.stats.commits.fetch_add(1, std::memory_order_relaxed));
    SWITCH_METAL_DIAGNOSTIC(if (pixelOpenings_)
                                d.stats.passPixelOpenings.fetch_add(pixelOpenings_, std::memory_order_relaxed));
    notSubmittedLine.submitted = true;
    return true;
}

// Before any of its words are submitted: each region carryZcull keeps is stored, each other one left unstored and its
// slot given back
void CommandBuffer::settleZcull()
{
    uint32_t kept = zcullTo_ ? zcullKept_ : 0u;
    if (!zcullTo_) {
        const auto &regions = scratch_->zcullPlanes.regions();
        for (size_t i = 0; i < regions.size() && i < 32; ++i)
            if (regions[i].valid && (!regions[i].store || dev_->zcullCarry_.isWanted(regions[i].zetaVa)))
                kept |= 1u << i;
    }
    scratch_->zcullPlanes.settle(kept, [this](int slot) {
        if (!dev_->zcullCarry_.hasPersistentSlot(slot))
            dev_->zcullSlots_.release(slot);
    });
}

// Once submitted: what settleZcull kept is parked for its command buffer's next range, or persisted across command
// buffers for depths known to be loaded across CB boundaries
void CommandBuffer::parkZcull()
{
    Device &d = *dev_;
    SWITCH_METAL_DIAGNOSTIC(
        if (zcullCounts_.passes) d.stats.zcullPasses.fetch_add(zcullCounts_.passes, std::memory_order_relaxed);
        if (zcullCounts_.loads) d.stats.zcullLoads.fetch_add(zcullCounts_.loads, std::memory_order_relaxed);
        if (zcullCounts_.carried) d.stats.zcullCarried.fetch_add(zcullCounts_.carried, std::memory_order_relaxed);
        if (const uint64_t s = scratch_->zcullPlanes.stores())
            d.stats.zcullStores.fetch_add(s, std::memory_order_relaxed);
        if (const uint64_t u = scratch_->zcullPlanes.unstored())
            d.stats.zcullUnstored.fetch_add(u, std::memory_order_relaxed));
    ZcullCarry &carry = d.zcullCarry_;
    if (zcullResumed_)
        carry.to = nullptr;
    zcullResumed_ = false;
    for (auto it = carry.persistent.begin(); it != carry.persistent.end();) {
        const ZcullStored &s = it->stored;
        if (scratch_->textureWrites.meets(s.memoryVa, s.memoryBytes) ||
            scratch_->bufferWrites.meets(s.memoryVa, s.memoryBytes)) {
            if (!scratch_->zcullPlanes.holdsSlot(s.slot))
                d.zcullSlots_.release(s.slot);
            it = carry.persistent.erase(it);
            ++carry.writeGen;
        } else {
            ++it;
        }
    }
    if (zcullTo_) {
        if (scratch_->zcullPlanes.empty())
            return;
        carry.planes.carryFrom(scratch_->zcullPlanes);
        carry.to = zcullTo_;
        carry.from = zcullFrom_;
        carry.owner = zcullOwner_;
        carry.generation = d.channelGeneration();
        carry.submitted = d.lastSubmitted();
        return;
    }
    if (!scratch_->zcullPlanes.empty()) {
        const uint64_t chGen = d.channelGeneration();
        for (const ZcullStored &s : scratch_->zcullPlanes.regions())
            carry.persistRegion(s, chGen, [&d](int slot) {
                d.zcullSlots_.release(slot);
            });
        d.zcullSlots_.keepFor(ZcullCarry::kPersistentOwner, carry.persistentPlanes());
    }
}

void CommandBuffer::resumeZcull(const void *cb, uint64_t from)
{
    Device &d = *dev_;
    ZcullCarry &carry = d.zcullCarry_;
    if (!carry.to || carry.to != cb || carry.from != from)
        return;
    if (!carry.live(d.channelGeneration(), d.lastSubmitted())) {
        carry.to = nullptr;
        SWITCH_METAL_DIAGNOSTIC(d.stats.zcullCarriesLost++);
        return;
    }
    scratch_->zcullPlanes.copyFrom(carry.planes);
    zcullOwner_ = carry.owner;
    zcullResumed_ = true;
}

// A resumed carry once its job is abandoned. Retried, the job submitted nothing, so the parked regions still hold what
// their storing job wrote; the abandoned encode's slot takes and settle's releases are undone for the retry.
void CommandBuffer::endResumedCarry(bool retried)
{
    if (!zcullResumed_)
        return;
    zcullResumed_ = false;
    Device &d = *dev_;
    ZcullCarry &carry = d.zcullCarry_;
    if (retried && carry.live(d.channelGeneration(), d.lastSubmitted())) {
        d.zcullSlots_.keepFor(carry.owner, carry.planes);
        return;
    }
    carry.to = nullptr;
    SWITCH_METAL_DIAGNOSTIC(d.stats.zcullCarriesLost++);
}

void CommandBuffer::abandonForRetry()
{
    endResumedCarry(true);
    abandon();
}

void CommandBuffer::abandon()
{
    clearCommandBufferZbc(this);
    endResumedCarry(false);
    releaseNativeReads();
    Device &d = *dev_;
    d.scrubsReturned(*this);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    d.rawClosing();
#endif
    d.cbOpen_ = false;
    d.closedCount_.store(d.closedCount_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    d.overflowing_ = false;
    d.wouldBlock_ = false;
    d.overflow_.clear();
    for (Device::Ring *r : {&d.push_, &d.upload_}) {
        // drop the open command buffer's spans and give back what it took (nothing else was allocated since: one encodes)
        for (auto it = r->inflight.begin(); it != r->inflight.end();)
            it = it->submitted ? std::next(it) : r->inflight.erase(it);
        r->head = r->since = (r == &d.push_ ? pushStart_ : uploadStart_);
        if (!r->outgrown.empty()) {  // it began in a ring it grew out of: the new one is empty
            for (const Bo &b : r->outgrown)
                d.grownOut_.push_back({b, d.lastSubmitted(), d.channelGeneration()});
            r->outgrown.clear();
            r->head = r->since = 0;
        }
        r->clear = r->head;
    }
    segments_.clear();
    scratch_->dirty.clear();
    dirtyBuffers_.clear();
    dirtyTextures_.clear();
    dirtyImports_.clear();
    dirtyHeaps_.clear();
    scratch_->surfaces.clear();
    named_.clear();
    cbArenaKinds_.clear();
    cbCrossSeen_.clear();
    activeBlit_ = nullptr;
    inRender_ = false;
    passBufferWrites_ = false;
    prevBufferWrites_ = false;
    pendingShaderFlush_ = false;
    tiledCacheDirty_ = false;
    pendingKindSwitch_ = false;
    arenaKindInvalidate_ = false;
    if (computeHeaderUpdated_) {
        computeTicInvalidated_ = computeTicBefore_;
        computeTscInvalidated_ = computeTscBefore_;
        computeHeaderGen_ = computeHeaderGenBefore_;
        computeHeaderUpdated_ = false;
    }
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
void Device::rawOpened()
{
    if (closedAtBegin_ != kNotOpen) {
        os_log_fault(gm20b::log(), "SwitchMetal: a raw command buffer begun while another is open");
        abort();
    }
    closedAtBegin_ = closedCount_.load(std::memory_order_relaxed);
}

void Device::rawClosing()
{
    if (closedAtBegin_ != closedCount_.load(std::memory_order_relaxed)) {
        os_log_fault(gm20b::log(), "SwitchMetal: command buffers closed while a raw one was open");
        abort();
    }
    closedAtBegin_ = kNotOpen;
}
#endif

}  // namespace gm20b
