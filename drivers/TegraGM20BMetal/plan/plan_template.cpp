// SPDX-License-Identifier: MIT
#include "plan_template.h"
#include "plan_cache.h"
#include "kits/SwitchGM20BEmit/SwitchGM20BEmit3D.h"
#include "kits/SwitchGM20BEmit/SwitchGM20BEmitBarrier.h"
#include "kits/SwitchGM20BEmit/SwitchGM20BMacroSlots.h"
#include "nv_push_clb197.h"

#include <algorithm>
#include <cstring>

namespace gm20b::plan {
namespace {

constexpr uint32_t kCbufUnit = 256;
constexpr uint32_t kCbufMaxBytes = 0x10000;
constexpr uint32_t kDefaultRootBytes = 0x800;

inline uint32_t fbits(float f) noexcept
{
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof u);
    return u;
}

constexpr uint32_t cbufBindBytes(uint32_t bytes) noexcept
{
    if (!bytes)
        return 0;
    const uint32_t aligned = (bytes + kCbufUnit - 1u) & ~(kCbufUnit - 1u);
    return aligned < kCbufMaxBytes ? aligned : kCbufMaxBytes;
}

// Metal MTLPrimitiveType (0..4) to MAXWELL_B SET_PRIMITIVE_TOPOLOGY (1..5).
constexpr uint32_t nvTopology(uint8_t primitive) noexcept
{
    constexpr uint32_t kMap[5] = {1u, 2u, 3u, 4u, 5u};
    return primitive < 5 ? kMap[primitive] : 4u;
}

uint32_t shaderCacheFlags(uint32_t arg) noexcept
{
    uint32_t flags = 0;
    if (arg & InvalidateInstructions)
        flags |= SWITCH_GM20B_SHADER_INSTRUCTIONS;
    if (arg & FlushShaderData)
        flags |= SWITCH_GM20B_SHADER_FLUSH_DATA;
    if (arg & InvalidateShaderData)
        flags |= SWITCH_GM20B_SHADER_DATA;
    if (arg & InvalidateConstants)
        flags |= SWITCH_GM20B_SHADER_CONSTANTS;
    return flags;
}

inline uint64_t resourceVa(const TemplateParams &params, uint32_t slot) noexcept
{
    return params.resources && slot < params.resourceCount ? params.resources[slot].va : 0;
}

inline RunBinding runBinding(const TemplateParams &params, uint32_t runIdx) noexcept
{
    return params.runs && runIdx < params.runCount ? params.runs[runIdx] : RunBinding{};
}

inline PassRect passRect(const Recording &r, uint32_t passIdx, const PassRect *overrideRects, size_t overrideCount,
                         uint32_t overrideIdx) noexcept
{
    if (overrideRects && overrideIdx < overrideCount)
        return overrideRects[overrideIdx];
    const PassDesc &p = r.passes[passIdx];
    return {0, uint16_t(std::min(p.width, 65535u)), 0, uint16_t(std::min(p.height, 65535u))};
}

inline ViewportRect defaultViewport(const PassDesc &p) noexcept
{
    const float wf = float(p.width);
    const float hf = float(p.height);
    ViewportRect v;
    v.scale[0] = 0.5f * wf;
    v.scale[1] = -0.5f * hf;
    v.scale[2] = 1.0f;
    v.offset[0] = 0.5f * wf;
    v.offset[1] = 0.5f * hf;
    v.offset[2] = 0.0f;
    v.clipX = 0;
    v.clipWidth = uint16_t(std::min(p.width, 65535u));
    v.clipY = 0;
    v.clipHeight = uint16_t(std::min(p.height, 65535u));
    return v;
}

inline ViewportRect resolveViewport(const TemplateParams &params, uint32_t runIdx, uint32_t passIdx) noexcept
{
    if (params.viewports && runIdx < params.viewportCount)
        return params.viewports[runIdx];
    return defaultViewport(params.recording->passes[passIdx]);
}

inline uint64_t bindingVa(const TemplateParams &params, uint32_t bindingIdx) noexcept
{
    const Binding &b = params.recording->bindings[bindingIdx];
    return resourceVa(params, b.resource) + b.offset;
}

inline uint64_t bindingLimit(const TemplateParams &params, uint32_t bindingIdx) noexcept
{
    const Binding &b = params.recording->bindings[bindingIdx];
    const ResourceFacts &res = params.recording->resources[b.resource];
    const uint64_t base = resourceVa(params, b.resource) + b.offset;
    const uint64_t avail = res.bytes > b.offset ? res.bytes - b.offset : 0;
    return avail ? base + avail - 1 : base;
}

inline uint32_t bindingBindBytes(const TemplateParams &params, uint32_t bindingIdx) noexcept
{
    const Binding &b = params.recording->bindings[bindingIdx];
    const ResourceFacts &res = params.recording->resources[b.resource];
    const uint64_t avail = res.bytes > b.offset ? res.bytes - b.offset : kCbufUnit;
    const uint32_t clamped = avail > kCbufMaxBytes ? kCbufMaxBytes : uint32_t(avail);
    return cbufBindBytes(clamped);
}

inline uint64_t indexVa(const TemplateParams &params, uint32_t drawIdx) noexcept
{
    const Draw &d = params.recording->draws[drawIdx];
    return resourceVa(params, d.indices) + d.indexOffset;
}

inline uint64_t indexLimit(const TemplateParams &params, uint32_t drawIdx) noexcept
{
    const Draw &d = params.recording->draws[drawIdx];
    const uint64_t base = resourceVa(params, d.indices) + d.indexOffset;
    const uint64_t bytes = uint64_t(d.count) * d.indexSize;
    return bytes ? base + bytes - 1 : base;
}

inline uint32_t evalReloc(const Reloc &rel, const TemplateParams &params) noexcept
{
    const Recording &r = *params.recording;
    switch (rel.kind) {
    case RelocKind::ResourceVaHi:
        return uint32_t(resourceVa(params, rel.index) >> 32);
    case RelocKind::ResourceVaLo:
        return uint32_t(resourceVa(params, rel.index));
    case RelocKind::BindingVaHi:
        return uint32_t(bindingVa(params, rel.index) >> 32);
    case RelocKind::BindingVaLo:
        return uint32_t(bindingVa(params, rel.index));
    case RelocKind::BindingLimitHi:
        return uint32_t(bindingLimit(params, rel.index) >> 32);
    case RelocKind::BindingLimitLo:
        return uint32_t(bindingLimit(params, rel.index));
    case RelocKind::BindingBindBytes:
        return bindingBindBytes(params, rel.index);
    case RelocKind::ClearColor0:
        return fbits(r.passes[rel.index].color[rel.aux].clear[0]);
    case RelocKind::ClearColor1:
        return fbits(r.passes[rel.index].color[rel.aux].clear[1]);
    case RelocKind::ClearColor2:
        return fbits(r.passes[rel.index].color[rel.aux].clear[2]);
    case RelocKind::ClearColor3:
        return fbits(r.passes[rel.index].color[rel.aux].clear[3]);
    case RelocKind::ClearRectHoriz: {
        const PassRect rect = passRect(r, rel.index, params.clearRects, params.clearRectCount, rel.index);
        return uint32_t(rect.xmax) << 16 | rect.xmin;
    }
    case RelocKind::ClearRectVert: {
        const PassRect rect = passRect(r, rel.index, params.clearRects, params.clearRectCount, rel.index);
        return uint32_t(rect.ymax) << 16 | rect.ymin;
    }
    case RelocKind::ViewportScaleX:
        return fbits(resolveViewport(params, rel.index, rel.aux).scale[0]);
    case RelocKind::ViewportScaleY:
        return fbits(resolveViewport(params, rel.index, rel.aux).scale[1]);
    case RelocKind::ViewportScaleZ:
        return fbits(resolveViewport(params, rel.index, rel.aux).scale[2]);
    case RelocKind::ViewportOffsetX:
        return fbits(resolveViewport(params, rel.index, rel.aux).offset[0]);
    case RelocKind::ViewportOffsetY:
        return fbits(resolveViewport(params, rel.index, rel.aux).offset[1]);
    case RelocKind::ViewportOffsetZ:
        return fbits(resolveViewport(params, rel.index, rel.aux).offset[2]);
    case RelocKind::ViewportClipHoriz: {
        const ViewportRect vp = resolveViewport(params, rel.index, rel.aux);
        return uint32_t(vp.clipWidth) << 16 | vp.clipX;
    }
    case RelocKind::ViewportClipVert: {
        const ViewportRect vp = resolveViewport(params, rel.index, rel.aux);
        return uint32_t(vp.clipHeight) << 16 | vp.clipY;
    }
    case RelocKind::ScissorHoriz: {
        const PassRect sc = passRect(r, rel.aux, params.scissors, params.scissorCount, rel.index);
        return uint32_t(sc.xmax) << 16 | sc.xmin;
    }
    case RelocKind::ScissorVert: {
        const PassRect sc = passRect(r, rel.aux, params.scissors, params.scissorCount, rel.index);
        return uint32_t(sc.ymax) << 16 | sc.ymin;
    }
    case RelocKind::RunCbufOffset:
        return runBinding(params, rel.index).cbufOffset;
    case RelocKind::RunSetVaHi:
        return uint32_t(runBinding(params, rel.index).setVa >> 32);
    case RelocKind::RunSetVaLo:
        return uint32_t(runBinding(params, rel.index).setVa);
    case RelocKind::RunSetBytes:
        return runBinding(params, rel.index).setBytes;
    case RelocKind::RunSetBindBytes:
        return cbufBindBytes(runBinding(params, rel.index).setBytes);
    case RelocKind::RootVaHi:
        return uint32_t(params.rootVa >> 32);
    case RelocKind::RootVaLo:
        return uint32_t(params.rootVa);
    case RelocKind::IndexVaHi:
        return uint32_t(indexVa(params, rel.index) >> 32);
    case RelocKind::IndexVaLo:
        return uint32_t(indexVa(params, rel.index));
    case RelocKind::IndexLimitHi:
        return uint32_t(indexLimit(params, rel.index) >> 32);
    case RelocKind::IndexLimitLo:
        return uint32_t(indexLimit(params, rel.index));
    case RelocKind::DrawInstances:
        return r.draws[rel.index].instances;
    case RelocKind::DrawFirst:
        return r.draws[rel.index].first;
    case RelocKind::DrawCount:
        return r.draws[rel.index].count;
    case RelocKind::DrawBaseVertex:
        return uint32_t(r.draws[rel.index].baseVertex);
    case RelocKind::DrawBaseInstance:
        return r.draws[rel.index].baseInstance;
    }
    return 0;
}

class WordSink {
public:
    WordSink(std::vector<uint32_t> *vec, std::vector<Reloc> *relocs) : vec_(vec), relocs_(relocs)
    {}

