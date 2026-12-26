// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalPlanAdapters.h"
#import "TegraGM20BMetalPassErrors.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalReach.h"
#import "TegraGM20BMetalSplitPlan.h"
#import "TegraGM20BMetalIndirect.h"
#import "TegraGM20BMetalIndirectCompute.h"
#import "TegraGM20BMetalTargetViews.h"
#include "compute_lookup.h"
#include "clear.h"
#include "srgb_pair.h"
#include "xr_parts.h"
#include "xr_pools.h"

static void noteWritten(std::vector<__unsafe_unretained SwitchMetalTexture *> &list, SwitchMetalTexture *t)
{
    if (std::find(list.begin(), list.end(), t) == list.end())
        list.push_back(t);
}

// textures sampled through a pool image (rows 16 but not 32 apart, gm20b::Texture::sampled): refreshed from their texels by the
// copy engine before the first pass that samples them, and again after work here wrote them (m2v copies such a surface into
// its shadow at each encoder that uses it once written since); a texture over a buffer, and a texel buffer held in a pool
// of a block-linear surface's rows (texel_rows.h), before every pass that samples it, as any work may write the
// buffer's bytes or the surface's rows. One the pass's draws store into is copied back after it.
void SwitchMetalRangeEncode::refresh(size_t pass)
{
    cb_->_plan.forEachResource(
        pass, cb_->_plan.encoderEnd(pass), SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
            if (!(use.access & gm20b::ResourceUse::Sample))
                return;
            __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)use.object;
            if (gm20b::xrPlanesPooled(t->_raw)) {
                // what the pass writes of it lands in its planes' rows: their pools go stale
                const bool held =
                    (use.access & gm20b::ResourceUse::Write) ? fresh_.erase(t) != 0 : !fresh_.insert(t).second;
                if (!held) {
                    const auto savedSeg = rc_->heldSegment();
                    gm20b::fillXrPools(*rc_, t->_raw);
                    rc_->restoreHeldSegment(savedSeg);
                    fusedAt_ = SIZE_MAX;
                }
                return;
            }
            const gm20b::Texture &x = t->_raw;
            if (rc_->readTexture(&x) != &x || !(x.sampled || x.texelRows))
                return;
            if (use.access & gm20b::ResourceUse::Write)
                noteWritten(shadowsWritten_, t);
            if (!x.surfaceView && !x.texelRows && t->_kind != SwitchMetalTextureBuffer && !fresh_.insert(t).second)
                return;
            if (x.texelRows)
                standInFresh_.erase(t);
            const auto savedSeg = rc_->heldSegment();
            gm20b::BlitEncoder *b = rc_->blit();
            gm20bMoveShadowImage(*b, x, true);
            b->end();
            rc_->restoreHeldSegment(savedSeg);
            fusedAt_ = SIZE_MAX;
        });
}

// A stand-in's conversion that failed: the stand-in and its pass are the driver's own, so the command buffer fails with
// the driver's error or for want of memory, its line naming the step
static void standInFails(SwitchMetalCommandBuffer *cb, bool ahead, const char *why, MTLCommandBufferError code)
{
    if (ahead)
        return;
    SWITCH_REFUSE_DETAIL("gm20b", "standin.conversion", uintptr_t(why), "%s: %s (MTLCommandBuffer.h)", why,
                         code == MTLCommandBufferErrorOutOfMemory ? "MTLCommandBufferErrorOutOfMemory"
                                                                  : "MTLCommandBufferErrorInternal");
    failCommandBuffer(cb, @(why), code);
}

