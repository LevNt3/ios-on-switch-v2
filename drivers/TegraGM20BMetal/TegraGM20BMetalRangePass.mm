// SPDX-License-Identifier: MIT
// The range encode's render passes as they begin: their attachments and the stand-ins and zeta parts they render into
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalPassAttachments.h"
#import "TegraGM20BMetalPassErrors.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalPassUses.h"
#import "TegraGM20BMetalReach.h"
#import "TegraGM20BMetalRotated.h"
#import "TegraGM20BMetalSplitPlan.h"
#import "TegraGM20BMetalTargetViews.h"
#include "attachment_lifetime.h"
#include "clear.h"
#include "format_standin.h"
#include "plain_rows.h"
#include "planar_target.h"
#include "shader_test_push.h"
#include "xr_pools.h"

#include <algorithm>
#include <iterator>

namespace {

__attribute__((objc_externally_retained)) gm20b::PassMemorylessHints
passMemorylessHints(SwitchMetalCommandBuffer *cb, size_t begin, size_t end, size_t limit, bool own,
                    uint8_t candidateColors, bool candidateZeta)
{
    if (!candidateColors && !candidateZeta)
        return {};
    uint8_t touchedColors = 0;
    bool touchedZeta = false;
    bool conservativeAll = false;
    const auto inspectPipeline = [&](const gm20b::Pipeline *pl) {
        if (!pl)
            return;
        touchedColors |= uint8_t(pl->writeBits | pl->readBits | pl->fetchBits | pl->storageBits | pl->storageWriteBits);
        if (pl->freeForm.rung != gm20b::FetchNone && pl->freeForm.colour < 8)
            touchedColors |= uint8_t(1u << pl->freeForm.colour);
        if (pl->fragmentDepth)
            touchedZeta = true;
        if (pl->rec &&
            (pl->rec->storageTests || pl->rec->shaderTests.flags || gm20b::shadowStencil(pl->rec->shaderTests)))
            touchedZeta = true;
    };
    const auto inspectState = [&](const gm20b::RasterState &state) {
        if (conservativeAll)
            return;
        gm20b::Pipeline *native = nativeOf(state);
        if (!native) {
            if (state.pipeline)
                conservativeAll = true;
            return;
        }
        inspectPipeline(native);
        inspectPipeline(native->barrierTwin);
        inspectPipeline(native->blendTwin);
        inspectPipeline(native->fetchFree);
        inspectPipeline(native->strideTwin);
        inspectPipeline(native->turnedTwin);
        if (candidateZeta && !touchedZeta && (state.set & gm20b::RasterState::DepthStencil) && state.depthStencil) {
            __unsafe_unretained SwitchMetalDepthStencil *depth = (__bridge SwitchMetalDepthStencil *)state.depthStencil;
            const gm20b::DepthStencilDesc &d = depth->_raw.desc();
            if (d.depthWrite || gm20b::testsHiddenZeta(d))
                touchedZeta = true;
        }
    };
    for (size_t cur = begin; cur < end && !conservativeAll;) {
        const Op op = own ? cb->_plan.ownOperation(cur).op : cb->_plan.operation(cur).op;
        if (op != OpRender)
            return {};
        const auto &curHeader = own ? cb->_plan.ownBegin(cur) : cb->_plan.begin(cur);
        if (curHeader.end <= cur || curHeader.end > limit)
            return {};
        const SwitchMetalPass &curPass = own ? cb->_passes.own(curHeader.pass) : cb->_passes[curHeader.pass];
        for (uint8_t m = candidateColors; m; m &= uint8_t(m - 1)) {
            const uint32_t j = uint32_t(__builtin_ctz(m));
            const SwitchMetalPass::Color &a = curPass.color[j];
            if (a.texture && (a.load == MTLLoadActionLoad || a.store != MTLStoreActionDontCare || a.resolve != nil))
                touchedColors |= uint8_t(1u << j);
        }
        if (candidateZeta && ((curPass.zeta[0].texture && (curPass.depthLoad == MTLLoadActionLoad ||
                                                           curPass.zeta[0].store != MTLStoreActionDontCare)) ||
                              (curPass.zeta[1].texture && (curPass.stencilLoad == MTLLoadActionLoad ||
                                                           curPass.zeta[1].store != MTLStoreActionDontCare)) ||
                              curPass.depthResolve != nil || curPass.stencilResolve != nil ||
                              curPass.shaderTestsDepth || curPass.testsStencil || curPass.testsHiddenZeta))
            touchedZeta = true;
        if (!curHeader.hasZeroDraw && !curHeader.hasNonDraw) {
            const void *lastPipe = nullptr, *lastNative = nullptr, *lastVar = nullptr, *lastDs = nullptr;
            uint32_t lastDsSet = 0;
            bool haveLast = false;
            cb->_plan.forEachRasterGroup(
                cur,
                [&](const gm20b::RasterState &state, uint32_t) {
                    const uint32_t dsSet = state.set & gm20b::RasterState::DepthStencil;
                    if (haveLast && state.pipeline == lastPipe && state.nativePipeline == lastNative &&
                        state.nativeVariant == lastVar && state.depthStencil == lastDs && dsSet == lastDsSet)
                        return;
                    lastPipe = state.pipeline;
                    lastNative = state.nativePipeline;
                    lastVar = state.nativeVariant;
                    lastDs = state.depthStencil;
                    lastDsSet = dsSet;
                    haveLast = true;
                    inspectState(state);
                },
                own);
        } else {
            for (size_t k = cur + 1; k < curHeader.end && !conservativeAll; ++k) {
                const SwitchMetalPlanOperation &subOp = own ? cb->_plan.ownOperation(k) : cb->_plan.operation(k);
                if (subOp.op == OpExecuteCommands) {
                    conservativeAll = true;
                    break;
                }
                if (!isPlanDraw(subOp.op))
                    continue;
                const SwitchMetalPlanDraw &draw = cb->_plan.drawAt(subOp.payload, own);
                const gm20b::RenderStateRef &ref =
                    own ? cb->_plan.renderStates.own(draw.state) : cb->_plan.renderStates[draw.state];
                const gm20b::RasterState &raster =
                    own ? cb->_plan.raster.own(ref.raster) : cb->_plan.raster[ref.raster];
                inspectState(raster);
            }
        }
        cur = curHeader.end;
    }
    if (conservativeAll)
        return {};
    gm20b::PassMemorylessHints out;
    out.untouchedColorMask = uint8_t(candidateColors & ~touchedColors);
    out.untouchedZeta = candidateZeta && !touchedZeta;
    return out;
}

}  // namespace