    WordSink(uint32_t *buf, size_t cap) : buf_(buf), cap_(cap)
    {}

    size_t count() const noexcept
    {
        return vec_ ? vec_->size() : written_;
    }

    bool overflowed() const noexcept
    {
        return overflow_;
    }

    void addReloc(uint32_t wordOffset, RelocKind kind, uint32_t index = 0, uint16_t aux = 0)
    {
        if (relocs_ && !overflow_)
            relocs_->push_back({wordOffset, index, aux, kind, 0});
    }

    template <typename Emit> void emitKit(size_t maxWords, Emit emit)
    {
        if (overflow_)
            return;
        uint32_t scratch[64];
        if (maxWords > 64) {
            overflow_ = true;
            return;
        }
        nv_push p;
        nv_push_init(&p, scratch, maxWords, SUBC_MASK_ALL);
        emit(&p);
        append(scratch, nv_push_dw_count(&p));
    }

    void append(const uint32_t *words, size_t n)
    {
        if (overflow_)
            return;
        if (vec_) {
            vec_->insert(vec_->end(), words, words + n);
            return;
        }
        if (written_ + n > cap_) {
            overflow_ = true;
            return;
        }
        std::memcpy(buf_ + written_, words, n * sizeof(uint32_t));
        written_ += n;
    }

private:
    std::vector<uint32_t> *vec_ = nullptr;
    std::vector<Reloc> *relocs_ = nullptr;
    uint32_t *buf_ = nullptr;
    size_t cap_ = 0;
    size_t written_ = 0;
    bool overflow_ = false;
};

constexpr uint32_t pushHdr(uint32_t op, uint32_t subc, uint32_t mthd, uint32_t count) noexcept
{
    return (op << 29) | (count << 16) | (subc << 13) | (mthd >> 2);
}

void emitColorTarget(WordSink &sink, const Recording &r, const TemplateParams *params, uint32_t passIdx, uint32_t slot)
{
    const PassDesc &pass = r.passes[passIdx];
    const Attachment &att = pass.color[slot];
    const ResourceFacts &res = r.resources[att.texture];
    const switch_gm20b_format *fmt = Caps::format(res.format);
    switch_gm20b_target target = {};
    target.address = params ? resourceVa(*params, att.texture) : 0;
    target.pitch = res.layout == Layout::Pitch;
    target.width = target.pitch ? res.width * (fmt ? fmt->bytes : 4u) : res.width;
    target.height = res.height;
    target.format = fmt ? fmt->ct : 0;
    target.layers = std::max<uint32_t>(pass.layers, 1u);
    target.layer = att.slice;

    const uint32_t base = uint32_t(sink.count());
    const bool compressed = res.has(ResourceFacts::Compressed);
    sink.emitKit(SWITCH_GM20B_COLOR_TARGET_WORDS, [&](nv_push *p) {
        switch_gm20b_color_target(p, slot, &target, compressed);
    });
    sink.addReloc(base + 1, RelocKind::ResourceVaHi, att.texture);
    sink.addReloc(base + 2, RelocKind::ResourceVaLo, att.texture);
}

void emitRenderArea(WordSink &sink, const Recording &r, uint32_t passIdx)
{
    const PassDesc &pass = r.passes[passIdx];
    uint32_t targetCount = 0;
    for (uint32_t j = 0; j < 8; ++j)
        if (pass.color[j].texture != kNone)
            targetCount = j + 1;
    sink.emitKit(8, [&](nv_push *p) {
        switch_gm20b_render_area(p, targetCount, pass.width, pass.height);
    });
}

void emitClear(WordSink &sink, const Recording &r, const TemplateParams *params, uint32_t passIdx, uint32_t slot)
{
    const PassDesc &pass = r.passes[passIdx];
    const Attachment &att = pass.color[slot];
    switch_gm20b_clear_state c = {};
    if (params) {
        for (uint32_t i = 0; i < 4; ++i)
            c.value[i] = fbits(att.clear[i]);
        const PassRect rect = passRect(r, passIdx, params->clearRects, params->clearRectCount, passIdx);
        c.xmin = rect.xmin;
        c.xmax = rect.xmax;
        c.ymin = rect.ymin;
        c.ymax = rect.ymax;
    }
    c.target = slot;
    c.layer = att.slice;
    c.layers = std::max<uint32_t>(pass.layers, 1u);
    c.layer_macro = SWITCH_GM20B_MACRO_CLEAR_LAYERS;

    const uint32_t base = uint32_t(sink.count());
    sink.emitKit(SWITCH_GM20B_CLEAR_WORDS + 4, [&](nv_push *p) {
        switch_gm20b_clear(p, &c);
    });
    sink.addReloc(base + 1, RelocKind::ClearColor0, passIdx, uint16_t(slot));
    sink.addReloc(base + 2, RelocKind::ClearColor1, passIdx, uint16_t(slot));
    sink.addReloc(base + 3, RelocKind::ClearColor2, passIdx, uint16_t(slot));
    sink.addReloc(base + 4, RelocKind::ClearColor3, passIdx, uint16_t(slot));
    sink.addReloc(base + 6, RelocKind::ClearRectHoriz, passIdx, uint16_t(slot));
    sink.addReloc(base + 7, RelocKind::ClearRectVert, passIdx, uint16_t(slot));
}

void emitProgramState(WordSink &sink, const WorkGraph &g, const Recording &r, const TemplateParams *params,
                      uint32_t passIdx, uint32_t runIdx)
{
    switch_gm20b_viewport_state vp = {};
    PassRect sc = {};
    if (params) {
        const ViewportRect vr = resolveViewport(*params, runIdx, passIdx);
        for (int i = 0; i < 3; ++i) {
            vp.scale[i] = vr.scale[i];
            vp.offset[i] = vr.offset[i];
        }
        vp.clip_x = vr.clipX;
        vp.clip_width = vr.clipWidth;
        vp.clip_y = vr.clipY;
        vp.clip_height = vr.clipHeight;
        sc = passRect(r, passIdx, params->scissors, params->scissorCount, runIdx);
    }

    const uint32_t vpBase = uint32_t(sink.count());
    sink.emitKit(SWITCH_GM20B_VIEWPORT_WORDS, [&](nv_push *p) {
        switch_gm20b_viewport(p, 0, &vp);
    });
    const uint16_t passTag = uint16_t(passIdx);
    sink.addReloc(vpBase + 1, RelocKind::ViewportScaleX, runIdx, passTag);
    sink.addReloc(vpBase + 2, RelocKind::ViewportScaleY, runIdx, passTag);
    sink.addReloc(vpBase + 3, RelocKind::ViewportScaleZ, runIdx, passTag);
    sink.addReloc(vpBase + 4, RelocKind::ViewportOffsetX, runIdx, passTag);
    sink.addReloc(vpBase + 5, RelocKind::ViewportOffsetY, runIdx, passTag);
    sink.addReloc(vpBase + 6, RelocKind::ViewportOffsetZ, runIdx, passTag);
    sink.addReloc(vpBase + 8, RelocKind::ViewportClipHoriz, runIdx, passTag);
    sink.addReloc(vpBase + 9, RelocKind::ViewportClipVert, runIdx, passTag);

    const uint32_t scBase = uint32_t(sink.count());
    sink.emitKit(4, [&](nv_push *p) {
        switch_gm20b_scissor(p, 0, sc.xmin, sc.xmax, sc.ymin, sc.ymax);
    });
    sink.addReloc(scBase + 2, RelocKind::ScissorHoriz, runIdx, passTag);
    sink.addReloc(scBase + 3, RelocKind::ScissorVert, runIdx, passTag);

    const DrawRun &run = g.runs[runIdx];
    if (run.draws.count > 0) {
        const Draw &firstDraw = r.draws[run.draws.first];
        const uint32_t topo = nvTopology(firstDraw.primitive);
        const uint32_t restart = (firstDraw.primitive == 2 || firstDraw.primitive == 4) ? 1u : 0u;
        const uint32_t words[2] = {
            pushHdr(4, SUBC_NVB197, NVB197_SET_PRIMITIVE_TOPOLOGY, topo),
            pushHdr(4, SUBC_NVB197, NVB197_SET_DA_PRIMITIVE_RESTART, restart),
        };
        sink.append(words, 2);
    }
}

void emitBindings(WordSink &sink, const WorkGraph &g, const Recording &r, const TemplateParams *params, uint32_t runIdx)
{
    const RunBinding rb = params ? runBinding(*params, runIdx) : RunBinding{0, 0, 0};
    const uint32_t setVaLo = uint32_t(rb.setVa);
    const uint32_t setVaHi = uint32_t(rb.setVa >> 32);
    const uint32_t setBind = params ? cbufBindBytes(rb.setBytes) : 0;

    // 2-word INC for LOAD_CONSTANT_BUFFER_OFFSET keeps a fixed patchable 32-bit word for any cbuf offset.
    const uint32_t offsetBase = uint32_t(sink.count());
    const uint32_t rootLoad[7] = {
        pushHdr(1, SUBC_NVB197, NVB197_LOAD_CONSTANT_BUFFER_OFFSET, 1),
        params ? rb.cbufOffset : 0u,
        pushHdr(3, SUBC_NVB197, NVB197_LOAD_CONSTANT_BUFFER(0), 4),
        setVaLo,
        setVaHi,
        rb.setBytes,
        0u,
    };
    sink.append(rootLoad, 7);
    sink.addReloc(offsetBase + 1, RelocKind::RunCbufOffset, runIdx);
    sink.addReloc(offsetBase + 3, RelocKind::RunSetVaLo, runIdx);
    sink.addReloc(offsetBase + 4, RelocKind::RunSetVaHi, runIdx);
    sink.addReloc(offsetBase + 5, RelocKind::RunSetBytes, runIdx);

    const uint32_t selBase = uint32_t(sink.count());
    const uint32_t setSelect[6] = {
        pushHdr(1, SUBC_NVB197, NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, 3),
        setBind,
        setVaHi,
        setVaLo,
        pushHdr(4, SUBC_NVB197, NVB197_BIND_GROUP_CONSTANT_BUFFER(0), 1u | (1u << 4)),
        pushHdr(4, SUBC_NVB197, NVB197_BIND_GROUP_CONSTANT_BUFFER(4), 1u | (1u << 4)),
    };
    sink.append(setSelect, 6);
    sink.addReloc(selBase + 1, RelocKind::RunSetBindBytes, runIdx);
    sink.addReloc(selBase + 2, RelocKind::RunSetVaHi, runIdx);
    sink.addReloc(selBase + 3, RelocKind::RunSetVaLo, runIdx);

    const DrawRun &run = g.runs[runIdx];
    const DrawState &state = r.states[run.state];
    for (uint32_t i = 0; i < state.bindings.count; ++i) {
        const uint32_t bIdx = state.bindings.first + i;
        const Binding &b = r.bindings[bIdx];
        if (b.resource == kNone)
            continue;
        if (b.path == Path::Vertex && b.index == 0) {
            const uint64_t va = params ? bindingVa(*params, bIdx) : 0;
            const uint64_t lim = params ? bindingLimit(*params, bIdx) : 0;
            const uint32_t vbBase = uint32_t(sink.count());
            const uint32_t vbWords[6] = {
                pushHdr(1, SUBC_NVB197, NVB197_SET_VERTEX_STREAM_A_LOCATION_A(0), 2),
                uint32_t(va >> 32),
                uint32_t(va),
                pushHdr(1, SUBC_NVB197, NVB197_SET_VERTEX_STREAM_LIMIT_A_A(0), 2),
                uint32_t(lim >> 32),
                uint32_t(lim),
            };
            sink.append(vbWords, 6);
            sink.addReloc(vbBase + 1, RelocKind::BindingVaHi, bIdx);
            sink.addReloc(vbBase + 2, RelocKind::BindingVaLo, bIdx);
            sink.addReloc(vbBase + 4, RelocKind::BindingLimitHi, bIdx);
            sink.addReloc(vbBase + 5, RelocKind::BindingLimitLo, bIdx);
        } else if (b.path == Path::Constant && b.stage <= 1) {
            const uint64_t va = params ? bindingVa(*params, bIdx) : 0;
            const uint32_t bytes = params ? bindingBindBytes(*params, bIdx) : 0;
            const uint32_t group = b.stage == 0 ? 0u : 4u;
            const uint32_t slot = 2u + (b.index & 0xfu);
            const uint32_t cbBase = uint32_t(sink.count());
            const uint32_t cbWords[5] = {
                pushHdr(1, SUBC_NVB197, NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, 3),
                bytes,
                uint32_t(va >> 32),
                uint32_t(va),
                pushHdr(4, SUBC_NVB197, NVB197_BIND_GROUP_CONSTANT_BUFFER(group), 1u | (slot << 4)),
            };
            sink.append(cbWords, 5);
            sink.addReloc(cbBase + 1, RelocKind::BindingBindBytes, bIdx);
            sink.addReloc(cbBase + 2, RelocKind::BindingVaHi, bIdx);
            sink.addReloc(cbBase + 3, RelocKind::BindingVaLo, bIdx);
        }
    }

    const uint64_t rootVa = params ? params->rootVa : 0;
    const uint32_t rootBase = uint32_t(sink.count());
    const uint32_t reselect[4] = {
        pushHdr(1, SUBC_NVB197, NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, 3),
        kDefaultRootBytes,
        uint32_t(rootVa >> 32),
        uint32_t(rootVa),
    };
    sink.append(reselect, 4);
    sink.addReloc(rootBase + 2, RelocKind::RootVaHi);
    sink.addReloc(rootBase + 3, RelocKind::RootVaLo);
}

void emitDraw(WordSink &sink, const Recording &r, const TemplateParams *params, uint32_t drawIdx)
{
    const Draw &d = r.draws[drawIdx];
    if (d.indexSize != 0) {
        const uint64_t va = params ? indexVa(*params, drawIdx) : 0;
        const uint64_t lim = params ? indexLimit(*params, drawIdx) : 0;
        const uint32_t ibBase = uint32_t(sink.count());
        const uint32_t ibWords[8] = {
            pushHdr(1, SUBC_NVB197, NVB197_SET_INDEX_BUFFER_A, 4),
            uint32_t(va >> 32),
            uint32_t(va),
            uint32_t(lim >> 32),
            uint32_t(lim),
            pushHdr(1, SUBC_NVB197, NVB197_SET_DA_PRIMITIVE_RESTART_INDEX, 1),
            d.indexSize == 2 ? 0xffffu : 0xffffffffu,
            pushHdr(4, SUBC_NVB197, NVB197_SET_INDEX_BUFFER_E, d.indexSize == 2 ? 1u : 2u),
        };
        sink.append(ibWords, 8);
        sink.addReloc(ibBase + 1, RelocKind::IndexVaHi, drawIdx);
        sink.addReloc(ibBase + 2, RelocKind::IndexVaLo, drawIdx);
        sink.addReloc(ibBase + 3, RelocKind::IndexLimitHi, drawIdx);
        sink.addReloc(ibBase + 4, RelocKind::IndexLimitLo, drawIdx);

        const uint32_t callBase = uint32_t(sink.count());
        const uint32_t callWords[6] = {
            pushHdr(5, SUBC_NVB197, NVB197_CALL_MME_MACRO(SWITCH_GM20B_MACRO_DRAW_INDEXED_PARAMS), 5),
            params ? d.instances : 0u,
            params ? d.first : 0u,
            params ? d.count : 0u,
            params ? uint32_t(d.baseVertex) : 0u,
            params ? d.baseInstance : 0u,
        };
        sink.append(callWords, 6);
        sink.addReloc(callBase + 1, RelocKind::DrawInstances, drawIdx);
        sink.addReloc(callBase + 2, RelocKind::DrawFirst, drawIdx);
        sink.addReloc(callBase + 3, RelocKind::DrawCount, drawIdx);
        sink.addReloc(callBase + 4, RelocKind::DrawBaseVertex, drawIdx);
        sink.addReloc(callBase + 5, RelocKind::DrawBaseInstance, drawIdx);
        return;
    }

    const uint32_t callBase = uint32_t(sink.count());
    const uint32_t callWords[5] = {
        pushHdr(5, SUBC_NVB197, NVB197_CALL_MME_MACRO(SWITCH_GM20B_MACRO_DRAW_PARAMS), 4),
        params ? d.instances : 0u,
        params ? d.first : 0u,
        params ? d.count : 0u,
        params ? d.baseInstance : 0u,
    };
    sink.append(callWords, 5);
    sink.addReloc(callBase + 1, RelocKind::DrawInstances, drawIdx);
    sink.addReloc(callBase + 2, RelocKind::DrawFirst, drawIdx);
    sink.addReloc(callBase + 3, RelocKind::DrawCount, drawIdx);
    sink.addReloc(callBase + 4, RelocKind::DrawBaseInstance, drawIdx);
}

bool emitOps(const Plan &plan, const Recording &r, const TemplateParams *params, WordSink &sink)
{
    const WorkGraph &g = plan.built.graph;
    for (const EmitOp &op : plan.ops) {
        switch (op.emitter) {
        case Emitter::TiledCacheFlush:
            sink.emitKit(4, switch_gm20b_tiled_cache_flush);
            break;
        case Emitter::WaitForIdle:
            sink.emitKit(4, switch_gm20b_wait_for_idle);
            break;
        case Emitter::InvalidateShaderCaches:
            sink.emitKit(4, [&](nv_push *p) {
                switch_gm20b_invalidate_shader_caches(p, shaderCacheFlags(op.arg));
            });
            break;
        case Emitter::InvalidateShaderCachesNoWfi:
            sink.emitKit(4, [&](nv_push *p) {
                switch_gm20b_invalidate_shader_caches_no_wfi(p, shaderCacheFlags(op.arg));
            });
            break;
        case Emitter::InvalidateTextureData:
            sink.emitKit(4, switch_gm20b_invalidate_texture_data);
            break;
        case Emitter::InvalidateTextureHeaders:
            sink.emitKit(4, switch_gm20b_invalidate_texture_headers);
            break;
        case Emitter::InvalidateSamplers:
            sink.emitKit(4, switch_gm20b_invalidate_samplers);
            break;
        case Emitter::PixelShaderBarrier:
            sink.emitKit(4, switch_gm20b_pixel_shader_barrier);
            break;
        case Emitter::ColorTarget:
            emitColorTarget(sink, r, params, g.nodes[op.node].pass, op.arg);
            break;
        case Emitter::RenderArea:
            emitRenderArea(sink, r, g.nodes[op.node].pass);
            break;
        case Emitter::Clear:
            emitClear(sink, r, params, g.nodes[op.node].pass, op.arg);
            break;
        case Emitter::ProgramState:
            emitProgramState(sink, g, r, params, g.nodes[op.node].pass, op.arg);
            break;
        case Emitter::Bindings:
            emitBindings(sink, g, r, params, op.arg);
            break;
        case Emitter::DrawMacro:
            emitDraw(sink, r, params, op.arg);
            break;
        case Emitter::Present:
            break;
        default:
            return false;
        }
        if (sink.overflowed())
            return false;
    }
    return !sink.overflowed();
}

}  // namespace

