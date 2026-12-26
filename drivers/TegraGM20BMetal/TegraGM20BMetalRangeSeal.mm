// SPDX-License-Identifier: MIT
// The range encode's encoders as they end, the stand-in stores after them (the resolves: TegraGM20BMetalRangeResolve.mm), and the
// range's commit
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalPassErrors.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalSplitPlan.h"
#import "TegraGM20BMetalTargetViews.h"
#include "plain_rows.h"
#include "ycbcr_load.h"
#include "xr_pools.h"

#include <algorithm>

// The pass's backings of its YCbCr targets' stand-ins, read before the resolve passes take the encoder over, then the
// stand-ins stored into the planes
void SwitchMetalRangeEncode::standInBackings()
{
    backings_ = {};
    for (const auto &[t, j] : standInStores_)
        if (t->_raw.ycbcrStore && re_)
            backings_[j] = re_->target(j);
}

bool SwitchMetalRangeEncode::storeStandIns()
{
    for (const auto &[t, j] : standInStores_) {
        if (!t->_raw.ycbcrStore) {
            if (standInPass(t, j, true))
                return false;
            continue;
        }
        if (!backings_[j]) {
            constexpr const char *kNoBacking = "a YCbCr texture's pass left no stand-in backing";
            gm20bPassWorkFails(cb_, ahead_, kNoBacking, MTLCommandBufferErrorInternal);
            return fail(PredEncPlanarRT, kNoBacking, j);
        }
        const gm20b::PassReach *reach = loadedTargets_ >> j & 1 ? &loadedReach_ : nullptr;
        if (const int failed = storeYcbcrPlanes(rc_, t->_raw, *backings_[j], why_, reach)) {
            if (failed == 2) {
                gm20bOwnDrawFails(cb_, ahead_, *why_, rc_->refusal);
                return refused();
            }
            gm20bPassWorkFails(cb_, ahead_, *why_, MTLCommandBufferErrorOutOfMemory);
            return fail(PredEncPlanarRT, *why_, j);
        }
        planesWritten_.push_back(t);
    }
    standInStores_.clear();
    loadedTargets_ = 0;
    return true;
}

bool SwitchMetalRangeEncode::storeOverlappingPlanes()
{
    // a pass that loads its planes and draws nothing stores nothing (an M4 Max over planes it reads and stores at other
    // rows: m2v-textures12 probes/f2/targets-full.txt #168, #169)
    for (SwitchMetalTexture *t : overlapStores_) {
        const bool loaded = std::find(overlapLoaded_.begin(), overlapLoaded_.end(), t) != overlapLoaded_.end();
        if (!passDrew_ && loaded)
            continue;
        int failed = 0;
        if (t->_raw.xrPlanes) {
            failed = gm20b::storeXrPlaneRows(*d_, *rc_, t->_raw, !passDrew_, why_);
        } else {
            const gm20b::TurnMask mask =
                loaded && loadedReach_.mask ? gm20b::ycbcrStoreMask(t->_raw, loadedReach_) : gm20b::TurnMask{};
            failed = gm20b::storePlainRows(*d_, *rc_, t->_raw, mask.mask ? &mask : nullptr, why_);
        }
        if (failed) {
            if (failed == 2) {
                gm20bOwnDrawFails(cb_, ahead_, *why_, rc_->refusal);
                return refused();
            }
            gm20bPassWorkFails(cb_, ahead_, *why_, MTLCommandBufferErrorInternal);
            return fail(PredEncPlanarRT, *why_);
        }
    }
    overlapStores_.clear();
    overlapLoaded_.clear();
    return true;
}