// A planar render target's stand-in passes (planar_target.h), the frontend's: the planes' codes into the stand-in before a
// pass that loads it (its code image from the planes first, the copy engine's remaps), the stand-in into the planes after one
// that stores it. The stand-in and plane targets are the texture's own, or the pass's (the scratch of attachment `slot`, the
// planes as targets of no header). 0: drawn; else fail()'s or refused()'s answer.
int SwitchMetalRangeEncode::standInPass(SwitchMetalTexture *t, uint32_t slot, bool store)
{
    gm20b::Texture &x = t->_raw;
    gm20b::Texture *standIn = x.planarStandIn ?: planarScratch_[slot];
    gm20b::Texture luma, chroma;
    if (store && !x.luma) {
        gm20b::planarPlaneTarget(x, false, luma);
        gm20b::planarPlaneTarget(x, true, chroma);
        if (!d_->sampleable(*standIn)) {
            constexpr const char *kNoHeader = "no texture header for a planar texture's stand-in";
            gm20bPassWorkFails(cb_, ahead_, kNoHeader, MTLCommandBufferErrorOutOfMemory);
            fail(PredEncPlanarRT, kNoHeader, slot);
            return 1;
        }
    }
    if (!store) {
        gm20b::BlitEncoder *b = rc_->blit();
        b->convertPlanar(x);
        b->end();
    }
    gm20b::PassDesc p;
    p.color[0].texture = store ? (x.luma ?: &luma) : standIn;
    p.color[1].texture = store ? (x.chroma ?: &chroma) : nullptr;
    for (gm20b::ColorAttachment &a : p.color) {
        a.load = gm20b::ColorAttachment::DontCare;
        a.store = true;
    }
    p.count = store ? 2 : 1;
    gm20b::RenderEncoder *e = rc_->render(p);
    if (!e) {
        constexpr const char *kNoPass = "no memory for a planar texture's stand-in pass";
        gm20bPassWorkFails(cb_, ahead_, kNoPass, MTLCommandBufferErrorOutOfMemory);
        fail(PredEncPlanarRT, kNoPass, store);
        return 1;
    }
    e->setPipeline(d_->standInPipeline(store));
    e->setTexture(0, store ? standIn : &x);
    if (!e->draw(3 /* MTLPrimitiveTypeTriangle */, 0, 3, 1, 0, why_)) {
        gm20bOwnDrawFails(cb_, ahead_, *why_, rc_->refusal);
        refused();
        return 2;
    }
    e->end();
    if (store) {
        gm20b::BlitEncoder *copy = rc_->blit();
        copy->copyPlanarStandIn(*standIn, x);
        copy->end();
        if (std::find(planarImagesCurrent_.begin(), planarImagesCurrent_.end(), t) == planarImagesCurrent_.end())
            planarImagesCurrent_.push_back(t);
        if (std::find(encoderPlanarCurrent_.begin(), encoderPlanarCurrent_.end(), t) == encoderPlanarCurrent_.end())
            encoderPlanarCurrent_.push_back(t);
    }
    return 0;
}