bool isTemplateEligible(const Plan &plan, const Recording &r)
{
    if (!plan.finding.plannable() || plan.ops.empty())
        return false;
    const WorkGraph &g = plan.built.graph;
    bool hasWorkWords = false;
    for (const EmitOp &op : plan.ops) {
        switch (op.emitter) {
        case Emitter::TiledCacheFlush:
        case Emitter::WaitForIdle:
        case Emitter::InvalidateShaderCaches:
        case Emitter::InvalidateShaderCachesNoWfi:
        case Emitter::InvalidateTextureData:
        case Emitter::InvalidateTextureHeaders:
        case Emitter::InvalidateSamplers:
        case Emitter::PixelShaderBarrier:
            hasWorkWords = true;
            break;
        case Emitter::ColorTarget:
        case Emitter::Clear: {
            if (op.node >= g.nodes.size() || op.arg >= 8)
                return false;
            const uint32_t passIdx = g.nodes[op.node].pass;
            if (passIdx == kNone || passIdx >= r.passes.size())
                return false;
            const uint32_t tex = r.passes[passIdx].color[op.arg].texture;
            if (tex == kNone || tex >= r.resources.size())
                return false;
            if (op.emitter == Emitter::ColorTarget) {
                const switch_gm20b_format *fmt = Caps::format(r.resources[tex].format);
                if (!fmt || !fmt->ct)
                    return false;
            }
            hasWorkWords = true;
            break;
        }
        case Emitter::RenderArea: {
            if (op.node >= g.nodes.size())
                return false;
            const uint32_t passIdx = g.nodes[op.node].pass;
            if (passIdx == kNone || passIdx >= r.passes.size())
                return false;
            hasWorkWords = true;
            break;
        }
        case Emitter::ProgramState:
        case Emitter::Bindings: {
            if (op.node >= g.nodes.size() || op.arg >= g.runs.size())
                return false;
            const uint32_t passIdx = g.nodes[op.node].pass;
            if (passIdx == kNone || passIdx >= r.passes.size())
                return false;
            const DrawRun &run = g.runs[op.arg];
            if (run.own != OwnState::None || run.state == kNone || run.state >= r.states.size())
                return false;
            hasWorkWords = true;
            break;
        }
        case Emitter::DrawMacro: {
            if (op.arg == kNone || op.arg >= r.draws.size())
                return false;
            const Draw &d = r.draws[op.arg];
            if (d.indirect)
                return false;
            if (d.indexSize != 0 &&
                (d.indices == kNone || d.indices >= r.resources.size() || (d.indexSize != 2 && d.indexSize != 4)))
                return false;
            hasWorkWords = true;
            break;
        }
        case Emitter::Present:
            break;
        default:
            return false;
        }
    }
    return hasWorkWords;
}