// extended-range textures (xr.h): a draw samples the stand-in, drawn from the codes by the pack's conversion state
// before the first pass whose draws sample it, and again after work here writes the codes. Their passes' prologue barrier
// orders the conversion between the codes' writes and the samples.
bool SwitchMetalRangeEncode::standIns(size_t pass)
{
    std::vector<__unsafe_unretained SwitchMetalTexture *> stale;
    cb_->_plan.forEachResource(
        pass, cb_->_plan.encoderEnd(pass), SwitchMetalResourceKind::Texture, [&](const SwitchMetalRangeResource &use) {
            if (!(use.access & gm20b::ResourceUse::Sample))
                return;
            __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
            if ((use.access & gm20b::ResourceUse::Write) && gm20bStandInBacked(texture))
                noteWritten(standInsWritten_, texture);
            __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(texture);
            if (texture->_raw.standIn && !standInFresh_.count(holder) &&
                (!texture->_raw.xrPlanes || cb_->_xrStandIns.count(texture)) &&
                std::find(stale.begin(), stale.end(), holder) == stale.end())
                stale.push_back(holder);
        });
    return drawStandIns(stale);
}

bool SwitchMetalRangeEncode::drawStandIns(const std::vector<__unsafe_unretained SwitchMetalTexture *> &stale)
{
    // one pass of the conversion state from `from` into `into`, `width` x `height` of each; false: refused
    auto convert = [&](gm20b::Texture *into, const gm20b::Texture *from, const gm20b::Texture &x, uint32_t width,
                       uint32_t height) -> bool {
        gm20b::PassDesc p;
        p.color[0].texture = into;
        p.color[0].load = gm20b::ColorAttachment::DontCare;
        p.color[0].store = true;
        p.count = 1;
        p.width = width;
        p.height = height;
        // a pass into one stand-in the device made as a target: render() refuses it only for want of a backing
        gm20b::RenderEncoder *conv = rc_->render(p, why_);
        if (!conv) {
            standInFails(cb_, ahead_, *why_, MTLCommandBufferErrorOutOfMemory);
            return fail(PredEncPassRender, *why_);
        }
        conv->setPipeline(d_->ownPipeline(gm20b::xrConversionOf(x.format, x.xrPlanes)));
        conv->setTexture(0, from);
        if (x.xrPlanes)
            conv->setTexture(1, x.chroma);
        conv->setViewport(0, 0, width, height, 0, 1);
        conv->setScissor(0, 0, width, height);
        if (!conv->draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why_)) {
            gm20bOwnDrawFails(cb_, ahead_, *why_, rc_->refusal);
            return refused();
        }
        conv->end();
        return true;
    };
    if (!stale.empty())
        fusedAt_ = SIZE_MAX;
    for (__unsafe_unretained SwitchMetalTexture *t : stale) {
        codes_.push_back(gm20bStandInCodes(t));
        gm20b::Texture x = codes_.back();
        gm20b::Texture &own = codes_.back();
        own.standIn = nullptr;
        useTexture(rc_, t, false);
        if (gm20b::srgbPair(x.format)) {  // RG8Unorm_sRGB: its bytes widened by the copy engine (srgb_pair.h)
            const auto savedSeg = rc_->heldSegment();
            gm20b::BlitEncoder *b = rc_->blit();
            const bool widened = b->widenSrgbPair(x);
            b->end();
            rc_->restoreHeldSegment(savedSeg);
            if (!widened) {
                constexpr const char *kUnlike = "an RG8Unorm_sRGB texture whose stand-in is not of its texels";
                standInFails(cb_, ahead_, kUnlike, MTLCommandBufferErrorInternal);
                return fail(PredEncPassRender, kUnlike);
            }
            standInFresh_.insert(t);
            continue;
        }
        if (x.type == gm20b::fx::kTexOneDBuffer) {
            // a texel buffer's codes copied in order into images of its stand-in's rows (Device::createTexelStandIn),
            // a two-plane one's alpha bytes beside its words, then converted as a 2D image
            gm20b::Texture &words = *x.standIn->luma;
            gm20b::BlitEncoder *b = rc_->blit();
            rc_->use(words, true);
            b->copyBytes(x.va, words.va, uint64_t(x.width) * x.bpp);
            if (gm20b::twoPlaneXr(x.format)) {
                rc_->use(*x.standIn->chroma, true);
                b->copyBytes(x.va + gm20b::texelBufferAlphaOffset(x.width), x.standIn->chroma->va, x.width);
                x.xrPlanes = true;
                x.chroma = x.standIn->chroma;
            }
            b->end();
            if (!convert(x.standIn, &words, x, x.standIn->width, x.standIn->height))
                return false;
            standInFresh_.insert(t);
            continue;
        }
        const bool one = x.xrPlanes || (!x.chain && x.layers <= 1 && x.samples <= 1 && x.type == gm20b::fx::kTexTwoD);
        if (one) {
            if (!convert(x.standIn, x.xrPlanes ? x.luma : &own, x, x.width, x.height))
                return false;
            standInFresh_.insert(t);
            continue;
        }
        // a layered, mipmapped, 3D or multisampled one: a pass a pair of 2D images over the same texels (xr_parts.h)
        std::vector<gm20b::XrPart> parts;
        if (!gm20b::xrParts(own, *x.standIn, parts)) {
            constexpr const char *kUnlike = "an extended-range texture whose stand-in is not of its texels";
            standInFails(cb_, ahead_, kUnlike, MTLCommandBufferErrorInternal);
            return fail(PredEncPassRender, kUnlike);
        }
        for (gm20b::XrPart &part : parts) {
            codeParts_.push_back(part);
            gm20b::XrPart &held = codeParts_.back();
            held.codes.tic = d_->attachmentTic(own, held.codes, held.level, held.key);
            held.standIn.tic = d_->attachmentTic(*x.standIn, held.standIn, held.level, held.key);
            if (!held.codes.tic || !held.standIn.tic) {
                constexpr const char *kNoHeader = "no header left for an extended-range texture's conversion";
                standInFails(cb_, ahead_, kNoHeader, MTLCommandBufferErrorOutOfMemory);
                return fail(PredEncPassRender, kNoHeader);
            }
            if (!convert(&held.standIn, &held.codes, x, held.codes.width, held.codes.height))
                return false;
        }
        standInFresh_.insert(t);
    }
    return true;
}

