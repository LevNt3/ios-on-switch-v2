// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalComputeState.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalSplitPlan.h"
#include "backdrop_memo.h"
#include "format_standin.h"
#include "glass_scale.h"

#include <algorithm>
#include <cstring>

namespace {

void *backdropOwnerWriteKey(__unsafe_unretained SwitchMetalTexture *owner)
{
    if (!owner)
        return nullptr;
    if (owner->_surfaceWrites)
        return static_cast<void *>(owner->_surfaceWrites);
    if (owner->_raw.import)
        return static_cast<void *>(owner->_raw.import);
    return (__bridge void *)owner;
}

uint64_t backdropNativeGen(gm20b::CommandBuffer *rc, __unsafe_unretained SwitchMetalTexture *owner)
{
    const gm20b::Texture *r = rc->readTexture(&owner->_raw);
    return r ? r->nativeGeneration : owner->_raw.nativeGeneration;
}

gm20b::BackdropSourceStamp backdropLiveStamp(gm20b::CommandBuffer *rc, __unsafe_unretained SwitchMetalTexture *owner)
{
    const uint64_t ownerGen = __atomic_load_n(&owner->_ownerWriteGen, __ATOMIC_ACQUIRE);
    const uint32_t seed = owner->_surface ? IOSurfaceGetSeed(owner->_surface) : 0u;
    return gm20b::makeBackdropSourceStamp(owner->_raw, owner->_identity, ownerGen, seed, backdropNativeGen(rc, owner));
}

bool backdropEligibleOwner(__unsafe_unretained SwitchMetalTexture *tex, __unsafe_unretained SwitchMetalTexture *&owner)
{
    if (!tex || !tex->_gm20bOk || tex->_raw.converted() || tex->_raw.standIn || tex->_raw.xrPlanes ||
        tex->_raw.sampled || tex->_raw.texelRows || tex->_raw.chain || tex->_raw.layers > 1 || tex->_raw.depth > 1 ||
        tex->_raw.samples > 1 || tex->_raw.rotation || tex->_props.shape.levels > 1 || tex->_viewLevels.location ||
        tex->_viewSlices.location)
        return false;
    for (uint32_t i = 0; i < 4; ++i)
        if (tex->_raw.swizzle[i] != gm20b::kIdentitySwizzle[i])
            return false;
    owner = gm20bStorageOwner(tex);
    return owner && owner->_identity && owner->_raw.va && tex->_raw.va == owner->_raw.va &&
           tex->_raw.width == owner->_raw.width && tex->_raw.height == owner->_raw.height &&
           tex->_raw.format == owner->_raw.format;
}

bool backdropMemoOwnerEligible(__unsafe_unretained SwitchMetalTexture *tex,
                               __unsafe_unretained SwitchMetalTexture *&owner)
{
    return backdropEligibleOwner(tex, owner) && !owner->_buffer && !owner->_aliasable.load(std::memory_order_acquire);
}

bool backdropMemoRenderTargetEligible(__unsafe_unretained SwitchMetalTexture *tex,
                                      __unsafe_unretained SwitchMetalTexture *&owner)
{
    if (!backdropMemoOwnerEligible(tex, owner))
        return false;
    const gm20b::Texture &raw = owner->_raw;
    if (raw.type != gm20b::fx::kTexTwoD || !raw.renderable || raw.nativePlane != ~0u || raw.planar || raw.ycbcr ||
        raw.luma || raw.chroma || raw.volatileState || raw.purged || raw.memoryless || owner->_levelsOwner)
        return false;
    return raw.format == 80 || raw.format == 70 || raw.format == 115 || raw.format == 81 || raw.format == 71 ||
           !gm20b::formatStandIn(raw.format);
}

template <size_t N>
void *snapshotObjectAt(const gm20b::ObjectSnapshots<N> &table, uint32_t index, uint32_t slot, bool own)
{
    constexpr size_t K = N <= 32 ? 4 : 8;
    const auto &entry = table.entriesData(own)[index];
    if (!gm20b::hasSlot(entry.bound, slot))
        return nullptr;
    return table.chunksData(own)[entry.header[slot / K]][slot % K];
}

void hashSamplerDesc(gm20b::BackdropUniformHasher &hasher, uint32_t tag, __unsafe_unretained SwitchMetalSampler *samp)
{
    if (!samp) {
        const uint32_t none = 0;
        hasher.feed(tag, &none, sizeof(none));
        return;
    }
    const gm20b::SamplerDesc &d = samp->_raw.desc;
    uint32_t lodMinBits = 0, lodMaxBits = 0;
    std::memcpy(&lodMinBits, &d.lodMin, sizeof(lodMinBits));
    std::memcpy(&lodMaxBits, &d.lodMax, sizeof(lodMaxBits));
    const uint32_t words[5] = {
        uint32_t(d.minFilter) | (uint32_t(d.magFilter) << 8) | (uint32_t(d.mipFilter) << 16) |
            (uint32_t(d.sAddress) << 24),
        uint32_t(d.tAddress) | (uint32_t(d.rAddress) << 8) | (uint32_t(d.maxAnisotropy) << 16) |
            (uint32_t(d.pixel ? 1u : 0u) << 24),
        uint32_t(d.compare) | (uint32_t(d.cubic ? 1u : 0u) << 8) | (uint32_t(d.border) << 16),
        lodMinBits,
        lodMaxBits,
    };
    hasher.feed(tag, words, sizeof(words));
}

bool resolveBytesBinding(const gm20b::BufferBinding &cur, const gm20b::Buffer *bytesChunks, size_t chunkCount,
                         const uint8_t *shadowData, size_t shadowSize, const uint8_t *&outPtr)
{
    if (cur.source != gm20b::BufferBinding::Source::Bytes)
        return false;
    if (!cur.length) {
        outPtr = nullptr;
        return true;
    }
    if (cur.shadow) {
        const size_t off = size_t(cur.shadow - 1u);
        if (!shadowData || off > shadowSize || cur.length > shadowSize - off)
            return false;
        outPtr = shadowData + off;
        return true;
    }
    if (!bytesChunks || cur.chunk >= chunkCount)
        return false;
    const gm20b::Buffer &chunk = bytesChunks[cur.chunk];
    if (!chunk.cpu || cur.offset > chunk.length || cur.length > chunk.length - cur.offset)
        return false;
    outPtr = chunk.cpu + cur.offset;
    return true;
}

bool aheadMemoLookupAllowed(__unsafe_unretained SwitchMetalCommandBuffer *cb, bool ahead)
{
    if (!ahead)
        return true;
    if (cb->_before && !cb->_before->_submittedAll.load(std::memory_order_acquire))
        return false;
    return !cb->_queue->_directActive.load(std::memory_order_acquire);
}

struct LiveCheckCtx {
    SwitchMetalRangeEncode *encode;
    gm20b::CommandBuffer *rc;
    __unsafe_unretained SwitchMetalQueue *queue;
    __unsafe_unretained SwitchMetalTexture *dstOwner;
};

bool renderPipelineMemoSafe(const gm20b::Pipeline *native, MTLLoadAction load)
{
    if (!native || !native->rec || !native->useMasksExact)
        return false;
    if (native->writtenSlots != 0 || native->xrSlots != 0 || native->useBufWrite[0] != 0 ||
        native->useBufWrite[1] != 0 || native->writesMemory[0] || native->writesMemory[1] || native->vertexStores)
        return false;
    if (native->storageBits != 0 || native->storageWriteBits != 0 || native->fetchBits != 0 || native->fragmentDepth ||
        native->stagesOff || native->heapSet || native->spill[0] || native->spill[1])
        return false;
    if (native->setSlot[2] != 0 || native->setSlot[3] != 0 || native->guestBases[0].word != 0 ||
        native->rec->controlWord != 0 || native->rec->amplificationMax > 1)
        return false;
    if (load == MTLLoadActionDontCare && native->readBits != 0)
        return false;
    for (uint32_t i = 0; i < native->entries.size(); ++i) {
        const gm20b::PackEntry &e = native->entries[i];
        if (e.kind == gm20b::EntryUbo) {
            if (e.stage < 1 || e.stage > 2 || e.slot >= 31)
                return false;
        } else if (e.kind == gm20b::EntryTexture || e.kind == gm20b::EntryTexture3d) {
            if (e.stage > 2 || e.slot >= 32)
                return false;
        } else if (e.kind == gm20b::EntrySamplerOnly) {
            if (e.stage > 2)
                return false;
        } else if (e.kind != gm20b::EntryColorTable) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool SwitchMetalRangeEncode::validateMemoCandidate(const gm20b::BackdropMemoResult &cand, void *rawCtx)
{
    const auto *c = static_cast<const LiveCheckCtx *>(rawCtx);
    if (cand.textureId == c->dstOwner->_identity)
        return !c->encode->ownerReallyWritten(c->dstOwner) &&
               !c->dstOwner->_aliasable.load(std::memory_order_acquire) && !c->dstOwner->_buffer &&
               cand.matchesLive(backdropLiveStamp(c->rc, c->dstOwner));
    for (uint32_t s = 0; s < gm20b::kBackdropMemoSlots; ++s) {
        __unsafe_unretained SwitchMetalTexture *copyTex = c->queue->_backdropMemoCopies[s];
        if (copyTex && copyTex->_identity == cand.textureId)
            return !c->encode->ownerReallyWritten(copyTex) && !copyTex->_aliasable.load(std::memory_order_acquire) &&
                   !copyTex->_buffer && cand.matchesLive(backdropLiveStamp(c->rc, copyTex));
    }
    return false;
}

void SwitchMetalRangeEncode::noteRealOwnerWrite(__unsafe_unretained SwitchMetalTexture *owner, size_t opAt)
{
    void *key = backdropOwnerWriteKey(owner);
    if (!key)
        return;
    for (RealOwnerWrite &w : realOwnerWrites_) {
        if (w.key == key) {
            if (opAt > w.lastOp)
                w.lastOp = opAt;
            return;
        }
    }
    realOwnerWrites_.push_back({key, opAt});
}

void SwitchMetalRangeEncode::noteRealEncoderTextureWrites(size_t encBegin, size_t encEnd)
{
    if (encEnd <= encBegin)
        return;
    cb_->_plan.forEachResource(encBegin, encEnd, SwitchMetalResourceKind::Texture,
                               [&](const SwitchMetalRangeResource &use) {
                                   if (!(use.access & gm20b::ResourceUse::Write) || !use.object)
                                       return;
                                   noteRealOwnerWrite(gm20bStorageOwner((__bridge SwitchMetalTexture *)use.object),
                                                      encBegin);
                               });
}

void SwitchMetalRangeEncode::noteRealOpTextureWrites(size_t at, bool own)
{
    static Class kTexClass = [SwitchMetalTexture class];
    cb_->_plan.forEachOpUse(at, own, [&](const gm20b::ResourceUse &use) {
        if (!use.object || !(use.access & gm20b::ResourceUse::Write))
            return;
        __unsafe_unretained id obj = (__bridge id)use.object;
        if (!gm20bIsClass(obj, kTexClass))
            return;
        noteRealOwnerWrite(gm20bStorageOwner((SwitchMetalTexture *)obj), at);
    });
}

bool SwitchMetalRangeEncode::ownerReallyWritten(__unsafe_unretained SwitchMetalTexture *owner) const
{
    void *key = backdropOwnerWriteKey(owner);
    if (!key)
        return false;
    for (const RealOwnerWrite &w : realOwnerWrites_)
        if (w.key == key)
            return true;
    return false;
}

bool SwitchMetalRangeEncode::ownerReallyWrittenAfter(size_t afterAt, __unsafe_unretained SwitchMetalTexture *owner) const
{
    void *key = backdropOwnerWriteKey(owner);
    if (!key)
        return false;
    for (const RealOwnerWrite &w : realOwnerWrites_)
        if (w.key == key)
            return w.lastOp > afterAt;
    return false;
}

void SwitchMetalRangeEncode::recordAheadMemoCheck(__unsafe_unretained SwitchMetalTexture *owner, size_t hitAt)
{
    if (!ahead_ || !owner)
        return;
    AheadMemoCheck c;
    c.tex = owner;
    c.ownerGen = __atomic_load_n(&owner->_ownerWriteGen, __ATOMIC_ACQUIRE);
    c.writeGen = owner->_raw.readWriteGeneration();
    c.importWriteGen = owner->_raw.import ? owner->_raw.import->readWriteGeneration() : 0;
    c.nativeGen = backdropNativeGen(rc_, owner);
    c.va = owner->_raw.va;
    c.surfaceSeed = owner->_surface ? IOSurfaceGetSeed(owner->_surface) : 0u;
    c.hitAt = hitAt;
    aheadMemoChecks_.push_back(c);
}

bool SwitchMetalRangeEncode::aheadMemoHitsCurrent() const
{
    for (const AheadMemoCheck &c : aheadMemoChecks_) {
        if (!c.tex || c.tex->_buffer || c.tex->_aliasable.load(std::memory_order_acquire))
            return false;
        if (c.tex->_raw.va != c.va)
            return false;
        if (__atomic_load_n(&c.tex->_ownerWriteGen, __ATOMIC_ACQUIRE) != c.ownerGen)
            return false;
        if ((c.tex->_surface ? IOSurfaceGetSeed(c.tex->_surface) : 0u) != c.surfaceSeed)
            return false;
        if (backdropNativeGen(rc_, c.tex) != c.nativeGen)
            return false;
        // Same-range GPU writes after hitAt bump _raw.writeGen during step(); external writes always bump _ownerWriteGen,
        // surfaceSeed, or nativeGen, which are already verified above.
        if (!ownerReallyWrittenAfter(c.hitAt, c.tex)) {
            if (c.tex->_raw.readWriteGeneration() != c.writeGen)
                return false;
            const uint64_t impGen = c.tex->_raw.import ? c.tex->_raw.import->readWriteGeneration() : 0;
            if (impGen != c.importWriteGen)
                return false;
        }
    }
    return true;
}

bool SwitchMetalRangeEncode::tryApplyBackdropMemoHit(const gm20b::BackdropMemoKey &key,
                                                     __unsafe_unretained SwitchMetalTexture *dstOwner,
                                                     __unsafe_unretained SwitchMetalTexture *const *srcOwners,
                                                     uint8_t nSrc, size_t at, bool reopenComputeAfterBlit)
{
    if (!aheadMemoLookupAllowed(cb_, ahead_))
        return false;
    LiveCheckCtx ctx{this, rc_, cb_->_queue, dstOwner};
    gm20b::BackdropMemoHit hit;
    if (!cb_->_queue->_backdropMemo.lookup(key, dstOwner->_identity, validateMemoCandidate, &ctx, hit))
        return false;
    if (hit.inPlace) {
        memoBypassedTargets_.push_back(dstOwner);
        if (ahead_) {
            for (uint8_t i = 0; i < nSrc; ++i)
                recordAheadMemoCheck(srcOwners[i], at);
            recordAheadMemoCheck(dstOwner, at);
        }
        return true;
    }
    SwitchMetalTexture *cached =
        hit.slot < gm20b::kBackdropMemoSlots ? cb_->_queue->_backdropMemoCopies[hit.slot] : nil;
    if (!cached || cached->_identity != hit.result.textureId || cached->_buffer ||
        cached->_aliasable.load(std::memory_order_acquire) || cached->_raw.format != dstOwner->_raw.format ||
        cached->_raw.width != dstOwner->_raw.width || cached->_raw.height != dstOwner->_raw.height)
        return false;
    if (reopenComputeAfterBlit) {
        ce_.end();
        ceActive_ = false;
    }
    gm20b::BlitEncoder *b = rc_->blit();
    const bool copied = b && b->copyTexels(cached->_raw, 0, 0, 0, dstOwner->_raw, 0, 0, 0, dstOwner->_raw.width,
                                           dstOwner->_raw.height);
    if (b)
        b->end();
    if (reopenComputeAfterBlit) {
        ce_.open(*rc_, *d_);
        ceActive_ = true;
        ce_.setSerial(serialCompute_);
        stateCursor_.reset();
    }
    if (!copied)
        return false;
    memoCopyOwners_.push_back(cached);
    noteRealOwnerWrite(dstOwner, at);
    if (ahead_) {
        for (uint8_t i = 0; i < nSrc; ++i)
            recordAheadMemoCheck(srcOwners[i], at);
        recordAheadMemoCheck(cached, at);
    }
    return true;
}

void SwitchMetalRangeEncode::recordPendingBackdropMemo(const gm20b::BackdropMemoKey &key,
                                                       __unsafe_unretained SwitchMetalTexture *dstOwner,
                                                       __unsafe_unretained SwitchMetalTexture *const *srcOwners,
                                                       uint8_t nSrc, size_t at)
{
    if (!key.valid())
        return;
    PendingBackdropMemo p;
    p.key = key;
    p.dst = dstOwner;
    p.sourceCount = nSrc;
    for (uint8_t i = 0; i < nSrc; ++i) {
        p.sources[i] = srcOwners[i];
        p.sourceOwnerGen[i] = __atomic_load_n(&srcOwners[i]->_ownerWriteGen, __ATOMIC_ACQUIRE);
        p.sourceNativeGen[i] = backdropNativeGen(rc_, srcOwners[i]);
        p.sourceSeed[i] = srcOwners[i]->_surface ? IOSurfaceGetSeed(srcOwners[i]->_surface) : 0u;
        p.sourceWrittenBefore[i] = ownerReallyWritten(srcOwners[i]);
    }
    p.at = at;
    pendingBackdropMemos_.push_back(p);
}

bool SwitchMetalRangeEncode::tryBackdropComputeFastPath(size_t at, const SwitchMetalPlanDispatch &dispatch,
                                                        const gm20b::ComputeKernelSet<gm20b::ComputeState> *kernels,
                                                        bool own)
{
    if (encoderShadows_ || dispatch.arguments || dispatch.stageInBuffer || !kernels || !kernels->count || !cb_->_queue)
        return false;
    const auto &plan = cb_->_plan;
    const auto &state = own ? plan.kernelStates.own(dispatch.state) : plan.kernelStates[dispatch.state];
    const auto &kstate = plan.kernel.valuesData(own)[state.state];
    __unsafe_unretained SwitchMetalComputeState *cs = (__bridge SwitchMetalComputeState *)kstate.pipeline;
    if (__builtin_expect(!cs || cs->_backdropKind == gm20b::BackdropPassKind::None, 1))
        return false;
    const gm20b::ComputeState *native = kernels->jobs[0] ? kernels->jobs[0]->value() : nullptr;
    if (!native || !native->rec || native->hasTableEntry || native->bufWriteMask != 0)
        return false;
    for (uint8_t r = 1; r < kernels->count; ++r) {
        const gm20b::ComputeState *other = kernels->jobs[r] ? kernels->jobs[r]->value() : nullptr;
        if (!other || !other->rec || other->hasTableEntry || other->bufWriteMask != 0 ||
            other->texWriteMask != native->texWriteMask || other->texReadMask != native->texReadMask ||
            other->bufReadMask != native->bufReadMask || other->sampSlotMask != native->sampSlotMask)
            return false;
    }
    const uint32_t writeMask = native->texWriteMask;
    const uint32_t readMask = native->texReadMask;
    if (__builtin_popcount(writeMask) != 1 || (writeMask & readMask) != 0)
        return false;
    const uint32_t srcCount = uint32_t(__builtin_popcount(readMask));
    if (srcCount == 0 || srcCount > gm20b::kBackdropMemoMaxSources)
        return false;

    const uint32_t dstSlot = uint32_t(__builtin_ctz(writeMask));
    if (dstSlot >= 31)
        return false;
    __unsafe_unretained SwitchMetalTexture *dstOwner = nil;
    if (!backdropEligibleOwner(
            (__bridge SwitchMetalTexture *)snapshotObjectAt(plan.kernelTextures, state.textures, dstSlot, own), dstOwner))
        return false;

    __unsafe_unretained SwitchMetalTexture *srcOwners[gm20b::kBackdropMemoMaxSources] = {};
    uint8_t nSrc = 0;
    bool memoEligible = !dstOwner->_buffer && !dstOwner->_aliasable.load(std::memory_order_acquire);
    for (uint32_t m = readMask; m; m &= m - 1) {
        const uint32_t slot = uint32_t(__builtin_ctz(m));
        if (slot >= 31)
            return false;
        __unsafe_unretained SwitchMetalTexture *owner = nil;
        if (!backdropEligibleOwner(
                (__bridge SwitchMetalTexture *)snapshotObjectAt(plan.kernelTextures, state.textures, slot, own), owner) ||
            owner == dstOwner)
            return false;
        if (owner->_buffer || owner->_aliasable.load(std::memory_order_acquire))
            memoEligible = false;
        srcOwners[nSrc++] = owner;
    }

    gm20b::BackdropUniformHasher hasher;
    bool uniformsExact = true;
    const uint8_t *uniform0Ptr = nullptr;
    size_t uniform0Len = 0;
    {
        const auto &bufEntries = plan.buffers[2].entriesData(own)[state.buffers];
        const auto *bufChunks = plan.buffers[2].chunksData(own);
        const gm20b::Buffer *bytesChunks = own ? cb_->_bytes.chunks.ownData() : cb_->_bytes.chunks.data();
        const size_t chunkCount = cb_->_bytes.chunks.size();
        const uint8_t *shadowData = own ? cb_->_shadow.ownData() : cb_->_shadow.data();
        const size_t shadowSize = cb_->_shadow.size();
        for (uint32_t bm = native->bufReadMask; bm; bm &= bm - 1) {
            const uint32_t slot = uint32_t(__builtin_ctz(bm));
            if (slot >= 31) {
                uniformsExact = false;
                break;
            }
            const auto &cur = bufChunks[bufEntries.header[slot >> 2]][slot & 3];
            if (cur.source == gm20b::BufferBinding::Source::Unset)
                continue;
            const uint8_t *ptr = nullptr;
            if (!resolveBytesBinding(cur, bytesChunks, chunkCount, shadowData, shadowSize, ptr)) {
                uniformsExact = false;
                break;
            }
            hasher.feed(slot, ptr, cur.length);
            if (slot == 0) {
                uniform0Ptr = ptr;
                uniform0Len = cur.length;
            }
        }
    }
    if (uniformsExact && native->sampSlotMask) {
        for (uint32_t sm = native->sampSlotMask; sm; sm &= sm - 1) {
            const uint32_t slot = uint32_t(__builtin_ctz(sm));
            if (slot >= 16) {
                uniformsExact = false;
                break;
            }
            __unsafe_unretained SwitchMetalSampler *samp =
                (__bridge SwitchMetalSampler *)snapshotObjectAt(plan.samplers[2], state.samplers, slot, own);
            hashSamplerDesc(hasher, 64u + slot, samp);
        }
    }

    gm20b::BackdropMemoKey key;
    bool sourceWrittenEarlier = false;
    if (memoEligible && uniformsExact && gm20b::backdropMemoEnabled()) {
        key.channelGen = generation_;
        uint64_t pipeMix = native->rec->keyHash ^ (uint64_t(kernels->count) << 56);
        for (uint32_t i = 0; i < 3; ++i)
            pipeMix ^= (dispatch.regions.grid[i] * 0x9e3779b97f4a7c15ull) +
                       (uint64_t(dispatch.regions.nominal[i]) << (i * 16));
        if (native->hasStageIn)
            hasher.feed(96u, dispatch.stageIn.data(), sizeof(dispatch.stageIn));
        key.pipelineHash = pipeMix ? pipeMix : 1ull;
        key.sourceCount = nSrc;
        for (uint8_t i = 0; i < nSrc; ++i) {
            key.sources[i] = backdropLiveStamp(rc_, srcOwners[i]);
            if (ownerReallyWritten(srcOwners[i]))
                sourceWrittenEarlier = true;
        }
        key.srcCrop = {0, 0, srcOwners[0]->_raw.width, srcOwners[0]->_raw.height};
        key.dstWidth = dstOwner->_raw.width;
        key.dstHeight = dstOwner->_raw.height;
        key.dstFormat = dstOwner->_raw.format;
        hasher.finalize(key.uniformHashLo, key.uniformHashHi, key.uniformBytes);

        if (!sourceWrittenEarlier && tryApplyBackdropMemoHit(key, dstOwner, srcOwners, nSrc, at, true))
            return true;
    }

    if (cs->_backdropDownsample != SwitchBackdropDownsample::None && nSrc == 1 && gm20b::glassHalfResEnabled()) {
        gm20b::GlassScalePolicy policy;
        policy.requireHalfRatio = true;
        gm20b::GlassScaleDecision dec;
        if (cs->_backdropDownsample == SwitchBackdropDownsample::Capture) {
            gm20b::GlassScaleRequest req;
            req.src = &srcOwners[0]->_raw;
            req.dst = &dstOwner->_raw;
            req.passKind = cs->_backdropKind;
            dec = gm20b::planGlassDownsample(req, policy);
        } else if (cs->_backdropDownsample == SwitchBackdropDownsample::BlurCopy && uniformsExact && uniform0Ptr) {
            dec = gm20b::planBlurCopyDownsample(srcOwners[0]->_raw, dstOwner->_raw, uniform0Ptr, uniform0Len,
                                                dispatch.regions.grid.data(), dispatch.regions.nominal.data(), policy);
        }
        if (dec.eligible) {
            ce_.end();
            ceActive_ = false;
            const bool done = rc_->downsampleGlassBackdrop(srcOwners[0]->_raw, dstOwner->_raw, dec);
            ce_.open(*rc_, *d_);
            ceActive_ = true;
            ce_.setSerial(serialCompute_);
            stateCursor_.reset();
            if (done) {
                noteRealOwnerWrite(dstOwner, at);
                if (memoEligible && uniformsExact)
                    recordPendingBackdropMemo(key, dstOwner, srcOwners, nSrc, at);
                return true;
            }
        }
    }

    if (memoEligible && uniformsExact)
        recordPendingBackdropMemo(key, dstOwner, srcOwners, nSrc, at);
    return false;
}

bool SwitchMetalRangeEncode::tryBackdropRenderPass(size_t at, bool own)
{
    if (!gm20b::backdropMemoEnabled() || !cb_->_queue || continuing_)
        return false;
    const SwitchMetalCommandPlan &plan = cb_->_plan;
    const auto &header = own ? plan.ownBegin(at) : plan.begin(at);
    const SwitchMetalPass &pass = own ? cb_->_passes.own(header.pass) : cb_->_passes[header.pass];
    if (pass.continues || pass.colorMask != 1u || pass.depth || pass.zeta[0].texture || pass.zeta[1].texture ||
        pass.depthResolve || pass.stencilResolve || pass.shaderTestsDepth || pass.testsStencil ||
        pass.testsHiddenZeta || pass.xrPlaneBinds || pass.layers > 1 || pass.positions.count != 0)
        return false;
    const size_t stepLimit = whole_ ? to_ : std::min(to_, std::min(ended_, gm20bAheadStepUntil()));
    if (!header.rasterCount || header.end <= at + 2 || header.end > stepLimit)
        return false;
    if (header.end < stepLimit && gm20bContinuesPass(cb_, header.end))
        return false;
    if (counters_->at(at) || counters_->at(header.end - 1))
        return false;

    const SwitchMetalPlanOperation firstOp = own ? plan.ownOperation(at + 1) : plan.operation(at + 1);
    if (firstOp.op != OpDraw)
        return false;
    {
        const SwitchMetalPlanDraw &firstDraw = plan.drawAt(firstOp.payload, own);
        const gm20b::RenderStateRef &firstRef =
            own ? plan.renderStates.own(firstDraw.state) : plan.renderStates[firstDraw.state];
        const gm20b::RasterState &firstRaster =
            own ? plan.raster.own(firstRef.raster) : plan.raster[firstRef.raster];
        __unsafe_unretained SwitchMetalPipeline *firstPipe = (__bridge SwitchMetalPipeline *)firstRaster.pipeline;
        if (__builtin_expect(!(firstRaster.set & gm20b::RasterState::Pipeline) || !firstPipe ||
                                 firstPipe->_backdropKind == gm20b::BackdropPassKind::None,
                             1))
            return false;
    }

    const SwitchMetalPass::Color &att = pass.color[0];
    if (!att.texture || att.level != 0 || att.slice != 0 || att.resolve != nil)
        return false;
    if (att.load != MTLLoadActionDontCare && att.load != MTLLoadActionClear)
        return false;
    if (att.store != MTLStoreActionStore)
        return false;
    __unsafe_unretained SwitchMetalTexture *dstOwner = nil;
    if (!backdropMemoRenderTargetEligible((SwitchMetalTexture *)att.texture, dstOwner))
        return false;

    const uint32_t passW = pass.width ? uint32_t(pass.width) : dstOwner->_raw.width;
    const uint32_t passH = pass.height ? uint32_t(pass.height) : dstOwner->_raw.height;
    if (passW != dstOwner->_raw.width || passH != dstOwner->_raw.height)
        return false;

    gm20b::BackdropUniformHasher hasher;
    {
        const uint32_t passWords[4] = {passW, passH, uint32_t(att.load), dstOwner->_raw.format};
        hasher.feed(0x100u, passWords, sizeof(passWords));
        if (att.load == MTLLoadActionClear) {
            const double clearVals[4] = {att.clear.red, att.clear.green, att.clear.blue, att.clear.alpha};
            hasher.feed(0x101u, clearVals, sizeof(clearVals));
        }
    }

    const gm20b::Buffer *bytesChunks = own ? cb_->_bytes.chunks.ownData() : cb_->_bytes.chunks.data();
    const size_t chunkCount = cb_->_bytes.chunks.size();
    const uint8_t *shadowData = own ? cb_->_shadow.ownData() : cb_->_shadow.data();
    const size_t shadowSize = cb_->_shadow.size();
    const uint64_t *viewArrays = own ? plan.viewArrays.ownData() : plan.viewArrays.data();
    const size_t viewArraysSize = plan.viewArrays.size();

    __unsafe_unretained SwitchMetalTexture *srcOwners[gm20b::kBackdropMemoMaxSources] = {};
    uint8_t nSrc = 0;
    uint32_t drawCount = 0;
    uint64_t pipeMix = 0x52454e4445524244ull;  // distinct domain from compute passes
    constexpr uint32_t kDisallowedRaster = gm20b::RasterState::DepthStencil | gm20b::RasterState::Stencil |
                                           gm20b::RasterState::DepthBias | gm20b::RasterState::Visibility |
                                           gm20b::RasterState::Amplification;

    for (size_t k = at + 1; k < header.end - 1; ++k) {
        const SwitchMetalPlanOperation op = own ? plan.ownOperation(k) : plan.operation(k);
        if (op.op != OpDraw)
            return false;
        const SwitchMetalPlanDraw &draw = plan.drawAt(op.payload, own);
        if (draw.indices || draw.arguments || draw.patches != gm20b::kNoSnapshot)
            return false;
        const gm20b::RenderStateRef &ref = own ? plan.renderStates.own(draw.state) : plan.renderStates[draw.state];
        const gm20b::RasterState &raster = own ? plan.raster.own(ref.raster) : plan.raster[ref.raster];
        if (!(raster.set & gm20b::RasterState::Pipeline) || (raster.set & kDisallowedRaster))
            return false;
        __unsafe_unretained SwitchMetalPipeline *pipe = (__bridge SwitchMetalPipeline *)raster.pipeline;
        if (!pipe || pipe->_backdropKind == gm20b::BackdropPassKind::None)
            return false;
        const gm20b::Pipeline *native = nativeOf(raster);
        if (!renderPipelineMemoSafe(native, att.load))
            return false;

        ++drawCount;
        pipeMix ^= (native->rec->keyHash * 0x9e3779b97f4a7c15ull) ^ (pipe->_packKey + drawCount);
        const uint64_t drawHeader[5] = {
            pipe->_packKey,
            native->rec->keyHash,
            (uint64_t(pipe->_alphaControl) << 32) | uint64_t(raster.set),
            (uint64_t(draw.primitive) << 32) | uint64_t(draw.first),
            (uint64_t(draw.count) << 32) | uint64_t(draw.instances),
        };
        hasher.feed(0x110u, drawHeader, sizeof(drawHeader));
        const uint32_t drawExtra[6] = {
            draw.baseInstance,
            raster.cull,
            raster.winding,
            raster.fill,
            raster.depthClip,
            ref.scissorMode,
        };
        hasher.feed(0x111u, drawExtra, sizeof(drawExtra));
        if (ref.scissorMode == 1)
            hasher.feed(0x112u, ref.scissor.data(), sizeof(ref.scissor));
        if (raster.set & gm20b::RasterState::Scissor) {
            if (raster.scissors > 1) {
                const size_t words = size_t(raster.scissors) * 4u;
                if (!viewArrays || raster.scissorsAt > viewArraysSize || words > viewArraysSize - raster.scissorsAt)
                    return false;
                hasher.feed(0x113u, viewArrays + raster.scissorsAt, words * sizeof(uint64_t));
            } else {
                hasher.feed(0x113u, raster.scissor.data(), sizeof(raster.scissor));
            }
        }
        if (raster.set & gm20b::RasterState::Viewport) {
            if (raster.viewports > 1) {
                const size_t words = size_t(raster.viewports) * 6u;
                if (!viewArrays || raster.viewportsAt > viewArraysSize || words > viewArraysSize - raster.viewportsAt)
                    return false;
                hasher.feed(0x114u, viewArrays + raster.viewportsAt, words * sizeof(uint64_t));
            } else {
                hasher.feed(0x114u, raster.viewport.data(), sizeof(raster.viewport));
            }
        }
        if (raster.set & gm20b::RasterState::Blend)
            hasher.feed(0x115u, raster.blend.data(), sizeof(raster.blend));

        for (uint32_t stage = 0; stage < 2; ++stage) {
            uint32_t bufMask = native->useBufRead[stage];
            if (stage == 0) {
                if (native->rec->vertexSlot != 0xFF && (native->rec->vertexStride || native->rec->vertexStrideDynamic)) {
                    if (native->rec->vertexSlot >= 31)
                        return false;
                    bufMask |= 1u << native->rec->vertexSlot;
                }
                for (uint8_t vs : native->rec->vertexStreams) {
                    if (!vs)
                        break;
                    const uint32_t slot = gm20b::streamSlot(vs);
                    if (slot >= 31)
                        return false;
                    bufMask |= 1u << slot;
                }
            }
            if (bufMask) {
                const auto &bufEntries = plan.buffers[stage].entriesData(own)[ref.buffers[stage]];
                const auto *bufChunks = plan.buffers[stage].chunksData(own);
                for (uint32_t bm = bufMask; bm; bm &= bm - 1) {
                    const uint32_t slot = uint32_t(__builtin_ctz(bm));
                    if (slot >= 31)
                        return false;
                    const auto &cur = bufChunks[bufEntries.header[slot >> 2]][slot & 3];
                    if (cur.source == gm20b::BufferBinding::Source::Unset)
                        continue;
                    const uint8_t *ptr = nullptr;
                    if (!resolveBytesBinding(cur, bytesChunks, chunkCount, shadowData, shadowSize, ptr))
                        return false;
                    hasher.feed(0x200u + stage * 64u + slot, ptr, cur.length);
                    if (stage == 0 && cur.stride != gm20b::kStaticStride)
                        hasher.feed(0x280u + slot, &cur.stride, sizeof(cur.stride));
                }
            }
            for (uint32_t tm = native->useTexLo[stage]; tm; tm &= tm - 1) {
                const uint32_t slot = uint32_t(__builtin_ctz(tm));
                __unsafe_unretained SwitchMetalTexture *tex =
                    (__bridge SwitchMetalTexture *)snapshotObjectAt(plan.textures[stage], ref.textures[stage], slot, own);
                __unsafe_unretained SwitchMetalTexture *owner = nil;
                if (!backdropMemoOwnerEligible(tex, owner) || owner == dstOwner)
                    return false;
                uint8_t srcIdx = nSrc;
                for (uint8_t i = 0; i < nSrc; ++i) {
                    if (srcOwners[i] == owner) {
                        srcIdx = i;
                        break;
                    }
                }
                if (srcIdx == nSrc) {
                    if (nSrc >= gm20b::kBackdropMemoMaxSources)
                        return false;
                    srcOwners[nSrc++] = owner;
                }
                const uint32_t texMap[3] = {stage, slot, srcIdx};
                hasher.feed(0x2c0u, texMap, sizeof(texMap));
            }
            for (uint32_t sm = native->useSamp[stage]; sm; sm &= sm - 1) {
                const uint32_t slot = uint32_t(__builtin_ctz(sm));
                if (slot >= 16)
                    return false;
                __unsafe_unretained SwitchMetalSampler *samp =
                    (__bridge SwitchMetalSampler *)snapshotObjectAt(plan.samplers[stage], ref.samplers[stage], slot, own);
                hashSamplerDesc(hasher, 0x300u + stage * 64u + slot, samp);
            }
        }
    }

    if (!drawCount || !nSrc)
        return false;

    gm20b::BackdropMemoKey key;
    key.channelGen = generation_;
    key.pipelineHash = pipeMix ? pipeMix : 1ull;
    key.sourceCount = nSrc;
    bool sourceWrittenEarlier = false;
    for (uint8_t i = 0; i < nSrc; ++i) {
        key.sources[i] = backdropLiveStamp(rc_, srcOwners[i]);
        if (ownerReallyWritten(srcOwners[i]))
            sourceWrittenEarlier = true;
    }
    key.srcCrop = {0, 0, srcOwners[0]->_raw.width, srcOwners[0]->_raw.height};
    key.dstWidth = dstOwner->_raw.width;
    key.dstHeight = dstOwner->_raw.height;
    key.dstFormat = dstOwner->_raw.format;
    hasher.finalize(key.uniformHashLo, key.uniformHashHi, key.uniformBytes);

    if (!sourceWrittenEarlier && tryApplyBackdropMemoHit(key, dstOwner, srcOwners, nSrc, at, false)) {
        // Advance to OpEnd - 1 so step()'s next iteration runs endEncoder(header.end - 1) normally.
        at_ = header.end - 2;
        return true;
    }

    recordPendingBackdropMemo(key, dstOwner, srcOwners, nSrc, at);
    return false;
}

void SwitchMetalRangeEncode::commitPendingBackdropMemos(size_t to)
{
    (void)to;
    if (__builtin_expect(pendingBackdropMemos_.empty() || cb_->_queue == nil, 1))
        return;
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
    constexpr uint64_t kMaxMemoCopyBytes = 4ull << 20;
    for (const PendingBackdropMemo &p : pendingBackdropMemos_) {
        if (!p.dst || p.dst->_buffer || p.dst->_aliasable.load(std::memory_order_acquire) ||
            ownerReallyWrittenAfter(p.at, p.dst))
            continue;
        bool sourceInvalid = false;
        gm20b::BackdropMemoKey key = p.key;
        for (uint8_t i = 0; i < p.sourceCount && i < gm20b::kBackdropMemoMaxSources; ++i) {
            __unsafe_unretained SwitchMetalTexture *src = p.sources[i];
            if (!src || src->_buffer || src->_aliasable.load(std::memory_order_acquire) ||
                ownerReallyWrittenAfter(p.at, src)) {
                sourceInvalid = true;
                break;
            }
            const uint64_t ownerGen = __atomic_load_n(&src->_ownerWriteGen, __ATOMIC_ACQUIRE);
            const uint32_t seed = src->_surface ? IOSurfaceGetSeed(src->_surface) : 0u;
            const uint64_t natGen = backdropNativeGen(rc, src);
            if (seed != p.sourceSeed[i] || natGen != p.sourceNativeGen[i]) {
                sourceInvalid = true;
                break;
            }
            if (!p.sourceWrittenBefore[i] && ownerGen != p.sourceOwnerGen[i]) {
                sourceInvalid = true;
                break;
            }
            key.sources[i] = gm20b::makeBackdropSourceStamp(src->_raw, src->_identity, ownerGen, seed, natGen);
        }
        if (sourceInvalid)
            continue;
        const gm20b::Texture &raw = p.dst->_raw;
        gm20b::BackdropMemoResult res;
        res.textureId = p.dst->_identity;
        res.va = raw.va;
        res.writeGen = raw.readWriteGeneration() + __atomic_load_n(&p.dst->_ownerWriteGen, __ATOMIC_ACQUIRE);
        res.importWriteGen = raw.import ? raw.import->readWriteGeneration() : 0;
        res.nativeGen = backdropNativeGen(rc, p.dst);
        res.surfaceSeed = p.dst->_surface ? IOSurfaceGetSeed(p.dst->_surface) : 0u;
        res.width = raw.width;
        res.height = raw.height;
        res.format = raw.format;
        res.blockHeight = raw.blockHeight;
        res.blockLinear = raw.blockLinear;
        res.comptags = raw.comptags;
        const uint64_t bytes = raw.storageRange().bytes ? raw.storageRange().bytes : uint64_t(raw.pitch) * raw.height;
        res.retainableForCopy = p.dst->_surface == nullptr && p.dst->_heap == nullptr && p.dst->_buffer == nullptr &&
                                !p.dst->_aliasable.load(std::memory_order_acquire) &&
                                p.dst->_descriptor.storageMode == MTLStorageModePrivate && bytes > 0 &&
                                bytes <= kMaxMemoCopyBytes;
        uint32_t slot = 0;
        uint64_t evictedId = 0;
        if (cb->_queue->_backdropMemo.store(key, res, &slot, &evictedId)) {
            p.dst->_inBackdropMemo.store(true, std::memory_order_release);
            for (uint8_t i = 0; i < p.sourceCount && i < gm20b::kBackdropMemoMaxSources; ++i)
                if (p.sources[i])
                    p.sources[i]->_inBackdropMemo.store(true, std::memory_order_release);
            if (slot < gm20b::kBackdropMemoSlots)
                cb->_queue->_backdropMemoCopies[slot] = res.retainableForCopy ? p.dst : nil;
            if (evictedId) {
                for (uint32_t s = 0; s < gm20b::kBackdropMemoSlots; ++s)
                    if (s != slot && cb->_queue->_backdropMemoCopies[s] &&
                        cb->_queue->_backdropMemoCopies[s]->_identity == evictedId)
                        cb->_queue->_backdropMemoCopies[s] = nil;
            }
        }
    }
}
