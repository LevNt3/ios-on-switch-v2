// SPDX-License-Identifier: MIT
// The range encode's resolves after a pass: colour (the 2D engine, the pack's resolve states, stand-in formats, into a
// multisampled texture), depth and stencil
#import "TegraGM20BMetalRangeEncode.h"
#import "TegraGM20BMetalPassAttachments.h"
#import "TegraGM20BMetalPassErrors.h"
#import "TegraGM20BMetalResolveAsk.h"
#import "TegraGM20BMetalTargetViews.h"
#include "format_standin.h"
#include "rotation.h"
#include "samples.h"

static const gm20b::DepthStencilState &depthWrites()
{
    static const gm20b::DepthStencilState state = [] {
        gm20b::DepthStencilDesc desc;
        desc.depthCompare = 7;  // MTLCompareFunctionAlways
        desc.depthWrite = true;
        return gm20b::DepthStencilState(desc);
    }();
    return state;
}

enum class ResolveEnd : uint8_t {
    Done,
    Internal,
    NoMemory,
    DrawRefused,
};

// A pass of the pack's resolve state `state` sampling `from` into `into` over the render area (an 8-bit sRGB one's samples
// read and its target written as its UNORM twin: the state takes the codes, with no sRGB decode for it to undo); the resolve
// pass's prologue barrier orders its reads after the pass's writes
static ResolveEnd resolveByState(gm20b::Device &d, gm20b::CommandBuffer &rc, gm20b::Pipeline *state,
                                 const gm20b::Texture &from, const gm20b::Texture &into, uint32_t width,
                                 uint32_t height, std::deque<gm20b::Texture> &targets, const char **why,
                                 bool keepSrgb = false)
{
    gm20b::Texture samples = from;
    if (!keepSrgb) {
        if (const uint32_t twin = gm20b::resolveTargetFormat(from.format); twin != from.format) {
            const gm20b::FormatInfo *f = gm20b::formatInfo(twin);
            if (!f || !(samples.tic = d.viewTic(from, f->tic0))) {
                *why = "no texture header for an sRGB resolve's samples as their codes";
                return ResolveEnd::NoMemory;
            }
            samples.format = twin;
        }
    }
    targets.push_back(into);
    if (!keepSrgb)
        targets.back().format = gm20b::resolveTargetFormat(into.format);
    gm20b::PassDesc p;
    p.color[0].texture = &targets.back();
    p.color[0].load = gm20b::ColorAttachment::DontCare;
    p.color[0].store = true;
    p.count = 1;
    p.width = width;
    p.height = height;
    gm20b::RenderEncoder *e = rc.render(p, why);
    if (!e)
        return ResolveEnd::NoMemory;
    const uint32_t count = from.samples;
    e->setPipeline(state);
    e->setTexture(0, &samples);
    e->setBytes(2, 0, &count, sizeof count);
    if (!e->draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why))
        return ResolveEnd::DrawRefused;
    e->end();
    SWITCH_METAL_DIAGNOSTIC(d.stats.resolveRoute[gm20b::ResolveByPass][gm20b::resolveSampleSlot(count)]++);
    return ResolveEnd::Done;
}

// The 2D engine's resolve of codes (attachment_target.h codesResolvedByTwod) over the render area of any target the
// recording took: straight into a block-linear image, else into a block-linear scratch of `slot`'s that the copy engine
// moves into the pitch target the 2D engine is not given (Texture::shadowTarget)
static bool codesResolve(gm20b::CommandBuffer &rc, const gm20b::Texture &from, const gm20b::Texture &into,
                         uint32_t width, uint32_t height, uint32_t slot, bool keep)
{
    const uint32_t w = std::min({width, from.width, into.width}), h = std::min({height, from.height, into.height});
    if (!into.shadowTarget)
        return rc.resolveTwod(from, into, false, keep, w, h);
    gm20b::Texture *scratch = rc.turnScratch(into.format, from.width, from.height, slot);
    if (!scratch || !rc.resolveTwod(from, *scratch, false, keep, w, h))
        return false;
    gm20b::BlitEncoder *b = rc.blit();
    b->copyTexels(*scratch, 0, 0, 0, into, 0, 0, 0, w, h);
    b->end();
    return true;
}