// setVisibility refuses a mode set at a result word its Metal encoder set before (Metal's validation: "Using the same
// offset in the visibility buffer twice in the same command encoder is not allowed"; an offset past
// maxVisibilityQueryOffset lands on one) and any mode once the device could not make its report page
// (visibility_pass.cpp, made once): a mode the encoder set before took a slot, so the page was there
static bool modeSetBefore(SwitchMetalCommandBuffer *cb, size_t at)
{
    for (size_t k = at; k-- > 0 && cb->_plan.operation(k).op != OpRender;)
        if (cb->_plan.operation(k).op == OpVisibility && cb->_plan.legacy(k).a != MTLVisibilityResultModeDisabled)
            return true;
    return false;
}

static void visibilityFails(SwitchMetalCommandBuffer *cb, const Cmd &c, const char *why, bool twice)
{
    if (twice) {
        visibilityError(cb, c.a, c.c, why);
        return failCommandBuffer(cb, [NSString stringWithFormat:@"setVisibilityResultMode:offset: %s: Metal's "
                                                                @"validation error (MTLRenderCommandEncoder.h)",
                                                                why]);
    }
    if (!predLogged(PredCallVisibility))
        logPred(PredCallVisibility, c.a, c.c,
                [NSString stringWithFormat:@"%s: MTLCommandBufferErrorOutOfMemory (MTLCommandBuffer.h)", why]);
    failCommandBuffer(cb, @(why), MTLCommandBufferErrorOutOfMemory);
}

bool SwitchMetalRangeEncode::openComputeEncoder(size_t at, bool serial, bool own)
{
    if (!computeUnit_ || serialCompute_ != serial) {
        rc_->endPredicationUnit();
        unitWithheld_ = own && cb_->_predicates.recorded() && gm20bComputeUnitWithheld(cb_, at, serial);
    }
    computeUnit_ = true;
    beginKernelShadows(at);
    if (__builtin_expect(standIns_, 0) && !standIns(at))
        return false;
    ce_.open(*rc_, *d_);
    ceActive_ = true;
    serialCompute_ = serial;
    ce_.setSerial(serialCompute_);
    counters_->started(at, ce_);
    return true;
}

