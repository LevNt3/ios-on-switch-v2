// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalPipeline.h"
#import "TegraGM20BMetalPlanAdapters.h"
#import "TegraGM20BMetalPlanApply.h"
#import "TegraGM20BMetalSplitPlan.h"
#import "TegraGM20BMetalTargetViews.h"
#include "clear.h"
#include "lock.h"
#include "pass_hazard.h"
#include "sampler_map.h"
#include "xr_pools.h"

namespace {

bool shadowPersistEligible(__unsafe_unretained SwitchMetalTexture *t)
{
    const gm20b::Texture &x = t->_raw;
    if (x.surfaceView || x.texelRows || t->_kind == SwitchMetalTextureBuffer)
        return false;
    if (!gm20b::xrPlanesPooled(x) && !x.sampled)
        return false;
    return t->_surface != nullptr || (t->_descriptor.storageMode == MTLStorageModePrivate && !t->_buffer && !t->_heap &&
                                      !t->_aliasable.load(std::memory_order_acquire));
}

bool standInPersistEligible(__unsafe_unretained SwitchMetalTexture *holder)
{
    __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
    const gm20b::Texture &x = holder->_raw;
    if (!x.standIn || x.type == gm20b::fx::kTexOneDBuffer || x.texelRows || owner->_buffer)
        return false;
    if (owner->_surface != nullptr) {
        const gm20b::Texture &ox = owner->_raw;
        return ox.converted() || ox.standIn || ox.sampled || gm20b::xrPlanesPooled(ox);
    }
    return owner->_descriptor.storageMode == MTLStorageModePrivate && !owner->_heap &&
           !owner->_aliasable.load(std::memory_order_acquire);
}

uint64_t textureNativeGen(gm20b::CommandBuffer *rc, __unsafe_unretained SwitchMetalTexture *owner, bool xrPlanes)
{
    if (xrPlanes) {
        const gm20b::Texture *l = rc->readTexture(owner->_raw.luma);
        const gm20b::Texture *c = rc->readTexture(owner->_raw.chroma);
        const uint64_t lg = l ? l->nativeGeneration : 0;
        const uint64_t cg = c ? c->nativeGeneration : 0;
        return lg ^ (cg * 0x9e3779b97f4a7c15ull);
    }
    const gm20b::Texture *r = rc->readTexture(&owner->_raw);
    return r ? r->nativeGeneration : 0;
}

bool shadowCurrentNow(gm20b::CommandBuffer *rc, uint64_t generation, __unsafe_unretained SwitchMetalTexture *t)
{
    if (!__atomic_load_n(&t->_shadowCurrent, __ATOMIC_ACQUIRE) || !shadowPersistEligible(t) ||
        t->_shadowChannelGen != generation)
        return false;
    const uint32_t seed = t->_surface ? IOSurfaceGetSeed(t->_surface) : 0;
    const uint64_t writes = t->_surface ? surfaceWrites(t->_surfaceWrites) : t->_ownerWriteGen;
    const uint64_t nat = textureNativeGen(rc, t, gm20b::xrPlanesPooled(t->_raw));
    return t->_shadowSeed == seed && t->_shadowWrites == writes && t->_shadowNativeGen == nat;
}

bool standInCurrentNow(gm20b::CommandBuffer *rc, uint64_t generation, __unsafe_unretained SwitchMetalTexture *holder)
{
    if (!__atomic_load_n(&holder->_standInCurrent, __ATOMIC_ACQUIRE) || !standInPersistEligible(holder) ||
        holder->_standInChannelGen != generation)
        return false;
    __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
    const uint32_t seed = owner->_surface ? IOSurfaceGetSeed(owner->_surface) : 0;
    const uint64_t writes = owner->_surface ? surfaceWrites(owner->_surfaceWrites) : owner->_ownerWriteGen;
    const uint64_t nat = textureNativeGen(rc, owner, owner->_raw.xrPlanes);
    return holder->_standInSeed == seed && holder->_standInWrites == writes && holder->_standInNativeGen == nat;
}

bool convertedCurrentNow(gm20b::CommandBuffer *rc, __unsafe_unretained SwitchMetalTexture *owner, uint32_t &seed,
                         uint64_t &writes, uint64_t &nativeGeneration)
{
    if (!owner->_surface || !owner->_imageCurrent)
        return false;
    seed = IOSurfaceGetSeed(owner->_surface);
    writes = surfaceWrites(owner->_surfaceWrites);
    const gm20b::Texture *luma = rc->readTexture(owner->_raw.luma);
    nativeGeneration = luma ? luma->nativeGeneration : 0;
    return owner->_imageSeed == seed && owner->_imageWrites == writes &&
           owner->_imageNativeGeneration == nativeGeneration;
}

void *writeTargetKey(__unsafe_unretained SwitchMetalTexture *owner)
{
    return owner->_surfaceWrites ? static_cast<void *>(owner->_surfaceWrites) : (__bridge void *)owner;
}

struct WrittenTarget {
    void *key;
    __unsafe_unretained SwitchMetalTexture *writer;  // nil when >1 distinct texture shares `key`
};

class WrittenTargetIndex {
public:
    void collectEncoders(const SwitchMetalCommandPlan &plan, size_t from, size_t to, bool own)
    {
        for (size_t at = from; at < to;) {
            const Op op = own ? plan.ownOperation(at).op : plan.operation(at).op;
            if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
                ++at;
                continue;
            }
            const size_t end = std::min(own ? plan.ownBegin(at).end : plan.encoderEnd(at), to);
            if (end <= at)
                break;
            collectRange(plan, at, end);
            at = end;
        }
        finish();
    }

    void add(__unsafe_unretained SwitchMetalTexture *owner, __unsafe_unretained SwitchMetalTexture *writer)
    {
        entries_.push_back({writeTargetKey(owner), writer});
    }

    void collectRange(const SwitchMetalCommandPlan &plan, size_t from, size_t to)
    {
        plan.forEachResource(from, to, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
            if (!(use.access & gm20b::ResourceUse::Write))
                return;
            __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
            void *key =
                use.facts.surfaceWrites ? static_cast<void *>(use.facts.surfaceWrites) : gm20bStorageOwnerPtr(t);
            entries_.push_back({key, t});
        });
    }

    void finish()
    {
        if (entries_.size() <= 1)
            return;
        std::sort(entries_.begin(), entries_.end(), [](const WrittenTarget &a, const WrittenTarget &b) {
            return uintptr_t(a.key) < uintptr_t(b.key);
        });
        size_t out = 0;
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (out && entries_[out - 1].key == entries_[i].key) {
                if (entries_[out - 1].writer != entries_[i].writer)
                    entries_[out - 1].writer = nil;
            } else {
                entries_[out++] = entries_[i];
            }
        }
        entries_.resize(out);
    }

    bool written(__unsafe_unretained SwitchMetalTexture *owner,
                 __unsafe_unretained SwitchMetalTexture *excludeSelf = nil) const
    {
        if (entries_.empty())
            return false;
        void *key = writeTargetKey(owner);
        const auto it = std::lower_bound(entries_.begin(), entries_.end(), key, [](const WrittenTarget &e, void *k) {
            return uintptr_t(e.key) < uintptr_t(k);
        });
        if (it == entries_.end() || it->key != key)
            return false;
        return !excludeSelf || !it->writer || it->writer != excludeSelf;
    }

private:
    std::vector<WrittenTarget> entries_;
};

}  // namespace

// ---- the tape onto the driver ----

SwitchMetalRangeEncode &gm20bRangeEncode()
{
    static SwitchMetalRangeEncode *encode = new SwitchMetalRangeEncode;
    return *encode;
}

SwitchMetalPred refusalPred(uint8_t id)
{
    static const SwitchMetalPred map[] = {PredEncPassRender, PredEncIndexedRange, PredEncColorFormats,
                                          PredEncNoTic,      PredEncDepthStencil, PredEncSamples,
                                          PredEncGeometry,   PredEncStorageView,  PredPassRotated,
                                          PredEncPassRender, PredEncPassRender};
    static_assert(sizeof map / sizeof *map == gm20b::RefWrittenTexture + 1, "a predicate for each refusal");
    return id < sizeof map / sizeof *map ? map[id] : PredEncPassRender;
}

