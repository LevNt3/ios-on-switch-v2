// SPDX-License-Identifier: MIT
// The render encoder's state that persists in the channel between draws: a state's registers by its segment or inline
// (state_segment.h), and the raster state.
#include "gpu.h"
#include "depth_bounds.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace gm20b {

// hw_test_app's inline arm (CommandBuffer::inlineStates) binds every state as before segments: inline, none skipped
bool RenderEncoder::measuringInline() const
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    return cb_->inlineStates_;
#else
    return false;
#endif
}

bool RenderEncoder::bindsBySegment() const
{
    return !measuringInline() && cb_->segmentBinds_ < segmentBindBudget(dev_->k_.maxPushes());
}

bool RenderEncoder::bindState(Push &p, const Pipeline &pl)
{
    HeldSegment &held = cb_->heldSegment_;
    if (held.holds(pl.segment) && !measuringInline()) {
        SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentSkips++);
        return false;
    }
    cb_->rasterHeld_.units = Raster::Units::Unknown;
    const auto reselectRoot = [&] {
        if (!pl.reselectRoot)
            return;
        constexpr uint32_t kRootBytes = 0x800;
        p.inc(NVB197_SET_CONSTANT_BUFFER_SELECTOR_A,
              {kRootBytes, uint32_t(dev_->root_.va >> 32), uint32_t(dev_->root_.va)});
    };
    if (!pl.segment || !bindsBySegment()) {
        SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentCopies += pl.segment && !measuringInline());
        p.raw(pl.methodWords(), pl.methodCount());
        reselectRoot();
        if (pl.segment && !measuringInline())
            held.bound(pl.segment);
        else
            held.lose();
        return true;
    }
    bindSegment(bodies_, bodyStart_, p.at, pl.segment);
    reselectRoot();
    held.bound(pl.segment);
    cb_->segmentBinds_++;
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentBinds++);
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentWords += pl.segment.words);
    return true;
}

void RenderEncoder::writeRaster(Push &p, const Raster &want)
{
    Raster &held = cb_->rasterHeld_;
    if (want.bias != held.bias) {
        p.m(NVB197_SET_POLY_OFFSET_POINT, want.bias);
        p.m(NVB197_SET_POLY_OFFSET_LINE, want.bias);
        p.m(NVB197_SET_POLY_OFFSET_FILL, want.bias);
        held.bias = want.bias;
    }
    if (want.biasConstant != held.biasConstant || want.biasSlope != held.biasSlope ||
        want.biasClamp != held.biasClamp) {
        p.m(NVB197_SET_DEPTH_BIAS, want.biasConstant);
        p.m(NVB197_SET_SLOPE_SCALE_DEPTH_BIAS, want.biasSlope);
        p.m(NVB197_SET_DEPTH_BIAS_CLAMP, want.biasClamp);
        held.biasConstant = want.biasConstant;
        held.biasSlope = want.biasSlope;
        held.biasClamp = want.biasClamp;
    }
    if (want.cull != held.cull) {
        p.m(NVB197_OGL_SET_CULL, want.cull != 0);
        if (want.cull)
            p.m(NVB197_OGL_SET_CULL_FACE, want.cull == 1 ? 0x404 : 0x405);  // FRONT, BACK
        held.cull = want.cull;
    }
    if (want.winding != held.winding) {
        p.m(NVB197_OGL_SET_FRONT_FACE, want.winding ? 0x901 : 0x900);  // CCW, CW
        held.winding = want.winding;
    }
    if (want.fill != held.fill) {
        const uint32_t mode = want.fill ? 0x1b01 : 0x1b02;  // LINE, FILL
        p.m(NVB197_SET_FRONT_POLYGON_MODE, mode);
        p.m(NVB197_SET_BACK_POLYGON_MODE, mode);
        held.fill = want.fill;
    }
}

void RenderEncoder::writeBiasUnits(Push &p, const Raster &want)
{
    Raster &held = cb_->rasterHeld_;
    if (!want.biasConstant || want.units == Raster::Units::Unknown || want.units == held.units)
        return;
    p.m(NVB197_SET_DEPTH_BIAS_CONTROL, want.units == Raster::Units::Format);
    held.units = want.units;
}