bool SwitchMetalRangeEncode::encodeDispatch(size_t at, bool own)
{
    if (__builtin_expect(unitWithheld_, 0))
        return true;
    SWITCH_METAL_ENCODE_SPAN(Compute);
    SwitchMetalCommandBuffer *cb = cb_;
    const auto &dispatch = own ? cb->_plan.ownDispatch(at) : cb->_plan.dispatch(at);
    const auto *kernels = static_cast<const gm20b::ComputeKernelSet<gm20b::ComputeState> *>(dispatch.kernel);
    const auto computeRefused = [&](SwitchMetalPred p, const char *w, uint64_t a) {
        if (!ahead_)
            gm20bComputeFails(cb, ce_.failure(), p, a, w);
        return fail(p, w, a);
    };
    if (!beforeKernelDispatch(at, dispatch))
        return false;
    encodePlannedKernelState(cb, dispatch.state, *rc_, &ce_, stateCursor_, own, &namedBytesChunk_);
    const auto &regions = dispatch.regions;
    ce_.setStageInRegion(dispatch.stageIn);
    ce_.setStageInRegionIndirect(dispatch.stageInBuffer ? &((__bridge SwitchMetalBuffer *)dispatch.stageInBuffer)->_raw
                                                        : nullptr,
                                 dispatch.stageInOffset);
    // the recording fails a dispatch of no region plan (TegraGM20BMetalCompute.mm), and readiness resolves its kernels
    if (__builtin_expect(!kernels || kernels->count != regions.count, 0)) {
        constexpr const char *incomplete =
            "a dispatch whose kernels are not its region plan's: the driver's error, MTLCommandBufferErrorInternal";
        if (!ahead_)
            failCommandBuffer(cb, @(incomplete));
        return fail(PredCompute, incomplete, OpDispatch, 0, incomplete);
    }
    if (__builtin_expect(tryBackdropComputeFastPath(at, dispatch, kernels, own), 0))
        return true;
    {
        const auto &state = own ? cb->_plan.kernelStates.own(dispatch.state) : cb->_plan.kernelStates[dispatch.state];
        const auto &texEntry = cb->_plan.kernelTextures.entriesData(own)[state.textures];
        const auto *texChunks = cb->_plan.kernelTextures.chunksData(own);
        uint32_t writeMask = 0;
        bool hasTable = dispatch.arguments != nullptr;
        for (uint8_t region = 0; region < kernels->count; ++region) {
            const gm20b::ComputeState *ks = kernels->jobs[region] ? kernels->jobs[region]->value() : nullptr;
            if (!ks)
                continue;
            writeMask |= ks->texWriteMask;
            hasTable |= ks->hasTableEntry;
        }
        for (uint32_t wm = writeMask; wm; wm &= wm - 1) {
            const uint32_t slot = uint32_t(__builtin_ctz(wm));
            if (slot < gm20b::kKernelTextures && gm20b::hasSlot(texEntry.bound, slot)) {
                void *obj = texChunks[texEntry.header[slot / 8]][slot % 8];
                if (obj)
                    noteRealOwnerWrite(gm20bStorageOwner((__bridge SwitchMetalTexture *)obj), at);
            }
        }
        if (__builtin_expect(hasTable, 0))
            noteRealOpTextureWrites(at, own);
    }
    if (__builtin_expect(dispatch.arguments != nullptr, 0)) {
        ce_.setState(kernels->jobs[0]->value());
        if (const char *w = nullptr; !ce_.dispatchIndirect(&((__bridge SwitchMetalBuffer *)dispatch.arguments)->_raw,
                                                           dispatch.argumentsOffset, regions.nominal, &w))
            return computeRefused(PredCompute, w, OpDispatch);
    } else {
        for (uint8_t region = 0; region < regions.count; ++region) {
            ce_.setState(kernels->jobs[region]->value());
            if (const char *w = nullptr; !ce_.dispatchRegion(regions.regions[region], regions.grid, regions.nominal,
                                                             !region, region + 1 == regions.count, &w))
                return computeRefused(PredCompute, w, OpDispatch);
        }
    }
    afterKernelDispatch();
    if (__builtin_expect(standIns_ && !standInFresh_.empty(), 0)) {
        const auto &state = own ? cb->_plan.kernelStates.own(dispatch.state) : cb->_plan.kernelStates[dispatch.state];
        const auto &textures = cb->_plan.kernelTextures[state.textures].objects;
        for (uint8_t region = 0; region < kernels->count; ++region) {
            const auto &record = *kernels->jobs[region]->value()->rec;
            for (uint32_t i = 0; i < record.entries; ++i)
                if ((gm20b::kernelEntryKind(record.entry[i]) == gm20b::KernelTexture ||
                     gm20b::kernelEntryKind(record.entry[i]) == gm20b::KernelTexturePlane) &&
                    gm20b::kernelTextureSlot(record.entry[i]) < 31 && gm20b::kernelEntryWrites(record, i))
                    standInFresh_.erase(
                        (__bridge SwitchMetalTexture *)textures[gm20b::kernelTextureSlot(record.entry[i])]);
        }
    }
    return true;
}

