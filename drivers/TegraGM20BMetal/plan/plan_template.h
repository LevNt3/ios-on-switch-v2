// SPDX-License-Identifier: MIT
#pragma once
#include "plan_lower.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gm20b::plan {

struct Plan;

constexpr uint32_t kTemplateCompileHits = 2;
constexpr uint32_t kTemplateReplayHits = 3;

enum class RelocKind : uint8_t {
    ResourceVaHi,
    ResourceVaLo,
    BindingVaHi,
    BindingVaLo,
    BindingLimitHi,
    BindingLimitLo,
    BindingBindBytes,
    ClearColor0,
    ClearColor1,
    ClearColor2,
    ClearColor3,
    ClearRectHoriz,
    ClearRectVert,
    ViewportScaleX,
    ViewportScaleY,
    ViewportScaleZ,
    ViewportOffsetX,
    ViewportOffsetY,
    ViewportOffsetZ,
    ViewportClipHoriz,
    ViewportClipVert,
    ScissorHoriz,
    ScissorVert,
    RunCbufOffset,
    RunSetVaHi,
    RunSetVaLo,
    RunSetBytes,
    RunSetBindBytes,
    RootVaHi,
    RootVaLo,
    IndexVaHi,
    IndexVaLo,
    IndexLimitHi,
    IndexLimitLo,
    DrawInstances,
    DrawFirst,
    DrawCount,
    DrawBaseVertex,
    DrawBaseInstance,
};

struct Reloc {
    uint32_t wordOffset = 0;
    uint32_t index = 0;
    uint16_t aux = 0;
    RelocKind kind = RelocKind::ResourceVaLo;
    uint8_t pad = 0;
};

static_assert(sizeof(Reloc) == 12, "Reloc stays compact for linear template patching");

struct CompiledTemplate {
    std::vector<uint32_t> words;
    std::vector<Reloc> relocs;
    bool attempted = false;
    bool eligible = false;

    bool ready() const
    {
        return eligible && !words.empty();
    }
};

struct ResourceBinding {
    uint64_t va = 0;
};

struct PassRect {
    uint16_t xmin = 0, xmax = 0, ymin = 0, ymax = 0;
};

struct ViewportRect {
    float scale[3] = {};
    float offset[3] = {};
    uint16_t clipX = 0, clipWidth = 0, clipY = 0, clipHeight = 0;
};

struct RunBinding {
    uint64_t setVa = 0;
    uint32_t setBytes = 256;
    uint32_t cbufOffset = 0x38;
};

struct TemplateParams {
    const Recording *recording = nullptr;
    const ResourceBinding *resources = nullptr;
    size_t resourceCount = 0;
    const RunBinding *runs = nullptr;
    size_t runCount = 0;
    const ViewportRect *viewports = nullptr;
    size_t viewportCount = 0;
    const PassRect *scissors = nullptr;
    size_t scissorCount = 0;
    const PassRect *clearRects = nullptr;
    size_t clearRectCount = 0;
    uint64_t rootVa = 0;
};

bool isTemplateEligible(const Plan &plan, const Recording &r);

CompiledTemplate compileTemplate(const Plan &plan, const Recording &r);

size_t lowerPushbuffer(const Plan &plan, const TemplateParams &params, uint32_t *out, size_t capacity);

size_t replayTemplate(const CompiledTemplate &tpl, const TemplateParams &params, uint32_t *out,
                      size_t capacity) noexcept;

size_t emitPlan(const Plan &plan, const TemplateParams &params, uint32_t *out, size_t capacity,
                bool *usedTemplate = nullptr);

}  // namespace gm20b::plan