// Encoded ahead, a failure is not the command buffer's yet: its encode at the commit meets it again and counts it. A draw
// that refused under another step (a turned pass's reach) still fails as Metal's error.
bool SwitchMetalRangeEncode::fail(SwitchMetalPred p, const char *w, uint64_t a, uint64_t b, const char *detail)
{
    *why_ = w;
    if (ahead_)
        veto_ = VetoFailed;
    else {
        nameFailure(cb_, p);
        if (!rc_->refusal.id || !drawFailed(cb_, rc_->refusal, w))
            hit(cb_, p, a, b, detail);
    }
    rc_->abandon();
    abandoned_ = true;
    return false;
}

bool SwitchMetalRangeEncode::stop(uint32_t veto)
{
    veto_ = veto;
    return false;
}

// A pass gm20b::CommandBuffer::render refused: Metal's validation or out of memory, named in the predicate's first line
bool SwitchMetalRangeEncode::passRefused(uint64_t a)
{
    if (!ahead_ && !predLogged(PredEncPassRender))
        logPred(PredEncPassRender, a, 0, @(*why_));
    return fail(PredEncPassRender, *why_, a);
}

// A draw the encoder refused: Metal's error, or its predicate and values (draw_refusal.h Refusal)
bool SwitchMetalRangeEncode::refused()
{
    const gm20b::Refusal &f = rc_->refusal;
    if (ahead_)
        veto_ = VetoFailed;
    else {
        nameFailure(cb_, refusalPred(f.id));
        if (!drawFailed(cb_, f, *why_))
            hit(cb_, refusalPred(f.id), f.a, uint64_t(f.b) | uint64_t(f.c) << 32, *why_);
    }
    rc_->abandon();
    abandoned_ = true;
    return false;
}

__attribute__((objc_externally_retained)) bool SwitchMetalRangeEncode::open(SwitchMetalCommandBuffer *cb, size_t from,
                                                                            size_t to, bool whole, const char **why)
{
    cb_ = cb;
    d_ = gRM->raw;
    why_ = why;
    from_ = at_ = from;
    to_ = to;
    whole_ = whole;
    ahead_ = !whole;
    abandoned_ = false;
    veto_ = 0;
    namedBytesChunk_ = UINT32_MAX;
    sampledShadows_ = whole && cb->_sampledShadows;
    standIns_ = whole && (cb->_standIns || !cb->_xrStandIns.empty());
    gm20b::Device &d = *d_;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (whole)
        d.nextForms = cb->_probeForms;
#endif
    rc_ = d.begin();
    if (!rc_) {
        *why = "the kernel gave the driver no channel";
        if (ahead_)
            return stop(VetoChannel);
        hit(cb, PredEncNoChannel, 0, 0, d.channelError().c_str());
        return false;
    }
    generation_ = d.channelGeneration();
    rc_->internalCompletion();
    beginInlineSignals(cb);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    rc_->forceWholePrograms(cb->_forceWholePrograms);
    rc_->inlineStates(cb->_inlineStates);
#endif
    if (whole && !producersOrdered())
        return false;
    // before any write the encode makes (first contents, conversions), which must mark a carried region stale
    if (from)
        rc_->resumeZcull((__bridge const void *)cb, from);
    if (whole) {
        const auto savedSeg = rc_->heldSegment();
        firstContents_.emplace(cb, from, to, *rc_);
        rc_->restoreHeldSegment(savedSeg);
    } else {
        firstContents_.emplace();
    }
    SWITCH_METAL_ENCODE_BEGIN(resourceSpan, Resources);
    if (whole) {
        resources(from, to);
        if (sampledShadows_ || standIns_) {
            WrittenTargetIndex writtenTargets;
            writtenTargets.collectRange(cb->_plan, from, to);
            writtenTargets.finish();
            cb->_plan.forEachResource(
                from, to, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                    if (!(use.access & gm20b::ResourceUse::Sample))
                        return;
                    __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                    if (sampledShadows_ && shadowCurrentNow(rc_, generation_, t) && !writtenTargets.written(t, t))
                        fresh_.insert(t);
                    if (standIns_) {
                        __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(t);
                        __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
                        if (standInCurrentNow(rc_, generation_, holder) && !writtenTargets.written(owner, holder))
                            standInFresh_.insert(holder);
                    }
                });
        }
        counters_.emplace(cb, from, to, *rc_);
    } else {
        counters_.emplace(*rc_);
    }
    // A range that starts inside a compute encoder (a loop's continuation, or what follows a block that holds loops:
    // SwitchMetalSegment::held): that encoder's work goes on in a new raw encoder, the planned state applied at its first dispatch
    for (size_t at = from; at-- > 0;) {
        const Cmd c = cb->_plan.legacy(at);
        if (c.op == OpCompute) {
            ce_.open(*rc_, d);
            ceActive_ = true;
            serialCompute_ = c.a == MTLDispatchTypeSerial;
            ce_.setSerial(serialCompute_);
            computeUnit_ = true;
        }
        if (c.op == OpCompute || c.op == OpRender || c.op == OpBlit || c.op == OpEnd)
            break;
    }
    if (whole && cb->_borderSamplers && !borderHeaders(from, to))
        return false;
    if (whole && !conversions())
        return false;
    SWITCH_METAL_ENCODE_END(resourceSpan);
    return true;
}