// A resolve of an attachment of a format the GM20B renders none of (attachment_target.h formatResolveState) into
// `into`, a texture of its format (its image or part): the attachment's stand-in resolved in the stand-in's format (the
// 2D engine's or the pack's state, as rule resolve.twod takes for that format) or by the format's own state, a
// one-sample one copied, into a stand-in of `into` of slot kFormatResolveSlot + `attachment` (*made), which the pass's
// stores then store into it. The stand-in is filled from `into` first where the render area leaves some of it, as Metal's
// resolve writes the area alone
static ResolveEnd standInResolve(gm20b::Device &d, gm20b::CommandBuffer &rc, SwitchMetalTexture *owner,
                                 const gm20b::ColorAttachment &into, const gm20b::Texture &from, uint32_t attachment,
                                 uint32_t width, uint32_t height, std::deque<gm20b::Texture> &targets,
                                 gm20b::Texture *&made, const char **why)
{
    const gm20b::Texture &t = *into.texture;
    const bool covered = width >= t.width && height >= t.height;
    gm20b::Texture *s = made =
        gm20b::formatStandInFor(d, rc, into, 1, gm20b::kFormatResolveSlot + attachment, !covered, why);
    if (!s)
        return ResolveEnd::Internal;
    if (from.samples <= 1) {
        gm20b::BlitEncoder *b = rc.blit();
        b->copyTexels(from, 0, 0, 0, *s, 0, 0, 0, std::min(width, s->width), std::min(height, s->height));
        b->end();
        return ResolveEnd::Done;
    }
    const char *own = gm20b::formatResolveState(t.format);
    const gm20b::ResolveAsk ask = resolveAsk(owner, *s, from, width, height);
    if (!own && width && height && gm20b::resolveRoute(ask) != gm20b::ResolveByPass &&
        rc.resolveTwod(from, *s, false, false, width, height))
        return ResolveEnd::Done;
    bool keepSrgb = false;
    gm20b::Pipeline *state = own ? d.ownPipeline(own) : nullptr;
    if (!state && !own && from.format == s->format && gm20b::srgbRopResolveAcceptable(ask)) {
        state = d.resolveSrgbRopPipeline(s->format, from.samples);
        keepSrgb = state != nullptr;
    }
    if (!state)
        state = d.resolvePipeline(s->format, from.samples);
    if (!state) {
        *why = "a stand-in attachment's resolve the recording took with no resolve state";
        return ResolveEnd::Internal;
    }
    return resolveByState(d, rc, state, from, *s, width, height, targets, why, keepSrgb);
}