// A pass fused into the open one (beginPass's continuing_) draws on the targets that one's begin laid out: the colours
// its draws bind as storage are taken where that layout holds them (gm20b::RenderEncoder::takeStorage)
static bool storageLaidOut(SwitchMetalCommandBuffer *cb, gm20b::RenderEncoder &open, size_t next, bool own)
{
    SwitchMetalPassStorageMasks b;
    passStorageMasks(cb, next, b, own);
    if (!open.mayFetch() && b.mayFetch)
        return false;
    return !b.storageMask || open.takeStorage(b.storageMask, b.arrayedStorageMask);
}

bool SwitchMetalRangeEncode::endEncoder(size_t at)
{
    SwitchMetalCommandBuffer *cb = cb_;
    const bool own = !ahead_;
    if (re_)
        re_->finishVisibility();
    // encoded ahead, the fresh textures the next encoder uses first are written between the two, so it fuses with none;
    // what follows an end there and begins no encoder was recorded on the ended one, which its commit moves inside it
    // An event the range goes on across (crossesEvent) is neither: nothing fuses over it, and the encoder after it
    // claims its fresh textures as it is entered.
    bool fresh = false;
    if (!whole_ && at + 1 < to_) {
        const Op next = cb->_plan.operation(at + 1).op;
        if (next != OpSignalEvent && next != OpWaitEvent) {
            if (!SwitchMetalCommandPlan::isEncoderBegin(next)) {
                rc_->abandon();
                abandoned_ = true;
                return stop(VetoOps);
            }
            freshAt_ = at + 1;
            fresh = firstContents_->claim(cb, at + 1, cb->_plan.encoderEnd(at + 1));
        }
    }
    if (re_ && !fresh && at + 1 < to_ &&
        (own ? cb->_plan.ownOperation(at + 1).op : cb->_plan.operation(at + 1).op) == OpRender) {
        if (gm20bContinuesPass(cb, at + 1)) {
            continuing_ = true;
            return true;
        }
        const auto &openHeader = own ? cb->_plan.ownBegin(renderBegin_) : cb->_plan.begin(renderBegin_);
        const auto &nextHeader = own ? cb->_plan.ownBegin(at + 1) : cb->_plan.begin(at + 1);
        const SwitchMetalPass &openPass = own ? cb->_passes.own(openHeader.pass) : cb->_passes[openHeader.pass];
        const SwitchMetalPass &nextPass = own ? cb->_passes.own(nextHeader.pass) : cb->_passes[nextHeader.pass];
        if (!re_->turned() && openPass.colorMask == nextPass.colorMask && openPass.depth == nextPass.depth &&
            (!(openPass.colorMask & 1u) || openPass.color[0].texture == nextPass.color[0].texture)) {
            const bool coalesceClears = !(ahead_ && at + 1 >= gm20bAheadStepUntil()) &&
                                        isClearOnlyPassHeader(openHeader) && isClearOnlyPassHeader(nextHeader);
            if (canFusePassHeaders(openPass, nextPass, coalesceClears) && !gm20bGroupedPass(cb, renderBegin_, to_) &&
                !gm20bGroupedPass(cb, at + 1, to_) && !counters_->at(at) && !counters_->at(at + 1)) {
                // the next pass's facts are the next boundary's first pass's
                const gm20b::FusionPass first =
                    fusedAt_ == renderBegin_ ? fused_ : fusionPass(cb, renderBegin_, own, &fresh_, &standInFresh_);
                fused_ = fusionPass(cb, at + 1, own, &fresh_, &standInFresh_);
                fusedAt_ = at + 1;
                if (gm20b::canFusePasses(first, fused_) && fusionTestedLaidOut(cb, renderBegin_, at + 1, own) &&
                    storageLaidOut(cb, *re_, at + 1, own)) {
                    continuing_ = true;
                    return true;
                }
            }
        }
    }
    if (!endEncoders())
        return false;
    if (fresh) {
        const auto savedSeg = rc_->heldSegment();
        firstContents_->written(*rc_);
        rc_->restoreHeldSegment(savedSeg);
    }
    counters_->ended(at);
    if (ahead_)
        ++aheadEndedEncoders_;
    re_ = nullptr;
    be_ = nullptr;
    return true;
}