// The resources [from, to) names: their pitch imports, their CPU lines cleaned, each named to the job
bool SwitchMetalRangeEncode::resources(size_t from, size_t to)
{
    gm20b::CommandBuffer *rc = rc_;
    rc->namingResources(true);
    const auto buffers = [&](auto visit) {
        cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Buffer, visit);
    };
    const auto textures = [&](auto visit) {
        cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Texture, visit);
    };
    const auto pitchBuffer = [&](const SwitchMetalRangeResource &use) {
        if (__unsafe_unretained SwitchMetalBuffer *buffer = (__bridge SwitchMetalBuffer *)use.facts.cpuBuffer)
            rc->requirePitch(buffer->_raw.import, use.access & gm20b::ResourceUse::Write);
    };
    const auto cleanBuffer = [&](const SwitchMetalRangeResource &use) {
        const bool write = use.access & gm20b::ResourceUse::Write;
        if (__unsafe_unretained SwitchMetalBuffer *buffer = (__bridge SwitchMetalBuffer *)use.facts.cpuBuffer;
            buffer && buffer->_raw.hostVisible && !buffer->_raw.wc &&
            (write || (use.access & gm20b::ResourceUse::Explicit)))
            rc->clean(buffer->_raw.cpu, buffer->_raw.length, write);
    };
    const auto visitBuffer = [&](const SwitchMetalRangeResource &use) {
        if (__builtin_expect(use.facts.cpuBuffer != nullptr, 0)) {
            pitchBuffer(use);
            cleanBuffer(use);
        }
        const bool write = (use.access & gm20b::ResourceUse::Write) != 0;
        const bool explicitWrite = write && (use.access & gm20b::ResourceUse::Explicit) != 0;
        if (__builtin_expect(explicitWrite, 0))
            rc->namingResources(false);
        __unsafe_unretained SwitchMetalBuffer *buffer = (__bridge SwitchMetalBuffer *)use.object;
        if (__builtin_expect(buffer != nil && !buffer->_raw.volatileState && !buffer->_raw.purged, 1))
            rc->use(buffer->_raw, write);
        else
            useBuffer(rc, buffer, write);
        if (__builtin_expect(explicitWrite, 0))
            rc->namingResources(true);
    };
    const auto isNativePlane = [](const gm20b::Texture &t) {
        return t.nativePlane != ~0u || (t.luma && t.luma->nativePlane != ~0u) ||
               (t.chroma && t.chroma->nativePlane != ~0u);
    };
    bool hasNativePlaneWrite = false;
    bool hasNativePlane = false;
    std::vector<__unsafe_unretained SwitchMetalTexture *> planar;
    const bool trackAhead = !whole_;
    const bool seedShadows = ahead_ && (cb_->_sampledShadows || cb_->_standIns);
    const auto visitTexture = [&](const SwitchMetalRangeResource &use) {
        if (__builtin_expect(use.facts.cpuBuffer != nullptr, 0))
            pitchBuffer(use);
        __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
        const bool writes = use.access & gm20b::ResourceUse::Write;
        const bool nativePlane = isNativePlane(texture->_raw);
        if (trackAhead && (use.access & gm20b::ResourceUse::Sample)) {
            if (__builtin_expect((use.facts.roles & SwitchMetalResourceFacts::Converted) != 0, 0)) {
                SwitchMetalTexture *owner = gm20bStorageOwner(texture);
                if (std::find(planar.begin(), planar.end(), owner) == planar.end())
                    planar.push_back(owner);
            }
            if (__builtin_expect(seedShadows, 0)) {
                const gm20b::Texture &raw = texture->_raw;
                if (raw.sampled || gm20b::xrPlanesPooled(raw))
                    fresh_.insert(texture);
                if (raw.standIn && !raw.xrPlanes)
                    standInFresh_.insert(gm20bStandInHolder(texture));
            }
        }
        if (__builtin_expect(nativePlane, 0)) {
            hasNativePlane = true;
            const bool eligibleNativeWrite =
                writes && !(use.access & gm20b::ResourceUse::Explicit) && !(use.access & gm20b::ResourceUse::Sample) &&
                texture->_raw.nativePlane != ~0u && texture->_raw.import && !texture->_raw.planar &&
                !texture->_raw.ycbcr && !texture->_raw.standIn && !texture->_raw.rotation && !texture->_raw.luma &&
                !texture->_raw.chroma && texture->_raw.type == gm20b::fx::kTexTwoD;
            if (eligibleNativeWrite) {
                hasNativePlaneWrite = true;
                return;
            }
        }
        if (writes || (use.access & gm20b::ResourceUse::Explicit) || !(use.access & gm20b::ResourceUse::Sample)) {
            if (__builtin_expect(texture->_raw.import != nullptr, 0))
                rc->requirePitch(texture->_raw.import, writes);
            if (__builtin_expect(texture->_raw.luma != nullptr || texture->_raw.chroma != nullptr, 0)) {
                for (const gm20b::Texture *plane : {texture->_raw.luma, texture->_raw.chroma})
                    if (plane && plane->import)
                        rc->requirePitch(plane->import, writes);
            }
        }
        if (__builtin_expect(!nativePlane, 1)) {
            if (__builtin_expect(use.facts.cpuBuffer != nullptr, 0))
                cleanBuffer(use);
            const bool explicitWrite = writes && (use.access & gm20b::ResourceUse::Explicit) != 0;
            if (__builtin_expect(explicitWrite, 0))
                rc->namingResources(false);
            if (__builtin_expect(!texture->_levelsOwner && !texture->_raw.volatileState && !texture->_raw.purged &&
                                     !texture->_buffer && !texture->_raw.luma && !texture->_raw.chroma,
                                 1))
                rc->use(texture->_raw, writes);
            else
                useTexture(rc, texture, writes);
            if (__builtin_expect(explicitWrite, 0))
                rc->namingResources(true);
        }
    };
    const auto visitHeap = [&](const SwitchMetalRangeResource &use) {
        if (__unsafe_unretained SwitchMetalHeap *heap = (__bridge SwitchMetalHeap *)use.object; heap->_members)
            rc->useHeap(*heap->_members);
    };
    const bool singlePass = cb_->_plan.forEachRangeResource(from, to, [&](const SwitchMetalRangeResource &use) {
        switch (use.facts.kind) {
        case SwitchMetalResourceKind::Buffer:
            visitBuffer(use);
            break;
        case SwitchMetalResourceKind::Texture:
            visitTexture(use);
            break;
        case SwitchMetalResourceKind::Heap:
            visitHeap(use);
            break;
        default:
            break;
        }
    });
    if (!singlePass) {
        buffers(visitBuffer);
        textures(visitTexture);
        cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Heap, visitHeap);
    }
    if (hasNativePlane) {
        if (hasNativePlaneWrite) {
            for (size_t at = from; at < to; ++at) {
                const Cmd c = cb_->_plan.legacy(at);
                if (c.op == OpBlit || c.op == OpCompute) {
                    const size_t end = std::min(cb_->_plan.encoderEnd(at), to);
                    cb_->_plan.forEachResource(
                        at, end, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                            __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
                            if (texture->_raw.nativePlane != ~0u)
                                rc->requirePitch(texture->_raw.import, use.access & gm20b::ResourceUse::Write);
                        });
                } else if (c.op == OpRender) {
                    const SwitchMetalPass &pass = cb_->_passes[c.x];
                    for (const SwitchMetalPass::Color &a : pass.color) {
                        if (__unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)a.texture;
                            t && t->_raw.nativePlane != ~0u &&
                            (a.level || a.slice || pass.layers > 1 || a.resolve || t->_raw.planarStandIn ||
                             t->_raw.planar || t->_raw.ycbcr || t->_raw.standIn || t->_raw.rotation))
                            rc->requirePitch(t->_raw.import, true);
                        if (__unsafe_unretained SwitchMetalTexture *r = (SwitchMetalTexture *)a.resolve;
                            r && r->_raw.nativePlane != ~0u)
                            rc->requirePitch(r->_raw.import, true);
                    }
                }
            }
            textures([&](const SwitchMetalRangeResource &use) {
                if (!(use.access & gm20b::ResourceUse::Write))
                    return;
                __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
                if (texture->_raw.nativePlane != ~0u && rc->writeTexture(&texture->_raw) == &texture->_raw)
                    rc->requirePitch(texture->_raw.import, true);
            });
        }
        textures([&](const SwitchMetalRangeResource &use) {
            if (!(use.access & gm20b::ResourceUse::Sample))
                return;
            __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
            for (const gm20b::Texture *plane : {&texture->_raw, texture->_raw.luma, texture->_raw.chroma})
                if (plane && plane->nativePlane != ~0u && rc->readTexture(plane) == plane)
                    rc->requirePitch(plane->import, false);
        });
        textures([&](const SwitchMetalRangeResource &use) {
            __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
            if (!isNativePlane(texture->_raw))
                return;
            cleanBuffer(use);
            const bool writes = (use.access & gm20b::ResourceUse::Write) != 0;
            const bool explicitWrite = writes && (use.access & gm20b::ResourceUse::Explicit) != 0;
            if (explicitWrite)
                rc->namingResources(false);
            useTexture(rc, texture, writes);
            if (explicitWrite)
                rc->namingResources(true);
        });
    }
    rc->namingResources(false);
    if (!planar.empty()) {
        std::vector<__unsafe_unretained SwitchMetalSampler *> samplers;
        cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Sampler,
                                   [&](const SwitchMetalRangeResource &use) {
                                       samplers.push_back((__bridge SwitchMetalSampler *)use.object);
                                   });
        bool placed = d_->constexprMapsPlaced();
        for (__unsafe_unretained SwitchMetalTexture *owner : planar) {
            const uint8_t map = owner->_raw.levelZero ? gm20b::kLevelZeroMap : owner->_raw.addressMap;
            placed = placed && (!owner->_raw.levelZero || d_->constexprLevelZeroPlaced());
            for (__unsafe_unretained SwitchMetalSampler *sm : samplers)
                placed = placed && (!map || d_->samplerVariant(sm->_raw, map));
        }
        if (!placed) {
            encoder_ = SIZE_MAX;
            if (ahead_)
                return fail(PredEncPlanarClamp, "no sampler header for a planar texture's address modes");
            hit(cb_, PredEncPlanarClamp, 0, 0, "no sampler header left in the device's table for an address map");
            failCommandBuffer(cb_, @"no sampler header left in the device's table for a planar texture's address modes",
                              MTLCommandBufferErrorOutOfMemory, PredEncPlanarClamp);
            rc_->abandon();
            abandoned_ = true;
            return false;
        }
        for (__unsafe_unretained SwitchMetalTexture *owner : planar) {
            const bool recorded = std::any_of(converted_.begin(), converted_.end(), [&](const Conversion &c) {
                return c.t == owner;
            });
            if (!recorded) {
                uint32_t seed = 0;
                uint64_t writes = 0, nativeGen = 0;
                convertedCurrentNow(rc_, owner, seed, writes, nativeGen);
                converted_.push_back({owner, seed, writes, nativeGen});
            }
        }
    }
    return true;
}

// opaque borders' headers for the textures [from, to) samples (Sampler::bordered), which the draws' handles take. With no
// entry left in the sampler header table the command buffer fails OutOfMemory; encoded ahead, that is the commit's encode's
// to meet (fail's veto).
bool SwitchMetalRangeEncode::borderHeaders(size_t from, size_t to)
{
    bordered_.clear();
    cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Sampler, [&](const SwitchMetalRangeResource &use) {
        if (SwitchMetalSampler *s = (__bridge SwitchMetalSampler *)use.object; s->_raw.desc.border)
            bordered_.push_back(s);
    });
    if (bordered_.empty())
        return true;
    bool made = true;
    cb_->_plan.forEachResource(from, to, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
        if (use.access & gm20b::ResourceUse::Sample)
            for (__unsafe_unretained SwitchMetalSampler *s : bordered_)
                made &= d_->borderVariant(s->_raw, ((__bridge SwitchMetalTexture *)use.object)->_raw);
    });
    if (!made) {
        encoder_ = SIZE_MAX;
        if (ahead_)
            return fail(PredCallSamplerForeign, "no sampler header for an opaque border");
        hit(cb_, PredCallSamplerForeign, 0, 0, "no sampler header left in the device's table for an opaque border");
        failCommandBuffer(cb_, @"no sampler header left in the device's table for an opaque border",
                          MTLCommandBufferErrorOutOfMemory, PredCallSamplerForeign);
        rc_->abandon();
        abandoned_ = true;
        return false;
    }
    return true;
}