bool SwitchMetalRangeEncode::beginPass(size_t at)
{
    SwitchMetalCommandBuffer *cb = cb_;
    gm20b::CommandBuffer *rc = rc_;
    const bool own = !ahead_;
    const auto &header = own ? cb->_plan.ownBegin(at) : cb->_plan.begin(at);
    computeUnit_ = false;
    rc->endPredicationUnit();
    SWITCH_METAL_ENCODE_SPAN(Pass);
    const SwitchMetalPass &pass = own ? cb->_passes.own(header.pass) : cb->_passes[header.pass];
    renderBegin_ = at;
    if (continuing_) {
        continuing_ = false;
        noteRealEncoderTextureWrites(at, header.end);
        continuePlannedRenderPass(*re_, pass, header);
        const size_t scanLimit = whole_ ? to_ : std::min(to_, ended_);
        planSplitPrograms(cb, at, *re_, own, scanLimit);
        planPassUses(cb, at, re_->plannedUses(), own);
        return true;
    }
    if (__builtin_expect(tryBackdropRenderPass(at, own), 0))
        return true;
    noteRealEncoderTextureWrites(at, header.end);
    gm20b::PassDesc &p = passDesc_;
    for (uint32_t j = 0; j < p.count && j < 8; ++j)
        p.color[j] = {};
    p.count = 0;
    p.depthStencil = {};
    p.separate = {};
    p.biasDepthBits = 0;
    p.width = 0;
    p.height = 0;
    p.storageMask = 0;
    p.arrayedStorageMask = 0;
    p.positions.count = 0;
    p.hiddenZeta = false;
    p.layers = 1;
    p.drawn = false;
    p.metalDraws = false;
    p.mayFetch = false;
    if (__builtin_expect(passHadWrittenPlanes_, 0)) {
        for (auto &w : p.writtenPlanes)
            w = {};
        p.morePlanes = nullptr;
        p.morePlaneCount = 0;
        passHadWrittenPlanes_ = false;
    }
    p.noWrittenPlanes = true;
    bool shaderTestsDepth = false, testsStencil = false;
    size_t sub = at;
    for (; sub == at || (sub < to_ && gm20bContinuesPass(cb, sub));
         sub = (own ? cb->_plan.ownBegin(sub).end : cb->_plan.begin(sub).end)) {
        const auto &subHeader = sub == at ? header : (own ? cb->_plan.ownBegin(sub) : cb->_plan.begin(sub));
        const SwitchMetalPass &subPass =
            sub == at ? pass : (own ? cb->_passes.own(subHeader.pass) : cb->_passes[subHeader.pass]);
        if (sampledShadows_)
            refresh(sub);
        if (standIns_ && !standIns(sub))
            return false;
        if (subPass.xrPlaneBinds) {
            passHadWrittenPlanes_ = true;
            p.noWrittenPlanes = false;
            if (!imagePlanes(sub, p))
                return false;
        }
        if (subHeader.rasterCount)
            passStorageMasks(cb, sub, p, own);
        p.hiddenZeta |= subPass.testsHiddenZeta;
        shaderTestsDepth |= subPass.shaderTestsDepth;
        testsStencil |= subPass.testsStencil;
    }
    const size_t fuseLimit = whole_ ? to_ : std::min(to_, ended_);
    size_t fusedEnd = sub;
    {
        bool checkedStartGrouped = false;
        bool havePrevFusion = false;
        gm20b::FusionPass prevFusion;
        size_t prevBegin = at;
        size_t next = sub;
        while (next < fuseLimit && (own ? cb->_plan.ownOperation(next).op : cb->_plan.operation(next).op) == OpRender) {
            const auto &prevHeader = own ? cb->_plan.ownBegin(prevBegin) : cb->_plan.begin(prevBegin);
            const auto &nextHeader = own ? cb->_plan.ownBegin(next) : cb->_plan.begin(next);
            if (nextHeader.end <= next || nextHeader.end > fuseLimit)
                break;
            const SwitchMetalPass &prevPass = own ? cb->_passes.own(prevHeader.pass) : cb->_passes[prevHeader.pass];
            const SwitchMetalPass &nextPass = own ? cb->_passes.own(nextHeader.pass) : cb->_passes[nextHeader.pass];
            if (prevPass.colorMask != nextPass.colorMask || prevPass.depth != nextPass.depth ||
                ((prevPass.colorMask & 1u) && prevPass.color[0].texture != nextPass.color[0].texture))
                break;
            if (!checkedStartGrouped) {
                checkedStartGrouped = true;
                if (gm20bGroupedPass(cb, at, fuseLimit))
                    break;
            }
            const size_t prevEnd = prevHeader.end - 1;
            if (gm20bGroupedPass(cb, next, fuseLimit) || counters_->at(prevEnd) || counters_->at(next))
                break;
            // Do not coalesce a clear-only pass across the encode-ahead step boundary: keeping re_ closed at `until`
            // lets gm20bPipelineSplit cut cleanly between encoders.
            const bool coalesceClears = !(ahead_ && next >= gm20bAheadStepUntil()) &&
                                        isClearOnlyPassHeader(prevHeader) && isClearOnlyPassHeader(nextHeader);
            if (!canFusePassHeaders(prevPass, nextPass, coalesceClears) || !fusionTestedLaidOut(cb, at, next, own))
                break;
            if (!havePrevFusion) {
                prevFusion = fusionPass(cb, prevBegin, own, &fresh_, &standInFresh_);
                havePrevFusion = true;
            }
            const gm20b::FusionPass nextFusion = fusionPass(cb, next, own, &fresh_, &standInFresh_);
            if (!gm20b::canFusePasses(prevFusion, nextFusion))
                break;
            SwitchMetalPassStorageMasks fused;
            size_t nextEnd = next;
            for (; nextEnd == next || (nextEnd < fuseLimit && gm20bContinuesPass(cb, nextEnd));
                 nextEnd = (own ? cb->_plan.ownBegin(nextEnd).end : cb->_plan.begin(nextEnd).end))
                passStorageMasks(cb, nextEnd, fused, own);
            bool linearArrayedConflict = false;
            for (uint8_t m = fused.arrayedStorageMask; m; m &= uint8_t(m - 1)) {
                const unsigned j = unsigned(__builtin_ctz(m));
                if (j < 8 && pass.color[j].texture &&
                    !((SwitchMetalTexture *)pass.color[j].texture)->_raw.blockLinear) {
                    linearArrayedConflict = true;
                    break;
                }
            }
            if (linearArrayedConflict)
                break;
            p.storageMask |= fused.storageMask;
            p.arrayedStorageMask |= fused.arrayedStorageMask;
            p.mayFetch |= fused.mayFetch;
            prevBegin = next;
            prevFusion = nextFusion;
            next = nextEnd;
            fusedEnd = nextEnd;
        }
    }
    bool hasRotated = false, mayOverlap = false, hasTexelRows = false;
    const uint8_t colorMask = pass.colorMask ? pass.colorMask : 0xffu;
    for (uint8_t cm = colorMask; cm; cm &= uint8_t(cm - 1)) {
        const unsigned j = unsigned(__builtin_ctz(cm));
        const SwitchMetalPass::Color &a = pass.color[j];
        __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)a.texture;
        if (!t)
            continue;
        gm20b::Texture &raw = t->_raw;
        if (__builtin_expect(!a.level && !a.slice && !a.resolve && !raw.planar && !raw.chain &&
                                 raw.type == gm20b::fx::kTexTwoD && raw.layers <= 1 && raw.renderable &&
                                 raw.nativePlane == ~0u && !raw.standIn && !raw.xrPlanes && !raw.texelRows &&
                                 !raw.rotation && !raw.sampled && !raw.ycbcr && !raw.luma && !raw.chroma &&
                                 !raw.volatileState && !raw.purged && !t->_levelsOwner && !t->_buffer &&
                                 (raw.format == 80 || raw.format == 70 || raw.format == 115 || raw.format == 81 ||
                                  raw.format == 71 || !gm20b::formatStandIn(raw.format)),
                             1)) {
            if (!fresh_.empty())
                fresh_.erase(t);
            if (!standInFresh_.empty())
                standInFresh_.erase(t);
            p.color[j].texture = &raw;
            p.color[j].image = nullptr;
            p.color[j].level = 0;
            p.color[j].slice = 0;
            p.color[j].load = a.load == MTLLoadActionClear  ? gm20b::ColorAttachment::Clear
                              : a.load == MTLLoadActionLoad ? gm20b::ColorAttachment::Load
                                                            : gm20b::ColorAttachment::DontCare;
            p.color[j].store = a.store == MTLStoreActionStore || a.store == MTLStoreActionStoreAndMultisampleResolve;
            p.color[j].discard = !p.color[j].store;
            if (a.load == MTLLoadActionClear) {
                const MTLClearColor k = a.clear;
                if (__builtin_expect(raw.format == 80 || raw.format == 70 || raw.format == 115 || raw.format == 81 ||
                                         raw.format == 71,
                                     1)) {
                    p.color[j].clear[0] = float(k.red);
                    p.color[j].clear[1] = float(k.green);
                    p.color[j].clear[2] = float(k.blue);
                    p.color[j].clear[3] = float(k.alpha);
                } else {
                    const double exact[4] = {k.red, k.green, k.blue, k.alpha};
                    if (!gm20b::integerClearSlots(raw.format, exact, p.color[j].clear))
                        for (int c = 0; c < 4; c++)
                            p.color[j].clear[c] = float(exact[c]);
                }
            }
            p.count = j + 1;
            continue;
        }
        hasRotated |= raw.rotation != 0;
        mayOverlap |= gm20b::plainRowsPooled(t->_raw) || gm20b::xrPlanesOverlap(t->_raw);
        hasTexelRows |= t->_raw.texelRows != nullptr;
        gm20b::Texture *standIn = t->_raw.planarStandIn;
        if (t->_raw.planar && !standIn &&
            !(standIn = planarScratch_[j] = rc->turnScratch(gm20b::kPlanarStandInFormat, t->_raw.width, t->_raw.height,
                                                            gm20b::kPlanarScratchTag + j))) {
            constexpr const char *kNoStandIn = "no memory for a planar texture's stand-in";
            gm20bPassWorkFails(cb, ahead_, kNoStandIn, MTLCommandBufferErrorOutOfMemory);
            return fail(PredEncPlanarRT, kNoStandIn, j);
        }
        useTexture(rc, t, true);
        // an M4 Max stores only the 32x32 frame tiles a loaded pass's draws reach of a plain target whose rows overlap
        // (the plain-rows probe: a scissored draw's texels win bytes later rows outside it would by the order)
        if (gm20b::plainRowsPooled(t->_raw) && a.load == MTLLoadActionLoad && a.store != MTLStoreActionDontCare)
            loadedTargets_ |= uint8_t(1u << j);
        if (standIn) {
            // Metal's DontCare load keeps the planes' codes where no draw writes, and the store writes every texel
            // (harness/standinoracle.mm): such a pass loads them too. A YCbCr code target's undrawn texels are
            // undefined there (ycbcr_store.h)
            const bool stores = a.store != MTLStoreActionDontCare;
            if (a.load == MTLLoadActionLoad && t->_raw.ycbcrStore) {
                planeLoads_.push_back({t, j});
                if (stores && !t->_raw.ycbcrStore->plane)
                    loadedTargets_ |= uint8_t(1u << j);
            } else if (a.load == MTLLoadActionLoad || (a.load == MTLLoadActionDontCare && stores && !t->_raw.ycbcr)) {
                standInLoads_.push_back({t, j});
            }
            if (stores)
                standInStores_.push_back({t, j});
        }
        if (!fresh_.empty())
            fresh_.erase(t);  // this pass writes it
        if (!standInFresh_.empty())
            standInFresh_.erase(t);
        // a one-layer pass's part has a header of its own (a fetch of the attachment reads it); a texture buffer's row and a
        // plane image are images of their own
        const uint32_t level = uint32_t(a.level), slice = uint32_t(a.slice);
        const bool own =
            gm20b::texelBufferTarget(t->_raw, levelTargets_[j]) || gm20b::planeInBlocks(t->_raw, level, slice);
        const bool stored = a.store != MTLStoreActionDontCare;
        gm20b::Texture *target =
            !own ? gm20bAttachmentTarget(t, level, slice, pass.layers <= 1, levelTargets_[j])
            : t->_raw.type == gm20b::fx::kTexOneDBuffer
                ? &levelTargets_[j]
                : planeImage(t, j, slice, pass.layers, a.load == MTLLoadActionLoad || stored, stored);
        if (!target) {
            const char *why = own ? *why_ : "a level, slice or plane the recording took and cannot be rendered to";
            gm20bPassWorkFails(cb, ahead_, why, own ? MTLCommandBufferErrorOutOfMemory : MTLCommandBufferErrorInternal);
            return fail(PredEncPassRender, why, a.level | a.slice << 8);
        }
        if (target == &t->_raw && gm20bWholeViewTarget(t)) {
            levelTargets_[j] = t->_raw;
            levelTargets_[j].renderable = true;
            target = &levelTargets_[j];
        }
        const bool whole = target == &t->_raw || (target == &levelTargets_[j] && gm20bWholeViewTarget(t));
        if (!whole && !own)
            SWITCH_METAL_DIAGNOSTIC(levelPasses_++);
        p.color[j].texture = target != &t->_raw ? target : standIn ? standIn : &t->_raw;
        if (p.color[j].texture == &t->_raw && t->_raw.nativePlane != ~0u) {
            if (const gm20b::Texture *native = rc->writeTexture(&t->_raw); native != &t->_raw)
                p.color[j].texture = const_cast<gm20b::Texture *>(native);
        }
        if (standIn && t->_raw.rotation) {  // laid out as its planes (TegraGM20BMetalRotated.mm): drawn turned
            levelTargets_[j] = *standIn;
            levelTargets_[j].rotation = t->_raw.rotation;
            p.color[j].texture = &levelTargets_[j];
        }
        p.color[j].image = whole || own ? nullptr : &t->_raw;
        p.color[j].level = own ? 0 : level;
        p.color[j].slice = own ? 0 : slice;
        p.color[j].load = a.load == MTLLoadActionClear  ? gm20b::ColorAttachment::Clear
                          : a.load == MTLLoadActionLoad ? gm20b::ColorAttachment::Load
                                                        : gm20b::ColorAttachment::DontCare;
        // a one-sample attachment's resolve copies it (resolvePasses), so its pass keeps all of it
        const bool copied = a.resolve && t->_raw.samples <= 1 && a.store == MTLStoreActionMultisampleResolve;
        p.color[j].store =
            a.store == MTLStoreActionStore || a.store == MTLStoreActionStoreAndMultisampleResolve || copied;
        p.color[j].discard = !p.color[j].store && !a.resolve;
        if (a.store == MTLStoreActionMultisampleResolve || a.store == MTLStoreActionStoreAndMultisampleResolve)
            if (__unsafe_unretained SwitchMetalTexture *r = (SwitchMetalTexture *)a.resolve)
                resolves_.push_back({j, r, a.store == MTLStoreActionStoreAndMultisampleResolve,
                                     uint32_t(a.resolveLevel), uint32_t(a.resolveSlice)});
        if (a.load == MTLLoadActionClear) {
            const MTLClearColor k = a.clear;
            const double exact[4] = {k.red, k.green, k.blue, k.alpha};
            if (!gm20b::integerClearSlots(t->_raw.format, exact, p.color[j].clear))
                for (int c = 0; c < 4; c++)
                    p.color[j].clear[c] = float(exact[c]);
            if (t->_raw.ycbcrStore)  // Metal holds a clear's colour rounded to the nearest half, a draw's maybe not
                for (float &c : p.color[j].clear)
                    c = float(_Float16(c));
        }
        if (gm20b::formatStandIn(t->_raw.format))
            formatTargets_.push_back({t, j});
        p.count = j + 1;
    }
    if (__unsafe_unretained SwitchMetalTexture *r = (SwitchMetalTexture *)pass.depthResolve)
        depthResolve_ = {r, pass.depthFilter, uint32_t(pass.depthResolveLevel), uint32_t(pass.depthResolveSlice)};
    if (__unsafe_unretained SwitchMetalTexture *r = (SwitchMetalTexture *)pass.stencilResolve)
        stencilResolve_ = {r, pass.stencilPick, uint32_t(pass.stencilResolveLevel), uint32_t(pass.stencilResolveSlice)};
    separateResolved_[0] = separateResolved_[1] = nullptr;
    if (__unsafe_unretained SwitchMetalTexture *z =
            (SwitchMetalTexture *)pass.depth) {  // (gm20bDepthStencil: decided at record)
        hasRotated |= z->_raw.rotation != 0;
        __unsafe_unretained SwitchMetalTexture *s = (SwitchMetalTexture *)pass.zeta[1].texture;
        // (gm20bSeparateZeta: two textures, or one at two levels or slices)
        const bool separate =
            s && pass.zeta[0].texture &&
            (s != z || pass.zeta[0].level != pass.zeta[1].level || pass.zeta[0].slice != pass.zeta[1].slice);
        p.depthStencil.texture = &z->_raw;
        if (!separate) {
            // a level and a layer of a 2D array or cube: its layers from there, through the chain of a view's texture
            const NSUInteger level = pass.zeta[0].texture ? pass.zeta[0].level : pass.zeta[1].level;
            const gm20b::Texture *part = gm20bZetaPart(z, level, pass.depthSlice, zetaPart_);
            if (!part) {
                constexpr const char *kNoLevel =
                    "a depth/stencil level the recording took that its texture has no chain of";
                gm20bPassWorkFails(cb, ahead_, kNoLevel, MTLCommandBufferErrorInternal);
                return fail(PredPassDepthStencil, kNoLevel, level);
            }
            p.depthStencil.texture = const_cast<gm20b::Texture *>(part);
            // a turned pass loads it through a turn copy (turned_pass.h), which reads the texture's own header of
            // the part: one made for the pass would never be freed
            const bool loads = pass.depthLoad == MTLLoadActionLoad || pass.stencilLoad == MTLLoadActionLoad;
            if (p.depthStencil.texture == &zetaPart_ && loads && passTurn(pass) &&
                !(zetaPart_.tic = gm20bZetaPartTic(z, level, pass.depthSlice, zetaPart_))) {
                constexpr const char *kNoHeader = "no texture header for a turned pass's depth/stencil level or slice";
                gm20bPassWorkFails(cb, ahead_, kNoHeader, MTLCommandBufferErrorOutOfMemory);
                return fail(PredPassRotated, kNoHeader, level | pass.depthSlice << 8);
            }
        }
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
        if (separate) {
            separateZeta(pass, z, s, p);
            if (!depth16Zeta(pass, p))
                return false;
        } else if (((z->_raw.format == MTLPixelFormatDepth16Unorm && (shaderTestsDepth || testsStencil)) ||
                    (z->_raw.format == MTLPixelFormatDepth32Float && testsStencil) ||
                    (z->_raw.format == MTLPixelFormatDepth32Float_Stencil8 && testsStencil &&
                     !(pass.zetaAspects & 2))) &&
                   !depth16Tested(pass, p)) {
            return false;
        }
    }
    p.width = uint32_t(std::min<NSUInteger>(pass.width, UINT32_MAX));
    p.height = uint32_t(std::min<NSUInteger>(pass.height, UINT32_MAX));
    p.layers = pass.layers;
    p.positions.count = pass.positions.count;
    if (__builtin_expect(pass.positions.count != 0, 0))
        p.positions = pass.positions;
    for (const auto &[t, j] : standInLoads_)
        if (standInPass(t, j, false))
            return false;
    standInLoads_.clear();
    if (!planeLoads_.empty() && !loadPlanes(p))
        return false;
    if (!formatTargets_.empty() || loadedTargets_ || hasRotated) {
        PlanDraws draws(cb, at, to_, *rc);
        const size_t next = header.end;
        if (!formatTargets_.empty() && !formatStandIns(pass, p, draws, next < to_ && gm20bContinuesPass(cb, next)))
            return false;
        if (loadedTargets_ && !reachOfLoadedTargets(pass, p, draws, *rc, loadedReach_, why_)) {
            gm20bReachFails(cb, ahead_, *why_, loadedReach_.memory, rc->refusal);
            return fail(PredEncPlanarRT, *why_, loadedTargets_, 0, *why_);
        }
        if (mayOverlap)
            overlappingPlanes(pass, p);
        if (hasTexelRows)
            texelRowsTargets(pass);
        if (hasRotated && !turned_.begin(*rc, p, draws, why_)) {
            gm20bReachFails(cb, ahead_, *why_, turned_.failedForMemory(), rc->refusal);
            return fail(PredPassRotated, *why_, 0, 0, *why_);
        }
    } else {
        if (mayOverlap)
            overlappingPlanes(pass, p);
        if (hasTexelRows)
            texelRowsTargets(pass);
    }
    p.metalDraws = true;
    std::optional<gm20b::ScopedPassMemorylessHints> memorylessHints;
    if (__builtin_expect(p.count != 1 || p.depthStencil.texture != nullptr ||
                             (p.color[0].texture && p.color[0].texture->memoryless),
                         0)) {
        uint8_t candidateColors = 0;
        for (uint32_t j = 0; j < p.count && j < 8; ++j)
            if (const gm20b::Texture *t = p.color[j].texture;
                t && t->memoryless && p.color[j].load != gm20b::ColorAttachment::Load && !p.color[j].store &&
                !((p.storageMask | p.arrayedStorageMask) >> j & 1))
                candidateColors |= uint8_t(1u << j);
        for (const auto &r : resolves_)
            candidateColors &= uint8_t(~(1u << r.attachment));
        for (const auto &ft : formatTargets_)
            candidateColors &= uint8_t(~(1u << ft.second));
        const bool candidateZeta = p.depthStencil.texture && p.depthStencil.texture->memoryless &&
                                   !p.separate.stencil && !p.depthStencil.loaded && !p.depthStencil.stored &&
                                   !p.depthStencil.resolved && !p.hiddenZeta && !shaderTestsDepth && !testsStencil;
        if (candidateColors != 0 || candidateZeta) {
            const gm20b::PassMemorylessHints hints =
                passMemorylessHints(cb, at, fusedEnd, fuseLimit, own, candidateColors, candidateZeta);
            if (hints.untouchedColorMask || hints.untouchedZeta)
                memorylessHints.emplace(hints);
        }
    }
    // the recording failed every pass Metal's validation stops (TegraGM20BMetalPassErrors.h): render() refuses the rest for
    // want of memory alone
    if (!(re_ = rc->render(p, why_))) {
        gm20bPassWorkFails(cb, ahead_, *why_, MTLCommandBufferErrorOutOfMemory);
        return passRefused(p.count);
    }
    counters_->started(at, *re_);
    passDraws_ = rc->draws;
    planSplitPrograms(cb, at, *re_, own, fuseLimit);
    gm20b::PassUses &planned = re_->plannedUses();
    planned.known = true;
    planPassUses(cb, at, planned, own);
    return true;
}