// NVK's clip control for depth clamp without depth clip (nvk_cmd_draw.c nvk_flush_rs_state): the pixel's depth clamped, no
// [0, 1] clamp of its own, the geometry clipped in x and y only, its depth guardband wide (SET_VIEWPORT_CLIP_CONTROL
// MIN_Z_ZERO_MAX_Z_ONE 0:0, GEOMETRY_GUARDBAND_Z 2:1, PIXEL_MIN_Z/MAX_Z 3:3/4:4, GEOMETRY_CLIP 13:11)
static uint32_t floatBits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static float bitsFloat(uint32_t u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static uint32_t depthClamped(uint32_t clip)
{
    constexpr uint32_t kZeroOne = 1u, kGuardbandZ = 3u << 1, kPixelClamp = 3u << 3, kGeometryClip = 7u << 11,
                       kGuardbandZ256 = 1u << 1, kFrustumXy = 2u << 11;
    return (clip & ~(kZeroOne | kGuardbandZ | kGeometryClip)) | kGuardbandZ256 | kPixelClamp | kFrustumXy;
}

// After the state's bind, whose registers hold its own clip control: the encoder's clamp written over it, and the segment
// the channel holds no longer its registers. Before Volta the pixel clamp is against the viewport's clip depth range, which
// NVK's MME sets to the viewport's depth range while clamping and to (-inf, +inf) otherwise (nvk_mme_set_z_clamp).
bool RenderEncoder::writeClipControl(Push &p, const Pipeline &pl, const Raster &raster, const char **why)
{
    if (depthClamp_ && !pl.namesViewportClip) {
        *why = "a depth clamp on a state whose registers set no clip control";
        cb_->refusal = {RefClipControl};
        return false;
    }
    const uint32_t want = depthClamp_ ? depthClamped(pl.viewportClip) : pl.viewportClip;
    if (pl.namesViewportClip && want != clipHeld_) {
        p.m(NVB197_SET_VIEWPORT_CLIP_CONTROL, want);
        clipHeld_ = want;
        cb_->heldSegment_.lose();
    }
    // Metal's draws store each depth within its bounds (depth_bounds.h) through the pixel clamp, which a float
    // zeta's clip control (MIN_Z_ZERO_MAX_Z_ONE clear, emit.cpp) and a clamping one leave to the range
    if (pass_.metalDraws) {
        const float unit = raster.units == Raster::Units::Unorm24 ? 0x1p-24f : 0x1p-23f;
        const DepthBounds bounds =
            metalDepthBounds(depthClamp_, depthRange_, pl.fragmentDepth,
                             topDepthBias(raster.bias, bitsFloat(raster.biasConstant), bitsFloat(raster.biasSlope),
                                          bitsFloat(raster.biasClamp), unit));
        const uint32_t range[2] = {floatBits(bounds.lo), floatBits(bounds.hi)};
        if (!cb_->clampRangeHeld_ || memcmp(range, cb_->clampRange_, sizeof range)) {
            writeClipDepthRange(p, range);
            memcpy(cb_->clampRange_, range, sizeof range);
            cb_->clampRangeHeld_ = true;
        }
    } else {
        unclampDepthRange(p);
    }
    clipDirty_ = false;
    return true;
}

void RenderEncoder::writeClipDepthRange(Push &p, const uint32_t range[2])
{
    p.m(NVB197_SET_VIEWPORT_CLIP_MIN_Z(0), range[0]);
    p.m(NVB197_SET_VIEWPORT_CLIP_MAX_Z(0), range[1]);
    // the channel holds the last drawn state's segment, whose registers hold the range only where it names it
    if (emitted_ && emitted_->namesViewportClipRange)
        cb_->heldSegment_.lose();
}

void RenderEncoder::unclampDepthRange(Push &p)
{
    if (!cb_->clampRangeHeld_)
        return;
    const uint32_t unbounded[2] = {floatBits(-INFINITY), floatBits(INFINITY)};
    writeClipDepthRange(p, unbounded);
    cb_->clampRangeHeld_ = false;
}

}  // namespace gm20b