// An event between two encoders the range goes on across: a wait for a value its event holds, or a signal released into
// its event's word where it stands. From the commit on the range holds no other (gm20bFoldReachedWaits, inlineSignals);
// ahead of it the worker judges the run of events the event stands in as the commit's turn will
// (gm20bEventsCrossAhead), and a range the commit ends before where the worker reached is given back
// (gm20bPipelineTake). Ahead, the commit's list of inlined signals is the committing thread's.
bool SwitchMetalRangeEncode::crossesEvent(size_t at, Op op) const
{
    if (ahead_)
        return gm20bEventsCrossAhead(cb_, at, ended_);
    return op == OpWaitEvent || isInlineSignal(cb_, at);
}

// What an encode ahead cannot take from [from, until): work it is not built for, or what only the commit makes final;
// `stopAt`: the first command of the encoder it is in, or the command itself between encoders (an event)
uint32_t SwitchMetalRangeEncode::ineligible(size_t from, size_t until, size_t &stopAt)
{
    const SwitchMetalCommandPlan &plan = cb_->_plan;
    size_t begin = from;
    bool inside = false;
    for (size_t at = from; at < until; ++at) {
        const Op op = plan.operation(at).op;
        const bool begins = SwitchMetalCommandPlan::isEncoderBegin(op);
        if (begins) {
            begin = at;
            inside = true;
        }
        stopAt = inside ? begin : at;
        if (op == OpSignalEvent || op == OpWaitEvent) {
            if (!crossesEvent(at, op))
                return VetoOps;
            continue;
        }
        if (op == OpExecuteCommands || op == OpDrawPatches || op == OpDrawPatchesIndirect || op == OpPredicate ||
            op == OpExecuteKernels || op == OpResetCommands || op == OpCopyCommands)
            return VetoOps;
        if (op == OpDispatch) {
            const auto &dispatch = plan.dispatch(at);
            if (dispatch.pending || !dispatch.kernel || dispatch.surfaceSlots)
                return VetoOps;
        }
        if (op == OpEnd)
            inside = false;
        if (!begins)
            continue;
        const size_t end = plan.encoderEnd(at);
        // Converted, shadowed, and stand-in textures stay eligible ahead when already current and unwritten in this
        // range (verified again at resume() before the commit submits).
        uint32_t veto = 0;
        const bool checkShadows = ahead_ && (cb_->_sampledShadows || cb_->_standIns);
        if (__builtin_expect(checkShadows || (plan.rangeRoles(at, end) & SwitchMetalResourceFacts::Converted) != 0,
                             0)) {
            bool writesReady = false;
            const auto writtenUpToEnd = [&](__unsafe_unretained SwitchMetalTexture *owner) -> bool {
                if (!writesReady) {
                    writesReady = true;
                    size_t scanAt = aheadWritesEnd_ == SIZE_MAX ? from_ : aheadWritesEnd_;
                    if (scanAt < end) {
                        const size_t before = aheadWrites_.size();
                        while (scanAt < end) {
                            const Op wop = plan.operation(scanAt).op;
                            if (!SwitchMetalCommandPlan::isEncoderBegin(wop)) {
                                ++scanAt;
                                continue;
                            }
                            const size_t wend = std::min(plan.encoderEnd(scanAt), end);
                            if (wend <= scanAt)
                                break;
                            plan.forEachResource(scanAt, wend, SwitchMetalResourceKind::Texture,
                                                 [&](const SwitchMetalRangeResource &wuse) {
                                                     if (!(wuse.access & gm20b::ResourceUse::Write))
                                                         return;
                                                     __unsafe_unretained SwitchMetalTexture *wt =
                                                         (__bridge SwitchMetalTexture *)wuse.object;
                                                     void *key = wuse.facts.surfaceWrites
                                                                     ? static_cast<void *>(wuse.facts.surfaceWrites)
                                                                     : gm20bStorageOwnerPtr(wt);
                                                     aheadWrites_.emplace_back(key, wend);
                                                 });
                            scanAt = wend;
                        }
                        aheadWritesEnd_ = scanAt;
                        if (aheadWrites_.size() != before) {
                            std::sort(aheadWrites_.begin(), aheadWrites_.end(),
                                      [](const std::pair<void *, size_t> &a, const std::pair<void *, size_t> &b) {
                                          if (a.first != b.first)
                                              return uintptr_t(a.first) < uintptr_t(b.first);
                                          return a.second < b.second;
                                      });
                            size_t out = 0;
                            for (size_t i = 0; i < aheadWrites_.size(); ++i) {
                                if (out && aheadWrites_[out - 1].first == aheadWrites_[i].first)
                                    continue;
                                aheadWrites_[out++] = aheadWrites_[i];
                            }
                            aheadWrites_.resize(out);
                        }
                    }
                }
                void *key = writeTargetKey(owner);
                const auto it = std::lower_bound(aheadWrites_.begin(), aheadWrites_.end(), key,
                                                 [](const std::pair<void *, size_t> &e, void *k) {
                                                     return uintptr_t(e.first) < uintptr_t(k);
                                                 });
                return it != aheadWrites_.end() && it->first == key && it->second <= end;
            };
            plan.forEachResource(at, end, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                if (veto || !(use.access & gm20b::ResourceUse::Sample))
                    return;
                if (use.facts.roles & SwitchMetalResourceFacts::Converted) {
                    __unsafe_unretained SwitchMetalTexture *owner =
                        gm20bStorageOwner((__bridge SwitchMetalTexture *)use.object);
                    uint32_t seed = 0;
                    uint64_t writes = 0, nativeGen = 0;
                    if (!convertedCurrentNow(rc_, owner, seed, writes, nativeGen) || writtenUpToEnd(owner)) {
                        veto = VetoPlanar;
                        return;
                    }
                }
                if (!checkShadows)
                    return;
                __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                const gm20b::Texture &raw = t->_raw;
                if (raw.sampled || gm20b::xrPlanesPooled(raw) || raw.texelRows) {
                    if ((use.access & gm20b::ResourceUse::Write) ||
                        (!fresh_.count(t) && !shadowCurrentNow(rc_, generation_, t)) ||
                        writtenUpToEnd(gm20bStorageOwner(t))) {
                        veto = VetoShadows;
                        return;
                    }
                }
                // During ahead_ we never inspect cb_->_xrStandIns (owned by the recording thread); TegraGM20BMetalCubic.mm
                // halts ahead encoding with VetoShadows before any encoder that falls back to an xrPlanes stand-in.
                if (raw.standIn && !raw.xrPlanes) {
                    __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(t);
                    __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
                    if ((use.access & gm20b::ResourceUse::Write) ||
                        (!standInFresh_.count(holder) && !standInCurrentNow(rc_, generation_, holder)) ||
                        writtenUpToEnd(owner)) {
                        veto = VetoShadows;
                        return;
                    }
                }
            });
            if (veto)
                return veto;
        }
        if (op == OpRender && end > at && end <= until) {
            const auto &enc = plan.begin(at);
            if (!enc.hasNonDraw && !enc.hasZeroDraw) {
                at = end - 1;
                inside = false;
            }
        }
    }
    return 0;
}

// Encoded ahead, the encoder at `begin` is entered: its resources named, its opaque borders' sampler headers made, the
// fresh textures it uses first written ahead of it (where the end of the encoder before it did not). A surface it writes
// that an encoder before it read through the native image stops it: the whole range's encode names the pitch view to every
// encoder.
bool SwitchMetalRangeEncode::enter(size_t begin)
{
    const size_t end = cb_->_plan.encoderEnd(begin);
    if (!resources(begin, end))
        return false;
    if (__builtin_expect(rc_->hasNativeReads() && rc_->pitchAfterNativeRead(), 0)) {
        rc_->abandon();
        abandoned_ = true;
        return stop(VetoNative);
    }
    if (cb_->_borderSamplers && !borderHeaders(begin, end))
        return false;
    if (freshAt_ != begin) {
        freshAt_ = begin;
        if (firstContents_->claim(cb_, begin, end)) {
            const auto savedSeg = rc_->heldSegment();
            firstContents_->written(*rc_);
            rc_->restoreHeldSegment(savedSeg);
        }
    }
    return true;
}

