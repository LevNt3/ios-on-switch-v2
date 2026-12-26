// SPDX-License-Identifier: MIT
// RenderEncoder's draws in scissor bands (draw_bands.h), priced by their state's learned rate (band_rates.h).
#include "gpu.h"
#include "mme.h"
#include "stamps.h"
#include "../../kits/SwitchGM20B/SwitchGM20B.h"
#if !SWITCH_METAL_DIAGNOSTICS
#include <ctime>
#endif

namespace gm20b {

#if !SWITCH_METAL_DIAGNOSTICS
static uint64_t hostNowNs()
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
#endif

uint64_t RenderEncoder::drawUnits(uint32_t instances) const
{
    if (__builtin_expect(instances == 1 && emitted_->samplePasses == 1, 1))
        return drawPixels_;
    return laneWork(laneWork(drawPixels_, instances), emitted_->samplePasses);
}

BandGrid RenderEncoder::drawBands(uint32_t vertices, uint32_t instances, uint64_t units) const
{
    if (dev_->compositorClass())
        return {};
    const Pipeline &pl = *emitted_;
    const uint64_t budget = dev_->bandBudgetNs();
    if (!budget || pl.vertexStores)
        return {};
    const bool hasProgress = dev_->channelProgressVa() != 0;
    if (!hasProgress && cb_->bands >= kBandsPerCommandBuffer)
        return {};
    const uint32_t rows = drawBox_.empty() ? 0 : drawBox_.y1 - drawBox_.y0;
    const uint32_t cols = drawBox_.empty() ? 0 : drawBox_.x1 - drawBox_.x0;
    const BandDraw d = buildBandDraw(pl.bandRate, units, pl.fragmentInstructions, vertices, instances,
                                     pl.vertexInstructions, rows, cols, pl.writesMemory[1],
                                     pl.storageBits != 0 || pl.readBits != 0, samples_, !SWITCH_METAL_DIAGNOSTICS);
    const uint32_t maxBands = hasProgress ? kMaxTileBands : kMaxBands;
    const uint32_t left = hasProgress ? kMaxTileBands : kBandsPerCommandBuffer - cb_->bands;
    const BandGrid grid = bandGrid(d, budget, left, maxBands);
#if SWITCH_METAL_DIAGNOSTICS
    const uint32_t total = grid.total();
    const uint32_t probed = probeBands(pl.bandRate, units, total, passDraws_ == 1);
    if (probed == total)
        return grid;
    return bandGridFor(d, probed, left, maxBands);
#else
    return grid;
#endif
}

// The pass's first draw, the one a pass of one draw measures at its end (measurePass): the render server is never banded,
// so its draws teach nothing
void RenderEncoder::noteCandidate(uint64_t units, uint32_t bands)
{
    if (passDraws_ != 1 || dev_->compositorClass())
        return;
    coldDirty_ |= kColdCandidate;
    candidate_ = {&emitted_->bandRate,
                  units,
                  0,
                  0,
                  emitted_->rec ? emitted_->rec->keyHash : 0,
                  emitted_->fragmentInstructions,
                  bands};
}

#if SWITCH_METAL_DIAGNOSTICS
void RenderEncoder::notePrice(uint64_t units, BandGrid, uint32_t) const
{
    const Pipeline &pl = *emitted_;
    if (units < kMeasureUnits || dev_->compositorClass() || pl.vertexStores)
        return;
    const bool learned = pl.bandRate.psPerUnit.load(std::memory_order_relaxed) != 0;
    (learned ? cb_->counts_.pricedLearned : cb_->counts_.pricedStatic)++;
}

// At the pass's end, `drained` where its draws' writes are out of the tiled cache: whether its one draw is measured, its
// stamps' slot taken. Release builds emit no PTIMER stamps and instead rely on static heuristics + lazy host timing.
bool RenderEncoder::measurePass(bool drained)
{
    if (!drained || passDraws_ != 1 || !candidate_.rate || cb_->timings.size() >= kMeasuredPerCommandBuffer ||
        !measure(*candidate_.rate, candidate_.units))
        return false;
    noteProbeBands(*candidate_.rate, candidate_.bands);
    const uint32_t n = dev_->drawStamps_++;
    candidate_.slot = n % kDrawStampSlots;
    candidate_.payload = n + 1 ? n + 1 : 1;
    cb_->timings.push_back(candidate_);
    return true;
}
#endif

#if !SWITCH_METAL_DIAGNOSTICS
void RenderEncoder::noteReleaseDraw(uint64_t units, uint32_t bands)
{
    if (units < kMeasureUnits)
        return;
    const Pipeline &pl = *emitted_;
    const uint32_t b = std::max<uint32_t>(bands, 1u);
    const uint64_t staticNs =
        std::max(workNs(laneWork(units, std::min(pl.fragmentInstructions, kMaxStaticInstructions))),
                 releaseMemoryFloorNs(units, pl.writesMemory[1], pl.storageBits != 0 || pl.readBits != 0, samples_));
    if (!cb_->releaseRate_) {
        cb_->releaseRate_ = &pl.bandRate;
        cb_->releaseUnits_ = units;
        cb_->releaseBands_ = b;
        return;
    }
    if (cb_->releaseRate_ == &pl.bandRate) {
        cb_->releaseUnits_ += units;
        cb_->releaseBands_ += b;
        return;
    }
    const bool newUnmeasured = !measuredOnce(pl.bandRate);
    const bool curMeasured = measuredOnce(*cb_->releaseRate_);
    if (newUnmeasured && curMeasured) {
        cb_->releaseOtherKnownNs_ += estimatedNs(*cb_->releaseRate_, cb_->releaseUnits_, 0);
        cb_->releaseRate_ = &pl.bandRate;
        cb_->releaseUnits_ = units;
        cb_->releaseBands_ = b;
        return;
    }
    if (!newUnmeasured) {
        cb_->releaseOtherKnownNs_ += estimatedNs(pl.bandRate, units, staticNs);
        return;
    }
    cb_->releaseAmbiguous_ = true;
}
#endif

void RenderEncoder::emitDraw(bool indexed, uint32_t first, uint32_t count, uint32_t instances, uint32_t root,
                             uint32_t baseInstance)
{
    const auto words = [&](Push &p) {
        mme::draw(p, params_, indexed, first, count, instances, root, baseInstance);
    };
    const uint64_t units = drawUnits(instances);
    const BandGrid grid = drawBands(count, instances, units);
    const uint32_t bands = grid.total();
    SWITCH_METAL_DIAGNOSTIC(notePrice(units, grid, instances));
#if !SWITCH_METAL_DIAGNOSTICS
    if (!dev_->compositorClass())
        noteReleaseDraw(units, bands);
#endif
    if (bands < 2) {
        noteCandidate(units, bands);
        if (p_.room() < kBandWords)
            reserve();
        words(p_);
        finishDraw(count, instances);
        return;
    }
    const PixelBox area = {sc_[0], sc_[1], sc_[0] + sc_[2], sc_[1] + sc_[3]};
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (dev_->probeMacroBands.load(std::memory_order_relaxed) && !indexed && instances == 1 && rot_.turn == 0 &&
        grid.cols == 1 && area.y1 > area.y0) {
        noteCandidate(units, bands);
        if (p_.room() < mme::kBandDrawMaxWords)
            reserve();
        mme::bandDraw(p_, params_, bands, first, count, root, baseInstance, uint16_t(area.x0), uint16_t(area.x1),
                      uint16_t(area.y0), uint16_t(area.y1));
        cb_->bands += bands;
        SWITCH_METAL_DIAGNOSTIC(if (cb_->drawTimes_) timeDraw(count, instances, false));
        SWITCH_METAL_DIAGNOSTIC(cb_->counts_.bandedDraws++; cb_->counts_.bands += bands);
        return;
    }
#endif
    const uint64_t progressVa = dev_->channelProgressVa();
    if (cb_->batchWork_.operations) {
        if (progressVa) {
            if (p_.room() < kProgressReleaseWords)
                reserve();
            emitProgressRelease(p_, progressVa, dev_->nextProgressSeq());
            cb_->batchWork_ = {};
        } else {
            cutBatch();
        }
    }
    bool selfMeasured = false;
    DrawTiming selfTiming;
#if SWITCH_METAL_DIAGNOSTICS
    if (!dev_->compositorClass() && cb_->timings.size() < kMeasuredPerCommandBuffer &&
        measure(emitted_->bandRate, units)) {
        noteProbeBands(emitted_->bandRate, bands);
        selfMeasured = true;
        const uint32_t n = dev_->drawStamps_++;
        selfTiming = {&emitted_->bandRate,
                      units,
                      n % kDrawStampSlots,
                      n + 1 ? n + 1 : 1,
                      emitted_->rec ? emitted_->rec->keyHash : 0,
                      emitted_->fragmentInstructions,
                      bands};
        cb_->timings.push_back(selfTiming);
        if (p_.room() < kDrawStampWords)
            reserve();
        emitDrawStamp(p_, dev_->stamps_.va, selfTiming.slot, false, selfTiming.payload);
    }
#endif
    uint32_t bandIndex = 0;
    const uint32_t perBandRoom = kBandWords + kDrawStampWords + kProgressReleaseWords;
    emitBandGrid(
        p_, rot_, area, drawBox_, grid,
        [&] {
            if (p_.room() < perBandRoom)
                reserve();
        },
        words,
        [&] {
            if (progressVa)
                emitProgressRelease(p_, progressVa, dev_->nextProgressSeq());
            else
                cutBatch();
            if (selfMeasured && ++bandIndex == bands) {
                if (p_.room() < kDrawStampWords)
                    reserve();
                emitDrawStamp(p_, dev_->stamps_.va, selfTiming.slot, true, selfTiming.payload);
            }
        });
    if (progressVa)
        cb_->batchWork_ = {};
    cb_->bands += bands;
    SWITCH_METAL_DIAGNOSTIC(if (cb_->drawTimes_) timeDraw(count, instances, false));
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.bandedDraws++; cb_->counts_.bands += bands);
}

