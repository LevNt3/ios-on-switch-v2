// SPDX-License-Identifier: MIT
#pragma once
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalStandIns.h"
#include "attachment_lifetime.h"
#include "clear.h"
#include "pass_fusion.h"
#include "xr_pools.h"

#include <set>

inline bool canFusePassHeaders(const SwitchMetalPass &first, const SwitchMetalPass &next, bool coalesceClears = false)
{
    if (first.colorMask != next.colorMask || first.depth != next.depth || first.width != next.width ||
        first.height != next.height || first.layers != next.layers || first.positions.count || next.positions.count ||
        (!first.depth && first.testsHiddenZeta) || (!next.depth && next.testsHiddenZeta))
        return false;
    bool target = false;
    for (uint8_t m = first.colorMask; m; m &= uint8_t(m - 1)) {
        const size_t i = size_t(__builtin_ctz(m));
        const auto &a = first.color[i], &b = next.color[i];
        if (a.texture != b.texture || a.level != b.level || a.slice != b.slice)
            return false;
        if (!a.texture)
            continue;
        target = true;
        if (a.resolve || b.resolve)
            return false;
        const bool carries = a.store == MTLStoreActionStore && b.load == MTLLoadActionLoad;
        if (!carries && !(coalesceClears && b.load == MTLLoadActionClear))
            return false;
    }
    if (first.depth) {
        for (size_t i = 0; i < 2; ++i) {
            const auto &a = first.zeta[i], &b = next.zeta[i];
            if (a.texture != b.texture || a.level != b.level || a.slice != b.slice)
                return false;
            if (!a.texture)
                continue;
            target = true;
            if (a.resolve || b.resolve)
                return false;
            const bool carries = a.store == MTLStoreActionStore && b.load == MTLLoadActionLoad;
            if (!carries && !(coalesceClears && b.load == MTLLoadActionClear))
                return false;
        }
    }
    return target;
}

inline bool isClearOnlyPassHeader(const SwitchMetalPlanBegin &header)
{
    return !header.rasterCount && !header.hasNonDraw && !header.unfinalDraws && !header.hasWaitFence;
}

inline size_t &gm20bAheadStepUntil()
{
    static thread_local size_t until = SIZE_MAX;
    return until;
}

inline bool gm20bRangeOverlapsTargets(const std::array<__unsafe_unretained SwitchMetalTexture *, 10> &targets,
                                      __unsafe_unretained SwitchMetalTexture *texture, uint64_t va, uint64_t cpu,
                                      uint64_t bytes, const gm20b::Import *import)
{
    for (__unsafe_unretained SwitchMetalTexture *attachment : targets) {
        if (!attachment)
            continue;
        const auto &t = attachment->_raw;
        const uint64_t size = gm20b::fusionImageBytes(t);
        if (texture == attachment || (import && import == t.import) ||
            gm20b::fusionRangesOverlap(va, bytes, t.va, size) ||
            gm20b::fusionRangesOverlap(cpu, bytes, uintptr_t(t.cpu), size) ||
            (import && t.import &&
             gm20b::fusionRangesOverlap(import->base, import->bytes, t.import->base, t.import->bytes)))
            return true;
    }
    return false;
}

inline bool gm20bTextureOverlapsTargets(const std::array<__unsafe_unretained SwitchMetalTexture *, 10> &targets,
                                        const gm20b::Texture &tex)
{
    return gm20bRangeOverlapsTargets(targets, nil, tex.va, uintptr_t(tex.cpu), gm20b::fusionImageBytes(tex),
                                     tex.import);
}

inline bool gm20bUseUnsafeAgainstTargets(const std::array<__unsafe_unretained SwitchMetalTexture *, 10> &targets,
                                         __unsafe_unretained SwitchMetalTexture *texture,
                                         __unsafe_unretained SwitchMetalBuffer *buffer, uint8_t access, bool &skip)
{
    skip = false;
    const bool target = texture && std::find(targets.begin(), targets.end(), texture) != targets.end();
    if ((access & gm20b::ResourceUse::Write) && !target)
        return true;
    if ((target && !(access & (gm20b::ResourceUse::Sample | gm20b::ResourceUse::Explicit))) || (!texture && !buffer)) {
        skip = true;
        return false;
    }
    const uint64_t va = texture ? texture->_raw.va : buffer->_raw.va;
    const uint64_t cpu = uintptr_t(texture ? texture->_raw.cpu : buffer->_raw.cpu);
    const uint64_t bytes = texture ? gm20b::fusionImageBytes(texture->_raw) : buffer->_raw.length;
    const gm20b::Import *import = texture ? texture->_raw.import : buffer->_raw.import;
    return gm20bRangeOverlapsTargets(targets, texture, va, cpu, bytes, import);
}