// The zcull regions the job ending at `to` stored that a pass of the raw ranges straight after it loads (none past an
// event's or a held range) are kept for those ranges (gm20b::CommandBuffer::carryZcull). Read at the seal, from the
// commit on, when every pass of the command buffer is recorded.
void SwitchMetalRangeEncode::carryZcull(size_t to)
{
    SwitchMetalCommandBuffer *cb = cb_;
    const std::vector<gm20b::ZcullStored> &regions = rc_->zcullRegions();
    if (regions.empty())
        return;
    size_t end = to;
    for (size_t s = cb->_segNext + 1; s < cb->_segs.size(); ++s) {
        const SwitchMetalSegment &next = cb->_segs[s];
        if (next.event || next.held || next.from != end)
            break;
        end = next.to;
    }
    const SwitchMetalCommandPlan &plan = cb->_plan;
    uint32_t kept = 0;
    for (size_t k = to; k < end;) {
        const Op op = plan.operation(k).op;
        if (op == OpRender) {
            const SwitchMetalPass &later = cb->_passes[plan.legacy(k).x];
            if (later.depth && later.depthLoad == MTLLoadActionLoad)
                for (size_t i = 0; i < regions.size(); i++)
                    kept |= uint32_t(regions[i].zetaVa == ((SwitchMetalTexture *)later.depth)->_raw.va) << i;
        }
        k = std::max(SwitchMetalCommandPlan::isEncoderBegin(op) ? plan.encoderEnd(k) : k + 1, k + 1);
    }
    if (end > to)
        rc_->carryZcull((__bridge const void *)cb, to, kept);
}