bool SwitchMetalRangeEncode::step(size_t until)
{
    if (!whole_) {
        until = std::min(until, to_);
        // the encoder beginning at `until` too: the end before it is encoded now and looks into it
        size_t scan = until;
        if (ahead_ && until < to_ && until < ended_ &&
            SwitchMetalCommandPlan::isEncoderBegin(cb_->_plan.operation(until).op))
            scan = std::min(cb_->_plan.encoderEnd(until), ended_);
        size_t stopAt = 0;
        if (const uint32_t veto = ineligible(at_, scan, stopAt)) {
            const bool clean = stopAt > at_ || (stopAt == at_ && betweenEncoders());
            if (!ahead_ || !clean) {
                rc_->abandon();
                abandoned_ = true;
                return stop(veto);
            }
            halt_ = to_ = stopAt;
            until = std::min(until, stopAt);
            cb_->_aheadStopped.fetch_or(veto, std::memory_order_relaxed);
        }
    }

    struct AheadStepUntilGuard {
        size_t prev;

        explicit AheadStepUntilGuard(size_t value) : prev(gm20bAheadStepUntil())
        {
            gm20bAheadStepUntil() = value;
        }

        ~AheadStepUntilGuard()
        {
            gm20bAheadStepUntil() = prev;
        }
    } stepUntilGuard(ahead_ ? until : SIZE_MAX);

    SWITCH_METAL_ENCODE_BEGIN(loopSpan, Loop);
    const bool own = !ahead_;
    for (; at_ < until; ++at_) {
        const SwitchMetalPlanOperation op = own ? cb_->_plan.ownOperation(at_) : cb_->_plan.operation(at_);
        if (ahead_ && op.op == OpSignalEvent)
            prefixSawEvent_ = true;
        if (!whole_ && SwitchMetalCommandPlan::isEncoderBegin(op.op) && !enter(at_))
            return false;
        if (!command(at_, op))
            return false;
        if (!rewritten_.empty() && !continuing_ && op.op == OpEnd && !remakeImages(at_ + 1))
            return false;
    }
    SWITCH_METAL_ENCODE_END(loopSpan);
    return true;
}

// The range's GPU event waits are on producers this channel orders, or that succeeded. False: one failed (the command
// buffer's error), or one is pending on a channel made again since (producerPending())
bool SwitchMetalRangeEncode::producersOrdered()
{
    const gm20b::EventDependencyState producers = validateNativeEventWaits(cb_, generation_);
    if (producers == gm20b::EventDependencyState::ready)
        return true;
    rc_->abandon();
    abandoned_ = true;
    producerPending_ = producers == gm20b::EventDependencyState::blocked;
    *why_ = "an event producer failed or is pending on a channel made again since";
    return false;
}

bool SwitchMetalRangeEncode::resume(size_t to, const char **why)
{
    why_ = why;
    to_ = to;
    ahead_ = false;
    sampledShadows_ = bool(cb_->_sampledShadows);
    standIns_ = cb_->_standIns || !cb_->_xrStandIns.empty();
    if (!producersOrdered())
        return false;
    // a surface it read through its native view before the commit, published or written since: the whole encode reads it
    // again
    if (!rc_->nativeReadsCurrent() || !aheadMemoHitsCurrent()) {
        rc_->abandon();
        abandoned_ = true;
        return stop(VetoNative);
    }
    const SwitchMetalCommandPlan &plan = cb_->_plan;
    WrittenTargetIndex writesAll, writesTail;
    if (!converted_.empty() || (at_ < to_ && (sampledShadows_ || standIns_)))
        writesAll.collectEncoders(plan, from_, to_, true);
    if (at_ < to_ && (!fresh_.empty() || !standInFresh_.empty()))
        writesTail.collectEncoders(plan, at_, to_, true);
    for (const Conversion &c : converted_) {
        uint32_t seed = 0;
        uint64_t writes = 0, nativeGen = 0;
        if (!convertedCurrentNow(rc_, c.t, seed, writes, nativeGen) || seed != c.seed || writes != c.writes ||
            nativeGen != c.nativeGeneration || writesAll.written(c.t)) {
            rc_->abandon();
            abandoned_ = true;
            return stop(VetoPlanar);
        }
    }
    for (auto it = fresh_.begin(); it != fresh_.end();) {
        __unsafe_unretained SwitchMetalTexture *t = *it;
        if (!shadowCurrentNow(rc_, generation_, t)) {
            rc_->abandon();
            abandoned_ = true;
            return stop(VetoShadows);
        }
        if (at_ < to_ && writesTail.written(gm20bStorageOwner(t), t))
            it = fresh_.erase(it);
        else
            ++it;
    }
    if (!standInFresh_.empty()) {
        bool stale = false;
        std::vector<__unsafe_unretained SwitchMetalTexture *> drop;
        for (size_t at = from_; at < at_ && !stale;) {
            const Op op = plan.ownOperation(at).op;
            if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
                ++at;
                continue;
            }
            const size_t end = std::min(plan.ownBegin(at).end, at_);
            if (end <= at)
                break;
            plan.forEachResource(at, end, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                if (stale || !(use.access & gm20b::ResourceUse::Sample))
                    return;
                __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(t);
                if (!standInFresh_.count(holder))
                    return;
                if (!standInCurrentNow(rc_, generation_, holder)) {
                    stale = true;
                    return;
                }
                if (at_ < to_ && writesTail.written(gm20bStorageOwner(holder), holder))
                    drop.push_back(holder);
            });
            at = end;
        }
        if (stale) {
            rc_->abandon();
            abandoned_ = true;
            return stop(VetoShadows);
        }
        for (__unsafe_unretained SwitchMetalTexture *holder : drop)
            standInFresh_.erase(holder);
    }
    if (at_ < to_ && (sampledShadows_ || standIns_)) {
        for (size_t at = at_; at < to_;) {
            const Op op = plan.ownOperation(at).op;
            if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
                ++at;
                continue;
            }
            const size_t end = std::min(plan.ownBegin(at).end, to_);
            if (end <= at)
                break;
            plan.forEachResource(at, end, SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
                if (!(use.access & gm20b::ResourceUse::Sample))
                    return;
                __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                if (sampledShadows_ && !fresh_.count(t) && shadowCurrentNow(rc_, generation_, t) &&
                    !writesAll.written(gm20bStorageOwner(t), t))
                    fresh_.insert(t);
                if (standIns_) {
                    __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(t);
                    __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(holder);
                    if (!standInFresh_.count(holder) && standInCurrentNow(rc_, generation_, holder) &&
                        !writesAll.written(owner, holder))
                        standInFresh_.insert(holder);
                }
            });
            at = end;
        }
    }
    return true;
}

bool SwitchMetalRangeEncode::prefixReadyToSeal(size_t to) const
{
    if (!canFlushPrefix() || at_ != to || from_ >= to)
        return false;
    if (!rc_->nativeReadsCurrent() || !aheadMemoHitsCurrent())
        return false;
    const SwitchMetalCommandPlan &plan = cb_->_plan;
    WrittenTargetIndex written;
    bool safe = true;
    const bool needWritten = !converted_.empty();
    for (size_t at = from_; at < to && safe;) {
        const Op op = plan.operation(at).op;
        if (!SwitchMetalCommandPlan::isEncoderBegin(op)) {
            ++at;
            continue;
        }
        const size_t end = std::min(plan.encoderEnd(at), to);
        if (end <= at)
            break;
        const bool cached = plan.forEachRangeResource(at, end, [&](const SwitchMetalRangeResource &use) {
            if (!safe || !use.object)
                return;
            if (use.access & gm20b::ResourceUse::Write) {
                if (use.facts.kind == SwitchMetalResourceKind::Buffer) {
                    safe = false;
                    return;
                }
                if (use.facts.kind == SwitchMetalResourceKind::Texture) {
                    __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
                    __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(t);
                    const MTLStorageMode mode = owner->_descriptor.storageMode;
                    const bool privateOrMemoryless =
                        !owner->_buffer && !owner->_surface &&
                        (mode == MTLStorageModePrivate || mode == MTLStorageModeMemoryless);
                    const bool surfaceTarget = owner->_surface != nullptr && !owner->_buffer && !owner->_raw.texelRows;
                    if (!privateOrMemoryless && !surfaceTarget) {
                        safe = false;
                        return;
                    }
                    if (needWritten)
                        written.add(owner, t);
                }
            } else if (use.facts.kind == SwitchMetalResourceKind::Buffer) {
                __unsafe_unretained SwitchMetalBuffer *b = (__bridge SwitchMetalBuffer *)use.object;
                if (b->_raw.hostVisible && !b->_raw.wc) {
                    safe = false;
                    return;
                }
            }
        });
        if (!cached)
            return false;
        at = end;
    }
    if (!safe)
        return false;
    if (needWritten)
        written.finish();
    for (const Conversion &c : converted_) {
        uint32_t seed = 0;
        uint64_t writes = 0, nativeGen = 0;
        if (!convertedCurrentNow(rc_, c.t, seed, writes, nativeGen) || seed != c.seed || writes != c.writes ||
            nativeGen != c.nativeGeneration || written.written(c.t))
            return false;
    }
    for (__unsafe_unretained SwitchMetalTexture *t : fresh_)
        if (!shadowCurrentNow(rc_, generation_, t))
            return false;
    if (!standInFresh_.allHolders([&](__unsafe_unretained SwitchMetalTexture *holder) {
            return standInCurrentNow(rc_, generation_, holder);
        }))
        return false;
    return true;
}