void Device::noteCommittedTimings(std::vector<DrawTiming> &timings)
{
#if SWITCH_METAL_DIAGNOSTICS
    if (timings.empty())
        return;
    committedTimings_.insert(committedTimings_.end(), timings.begin(), timings.end());
    timings.clear();
#else
    timings.clear();
    if (!releasePending_.rate && cb_.releaseRate_ && (!cb_.releaseAmbiguous_ || !measuredOnce(*cb_.releaseRate_))) {
        releasePending_ = {cb_.releaseRate_, cb_.releaseUnits_, cb_.releaseBands_,       lastSubmitted(),
                           cb_.stamp,        hostNowNs(),       cb_.releaseOtherKnownNs_};
    }
    cb_.releaseRate_ = nullptr;
    cb_.releaseUnits_ = 0;
    cb_.releaseBands_ = 0;
    cb_.releaseOtherKnownNs_ = 0;
    cb_.releaseAmbiguous_ = false;
#endif
}

// Each command buffer's begin calls this, on the thread its commit handed the measured draws over on: the one thread that
// encodes at a time, which alone takes stamp slots, so the list has one owner and no completion thread reads it. Each
// committed measured draw whose two stamps the GPU wrote teaches its state, one whose slot a later draw took is dropped,
// the rest wait for a later begin.
void Device::learnCompleted()
{
#if SWITCH_METAL_DIAGNOSTICS
    if (committedTimings_.empty())
        return;
    const uint32_t taken = drawStamps_;
    size_t kept = 0;
    for (const DrawTiming &t : committedTimings_) {
        const auto *slot = reinterpret_cast<const volatile StampSlot *>(stamps_.cpu + drawStampOffset(t.slot, false));
        uint64_t ns = 0;
        if (stampedNanoseconds(*slot, t.payload, ns)) {
            learn(*t.rate, ns, t.units, t.bands);
            SWITCH_METAL_DIAGNOSTIC(stats.learnedDraws++);
            continue;
        }
        if (taken - (t.payload - 1) <= kDrawStampSlots)
            committedTimings_[kept++] = t;
    }
    committedTimings_.resize(kept);
#else
    if (!releasePending_.rate || !releasePending_.seq || !done(releasePending_.seq))
        return;
    const uint64_t now = hostNowNs();
    uint64_t elapsed = 0;
    if (!gpuNanoseconds(releasePending_.stamp, elapsed))
        elapsed = now > releasePending_.submitNs ? now - releasePending_.submitNs : 0;
    const bool alreadyMeasured = measuredOnce(*releasePending_.rate);
    if (shouldLearnReleaseSample(alreadyMeasured, elapsed, now, releaseLastCheckNs_)) {
        const uint64_t adjusted =
            elapsed > releasePending_.otherKnownNs ? elapsed - releasePending_.otherKnownNs : 1ull;
        learn(*releasePending_.rate, adjusted, releasePending_.units, releasePending_.bands);
        releaseLastCheckNs_ = now;
    }
    releasePending_ = {};
#endif
}

}  // namespace gm20b