// The open encoders ended at an encoder's end
bool SwitchMetalRangeEncode::endEncoders()
{
    return closeEncoders();
}

// The open encoders ended, their resolves and stand-ins after them
bool SwitchMetalRangeEncode::closeEncoders()
{
    const bool closing = re_ || be_ || ceActive_;
    passDrew_ = rc_->draws != passDraws_;
    if (re_)
        re_->end();
    if (!standInStores_.empty())
        standInBackings();
    if (re_ && (!resolves_.empty() || depthResolve_.into || stencilResolve_.into) && !resolvePasses())
        return false;
    if (be_)
        be_->end();
    if (ceActive_) {
        ce_.end();
        ceActive_ = false;
        if (__builtin_expect(encoderShadows_, 0)) {
            endKernelShadows();
        } else {
            if (__builtin_expect(!fresh_.empty(), 0))
                fresh_.clear();
            clearKernelShadows();
        }
    }
    if (re_ && turned_.active() && !turned_.end(*rc_, why_)) {
        gm20bPassWorkFails(cb_, ahead_, *why_, MTLCommandBufferErrorInternal);
        return fail(PredPassRotated, *why_);
    }
    if (closing && !encoderPlanarCurrent_.empty())
        encoderPlanarCurrent_.clear();
    if (!standInStores_.empty()) {
        if (!storeStandIns())
            return false;
    } else {
        loadedTargets_ = 0;
    }
    if (!overlapStores_.empty() && !storeOverlappingPlanes())
        return false;
    if (!formatStores_.empty() && !storeFormatTargets())
        return false;
    if (closing && !planarImagesCurrent_.empty() && encoder_ != SIZE_MAX) {
        const size_t encEnd = std::min(to_, cb_->_plan.encoderEnd(encoder_));
        planarImagesCurrent_.erase(
            std::remove_if(
                planarImagesCurrent_.begin(), planarImagesCurrent_.end(),
                [&](__unsafe_unretained SwitchMetalTexture *p) {
                    const bool storedHere = std::find(encoderPlanarCurrent_.begin(), encoderPlanarCurrent_.end(), p) !=
                                            encoderPlanarCurrent_.end();
                    bool invalidated = false;
                    cb_->_plan.forEachResource(
                        encoder_, encEnd, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                            if (!(use.access & gm20b::ResourceUse::Write))
                                return;
                            __unsafe_unretained SwitchMetalTexture *owner =
                                gm20bStorageOwner((__bridge SwitchMetalTexture *)use.object);
                            const bool sameSurface =
                                p->_surfaceWrites ? use.facts.surfaceWrites == p->_surfaceWrites : owner == p;
                            if (sameSurface && (!storedHere || owner != p))
                                invalidated = true;
                        });
                    return invalidated;
                }),
            planarImagesCurrent_.end());
    }
    if (!planeImages_.empty())
        planesBack();
    if (depth16Scratch_ && !depth16Back())
        return false;
    if ((!shadowsWritten_.empty() || !standInsWritten_.empty() || !planesImaged_.empty()) && !writtenBack())
        return false;
    return true;
}