void SwitchMetalRangeEncode::overlappingPlanes(const SwitchMetalPass &pass, gm20b::PassDesc &p)
{
    const uint8_t mask = pass.colorMask ? pass.colorMask : 0xffu;
    for (uint8_t m = mask; m; m &= uint8_t(m - 1)) {
        const unsigned j = unsigned(__builtin_ctz(m));
        const SwitchMetalPass::Color &a = pass.color[j];
        __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)a.texture;
        if (!t)
            continue;
        const bool plain = gm20b::plainRowsPooled(t->_raw) && p.color[j].texture == &t->_raw;
        if (plain) {
            levelTargets_[j] = *t->_raw.sampled;
            levelTargets_[j].rotation = t->_raw.rotation;  // laid out as the plane: a turned one's drawn turned
            p.color[j].texture = &levelTargets_[j];
        } else if (!gm20b::xrPlanesOverlap(t->_raw) ||
                   // drawn in an image of its planes, or through its format's stand-in, it is stored there
                   std::none_of(std::begin(p.color), std::end(p.color), [&](const gm20b::ColorAttachment &c) {
                       return c.texture == t->_raw.luma->sampled;
                   })) {
            continue;
        }
        if (a.load == MTLLoadActionLoad && plain)
            gm20b::fillPlainRows(*rc_, t->_raw);
        else if (a.load == MTLLoadActionLoad)
            gm20b::fillXrPools(*rc_, t->_raw);
        if (a.store == MTLStoreActionDontCare)
            continue;
        overlapStores_.push_back(t);
        if (a.load == MTLLoadActionLoad)
            overlapLoaded_.push_back(t);
    }
}