// Multisampled attachments' resolves (MTLStoreActionMultisampleResolve): after their pass, by the 2D engine (rule
// resolve.twod, and every resolve of codes) or a pass of the pack's resolve state of the format each, into the resolve
// texture over the pass's render area. A resolve into a multisampled texture (Metal's validation error) is made into a
// one-sample image of its format, then written into every sample of it by the 2D engine (CommandBuffer::spreadSamples),
// for a pass that records no draw alone: an M4 Max writes a clear-only pass's resolve so and leaves the texture as it was
// after a drawn pass (harness/passoracle.mm resolve_other_count; HW Test gpu.gm20b.resolve_other_count)
bool SwitchMetalRangeEncode::resolvePasses()
{
    gm20b::Device &d = *d_;
    gm20b::CommandBuffer *rc = rc_;
    const gm20b::Texture *from[8] = {};
    for (const Resolve &r : resolves_)
        from[r.attachment] = re_->target(r.attachment);
    const gm20b::Texture *depthFrom =
        depthResolve_.into ? (separateResolved_[0] ? separateResolved_[0] : re_->depthTarget()) : nullptr;
    const gm20b::Texture *stencilFrom =
        stencilResolve_.into ? (separateResolved_[1] ? separateResolved_[1] : re_->depthTarget()) : nullptr;
    // a memoryless zeta's compressed backing is made without a texture header (Device::compBacking)
    for (const gm20b::Texture *zeta : {depthFrom, stencilFrom})
        if (zeta && !d.sampleable(*const_cast<gm20b::Texture *>(zeta))) {
            constexpr const char *kNoHeader = "no texture header for a multisampled zeta's resolve";
            gm20bPassWorkFails(cb_, ahead_, kNoHeader, MTLCommandBufferErrorOutOfMemory);
            return fail(PredPassDepthStencil, kNoHeader, zeta->format);
        }
    // as far as Metal's Clear reaches (pass_end.cpp): the render area in whole 32-pixel tiles in a pass that drew, the
    // whole attachment in one that did not (an M4 Max: HW Test gpu.gm20b.resolve_codes_parts' area case; a clear-only
    // pass's clear covers all of a texture past renderTargetWidth and renderTargetHeight); clipped to each resolve's images
    const bool drew = rc->draws != passDraws_;
    const auto reach = [drew](uint32_t area) {
        return drew ? (area + gm20b::kReachTile - 1) / gm20b::kReachTile * gm20b::kReachTile : UINT32_MAX;
    };
    const uint32_t reachWidth = reach(re_->areaWidth()), reachHeight = reach(re_->areaHeight());
    const auto ended = [&](ResolveEnd end, uint32_t format, uint32_t attachment) {
        switch (end) {
        case ResolveEnd::Done:
            return true;
        case ResolveEnd::Internal:
            gm20bPassWorkFails(cb_, ahead_, *why_, MTLCommandBufferErrorInternal);
            return fail(PredEncPassRender, *why_, format, attachment);
        case ResolveEnd::NoMemory:
            gm20bPassWorkFails(cb_, ahead_, *why_, MTLCommandBufferErrorOutOfMemory);
            return passRefused(attachment);
        case ResolveEnd::DrawRefused:
            gm20bOwnDrawFails(cb_, ahead_, *why_, rc->refusal);
            return refused();
        }
        return false;
    };
    for (const Resolve &r : resolves_) {
        gm20b::Texture part;
        const gm20b::Texture *into = gm20bAttachmentTarget(r.into, r.level, r.slice, false, part);
        if (!into) {
            constexpr const char *kNoPart = "a resolve level, slice or plane the recording took and cannot be rendered";
            gm20bPassWorkFails(cb_, ahead_, kNoPart, MTLCommandBufferErrorInternal);
            return fail(PredEncPassRender, kNoPart, r.attachment);
        }
        const gm20b::Texture &source = *from[r.attachment];
        const gm20b::Rect within =
            gm20b::frameWithin(*into, std::min(reachWidth, source.width), std::min(reachHeight, source.height));
        const uint32_t width = within.x1, height = within.y1;
        useTexture(rc, r.into, true);
        if (gm20b::formatStandIn(into->format)) {
            gm20b::ColorAttachment a;
            const bool whole = into == &r.into->_raw;
            if (!whole) {  // a header of its own, which a fill of its stand-in reads
                resolveTargets_.push_back(part);
                resolveTargets_.back().tic = d.attachmentTic(gm20bLevelsOwner(r.into)->_raw, part, r.level, r.slice);
            }
            a.texture = whole ? &r.into->_raw : &resolveTargets_.back();
            a.image = whole ? nullptr : &r.into->_raw;
            a.level = r.level;
            a.slice = r.slice;
            gm20b::Texture *standIn = nullptr;
            const ResolveEnd end =
                standInResolve(d, *rc, r.into, a, source, r.attachment, width, height, resolveTargets_, standIn, why_);
            if (end != ResolveEnd::Done)
                return ended(end, into->format, r.attachment);
            formatStores_.push_back({a, 1, standIn, width < a.texture->width || height < a.texture->height});
            continue;
        }
        if (into->samples > 1 && drew)
            continue;
        if (source.samples <= 1) {
            gm20b::BlitEncoder *b = rc->blit();
            if (gm20b::copiesInto(source.format, into->format))
                b->copyTexels(source, 0, 0, 0, *into, 0, 0, 0, std::min(width, into->width),
                              std::min(height, into->height));
            else
                b->copyRedBlueSwapped(source, *into, std::min(width, into->width), std::min(height, into->height));
            b->end();
            continue;
        }
        const gm20b::Texture *target = into;
        if (into->samples > 1 &&
            !(target = rc->turnScratch(into->format, into->width, into->height,
                                       gm20b::kFormatStandInTag + gm20b::kFormatResolveSlot + r.attachment))) {
            *why_ = "no memory for a resolve into a multisampled texture";
            return ended(ResolveEnd::NoMemory, into->format, r.attachment);
        }
        const gm20b::ResolveAsk ask = resolveAsk(r.into, *target, source, width, height);
        gm20b::ResolveRoute route = gm20b::resolveRoute(ask);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        if (d.probeResolveDraw.load(std::memory_order_relaxed))
            route = gm20b::ResolveByPass;
        else if (gm20b::twodResolveComplementShape(ask) && d.probeResolveExact.load(std::memory_order_relaxed))
            route = gm20b::ResolveByComplement;
#endif
        // a turned target's resolve is its state's turned variant, which reads the frame's position; one across formats
        // (gm20b::resolvesInto) keeps the attachment's encoding, which the 2D engine's filter of the target's does not
        const bool turned = r.into->_raw.rotation;
        bool done = false;
        if (gm20b::codesResolvedByTwod(target->format)) {
            if (!codesResolve(*rc, source, *target, width, height,
                              gm20b::kFormatStandInTag + gm20b::kFormatResolveSlot + r.attachment, r.keepSamples)) {
                *why_ = "a resolve of codes the 2D engine takes no grid or memory for";
                return ended(ResolveEnd::Internal, target->format, r.attachment);
            }
            done = true;
        } else if (!turned && width && height && source.format == target->format && route != gm20b::ResolveByPass) {
            done = rc->resolveTwod(source, *target, route == gm20b::ResolveByComplement, r.keepSamples, width, height);
        }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        if (!done && !turned && rc->probeForms().resolveTwoD) {
            done = rc->probeResolve(source, *target);
            // T11 reads the engine's resolve of 4x sRGB through this probe, which has taken none since 14 Nov
            if (!done)
                os_log(gm20bLog(),
                       "SwitchMetal: resolve probe declined: format %u into %u, %ux%u x%u samples into %ux%u",
                       source.format, target->format, source.width, source.height, source.samples, target->width,
                       target->height);
        }
#endif
        if (!done) {
            bool keepSrgb = false;
            gm20b::Pipeline *state = nullptr;
            bool exactProbe = false;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
            exactProbe = d.probeResolveDraw.load(std::memory_order_relaxed);
#endif
            if (!exactProbe && source.format == target->format && gm20b::srgbRopResolveAcceptable(ask)) {
                state = d.resolveSrgbRopPipeline(source.format, source.samples);
                keepSrgb = state != nullptr;
            }
            if (!state)
                state = d.resolvePipeline(source.format, source.samples);
            if (!state)
                *why_ = "a resolve the recording took of a format with no resolve state";
            const ResolveEnd end =
                state ? resolveByState(d, *rc, state, source, *target, width, height, resolveTargets_, why_, keepSrgb)
                      : ResolveEnd::Internal;
            if (end != ResolveEnd::Done)
                return ended(end, target->format, r.attachment);
        }
        if (target != into && !rc->spreadSamples(*target, *into, width, height)) {
            *why_ = "a resolve into a multisampled texture of a format the 2D engine takes none of";
            return ended(ResolveEnd::Internal, into->format, r.attachment);
        }
    }
    resolves_.clear();
    if (__unsafe_unretained SwitchMetalTexture *into = depthResolve_.into) {
        gm20b::PassDesc p;
        resolveTargets_.emplace_back();
        p.depthStencil.texture = const_cast<gm20b::Texture *>(
            gm20bZetaPart(into, depthResolve_.level, depthResolve_.slice, resolveTargets_.back()));
        p.width = depthFrom ? std::min(reachWidth, depthFrom->width) : 0;
        p.height = depthFrom ? std::min(reachHeight, depthFrom->height) : 0;
        useTexture(rc, into, true);
        gm20b::RenderEncoder *e = depthFrom && p.depthStencil.texture ? rc->render(p) : nullptr;
        if (!e) {
            constexpr const char *kNoPass = "no memory for a depth resolve's pass";
            gm20bPassWorkFails(cb_, ahead_, kNoPass, MTLCommandBufferErrorOutOfMemory);
            return fail(PredPassDepthStencil, kNoPass, into->_raw.format);
        }
        const uint32_t samples = depthFrom->samples;
        e->setPipeline(d.depthResolvePipeline(into->_raw.format, depthResolve_.filter));
        e->setDepthStencil(&depthWrites());
        e->setTexture(0, depthFrom);
        e->setBytes(2, 0, &samples, sizeof samples);
        if (!e->draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why_)) {
            gm20bOwnDrawFails(cb_, ahead_, *why_, rc->refusal);
            return refused();
        }
        e->end();
        depthResolve_ = {};
    }
    if (__unsafe_unretained SwitchMetalTexture *into = stencilResolve_.into) {
        useTexture(rc, into, true);
        resolveTargets_.emplace_back();
        gm20b::Texture *target = const_cast<gm20b::Texture *>(
            gm20bZetaPart(into, stencilResolve_.level, stencilResolve_.slice, resolveTargets_.back()));
        if (!stencilFrom || !target ||
            !rc->stencilResolve(*target, *stencilFrom, stencilResolve_.pick, std::min(reachWidth, stencilFrom->width),
                                std::min(reachHeight, stencilFrom->height), why_)) {
            const char *why = stencilFrom ? *why_ : "a stencil resolve the recording took without its source";
            gm20bPassWorkFails(cb_, ahead_, why, MTLCommandBufferErrorInternal);
            return fail(PredPassDepthStencil, why, into->_raw.format);
        }
        stencilResolve_ = {};
    }
    return true;
}