// The pass's attachments and resources from what its recording kept (SwitchMetalPass, the plan's range facts): no message to
// its descriptor or its objects, and nothing retained. `fresh`/`standInFresh`: shadows and stand-ins already current before
// this pass, so only textures this pass itself would need to refresh or draw a stand-in for make it unsafe to fuse.
__attribute__((objc_externally_retained)) inline gm20b::FusionPass
fusionPass(SwitchMetalCommandBuffer *cb, size_t begin, bool own = false,
           const std::set<__unsafe_unretained SwitchMetalTexture *> *fresh = nullptr,
           const SwitchMetalStandInFresh *standInFresh = nullptr)
{
    SWITCH_METAL_ENCODE_SPAN(Fusion);
    const auto &header = own ? cb->_plan.ownBegin(begin) : cb->_plan.begin(begin);
    const SwitchMetalPass &pass = own ? cb->_passes.own(header.pass) : cb->_passes[header.pass];
    gm20b::FusionPass result;
    result.width = pass.width;
    result.height = pass.height;
    result.layers = pass.layers;
    // a fused pass's draws take the first pass's sample layout; each Metal pass's hidden depth starts at 1.0
    result.bodySafe =
        !pass.positions.count && (pass.depth || !pass.testsHiddenZeta) && !header.hasNonDraw && !header.unfinalDraws;
    result.clearOnly = isClearOnlyPassHeader(header);
    std::array<__unsafe_unretained SwitchMetalTexture *, 10> targets{};
    auto attachment = [&](size_t slot, __unsafe_unretained id object, NSUInteger level, NSUInteger slice,
                          MTLLoadAction load, MTLStoreAction store, bool resolve) {
        if (!object)
            return;
        __unsafe_unretained SwitchMetalTexture *texture = (SwitchMetalTexture *)object;
        const auto &t = texture->_raw;
        targets[slot] = texture;
        auto &a = result.attachments[slot];
        a.identity = uintptr_t((__bridge void *)texture);
        a.level = level;
        a.slice = slice;
        a.loads = load == MTLLoadActionLoad;
        a.clears = load == MTLLoadActionClear;
        a.stores = store == MTLStoreActionStore;
        a.resolves = resolve;
        a.native = gm20b::fusionTargetEligible(t, level | slice);
    };
    for (size_t i = 0; i < 8; ++i) {
        const auto &a = pass.color[i];
        attachment(i, a.texture, a.level, a.slice, a.load, a.store, a.resolve != nil);
    }
    for (size_t i = 0; i < 2; ++i) {
        const auto &z = pass.zeta[i];
        attachment(8 + i, z.texture, z.level, z.slice, z.load, z.store, z.resolve);
    }
    const size_t end = header.end;
    if (!result.bodySafe)
        return result;
    const bool cached = cb->_plan.forEachRangeResource(begin, end, [&](const SwitchMetalRangeResource &use) {
        if (!result.bodySafe)
            return;
        const bool isTexture = use.facts.kind == SwitchMetalResourceKind::Texture,
                   isBuffer = use.facts.kind == SwitchMetalResourceKind::Buffer;
        __unsafe_unretained SwitchMetalTexture *texture = isTexture ? (__bridge SwitchMetalTexture *)use.object : nil;
        __unsafe_unretained SwitchMetalBuffer *buffer = isBuffer ? (__bridge SwitchMetalBuffer *)use.object : nil;
        bool skip = false;
        if (gm20bUseUnsafeAgainstTargets(targets, texture, buffer, use.access, skip)) {
            result.bodySafe = false;
            return;
        }
        if (skip || !texture)
            return;
        const gm20b::Texture &raw = texture->_raw;
        if (use.access & gm20b::ResourceUse::Sample) {
            const bool needsRefresh =
                raw.texelRows ||
                ((raw.sampled || gm20b::xrPlanesPooled(raw)) &&
                 (raw.surfaceView || texture->_kind == SwitchMetalTextureBuffer || !fresh || !fresh->count(texture)));
            if (needsRefresh) {
                result.bodySafe = false;
                return;
            }
            const bool usesStandIn = raw.standIn && (!raw.xrPlanes || (own && cb->_xrStandIns.count(texture)));
            if (usesStandIn) {
                __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(texture);
                if (!standInFresh || !standInFresh->count(holder) ||
                    gm20bTextureOverlapsTargets(targets, *raw.standIn)) {
                    result.bodySafe = false;
                    return;
                }
            }
        }
        if (raw.sampled && gm20bTextureOverlapsTargets(targets, *raw.sampled)) {
            result.bodySafe = false;
            return;
        }
        // a converted or two-plane texture is read through its planes (or an image drawn from them between passes)
        if (raw.converted() || raw.xrPlanes) {
            for (const gm20b::Texture *plane : {raw.luma, raw.chroma}) {
                if (!plane || plane->memoryless)
                    continue;
                if (gm20bTextureOverlapsTargets(targets, *plane) ||
                    (plane->sampled && gm20bTextureOverlapsTargets(targets, *plane->sampled))) {
                    result.bodySafe = false;
                    return;
                }
            }
        }
    });
    if (!cached)
        result.bodySafe = false;
    return result;
}