CompiledTemplate compileTemplate(const Plan &plan, const Recording &r)
{
    CompiledTemplate tpl;
    tpl.attempted = true;
    if (!isTemplateEligible(plan, r))
        return tpl;
    tpl.words.reserve(plan.ops.size() * 8);
    tpl.relocs.reserve(plan.ops.size() * 4);
    WordSink sink(&tpl.words, &tpl.relocs);
    if (!emitOps(plan, r, nullptr, sink) || tpl.words.empty()) {
        tpl.words.clear();
        tpl.relocs.clear();
        return tpl;
    }
    tpl.eligible = true;
    return tpl;
}

size_t lowerPushbuffer(const Plan &plan, const TemplateParams &params, uint32_t *out, size_t capacity)
{
    if (!params.recording || !out || !isTemplateEligible(plan, *params.recording))
        return 0;
    WordSink sink(out, capacity);
    if (!emitOps(plan, *params.recording, &params, sink))
        return 0;
    return sink.count();
}

size_t replayTemplate(const CompiledTemplate &tpl, const TemplateParams &params, uint32_t *out,
                      size_t capacity) noexcept
{
    if (!tpl.ready() || !params.recording || !out || tpl.words.size() > capacity)
        return 0;
    const size_t n = tpl.words.size();
    std::memcpy(out, tpl.words.data(), n * sizeof(uint32_t));
    for (const Reloc &rel : tpl.relocs)
        out[rel.wordOffset] = evalReloc(rel, params);
    return n;
}

size_t emitPlan(const Plan &plan, const TemplateParams &params, uint32_t *out, size_t capacity, bool *usedTemplate)
{
    if (plan.hitCount >= kTemplateReplayHits && plan.compiled.ready()) {
        if (usedTemplate)
            *usedTemplate = true;
        return replayTemplate(plan.compiled, params, out, capacity);
    }
    if (usedTemplate)
        *usedTemplate = false;
    return lowerPushbuffer(plan, params, out, capacity);
}

}  // namespace gm20b::plan