bool SwitchMetalRangeEncode::command(size_t at, const SwitchMetalPlanOperation &op)
{
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
    const bool own = !ahead_;
    if (op.op == OpDrawIndexed && at != from_) {
        const SwitchMetalPlanDraw &draw = cb->_plan.drawAt(op.payload, own);
        {
            SWITCH_METAL_ENCODE_SPAN(State);
            encodePlannedDrawState(cb, draw.state, *rc, re_, stateCursor_, own, &namedBytesChunk_);
        }
        __unsafe_unretained SwitchMetalBuffer *indices = (__bridge SwitchMetalBuffer *)draw.indices;
        if (__builtin_expect(indices != nil && (indices->_raw.volatileState || indices->_raw.purged), 0))
            useBuffer(rc, indices, false);
        if (!re_->drawIndexed(draw.primitive, draw.count, draw.indexType == MTLIndexTypeUInt16 ? 2 : 4,
                              indices ? &indices->_raw : nullptr, draw.indexOffset, draw.instances, draw.baseVertex,
                              draw.baseInstance, why_))
            return refused();
        return true;
    }
    if (op.op == OpDraw && at != from_) {
        const SwitchMetalPlanDraw &draw = cb->_plan.drawAt(op.payload, own);
        {
            SWITCH_METAL_ENCODE_SPAN(State);
            encodePlannedDrawState(cb, draw.state, *rc, re_, stateCursor_, own, &namedBytesChunk_);
        }
        if (!re_->draw(draw.primitive, draw.first, draw.count, draw.instances, draw.baseInstance, why_))
            return refused();
        return true;
    }
    if (op.op == OpEnd && at != from_) {
        stateCursor_.reset();
        return endEncoder(at);
    }
    if (op.op == OpRender && at != from_) {
        const auto &header = own ? cb->_plan.ownBegin(at) : cb->_plan.begin(at);
        const SwitchMetalPass &pass = own ? cb->_passes.own(header.pass) : cb->_passes[header.pass];
        if (!pass.continues) {
            encoder_ = at;
#if SWITCH_METAL_DIAGNOSTICS
            traceFreshUses(cb, at);
#endif
        }
        stateCursor_.reset();
        return beginPass(at);
    }
    if (op.op == OpDispatch && at != from_)
        return encodeDispatch(at, own);
    if (op.op == OpCompute && at != from_) {
        encoder_ = at;
#if SWITCH_METAL_DIAGNOSTICS
        traceFreshUses(cb, at);
#endif
        stateCursor_.reset();
        const auto &header = own ? cb->_plan.ownBegin(at) : cb->_plan.begin(at);
        return openComputeEncoder(at, header.dispatchType == MTLDispatchTypeSerial, own);
    }
    const Cmd c = cb->_plan.legacy(at);
    // a compute command the encode refused fails its command buffer as its encoder names it (gm20b::ComputeFailure);
    // predication records the recording found misused are the client's
    const auto computeRefused = [&](SwitchMetalPred p, const char *w, uint64_t a) {
        if (!ahead_)
            gm20bComputeFails(cb,
                              p == PredComputePredicate && cb->_predicates.misused() ? gm20b::ComputeFailure::Invalid
                                                                                     : ce_.failure(),
                              p, a, w);
        return fail(p, w, a);
    };
    // The predication records are the recording thread's until the commit (`own`), and what is encoded ahead of a
    // command buffer that records one is thrown away (its record vetoes the encode ahead whole)
    if (at == from_)  // a range begun inside a compute encoder (open) is inside that encoder's unit
        unitWithheld_ =
            computeUnit_ && own && cb->_predicates.recorded() && gm20bComputeUnitWithheld(cb, at, serialCompute_);
    if ((c.op == OpRender && !gm20bContinuesPass(cb, at)) || c.op == OpCompute || c.op == OpBlit) {
        encoder_ = at;
#if SWITCH_METAL_DIAGNOSTICS
        traceFreshUses(cb, at);
#endif
    }
    if (c.op == OpDispatch)
        return encodeDispatch(at, own);
    {
        SWITCH_METAL_ENCODE_SPAN(State);
        encodePlannedState(cb, at, *rc, re_, ceActive_ ? &ce_ : nullptr, stateCursor_, own, &namedBytesChunk_);
    }
    if (isKernelCommand(c.op)) {
        SWITCH_METAL_ENCODE_SPAN(Compute);
        if (unitWithheld_ && (c.op == OpExecuteKernels || c.op == OpPredicate))
            return true;
        if (const char *w = nullptr; !encodeKernel(ce_, *rc, cb, c, at, &w))
            return computeRefused(c.op == OpPredicate        ? PredComputePredicate
                                  : c.op == OpExecuteKernels ? PredComputeKernel
                                                             : PredCompute,
                                  w, c.op);
        if (c.op == OpExecuteKernels)
            noteRealOpTextureWrites(at, own);
        return true;
    }
    switch (c.op) {
    case OpCompute:
        return openComputeEncoder(at, c.a == MTLDispatchTypeSerial, own);
    case OpRender:
        return beginPass(at);
    case OpBlit:
        computeUnit_ = false;
        rc->endPredicationUnit();
        noteRealEncoderTextureWrites(at, own ? cb->_plan.ownBegin(at).end : cb->_plan.begin(at).end);
        be_ = rc->blit();
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        // the recording thread's until the commit, and a probe vetoes the encode ahead whole (VetoProbes)
        if (own)
            for (const auto &o : cb->_probeOps)
                if (o.at == at)
                    be_->probe(o.op, o.read ? &o.read->_raw : nullptr, o.written->_raw);
#endif
        counters_->started(at, *be_);
        break;
    case OpEnd:
        return endEncoder(at);
    case OpDraw:
        if (!re_->draw(c.stage, c.a, c.b, uint32_t(c.c >> 32), uint32_t(c.c), why_))
            return refused();
        break;
    case OpBarrier:
        re_->barrier();
        break;
    case OpVisibility:
        if (!re_->setVisibility(c.a,
                                [(__bridge id)c.obj isKindOfClass:[SwitchMetalBuffer class]]
                                    ? &((__bridge SwitchMetalBuffer *)c.obj)->_raw
                                    : nullptr,
                                c.c, c.b != 0)) {
            const bool twice = modeSetBefore(cb, at);
            const char *why = twice ? "an offset its encoder set before, or one past maxVisibilityQueryOffset onto it"
                                    : "no memory for the device's visibility report page";
            if (!ahead_)
                visibilityFails(cb, c, why, twice);
            return fail(PredCallVisibility, why, c.a, c.c);
        }
        break;
    case OpDrawIndexed: {
        const auto &draw = cb->_plan.draw(at);
        __unsafe_unretained SwitchMetalBuffer *indices = (__bridge SwitchMetalBuffer *)draw.indices;
        useBuffer(rc, indices, false);
        if (!re_->drawIndexed(draw.primitive, draw.count, draw.indexType == MTLIndexTypeUInt16 ? 2 : 4, &indices->_raw,
                              draw.indexOffset, draw.instances, draw.baseVertex, draw.baseInstance, why_))
            return refused();
        break;
    }
    case OpDrawIndirect:
    case OpDrawIndexedIndirect: {
        const auto &draw = cb->_plan.draw(at);
        __unsafe_unretained SwitchMetalBuffer *arguments = (__bridge SwitchMetalBuffer *)draw.arguments;
        __unsafe_unretained SwitchMetalBuffer *indices = (__bridge SwitchMetalBuffer *)draw.indices;
        useBuffer(rc, arguments, false);
        useBuffer(rc, indices, false);
        const bool accepted =
            c.op == OpDrawIndirect
                ? re_->drawIndirect(draw.primitive, &arguments->_raw, draw.argumentOffset, why_)
                : re_->drawIndexedIndirect(draw.primitive, draw.indexType == MTLIndexTypeUInt16 ? 2 : 4, &indices->_raw,
                                           draw.indexOffset, &arguments->_raw, draw.argumentOffset, why_);
        if (!accepted)
            return refused();
        break;
    }
    case OpExecuteCommands:
        if (!encodeCommands(re_, rc, cb->_plan.draw(at), why_))
            return refused();
        break;
    case OpDrawPatches:
    case OpDrawPatchesIndirect:
        if (!encodePatches(re_, rc, cb->_plan.draw(at), cb->_plan.patches(at), c.op == OpDrawPatchesIndirect, why_))
            return refused();
        break;
    case OpResetCommands:
    case OpCopyCommands:
        encodeCommandsBlit(rc, be_, c);
        break;
    case OpMipmaps: {
        SWITCH_METAL_ENCODE_SPAN(Blit);
        __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)c.obj;
        if (!encodeMipmaps(rc, t, uint32_t(c.c), be_, why_)) {
            // every step was routed at record: what fails here is a header or a backing the device had no room for
            constexpr const char *memory = "no texture header or memory for a generateMipmapsForTexture: step";
            if (!ahead_) {
                SWITCH_REFUSE("gm20b", "mipmaps.memory",
                              "%s (%s): MTLCommandBufferErrorOutOfMemory (MTLCommandBuffer.h)", memory,
                              *why_ ? *why_ : "");
                failCommandBuffer(cb, @(memory), MTLCommandBufferErrorOutOfMemory);
            }
            return fail(PredEncPassRender, memory, t->_descriptor.pixelFormat);
        }
        if (!fresh_.empty())
            fresh_.erase(t);  // its levels written: its pool image and stand-in are refreshed again before a sample
        standInFresh_.erase(t);
        break;
    }
    case OpCopyTexture:
    case OpCopyBuffer:
    case OpFillBuffer:
    case OpFillTexture:
    case OpCopyBufferToTexture:
    case OpCopyTextureToBuffer: {
        SWITCH_METAL_ENCODE_SPAN(Blit);
        blitTexelRows(c, true);
        if (!encodeBlit(cb, c, rc, be_, fresh_, standInFresh_, why_)) {
            constexpr const char *clamp =
                "no memory, header or pack state for a copy's alpha clamp (TegraGM20BMetalCopyClamp.h) "
                "or a decoded format's upload (decode_pass.h)";
            if (!ahead_) {
                SWITCH_REFUSE("gm20b", "copy.clamp", "%s (%s): MTLCommandBufferErrorOutOfMemory (MTLCommandBuffer.h)",
                              clamp, *why_ ? *why_ : "");
                failCommandBuffer(cb, @(clamp), MTLCommandBufferErrorOutOfMemory);
            }
            return fail(PredEncPassRender, clamp, uint32_t(c.op));
        }
        blitTexelRows(c, false);
        break;
    }
    case OpSignalEvent:
        if (!ahead_ && !isInlineSignal(cb, at))
            break;
        computeUnit_ = false;
        rc->endPredicationUnit();
        if (!releaseInlineSignal(cb, at, rc)) {
            encoder_ = SIZE_MAX;
            const char *lost = "an inlined signal whose shared event holds no kernel lease, which its commit took "
                               "(inlineSignals): the driver's error, MTLCommandBufferErrorInternal";
            if (!ahead_) {
                eventError(cb, true, lost);
                failCommandBuffer(cb, @(lost));
            }
            return fail(PredEvent, lost);
        }
        break;
    default:  // states, fences, events, resources the driver needs nothing for
        break;
    }
    return true;
}