void SwitchMetalRangeEncode::finishCommitted(size_t to, uint32_t seq, bool prefix)
{
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
#if SWITCH_METAL_PROF
    d_->stats.slotsCompared += stateCursor_.slotsCompared;
    d_->stats.slotsInTables += stateCursor_.slotsInTables;
#endif
    for (const Conversion &c : converted_) {
        c.t->_imageSeed = c.seed;
        c.t->_imageWrites = c.writes;
        c.t->_imageNativeGeneration = c.nativeGeneration;
        c.t->_imageCurrent = true;
    }
    const SwitchMetalCommandPlan &plan = cb->_plan;
    const auto forEachCommittedTex = [&](auto &&visit) {
        if (!prefix) {
            plan.forEachResource(from_, to, SwitchMetalResourceKind::Texture, visit);
            return;
        }
        for (size_t at = from_; at < to;) {
            const Op op = plan.operation(at).op;
            if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
                ++at;
                continue;
            }
            const size_t end = std::min(plan.encoderEnd(at), to);
            if (end <= at)
                break;
            plan.forEachResource(at, end, SwitchMetalResourceKind::Texture, visit);
            at = end;
        }
    };
    if (prefix) {
        for (size_t at = from_; at < to;) {
            const Op op = plan.operation(at).op;
            if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
                ++at;
                continue;
            }
            const size_t end = std::min(plan.encoderEnd(at), to);
            if (end <= at)
                break;
            noteSurfaceWrites(cb, at, end);
            at = end;
        }
    } else {
        noteSurfaceWrites(cb, from_, to);
    }
    for (__unsafe_unretained SwitchMetalTexture *t : planesWritten_)
        t->_imageCurrent = false;
    for (__unsafe_unretained SwitchMetalTexture *t : planarImagesCurrent_) {
        if (!t->_surface || std::find(planesWritten_.begin(), planesWritten_.end(), t) != planesWritten_.end()) {
            t->_imageCurrent = false;
            continue;
        }
        t->_imageSeed = IOSurfaceGetSeed(t->_surface);
        t->_imageWrites = surfaceWrites(t->_surfaceWrites);
        const gm20b::Texture *luma = rc->readTexture(t->_raw.luma);
        t->_imageNativeGeneration = luma ? luma->nativeGeneration : 0;
        t->_imageCurrent = true;
    }
    {
        const bool needWrittenTargets = !fresh_.empty() || !standInFresh_.empty();
        std::vector<std::pair<void *, __unsafe_unretained SwitchMetalTexture *>> writtenTargets;
        forEachCommittedTex([&](const SwitchMetalRangeResource &use) {
            if (!(use.access & gm20b::ResourceUse::Write))
                return;
            __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
            __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(t);
            const bool memoBypassed = !memoBypassedTargets_.empty() &&
                                      std::find(memoBypassedTargets_.begin(), memoBypassedTargets_.end(), owner) !=
                                          memoBypassedTargets_.end() &&
                                      !ownerReallyWritten(owner);
            if (!memoBypassed) {
                __atomic_add_fetch(&owner->_ownerWriteGen, uint64_t(1), __ATOMIC_RELEASE);
                owner->_raw.noteWrite();
                if (__builtin_expect(owner->_inBackdropMemo.load(std::memory_order_acquire), 0)) {
                    gm20bBackdropMemoInvalidateTexture(owner->_identity);
                    if (cb->_queue) {
                        for (uint32_t s = 0; s < gm20b::kBackdropMemoSlots; ++s)
                            if (cb->_queue->_backdropMemoCopies[s] == owner)
                                cb->_queue->_backdropMemoCopies[s] = nil;
                    }
                }
            }
            if (__builtin_expect(__atomic_load_n(&t->_shadowCurrent, __ATOMIC_RELAXED), 0))
                __atomic_store_n(&t->_shadowCurrent, false, __ATOMIC_RELEASE);
            if (__builtin_expect(__atomic_load_n(&owner->_shadowCurrent, __ATOMIC_RELAXED), 0))
                __atomic_store_n(&owner->_shadowCurrent, false, __ATOMIC_RELEASE);
            if (__builtin_expect(__atomic_load_n(&t->_standInCurrent, __ATOMIC_RELAXED), 0))
                __atomic_store_n(&t->_standInCurrent, false, __ATOMIC_RELEASE);
            if (__builtin_expect(__atomic_load_n(&owner->_standInCurrent, __ATOMIC_RELAXED), 0))
                __atomic_store_n(&owner->_standInCurrent, false, __ATOMIC_RELEASE);
            if (needWrittenTargets) {
                void *key = owner->_surfaceWrites ? static_cast<void *>(owner->_surfaceWrites) : (__bridge void *)owner;
                writtenTargets.emplace_back(key, t);
            }
        });
        if (writtenTargets.size() > 1) {
            std::sort(writtenTargets.begin(), writtenTargets.end(), [](const auto &a, const auto &b) {
                return uintptr_t(a.first) < uintptr_t(b.first);
            });
            size_t out = 0;
            for (size_t i = 0; i < writtenTargets.size(); ++i) {
                if (out && writtenTargets[out - 1].first == writtenTargets[i].first) {
                    if (writtenTargets[out - 1].second != writtenTargets[i].second)
                        writtenTargets[out - 1].second = nil;
                } else {
                    writtenTargets[out++] = writtenTargets[i];
                }
            }
            writtenTargets.resize(out);
        }
        const auto aliasedWrite = [&](__unsafe_unretained SwitchMetalTexture *owner,
                                      __unsafe_unretained SwitchMetalTexture *self) {
            if (writtenTargets.empty())
                return false;
            void *key = owner->_surfaceWrites ? static_cast<void *>(owner->_surfaceWrites) : (__bridge void *)owner;
            const auto it =
                std::lower_bound(writtenTargets.begin(), writtenTargets.end(), key, [](const auto &entry, void *k) {
                    return uintptr_t(entry.first) < uintptr_t(k);
                });
            return it != writtenTargets.end() && it->first == key && (!it->second || it->second != self);
        };
        const auto nativeGen = [&](__unsafe_unretained SwitchMetalTexture *owner, bool xrPlanes) -> uint64_t {
            if (xrPlanes) {
                const gm20b::Texture *l = rc->readTexture(owner->_raw.luma);
                const gm20b::Texture *c = rc->readTexture(owner->_raw.chroma);
                const uint64_t lg = l ? l->nativeGeneration : 0;
                const uint64_t cg = c ? c->nativeGeneration : 0;
                return lg ^ (cg * 0x9e3779b97f4a7c15ull);
            }
            const gm20b::Texture *r = rc->readTexture(&owner->_raw);
            return r ? r->nativeGeneration : 0;
        };
        for (__unsafe_unretained SwitchMetalTexture *t : fresh_) {
            const gm20b::Texture &x = t->_raw;
            if (x.surfaceView || x.texelRows || t->_kind == SwitchMetalTextureBuffer)
                continue;
            if (!gm20b::xrPlanesPooled(x) && !x.sampled)
                continue;
            const bool eligible =
                t->_surface != nullptr || (t->_descriptor.storageMode == MTLStorageModePrivate && !t->_buffer &&
                                           !t->_heap && !t->_aliasable.load(std::memory_order_acquire));
            if (!eligible || aliasedWrite(t, t))
                continue;
            t->_shadowChannelGen = generation_;
            t->_shadowSeed = t->_surface ? IOSurfaceGetSeed(t->_surface) : 0;
            t->_shadowWrites = t->_surface ? surfaceWrites(t->_surfaceWrites) : t->_ownerWriteGen;
            t->_shadowNativeGen = nativeGen(t, gm20b::xrPlanesPooled(x));
            __atomic_store_n(&t->_shadowCurrent, true, __ATOMIC_RELEASE);
        }
        if (!standInFresh_.empty()) {
            forEachCommittedTex([&](const SwitchMetalRangeResource &use) {
                if (!(use.access & gm20b::ResourceUse::Sample))
                    return;
                __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(t);
                if (!holder->_raw.standIn || !standInFresh_.count(holder))
                    return;
                __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
                const gm20b::Texture &x = holder->_raw;
                if (x.type == gm20b::fx::kTexOneDBuffer || x.texelRows || owner->_buffer)
                    return;
                const gm20b::Texture &ox = owner->_raw;
                const bool eligible = owner->_surface != nullptr
                                          ? (ox.converted() || ox.standIn || ox.sampled || gm20b::xrPlanesPooled(ox))
                                          : (owner->_descriptor.storageMode == MTLStorageModePrivate && !owner->_heap &&
                                             !owner->_aliasable.load(std::memory_order_acquire));
                if (!eligible || aliasedWrite(owner, holder))
                    return;
                holder->_standInChannelGen = generation_;
                holder->_standInSeed = owner->_surface ? IOSurfaceGetSeed(owner->_surface) : 0;
                holder->_standInWrites = owner->_surface ? surfaceWrites(owner->_surfaceWrites) : owner->_ownerWriteGen;
                holder->_standInNativeGen = nativeGen(owner, owner->_raw.xrPlanes);
                __atomic_store_n(&holder->_standInCurrent, true, __ATOMIC_RELEASE);
            });
        }
    }
    if (__builtin_expect(!memoCopyOwners_.empty(), 0)) {
        for (SwitchMetalTexture *t : memoCopyOwners_)
            cb->_submitOwners.push_back(t);
        memoCopyOwners_.clear();
    }
    cb->_seqno = seq;
    cb->_channelGeneration = generation_;
    cb->_stamp = rc->stamp;