void SwitchMetalRangeEncode::reset()
{
    if (rc_ && !abandoned_ && !sealed_)
        rc_->abandon();
    cb_ = nil;
    d_ = nullptr;
    rc_ = nullptr;
    why_ = nullptr;
    from_ = to_ = at_ = 0;
    ended_ = halt_ = 0;
    whole_ = true;
    ahead_ = abandoned_ = sealed_ = producerPending_ = false;
    prefixSawEvent_ = false;
    aheadEndedEncoders_ = 0;
    veto_ = 0;
    sampledShadows_ = standIns_ = false;
    generation_ = 0;
    firstContents_.reset();
    counters_.reset();
    re_ = nullptr;
    be_ = nullptr;
    ceActive_ = false;
    serialCompute_ = computeUnit_ = unitWithheld_ = continuing_ = false;
    clearKernelShadows();
    stateCursor_ = {};
    namedBytesChunk_ = UINT32_MAX;
    fused_ = {};
    fusedAt_ = renderBegin_ = encoder_ = freshAt_ = SIZE_MAX;
    for (uint32_t j = 0; j < passDesc_.count && j < 8; ++j)
        passDesc_.color[j] = {};
    passDesc_.count = 0;
    passDesc_.depthStencil = {};
    passDesc_.separate = {};
    if (__builtin_expect(passHadWrittenPlanes_, 0)) {
        for (auto &w : passDesc_.writtenPlanes)
            w = {};
        passDesc_.morePlanes = nullptr;
        passDesc_.morePlaneCount = 0;
        passHadWrittenPlanes_ = false;
    }
    passDesc_.noWrittenPlanes = true;
    passDraws_ = 0;
    passDrew_ = false;
    standInLoads_.clear();
    standInStores_.clear();
    planarScratch_ = {};
    planesWritten_.clear();
    planarImagesCurrent_.clear();
    encoderPlanarCurrent_.clear();
    overlapStores_.clear();
    overlapLoaded_.clear();
    backings_ = {};
    planeLoads_.clear();
    loadedReach_ = {};
    loadedTargets_ = 0;
    formatTargets_.clear();
    formatStores_.clear();
    planeImages_.clear();
    resolves_.clear();
    resolveTargets_.clear();
    turned_ = {};
    depthResolve_ = {};
    stencilResolve_ = {};
    bordered_.clear();
    converted_.clear();
    vicWaits_.clear();
    rewritten_.clear();
    fresh_.clear();
    for (gm20b::Texture &t : levelTargets_)
        t = {};
    zetaPart_ = {};
    separatePart_[0] = separatePart_[1] = {};
    separateResolved_[0] = separateResolved_[1] = nullptr;
    depth16Scratch_ = nullptr;
    shadowsWritten_.clear();
    standInsWritten_.clear();
    planesImaged_.clear();
    morePlanes_.clear();
    standInFresh_.clear();
    codes_.clear();
    codeParts_.clear();
    pendingBackdropMemos_.clear();
    memoBypassedTargets_.clear();
    memoCopyOwners_.clear();
    realOwnerWrites_.clear();
    aheadMemoChecks_.clear();
    aheadWrites_.clear();
    aheadWritesEnd_ = SIZE_MAX;
#if SWITCH_METAL_DIAGNOSTICS
    levelPasses_ = 0;
#endif
}

SwitchMetalEncoded encodeRaw(SwitchMetalCommandBuffer *cb, size_t from, size_t to, const char **why)
{
    SwitchMetalRangeEncode &encode = gm20bRangeEncode();
    // what was encoded ahead of the commit goes on: the rest of the range, then the seal; one that stopped submitted
    // nothing, and the range is encoded whole
    if (gm20bPipelineTake(cb, from, to)) {
        const bool encoded = encode.resume(to, why) && encode.step(to) && encode.seal(to);
        const uint32_t veto = !encoded ? encode.vetoed() : 0;
        const bool waits = encode.producerPending();
        encode.reset();
        if (encoded) {
            gm20bPipelineSealed(cb, to);
            return SwitchMetalEncoded::submitted;
        }
        cb->_released.clear();
        gm20bPipelineAbandoned(cb, veto);
        if (!veto)
            return waits ? SwitchMetalEncoded::producerPending : SwitchMetalEncoded::stopped;
    }
    const bool encoded = encode.open(cb, from, to, true, why) && encode.step(to) && encode.seal(to);
    const bool waits = encode.producerPending();
    encode.reset();
    if (!encoded) {
        cb->_released.clear();
        return waits ? SwitchMetalEncoded::producerPending : SwitchMetalEncoded::stopped;
    }
    gm20bPipelineSealed(cb, to);
    return SwitchMetalEncoded::submitted;
}

namespace {

struct DirectPlanSink {
    gm20b::CommandBuffer &commands;
    gm20b::RenderEncoder *render;
    gm20b::PassUses *passUses;
    const gm20b::Buffer *bytesChunks;
    const uint8_t *shadowData;
    const uint64_t *viewArrays;
    uint32_t namedBytesChunk;

    void buffer(uint32_t stage, uint32_t slot, const gm20b::BufferBinding &binding)
    {
        if (stage == 1)
            render->setVertexStride(slot, binding.stride);
        if (binding.source == gm20b::BufferBinding::Source::Offset) {
            render->setBufferOffset(stage, slot, binding.offset);
            return;
        }
        if (binding.source == gm20b::BufferBinding::Source::Bytes) {
            const gm20b::Buffer &chunk = bytesChunks[binding.chunk];
            if (!chunk.wc)
                commands.clean(chunk.cpu + binding.offset, std::max<uint32_t>((binding.length + 255) & ~255u, 256));
            const uint8_t *cpu = binding.shadow ? shadowData + binding.shadow - 1
                                                : (stage == 1 && chunk.wc ? nullptr : chunk.cpu + binding.offset);
            if (namedBytesChunk != binding.chunk) {
                commands.use(chunk, false);
                namedBytesChunk = binding.chunk;
            }
            render->setNamedBytesAt(int(stage), slot, chunk.va + binding.offset, binding.length, cpu, chunk.va);
            return;
        }
        __unsafe_unretained SwitchMetalBuffer *object = (__bridge SwitchMetalBuffer *)binding.object;
        if (object) {
            if (object->_raw.import)
                commands.requirePitch(object->_raw.import, false);
            if (object->_raw.hostVisible && !object->_raw.wc)
                commands.clean(object->_raw.cpu, object->_raw.length, false);
            useBuffer(&commands, object, false);
        }
        render->setBuffer(stage, slot, object ? &object->_raw : nullptr, binding.offset);
    }

    void texture(uint32_t stage, uint32_t slot, void *value)
    {
        __unsafe_unretained SwitchMetalTexture *object = (__bridge SwitchMetalTexture *)value;
        if (object) {
            if (object->_raw.import)
                commands.requirePitch(object->_raw.import, false);
            if (object->_buffer && object->_buffer->_raw.hostVisible && !object->_buffer->_raw.wc)
                commands.clean(object->_buffer->_raw.cpu, object->_buffer->_raw.length, false);
            useTexture(&commands, object, false);
            passUses->sample(gm20b::hazardImage(object->_raw), false);
        }
        render->setTexture(int(stage), slot, object ? &object->_raw : nullptr);
    }

