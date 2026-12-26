// SPDX-License-Identifier: MIT
#include "plan_fusion.h"
#include "../pass_fusion.h"

namespace gm20b::plan {

namespace {

bool nativeTarget(const ResourceFacts &f, uint16_t level)
{
    constexpr uint32_t drawnElsewhere = ResourceFacts::Memoryless | ResourceFacts::SampledShadow |
                                        ResourceFacts::ExtendedRange | ResourceFacts::PlanarStandIn |
                                        ResourceFacts::PlanarCodes | ResourceFacts::Ycbcr;
    return !(f.flags & drawnElsewhere) && !level;
}

bool sharesMemory(const Recording &r, uint32_t a, uint32_t b)
{
    if (a == b)
        return true;
    const ResourceFacts &x = r.resources[a], &y = r.resources[b];
    if (x.memory == kNone || x.memory != y.memory)
        return false;
    return !x.bytes || !y.bytes || (x.offset < y.offset + y.bytes && y.offset < x.offset + x.bytes);
}

// TegraGM20BMetalPassFusion.h fusionPass: the pass's attachments, and whether its body is draws alone over memory no target
// shares, writing nothing but its targets
gm20b::FusionPass fusionPass(const Recording &r, const Encoder &e)
{
    const PassDesc &pass = r.passes[e.pass];
    const UntouchedMemoryless untouched = untouchedMemoryless(r, e);
    gm20b::FusionPass out;
    out.width = pass.width;
    out.height = pass.height;
    out.bodySafe = true;
    std::array<uint32_t, 10> targets;
    targets.fill(kNone);
    const auto attachment = [&](size_t i, const Attachment &a) {
        if (a.texture == kNone)
            return;
        targets[i] = a.texture;
        auto &f = out.attachments[i];
        f.identity = uintptr_t(a.texture) + 1;
        f.level = a.level;
        f.loads = a.load == Load::Load;
        f.stores = a.store == Store::Store;
        f.resolves = a.resolve != kNone;
        f.native = nativeTarget(r.resources[a.texture], a.level);
    };
    for (size_t i = 0; i < 8; ++i)
        if (!(untouched.colorMask >> i & 1))
            attachment(i, pass.color[i]);
    if (!untouched.depth)
        attachment(8, pass.depth);
    if (!untouched.stencil)
        attachment(9, pass.stencil);
    for (uint32_t i = 0; i < e.ops.count && out.bodySafe; ++i) {
        const Op &op = r.ops[e.ops.first + i];
        if (op.kind == OpKind::Control && r.controls[op.payload].kind == Control::MemoryBarrier)
            continue;
        if (op.kind != OpKind::Draw) {
            out.bodySafe = false;
            break;
        }
        const Draw &d = r.draws[op.payload];
        const DrawState &s = r.states[d.state];
        for (uint32_t k = 0; k < s.bindings.count; ++k) {
            const Binding &b = r.bindings[s.bindings.first + k];
            if (b.resource == kNone)
                continue;
            for (uint32_t t : targets)
                if (t != kNone && sharesMemory(r, b.resource, t))
                    out.bodySafe = false;
            if (b.write)
                out.bodySafe = false;
        }
    }
    return out;
}

}  // namespace

UntouchedMemoryless untouchedMemoryless(const Recording &r, const Encoder &e)
{
    UntouchedMemoryless out;
    if (e.kind != EncoderKind::Render || e.pass == kNone)
        return out;
    const PassDesc &pass = r.passes[e.pass];
    const auto candidate = [&](const Attachment &a) {
        return a.texture != kNone && r.resources[a.texture].has(ResourceFacts::Memoryless) && a.load != Load::Load &&
               a.store == Store::DontCare && a.resolve == kNone;
    };
    uint8_t candColor = 0;
    for (uint32_t j = 0; j < 8; ++j)
        if (candidate(pass.color[j]))
            candColor |= uint8_t(1u << j);
    const bool candDepth = candidate(pass.depth);
    const bool candStencil = candidate(pass.stencil);
    if (!candColor && !candDepth && !candStencil)
        return out;

    uint8_t touchedColor = 0;
    bool touchedDepth = false;
    bool touchedStencil = false;
    const auto touchSlotByResource = [&](uint32_t res) {
        if (res == kNone)
            return;
        for (uint32_t j = 0; j < 8; ++j)
            if ((candColor >> j & 1) && sharesMemory(r, res, pass.color[j].texture))
                touchedColor |= uint8_t(1u << j);
        if (candDepth && sharesMemory(r, res, pass.depth.texture))
            touchedDepth = true;
        if (candStencil && sharesMemory(r, res, pass.stencil.texture))
            touchedStencil = true;
    };

    for (uint32_t i = 0; i < e.ops.count; ++i) {
        const Op &op = r.ops[e.ops.first + i];
        if (op.kind == OpKind::Control) {
            const Control &c = r.controls[op.payload];
            if (c.kind == Control::UseResource)
                touchSlotByResource(c.resource);
            continue;
        }
        if (op.kind != OpKind::Draw)
            return {};
        const Draw &d = r.draws[op.payload];
        if (d.state == kNone)
            return {};
        const DrawState &s = r.states[d.state];
        if (s.program == kNone)
            return {};
        const ProgramFacts &p = r.programs[s.program];
        touchedColor |= uint8_t(p.writeMask | p.readMask | p.fetchMask | p.storageMask | p.storageWriteMask);
        if (s.depthWrite || s.depthTest)
            touchedDepth = true;
        // DrawState carries no separate stencilTest bit, so treat any stencil format or stencil write as touched.
        if (s.stencilWrite || p.stencilFormat != 0)
            touchedStencil = true;
        if (pass.depth.texture != kNone && pass.depth.texture == pass.stencil.texture &&
            (touchedDepth || touchedStencil)) {
            touchedDepth = true;
            touchedStencil = true;
        }
        for (uint32_t k = 0; k < s.bindings.count; ++k)
            touchSlotByResource(r.bindings[s.bindings.first + k].resource);
    }

    out.colorMask = uint8_t(candColor & ~touchedColor);
    out.depth = candDepth && !touchedDepth;
    out.stencil = candStencil && !touchedStencil;
    return out;
}

bool fusible(const Recording &r, const Encoder &first, const Encoder &next)
{
    if (first.kind != EncoderKind::Render || next.kind != EncoderKind::Render)
        return false;
    return gm20b::canFusePasses(fusionPass(r, first), fusionPass(r, next));
}

bool backdropPassCandidate(const Recording &r, const Encoder &e, BackdropPassSummary &out)
{
    out = {};
    if (e.kind != EncoderKind::Render || e.pass == kNone || !e.ops.count)
        return false;
    const PassDesc &pass = r.passes[e.pass];
    const Attachment &c0 = pass.color[0];
    if (c0.texture == kNone || c0.load == Load::Load || c0.store != Store::Store || c0.resolve != kNone ||
        !nativeTarget(r.resources[c0.texture], c0.level))
        return false;
    for (size_t i = 1; i < 8; ++i)
        if (pass.color[i].texture != kNone)
            return false;
    if (pass.depth.texture != kNone || pass.stencil.texture != kNone)
        return false;

    uint32_t sources[2] = {kNone, kNone};
    uint8_t sourceCount = 0;
    uint32_t drawCount = 0;
    for (uint32_t i = 0; i < e.ops.count; ++i) {
        const Op &op = r.ops[e.ops.first + i];
        if (op.kind != OpKind::Draw)
            return false;
        ++drawCount;
        const Draw &d = r.draws[op.payload];
        if (d.state == kNone)
            return false;
        const DrawState &s = r.states[d.state];
        for (uint32_t k = 0; k < s.bindings.count; ++k) {
            const Binding &b = r.bindings[s.bindings.first + k];
            if (b.resource == kNone)
                continue;
            if (b.write || sharesMemory(r, b.resource, c0.texture))
                return false;
            if (r.resources[b.resource].kind != ResourceFacts::Texture)
                continue;
            bool seen = false;
            for (uint8_t j = 0; j < sourceCount; ++j)
                if (sources[j] == b.resource) {
                    seen = true;
                    break;
                }
            if (!seen) {
                if (sourceCount == 2)
                    return false;
                sources[sourceCount++] = b.resource;
            }
        }
    }
    if (!drawCount || !sourceCount)
        return false;
    out.target = c0.texture;
    out.sources[0] = sources[0];
    out.sources[1] = sources[1];
    out.sourceCount = sourceCount;
    out.width = pass.width;
    out.height = pass.height;
    return true;
}

}  // namespace gm20b::plan