#if SWITCH_METAL_DIAGNOSTICS
    if (!cb->_firstStamp)
        cb->_firstStamp = rc->stamp;
#endif
    SWITCH_METAL_DIAGNOSTIC(if (levelPasses_) d_->stats.levelPasses.fetch_add(levelPasses_, std::memory_order_relaxed));
    SWITCH_METAL_DIAGNOSTIC(if (rc->draws) gRM->stats.draws.fetch_add(rc->draws, std::memory_order_relaxed));
    SWITCH_METAL_DIAGNOSTIC(if (rc->passes) gRM->stats.passes.fetch_add(rc->passes, std::memory_order_relaxed));
    SWITCH_METAL_DIAGNOSTIC(if (rc->blits) gRM->stats.copies.fetch_add(rc->blits, std::memory_order_relaxed));
}

bool SwitchMetalRangeEncode::sealPrefix(size_t to)
{
    if (!prefixReadyToSeal(to))
        return false;
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
    to_ = to;
    sealed_ = true;
    encoder_ = SIZE_MAX;
    rc->quietEnd = true;
    uint32_t seq = 0;
    const bool prefixCommitted = rc->commit(seq);
    cb->_rangeQuiet = rc->quietEnd;
    cb->_rangeHeld = false;
    if (!prefixCommitted) {
        sealed_ = false;
        if (rc->nativeError == kIOReturnNotReady)
            rc->invalidateNativeReads();
        rc->abandon();
        abandoned_ = true;
        return false;
    }
    firstContents_->submitted(cb);
    if (rc->skips)
        skip(cb, refusalPred(rc->skipped.id), rc->skipped.a, uint64_t(rc->skipped.b) | uint64_t(rc->skipped.c) << 32,
             "a draw Apple's driver draws nothing defined for: skipped", rc->skips);
    finishCommitted(to, seq, true);
    commitPendingBackdropMemos(to);
    cb->_rangeLoopStamp = 0;
    return true;
}

