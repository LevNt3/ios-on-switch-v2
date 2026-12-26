// SPDX-License-Identifier: MIT
#include "plan_engine.h"

namespace gm20b::plan {

namespace {

constexpr uint8_t kRungMask = 0x0f, kCandidateBlend = 0x10, kCandidateIterated = 0x20;

Choice pick(const Caps &caps, Rule rule, Engine engine)
{
    return caps.selectable(rule) ? Choice{rule, engine} : Choice{};
}

template <typename... Rest> Choice first(Choice c, Rest... rest)
{
    if constexpr (sizeof...(rest) == 0)
        return c;
    else
        return c.valid() ? c : first(rest...);
}

bool sameTexels(const ResourceFacts &a, const ResourceFacts &b)
{
    if (a.kind == ResourceFacts::Buffer || b.kind == ResourceFacts::Buffer)
        return true;
    const switch_gm20b_format *fa = Caps::format(a.format), *fb = Caps::format(b.format);
    return fa && fb && fa->bytes == fb->bytes && fa->block_w == fb->block_w && fa->block_h == fb->block_h &&
           (fa->flags & SWITCH_GM20B_FORMAT_COPY);
}

// copy.ce_compressed is proven for one-sample 32-bit and 64-bit colour kinds only; C128 falls through to copy.twod.
bool ceCompressedSupported(const ResourceFacts &f)
{
    if (!f.has(ResourceFacts::Compressed))
        return true;
    if (f.kind != ResourceFacts::Texture || f.samples != 1)
        return false;
    const switch_gm20b_format *fmt = Caps::format(f.format);
    return fmt && (fmt->bytes == 4 || fmt->bytes == 8) && !(fmt->flags & SWITCH_GM20B_FORMAT_ZETA);
}

// Single-word packed UNORM formats accepted by switch_gm20b_2d_fill (twod_fill.h); float colour formats hang GR.
bool twodClearSupported(uint16_t format)
{
    switch (format) {
    case 10:  // R8Unorm
    case 20:  // R16Unorm
    case 30:  // RG8Unorm
    case 40:  // B5G6R5Unorm
    case 60:  // RG16Unorm
    case 70:  // RGBA8Unorm
    case 71:  // RGBA8Unorm_sRGB
    case 80:  // BGRA8Unorm
    case 81:  // BGRA8Unorm_sRGB
    case 90:  // RGB10A2Unorm
    case 94:  // BGR10A2Unorm
        return true;
    default:
        return false;
    }
}

// Matches resolve_rule.h (twodResolveFit) and attachment_target.h (codesResolvedByTwod): 4x sRGB drifts 2 codes off
// on GM20B, and CPU-visible targets take only exact 2D resolves.
bool twodResolveSupported(const ResourceFacts &multisample, const ResourceFacts &into)
{
    if ((multisample.samples != 2 && multisample.samples != 4) || into.samples > 1 ||
        into.has(ResourceFacts::RotatedPlane))
        return false;
    switch (into.format) {
    case 22:   // R16Snorm
    case 62:   // RG16Snorm
    case 112:  // RGBA16Snorm
        return true;
    case 115:  // RGBA16Float: 2x exact, 4x within one code
        return multisample.samples == 2 || !into.has(ResourceFacts::HostVisible);
    case 70:  // RGBA8Unorm
    case 80:  // BGRA8Unorm
    case 90:  // RGB10A2Unorm
    case 92:  // RG11B10Float
        return !into.has(ResourceFacts::HostVisible);
    case 71:  // RGBA8Unorm_sRGB
    case 81:  // BGRA8Unorm_sRGB
        return multisample.samples == 2 && !into.has(ResourceFacts::HostVisible);
    default:
        return false;
    }
}

}  // namespace

bool mipFilteredByTwoD(uint16_t format)
{
    switch (format) {
    case 80:
    case 70:
    case 115:
    case 10:
    case 30:
        return true;
    default:
        return false;
    }
}

Choice copyEngine(const ResourceFacts &source, const ResourceFacts &destination, const Caps &caps)
{
    if (!sameTexels(source, destination))
        return {};
    const bool compressed = source.has(ResourceFacts::Compressed) || destination.has(ResourceFacts::Compressed);
    if (!compressed)
        return pick(caps, Rule::CopyEngine, Engine::Copy);
    const bool ce = ceCompressedSupported(source) && ceCompressedSupported(destination);
    const bool twod = source.kind == ResourceFacts::Texture && destination.kind == ResourceFacts::Texture &&
                      source.format == destination.format && source.samples == 1 && destination.samples == 1 &&
                      Caps::formatHas(source.format, SWITCH_GM20B_FORMAT_TWOD);
    return first(ce ? pick(caps, Rule::CopyEngineCompressed, Engine::Copy) : Choice{},
                 twod ? pick(caps, Rule::CopyTwoD, Engine::TwoD) : Choice{});
}

Choice fillEngine(const ResourceFacts &buffer, const Caps &caps)
{
    if (buffer.kind != ResourceFacts::Buffer)
        return {};
    return pick(caps, Rule::FillCopyEngine, Engine::Copy);
}

Choice clearEngine(const ResourceFacts &target, const Caps &caps)
{
    const bool twod = target.layout == Layout::Pitch && target.samples == 1 && !target.has(ResourceFacts::Compressed) &&
                      twodClearSupported(target.format);
    return first(twod ? pick(caps, Rule::ClearTwoD, Engine::TwoD) : Choice{},
                 pick(caps, Rule::ClearThreeD, Engine::ThreeD));
}

Choice resolveEngine(const ResourceFacts &multisample, const ResourceFacts &into, const Caps &caps)
{
    const bool twod = multisample.format == into.format && twodResolveSupported(multisample, into) &&
                      Caps::formatHas(into.format, SWITCH_GM20B_FORMAT_TWOD) &&
                      !Caps::formatHas(into.format, SWITCH_GM20B_FORMAT_ZETA);
    const bool draw = caps.own.available(OwnState::Resolve, into.format);
    return first(twod ? pick(caps, Rule::ResolveTwoD, Engine::TwoD) : Choice{},
                 draw ? pick(caps, Rule::ResolveDraw, Engine::ThreeD) : Choice{});
}

Choice mipEngine(const ResourceFacts &texture, const Caps &caps)
{
    const bool today = texture.has(ResourceFacts::MipChain2D) && mipFilteredByTwoD(texture.format);
    const bool candidate = Caps::formatHas(texture.format, SWITCH_GM20B_FORMAT_TWOD) &&
                           Caps::formatHas(texture.format, SWITCH_GM20B_FORMAT_FILTER);
    const bool draw = caps.own.available(OwnState::Mip, texture.format);
    return first(today ? pick(caps, Rule::MipTwoD, Engine::TwoD) : Choice{},
                 candidate ? pick(caps, Rule::MipTwoDProbed, Engine::TwoD) : Choice{},
                 draw ? pick(caps, Rule::MipDraw, Engine::ThreeD) : Choice{});
}

Rung fetchRung(uint8_t recorded, const Caps &caps, Rule &rule)
{
    const Rung base = Rung(recorded & kRungMask);
    if ((recorded & kCandidateBlend) && caps.selectable(Rule::FetchBlend)) {
        rule = Rule::FetchBlend;
        return Rung::Blend;
    }
    if ((recorded & kCandidateIterated) && caps.selectable(Rule::FetchIterated)) {
        rule = Rule::FetchIterated;
        return Rung::Iterated;
    }
    switch (base) {
    case Rung::Barrier:
        rule = Rule::FetchBarrier;
        break;
    case Rung::Blend:
        rule = Rule::FetchBlend;
        break;
    case Rung::Iterated:
        rule = Rule::FetchIterated;
        break;
    case Rung::Interlock:
        rule = Rule::FetchInterlock;
        break;
    case Rung::None:
        rule = Rule::Recorded;
        break;
    }
    return base;
}

}  // namespace gm20b::plan