    void sampler(uint32_t stage, uint32_t slot, void *value)
    {
        __unsafe_unretained SwitchMetalSampler *object = (__bridge SwitchMetalSampler *)value;
        render->setSampler(int(stage), slot, object ? &object->_raw : nullptr);
    }

    void inlineScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h, bool set)
    {
        if (set)
            render->setScissor(x, y, w, h);
        else
            render->setScissor(0, 0, render->areaWidth(), render->areaHeight());
    }

    void raster(const gm20b::RasterState &next, const gm20b::RasterState *previous)
    {
        applyNativeRasterState(render, next, previous, viewArrays,
                               [](const gm20b::RasterState &s, SwitchMetalPipeline *pipeline) {
                                   gm20b::Pipeline *native = static_cast<gm20b::Pipeline *>(s.nativePipeline);
                                   return (!native && pipeline) ? pipeline->_raw : native;
                               });
    }
};

bool directPassBodySafe(const SwitchMetalCommandPlan &plan, size_t begin, const SwitchMetalPass &pass)
{
    const SwitchMetalPlanBegin &header = plan.ownBegin(begin);
    if (header.hasNonDraw || header.unfinalDraws || pass.positions.count || (!pass.depth && pass.testsHiddenZeta))
        return false;
    std::array<__unsafe_unretained SwitchMetalTexture *, 10> targets{};
    bool anyTarget = false;
    for (uint8_t cm = pass.colorMask; cm; cm &= uint8_t(cm - 1)) {
        const unsigned j = unsigned(__builtin_ctz(cm));
        const SwitchMetalPass::Color &a = pass.color[j];
        if (!a.texture)
            continue;
        __unsafe_unretained SwitchMetalTexture *tex = (SwitchMetalTexture *)a.texture;
        if (!gm20b::fusionTargetEligible(tex->_raw, a.level | a.slice))
            return false;
        targets[j] = tex;
        anyTarget = true;
    }
    for (size_t i = 0; i < 2; ++i) {
        const auto &z = pass.zeta[i];
        if (!z.texture)
            continue;
        __unsafe_unretained SwitchMetalTexture *tex = (SwitchMetalTexture *)z.texture;
        if (!gm20b::fusionTargetEligible(tex->_raw, z.level | z.slice))
            return false;
        targets[8 + i] = tex;
        anyTarget = true;
    }
    if (!anyTarget)
        return false;
    bool safe = true;
    for (size_t opAt = begin + 1; opAt + 1 < header.end && safe; ++opAt) {
        plan.forEachOwnOpUse(opAt, [&](const gm20b::ResourceUse &use) {
            if (!safe || !use.object)
                return;
            const SwitchMetalResourceFacts *facts = plan.factsOf(use.object, use.slot);
            const bool isTexture = facts && facts->kind == SwitchMetalResourceKind::Texture;
            const bool isBuffer = facts && facts->kind == SwitchMetalResourceKind::Buffer;
            __unsafe_unretained SwitchMetalTexture *texture =
                isTexture ? (__bridge SwitchMetalTexture *)use.object : nil;
            __unsafe_unretained SwitchMetalBuffer *buffer = isBuffer ? (__bridge SwitchMetalBuffer *)use.object : nil;
            bool skip = false;
            if (gm20bUseUnsafeAgainstTargets(targets, texture, buffer, use.access, skip)) {
                safe = false;
                return;
            }
            if (skip)
                return;
            if (texture && texture->_raw.converted())
                for (const gm20b::Texture *plane : {texture->_raw.luma, texture->_raw.chroma})
                    if (plane && gm20bTextureOverlapsTargets(targets, *plane)) {
                        safe = false;
                        return;
                    }
        });
    }
    return safe;
}

}  // namespace

