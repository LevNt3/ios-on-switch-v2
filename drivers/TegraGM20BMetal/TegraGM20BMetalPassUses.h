// SPDX-License-Identifier: MIT
#pragma once
#import "TegraGM20BMetalInternal.h"
#include "pass_hazard.h"

// What the Metal pass at `begin` samples and names, from what its recording kept (the plan's range facts), into `uses`
// (pass_hazard.h); its targets are the encoder's. Unknown where the range was not cached, a draw's uses are not
// final, it waits for a fence, names a heap or another kind of object, or writes memory other than its attachments.
__attribute__((objc_externally_retained)) inline void planPassUses(SwitchMetalCommandBuffer *cb, size_t begin,
                                                                   gm20b::PassUses &uses, bool own = false)
{
    const auto &header = own ? cb->_plan.ownBegin(begin) : cb->_plan.begin(begin);
    const size_t end = header.end;
    if (header.hasWaitFence)
        uses.known = false;
    if (header.unfinalDraws) {
        uses.known = false;
        uses.shaderWrites = true;
        uses.bufferWrites = true;
    }
    const SwitchMetalPass &pass = own ? cb->_passes.own(header.pass) : cb->_passes[header.pass];
    const uint8_t colorMask = pass.colorMask ? pass.colorMask : 0xffu;
    for (uint8_t m = colorMask; m; m &= uint8_t(m - 1)) {
        const unsigned j = unsigned(__builtin_ctz(m));
        __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)pass.color[j].texture;
        if (t && __builtin_expect(t->_viewPart, 0) && t->_levelsOwner && t->_levelsOwner->_raw.chain &&
            t->_levelsOwner->_raw.layers == 1 && t->_levelsOwner->_raw.depth == 1 && !t->_raw.span.bytes) {
            const uint32_t level = t->_levelsBase + uint32_t(pass.color[j].level);
            if (const uint64_t bytes = gm20b::mipLevelRangeBytes(t->_levelsOwner->_raw.chain->layout, level, 1)) {
                uses.colorWriteBytes[j] = bytes;
                uses.hasColorWriteBytes = true;
            }
        }
    }
    if (__builtin_expect(!header.rasterCount && !header.hasNonDraw && !header.hasZeroDraw && !header.hasWaitFence &&
                             !header.unfinalDraws && end == begin + 2,
                         0))
        return;
    const bool simpleAttachments = colorMask <= 3u && !pass.depth && !pass.depthResolve && !pass.stencilResolve &&
                                   (!(colorMask & 1u) || !pass.color[0].resolve) &&
                                   (!(colorMask & 2u) || !pass.color[1].resolve);
    const auto attachment = [&](void *object) {
        if (__builtin_expect(simpleAttachments, 1))
            return ((colorMask & 1u) && (__bridge void *)pass.color[0].texture == object) ||
                   ((colorMask & 2u) && (__bridge void *)pass.color[1].texture == object);
        for (uint8_t m = colorMask; m; m &= uint8_t(m - 1)) {
            const SwitchMetalPass::Color &a = pass.color[__builtin_ctz(m)];
            if ((__bridge void *)a.texture == object || (__bridge void *)a.resolve == object)
                return true;
        }
        return (__bridge void *)pass.depth == object || (__bridge void *)pass.depthResolve == object ||
               (__bridge void *)pass.stencilResolve == object;
    };
    const bool cached = cb->_plan.forEachRangeResource(begin, end, [&](const SwitchMetalRangeResource &use) {
        constexpr uint8_t reads = gm20b::ResourceUse::Read | gm20b::ResourceUse::Sample | gm20b::ResourceUse::Explicit;
        switch (use.facts.kind) {
        case SwitchMetalResourceKind::Sampler:
            return;
        case SwitchMetalResourceKind::Buffer:
            if (use.access & gm20b::ResourceUse::Write) {
                uses.known = false;
                uses.shaderWrites = true;
                uses.bufferWrites = true;
            }
            return;
        case SwitchMetalResourceKind::Texture:
            break;
        default:
            uses.known = false;
            uses.shaderWrites = true;
            uses.bufferWrites = true;
            return;
        }
        const bool target = attachment(use.object);
        if ((use.access & gm20b::ResourceUse::Write) && !target) {
            uses.known = false;
            uses.shaderWrites = true;
        }
        if (target && !(use.access & (gm20b::ResourceUse::Sample | gm20b::ResourceUse::Explicit)))
            return;
        if (use.access & reads) {
            if (!uses.known)
                return;
            __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)use.object;
            const gm20b::Texture &raw = texture->_raw;
            const bool explicitUse = (use.access & gm20b::ResourceUse::Explicit) != 0;
            if (raw.texelRows) {
                uses.known = false;
                return;
            }
            const bool usesStandIn = raw.standIn && (!raw.xrPlanes || (own && cb->_xrStandIns.count(texture)));
            if (usesStandIn) {
                uses.sample(gm20b::hazardImage(*raw.standIn), explicitUse);
                return;
            }
            if (raw.xrPlanes) {
                if (raw.luma) {
                    uses.sample(gm20b::hazardImage(*raw.luma), explicitUse);
                    if (raw.luma->sampled)
                        uses.sample(gm20b::hazardImage(*raw.luma->sampled), explicitUse);
                }
                if (raw.chroma && !raw.chroma->memoryless) {
                    uses.sample(gm20b::hazardImage(*raw.chroma), explicitUse);
                    if (raw.chroma->sampled)
                        uses.sample(gm20b::hazardImage(*raw.chroma->sampled), explicitUse);
                }
                return;
            }
            gm20b::HazardImage image = gm20b::hazardImage(raw);
            if (texture->_viewPart && texture->_levelsOwner && texture->_levelsOwner->_raw.chain &&
                texture->_levelsOwner->_raw.layers == 1 && texture->_levelsOwner->_raw.depth == 1 && !raw.span.bytes) {
                const uint32_t base = texture->_levelsBase;
                const uint32_t count = uint32_t(texture->_descriptor.mipmapLevelCount);
                if (const uint64_t span =
                        gm20b::mipLevelRangeBytes(texture->_levelsOwner->_raw.chain->layout, base, count))
                    image.bytes = span;
            }
            uses.sample(image, explicitUse);
            if (raw.sampled)
                uses.sample(gm20b::hazardImage(*raw.sampled), explicitUse);
        }
    });
    if (!cached) {
        uses.known = false;
        uses.shaderWrites = true;
        uses.bufferWrites = true;
    }
}