bool SwitchMetalRangeEncode::seal(size_t to)
{
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
    to_ = to;
    sealed_ = true;
    SWITCH_METAL_ENCODE_SPAN(Tail);
    if (!closeEncoders())
        return false;
    encoder_ = SIZE_MAX;
    uint32_t seq = 0;
    for (SwitchMetalSharedEventWait &w : vicWaits_)
        cb->_sharedEventWaits.push_back(std::move(w));
    vicWaits_.clear();
    prepareSharedEvents(cb, rc);
    gm20bNameResidencySets(cb, rc);
    rc->quietEnd = cb->_rangeQuiet;
    const bool lastRange = cb->_segNext + 1 == cb->_segs.size() && cb->_promised.load(std::memory_order_acquire);
    if (lastRange) {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        cb->_promisesTaken = true;
        rc->promises = cb->_promises;
    }
    carryZcull(to);
#if SWITCH_METAL_DIAGNOSTICS
    splitCaptureCommitted(*rc);
#endif
    const bool committed = rc->commit(seq);
    cb->_rangeQuiet = rc->quietEnd;
    if (!committed) {
        if (rc->admissionBlocked) {
            SwitchMetalQueue *queue = cb->_queue;
            int armed = KERN_SUCCESS;
            cb->_resourceReady = rc->resourceReadiness(
                [queue] {
                    wakeSubmit((__bridge void *)queue);
                },
                armed);
            if (!cb->_resourceReady) {
                std::lock_guard<gm20b::UnfairMutex> lock(cb->_lock);
                cb->_segError = [NSError
                    errorWithDomain:MTLCommandBufferErrorDomain
                               code:MTLCommandBufferErrorInternal
                           userInfo:@{
                               NSLocalizedDescriptionKey : @"Resource readiness notification could not be armed"
                           }];
            }
            if (cb->_resourceReady)
                rc->abandonForRetry();
            else
                rc->abandon();
            return false;
        }
        // its promises were given up at the holder's bound before this keep: it fails as one held past it
        if (rc->kernelResult == kIOReturnTimeout && !rc->promises.empty()) {
            heldTooLong(cb, 0, 0);
            rc->abandon();
            return false;
        }
        if (!rc->setRefused.empty() && !rc->partial) {
            failCommandBuffer(cb, [NSString stringWithUTF8String:rc->setRefused.c_str()]);
            rc->abandon();
            return false;
        }
        // A view the kernel found stale stays stale for every later command buffer, and one whose seed did not move (another
        // process's GPU write of its surface) would be refused again
        if (rc->nativeError == kIOReturnNotReady)
            rc->invalidateNativeReads();
        char reason[192];
        rc->describeRefusal(reason, sizeof reason);
        if (rc->nativeError && !rc->partial)
            failCommandBuffer(
                cb,
                rc->nativeError == kIOReturnNotReady
                    ? @"A surface it reads changed while it was submitted"
                    : [NSString stringWithFormat:@"Native ownership or event dependency failed: %s", reason],
                MTLCommandBufferErrorInternal, PredEncKernel);
        // as Metal fails a command buffer its driver could not submit: nothing of it runs elsewhere
        if (!ahead_ && !rc->partial && !rc->nativeError)
            failCommandBuffer(
                cb, [NSString stringWithFormat:@"The GPU driver did not submit the command buffer: %s", reason],
                MTLCommandBufferErrorInternal);
        // a refusal after part of it ran: nothing of it may run again elsewhere
        if (!ahead_ && rc->partial)
            failCommandBuffer(cb,
                              [NSString stringWithFormat:@"The GPU driver ran part of the command buffer and the "
                                                         @"kernel refused the rest: %s",
                                                         reason],
                              MTLCommandBufferErrorInternal);
        return fail(PredEncKernel, "the kernel refused the submission",
                    uint32_t(rc->kernelResult ? rc->kernelResult : rc->nativeError), 0, reason);
    }
    firstContents_->submitted(cb);
    if (rc->skips)
        skip(cb, refusalPred(rc->skipped.id), rc->skipped.a, uint64_t(rc->skipped.b) | uint64_t(rc->skipped.c) << 32,
             "a draw Apple's driver draws nothing defined for: skipped", rc->skips);
    publishSharedEvents(cb);
    if (rc->promisesKept) {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        cb->_promises.clear();
    }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    cb->_probeTaken.add(rc->probeTaken());
#endif
    finishCommitted(to, seq, false);
    commitPendingBackdropMemos(to);
    cb->_rangeLoopStamp = rc->loopsLaid ? rc->stamp : 0;
    return true;
}