__attribute__((objc_externally_retained)) SwitchMetalDirectResult encodeDirectRender(SwitchMetalCommandBuffer *cb,
                                                                                     gm20b::RetirementWrites &writes,
                                                                                     gm20b::CpuCompletion &cpu,
                                                                                     uint32_t &encoderCount,
                                                                                     const char **why)
{
    gm20b::Device &d = *gRM->raw;
    if (!d.directRingsReady())
        return SwitchMetalDirectResult::Fallback;

    struct NonBlockingGuard {
        gm20b::Device &dev;

        explicit NonBlockingGuard(gm20b::Device &device) : dev(device)
        {
            dev.setNonBlockingEncode(true);
        }

        ~NonBlockingGuard()
        {
            dev.setNonBlockingEncode(false);
        }
    } nonBlocking(d);

    gm20b::CommandBuffer *rc = d.begin();
    if (!rc)
        return SwitchMetalDirectResult::Fallback;
    if (d.wouldBlock()) {
        rc->abandon();
        return SwitchMetalDirectResult::Fallback;
    }
    const uint64_t generation = d.channelGeneration();
    rc->internalCompletion();
    rc->quietEnd = false;

    static thread_local std::vector<__unsafe_unretained SwitchMetalTexture *> writtenTex;
    writtenTex.clear();
    const auto noteWrittenTex = [&](__unsafe_unretained SwitchMetalTexture *t) {
        if (std::find(writtenTex.begin(), writtenTex.end(), t) == writtenTex.end())
            writtenTex.push_back(t);
    };

    const SwitchMetalCommandPlan &plan = cb->_plan;
    const size_t total = plan.size();
    gm20b::RenderEncoder *re = nullptr;
    size_t openBegin = SIZE_MAX;
    bool continuing = false;
    int8_t openBodySafe = -1;
    gm20b::StateCursor cursor;
    gm20b::PassUses passUses;
    DirectPlanSink sink{
        *rc,       nullptr, &passUses, cb->_bytes.chunks.ownData(), cb->_shadow.ownData(), plan.viewArrays.ownData(),
        UINT32_MAX};
    encoderCount = 0;

    for (size_t at = 0; at < total; ++at) {
        const SwitchMetalPlanOperation op = plan.ownOperation(at);
        if (op.op == OpDraw) {
            if (!re) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            const SwitchMetalPlanDraw &draw = plan.drawAt(op.payload, true);
            if (cursor.render != draw.state)
                gm20b::applyRenderState(plan, draw.state, cursor, sink, true);
            if (!re->draw(draw.primitive, draw.first, draw.count, draw.instances, draw.baseInstance, why) ||
                d.wouldBlock()) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            continue;
        }
        if (op.op == OpEnd) {
            cursor.reset();
            if (d.wouldBlock()) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            if (re && at + 1 < total && plan.ownOperation(at + 1).op == OpRender) {
                const auto &openHeader = plan.ownBegin(openBegin);
                const auto &nextHeader = plan.ownBegin(at + 1);
                const SwitchMetalPass &openPass = cb->_passes.own(openHeader.pass);
                const SwitchMetalPass &nextPass = cb->_passes.own(nextHeader.pass);
                const bool coalesceClears = isClearOnlyPassHeader(openHeader) && isClearOnlyPassHeader(nextHeader);
                if (!re->turned() && canFusePassHeaders(openPass, nextPass, coalesceClears) &&
                    fusionTestedLaidOut(cb, openBegin, at + 1, true)) {
                    if (openBodySafe < 0)
                        openBodySafe = directPassBodySafe(plan, openBegin, openPass) ? 1 : 0;
                    if (openBodySafe > 0 && directPassBodySafe(plan, at + 1, nextPass)) {
                        continuing = true;
                        openBodySafe = 1;
                        continue;
                    }
                }
            }
            if (re) {
                re->plan(passUses);
                re->end();
                re = nullptr;
                sink.render = nullptr;
                openBegin = SIZE_MAX;
                openBodySafe = -1;
            }
            if (d.wouldBlock()) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            continue;
        }
        if (op.op == OpRender) {
            if (continuing) {
                continuing = false;
                openBegin = at;
                cursor.reset();
                ++encoderCount;
                const auto &header = plan.ownBegin(at);
                const SwitchMetalPass &pass = cb->_passes.own(header.pass);
                continuePlannedRenderPass(*re, pass, header);
                continue;
            }
            if (re) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            openBegin = at;
            openBodySafe = -1;
            cursor.reset();
            ++encoderCount;
            const SwitchMetalPass &pass = cb->_passes.own(plan.ownBegin(at).pass);
            gm20b::PassDesc p;
            p.mayFetch = false;
            p.metalDraws = true;
            for (uint8_t cm = pass.colorMask; cm; cm &= uint8_t(cm - 1)) {
                const unsigned j = unsigned(__builtin_ctz(cm));
                const SwitchMetalPass::Color &a = pass.color[j];
                __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)a.texture;
                if (t->_raw.import)
                    rc->requirePitch(t->_raw.import, true);
                if (t->_buffer && t->_buffer->_raw.hostVisible && !t->_buffer->_raw.wc)
                    rc->clean(t->_buffer->_raw.cpu, t->_buffer->_raw.length, true);
                useTexture(rc, t, true);
                noteWrittenTex(t);
                p.color[j].texture = &t->_raw;
                p.color[j].load = a.load == MTLLoadActionClear  ? gm20b::ColorAttachment::Clear
                                  : a.load == MTLLoadActionLoad ? gm20b::ColorAttachment::Load
                                                                : gm20b::ColorAttachment::DontCare;
                p.color[j].store = a.store == MTLStoreActionStore;
                p.color[j].discard = !p.color[j].store;
                const MTLClearColor k = a.clear;
                const double exact[4] = {k.red, k.green, k.blue, k.alpha};
                if (!gm20b::integerClearSlots(t->_raw.format, exact, p.color[j].clear))
                    for (int c = 0; c < 4; c++)
                        p.color[j].clear[c] = float(exact[c]);
                p.count = j + 1;
            }
            if (__unsafe_unretained SwitchMetalTexture *z = (SwitchMetalTexture *)pass.depth) {
                if (z->_raw.import)
                    rc->requirePitch(z->_raw.import, true);
                if (z->_buffer && z->_buffer->_raw.hostVisible && !z->_buffer->_raw.wc)
                    rc->clean(z->_buffer->_raw.cpu, z->_buffer->_raw.length, true);
                useTexture(rc, z, true);
                noteWrittenTex(z);
                p.depthStencil.texture = &z->_raw;
                p.depthStencil.clearDepth = pass.zeta[0].texture && pass.depthLoad == MTLLoadActionClear;
                p.depthStencil.clearStencil = pass.zeta[1].texture && pass.stencilLoad == MTLLoadActionClear;
                p.depthStencil.loaded = (pass.zeta[0].texture && pass.depthLoad == MTLLoadActionLoad) ||
                                        (pass.zeta[1].texture && pass.stencilLoad == MTLLoadActionLoad);
                p.depthStencil.stored = (pass.zeta[0].texture && pass.zeta[0].store != MTLStoreActionDontCare) ||
                                        (pass.zeta[1].texture && pass.zeta[1].store != MTLStoreActionDontCare);
                p.depthStencil.resolved = pass.depthResolve != nil || pass.stencilResolve != nil;
                p.depthStencil.depthEnabled = (pass.zetaAspects & 1) != 0;
                p.depthStencil.stencilEnabled = (pass.zetaAspects & 2) != 0;
                p.depthStencil.depth = gm20b::metalClearDepth(pass.clearDepth, z->_raw.format);
                p.depthStencil.stencil = pass.clearStencil;
            }
            p.width = uint32_t(std::min<NSUInteger>(pass.width, UINT32_MAX));
            p.height = uint32_t(std::min<NSUInteger>(pass.height, UINT32_MAX));
            p.layers = 1;
            re = rc->render(p, why);
            if (!re || d.wouldBlock()) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            sink.render = re;
            planSplitPrograms(cb, at, *re, true, total);
            passUses.reset();
            passUses.known = true;
            continue;
        }
        if (op.op == OpDrawIndexed) {
            if (!re) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            const SwitchMetalPlanDraw &draw = plan.drawAt(op.payload, true);
            if (cursor.render != draw.state)
                gm20b::applyRenderState(plan, draw.state, cursor, sink, true);
            __unsafe_unretained SwitchMetalBuffer *indices = (__bridge SwitchMetalBuffer *)draw.indices;
            if (indices->_raw.import)
                rc->requirePitch(indices->_raw.import, false);
            if (indices->_raw.hostVisible && !indices->_raw.wc)
                rc->clean(indices->_raw.cpu, indices->_raw.length, false);
            useBuffer(rc, indices, false);
            if (!re->drawIndexed(draw.primitive, draw.count, draw.indexType == MTLIndexTypeUInt16 ? 2 : 4,
                                 &indices->_raw, draw.indexOffset, draw.instances, draw.baseVertex, draw.baseInstance,
                                 why) ||
                d.wouldBlock()) {
                rc->abandon();
                return SwitchMetalDirectResult::Fallback;
            }
            continue;
        }
        rc->abandon();
        return SwitchMetalDirectResult::Fallback;
    }

    if (re) {
        re->plan(passUses);
        re->end();
        re = nullptr;
    }
    if (d.wouldBlock()) {
        rc->abandon();
        return SwitchMetalDirectResult::Fallback;
    }
    uint32_t seq = 0;
    const bool committed = rc->commit(seq);
    if (!committed) {
        if (rc->admissionBlocked) {
            rc->abandon();
            return SwitchMetalDirectResult::Fallback;
        }
        if (!rc->setRefused.empty() && !rc->partial) {
            failCommandBuffer(cb, [NSString stringWithUTF8String:rc->setRefused.c_str()]);
            rc->abandon();
            return SwitchMetalDirectResult::Failed;
        }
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
        else if (rc->partial)
            failCommandBuffer(
                cb,
                [NSString stringWithFormat:@"The GPU driver ran part of the command buffer and the kernel refused the "
                                           @"rest: %s",
                                           reason],
                MTLCommandBufferErrorInternal, PredEncKernel);
        else
            failCommandBuffer(
                cb, [NSString stringWithFormat:@"The GPU driver did not submit the command buffer: %s", reason],
                MTLCommandBufferErrorInternal, PredEncKernel);
        nameFailure(cb, PredEncKernel);
        hit(cb, PredEncKernel, uint32_t(rc->kernelResult ? rc->kernelResult : rc->nativeError), 0, reason);
        rc->abandon();
        return SwitchMetalDirectResult::Failed;
    }
    if (rc->skips)
        skip(cb, refusalPred(rc->skipped.id), rc->skipped.a, uint64_t(rc->skipped.b) | uint64_t(rc->skipped.c) << 32,
             "a draw Apple's driver draws nothing defined for: skipped", rc->skips);

    writes.buffers.clear();
    writes.textures.clear();
    static thread_local std::vector<const gm20b::Buffer *> cached;
    cached.clear();
    for (__unsafe_unretained SwitchMetalTexture *t : writtenTex) {
        __unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(t);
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
        __atomic_store_n(&t->_shadowCurrent, false, __ATOMIC_RELEASE);
        __atomic_store_n(&owner->_shadowCurrent, false, __ATOMIC_RELEASE);
        __atomic_store_n(&t->_standInCurrent, false, __ATOMIC_RELEASE);
        __atomic_store_n(&owner->_standInCurrent, false, __ATOMIC_RELEASE);
        noteSurfaceWrite(owner->_surfaceWrites);
        writes.textures.push_back((__bridge void *)t);
        if (__unsafe_unretained SwitchMetalBuffer *buf = owner->_buffer) {
            void *bp = (__bridge void *)buf;
            if (std::find(writes.buffers.begin(), writes.buffers.end(), bp) == writes.buffers.end()) {
                writes.buffers.push_back(bp);
                if (buf->_raw.hostVisible && !buf->_raw.wc && buf->_raw.cpu)
                    cached.push_back(&buf->_raw);
            }
        }
    }
    cpu = d.captureCpuCompletion(seq, generation, cached);
    cb->_seqno = seq;
    cb->_channelGeneration = generation;
    cb->_stamp = rc->stamp;
    cb->_rangeQuiet = false;
    cb->_rangeHeld = false;
    cb->_rangeLoopStamp = 0;
#if SWITCH_METAL_DIAGNOSTICS
    if (!cb->_firstStamp)
        cb->_firstStamp = rc->stamp;
    cb->_pipelineEncoders = encoderCount;
    gRM->stats.sealedEncoders.fetch_add(encoderCount, std::memory_order_relaxed);
    gRM->stats.raw.fetch_add(1, std::memory_order_relaxed);
    if (rc->draws)
        gRM->stats.draws.fetch_add(rc->draws, std::memory_order_relaxed);
    if (rc->passes)
        gRM->stats.passes.fetch_add(rc->passes, std::memory_order_relaxed);
#endif
#if SWITCH_METAL_STATS
    if (!cb->_kickedTicks)
        cb->_kickedTicks = mach_absolute_time();
#endif
    return SwitchMetalDirectResult::Submitted;
}