__attribute__((objc_externally_retained)) inline bool fusionTestedLaidOut(SwitchMetalCommandBuffer *cb, size_t open,
                                                                          size_t next, bool own = false)
{
    const SwitchMetalPass &first =
        own ? cb->_passes.own(cb->_plan.ownBegin(open).pass) : cb->_passes[cb->_plan.begin(open).pass];
    const SwitchMetalPass &pass =
        own ? cb->_passes.own(cb->_plan.ownBegin(next).pass) : cb->_passes[cb->_plan.begin(next).pass];
    __unsafe_unretained SwitchMetalTexture *depth = (SwitchMetalTexture *)pass.zeta[0].texture;
    if (!depth)
        return true;
    if (depth->_raw.format == MTLPixelFormatDepth32Float ||
        (depth->_raw.format == MTLPixelFormatDepth32Float_Stencil8 && !(pass.zetaAspects & 2)))
        return !pass.testsStencil && !first.testsStencil;
    if (depth->_raw.format == MTLPixelFormatDepth16Unorm)
        return !pass.testsStencil && !first.testsStencil && (!pass.shaderTestsDepth || first.shaderTestsDepth);
    return true;
}

inline void continuePlannedRenderPass(gm20b::RenderEncoder &re, const SwitchMetalPass &pass,
                                      const SwitchMetalPlanBegin &header)
{
    uint8_t stores = 0, discards = 0;
    bool hasClear = (pass.zeta[0].texture && pass.depthLoad == MTLLoadActionClear) ||
                    (pass.zeta[1].texture && pass.stencilLoad == MTLLoadActionClear);
    const uint8_t mask = pass.colorMask ? pass.colorMask : 0xffu;
    for (uint8_t m = mask; m; m &= uint8_t(m - 1)) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        if (pass.color[i].texture && pass.color[i].store == MTLStoreActionStore)
            stores |= uint8_t(1u << i);
        if (pass.color[i].texture && pass.color[i].store == MTLStoreActionDontCare)
            discards |= uint8_t(1u << i);
        if (pass.color[i].texture && pass.color[i].load == MTLLoadActionClear)
            hasClear = true;
    }
    bool coalescedClear = false;
    if (hasClear && isClearOnlyPassHeader(header)) {
        gm20b::PassDesc clearNext;
        for (uint8_t m = mask; m; m &= uint8_t(m - 1)) {
            const uint32_t i = uint32_t(__builtin_ctz(m));
            const SwitchMetalPass::Color &a = pass.color[i];
            __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)a.texture;
            if (!t)
                continue;
            clearNext.color[i].load = a.load == MTLLoadActionClear  ? gm20b::ColorAttachment::Clear
                                      : a.load == MTLLoadActionLoad ? gm20b::ColorAttachment::Load
                                                                    : gm20b::ColorAttachment::DontCare;
            clearNext.color[i].store = a.store == MTLStoreActionStore;
            clearNext.color[i].discard = a.store == MTLStoreActionDontCare;
            const MTLClearColor k = a.clear;
            const double exact[4] = {k.red, k.green, k.blue, k.alpha};
            if (!gm20b::integerClearSlots(t->_raw.format, exact, clearNext.color[i].clear))
                for (int c = 0; c < 4; ++c)
                    clearNext.color[i].clear[c] = float(exact[c]);
            clearNext.count = i + 1;
        }
        if (__unsafe_unretained SwitchMetalTexture *z = (SwitchMetalTexture *)pass.depth) {
            clearNext.depthStencil.clearDepth = pass.zeta[0].texture && pass.depthLoad == MTLLoadActionClear;
            clearNext.depthStencil.clearStencil = pass.zeta[1].texture && pass.stencilLoad == MTLLoadActionClear;
            clearNext.depthStencil.loaded = (pass.zeta[0].texture && pass.depthLoad == MTLLoadActionLoad) ||
                                            (pass.zeta[1].texture && pass.stencilLoad == MTLLoadActionLoad);
            clearNext.depthStencil.stored = (pass.zeta[0].texture && pass.zeta[0].store != MTLStoreActionDontCare) ||
                                            (pass.zeta[1].texture && pass.zeta[1].store != MTLStoreActionDontCare);
            clearNext.depthStencil.resolved = pass.depthResolve != nil || pass.stencilResolve != nil;
            clearNext.depthStencil.depth = gm20b::metalClearDepth(pass.clearDepth, z->_raw.format);
            clearNext.depthStencil.stencil = pass.clearStencil;
        }
        coalescedClear = re.continueClearPass(clearNext);
    }
    if (!coalescedClear)
        re.continuePass(stores, discards);
}
