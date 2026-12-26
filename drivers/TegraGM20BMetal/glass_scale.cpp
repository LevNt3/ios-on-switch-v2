// SPDX-License-Identifier: MIT
#include "glass_scale.h"

#include "../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../../kits/SwitchGM20BEmit/SwitchGM20BEmit2D.h"
#include "gpu.h"
#include "kit.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace gm20b {

namespace {

std::atomic<int8_t> gGlassHalfResEnabled{-1};

bool isSrgbFormat(uint32_t mtl)
{
    return mtl == 11 || mtl == 31 || mtl == 71 || mtl == 81 || mtl == 551 || mtl == 553 || mtl == 555;
}

bool hasIdentitySwizzle(const Texture &t)
{
    return t.swizzle[0] == kIdentitySwizzle[0] && t.swizzle[1] == kIdentitySwizzle[1] &&
           t.swizzle[2] == kIdentitySwizzle[2] && t.swizzle[3] == kIdentitySwizzle[3];
}

bool validTwodSurface(const Texture &t)
{
    if (!t.va || !t.width || !t.height || !t.bpp)
        return false;
    if (t.width > kGlassMaxDimension || t.height > kGlassMaxDimension)
        return false;
    if (t.type != fx::kTexTwoD || t.samples > 1 || t.depth > 1 || t.rotation != 0)
        return false;
    if (t.zeta || t.zetaPages || t.memoryless || t.converted() || t.standIn || t.xrPlanes || t.sampled || t.texelRows)
        return false;
    if (t.blockW > 1 || t.blockH > 1 || !hasIdentitySwizzle(t))
        return false;
    if (t.blockLinear) {
        if (t.blockHeight > 5 || (t.va & 0xffull) != 0 || (t.pitch & 63u) != 0)
            return false;
        if (t.pitch < uint64_t(t.width) * t.bpp)
            return false;
    } else {
        if ((t.va & 63ull) != 0 || (t.pitch & 63u) != 0 || t.pitch < uint64_t(t.width) * t.bpp)
            return false;
    }
    return true;
}

bool storageOverlaps(const Texture &a, const Texture &b)
{
    const Texture::StorageRange ar = a.storageRange();
    const Texture::StorageRange br = b.storageRange();
    const uint64_t aVa = ar.va ? ar.va : a.va;
    const uint64_t bVa = br.va ? br.va : b.va;
    const uint64_t aBytes = ar.bytes ? ar.bytes : uint64_t(a.pitch) * a.height;
    const uint64_t bBytes = br.bytes ? br.bytes : uint64_t(b.pitch) * b.height;
    if (!aVa || !bVa || !aBytes || !bBytes)
        return aVa == bVa;
    if (aVa > UINT64_MAX - aBytes || bVa > UINT64_MAX - bBytes)
        return true;
    return aVa < bVa + bBytes && bVa < aVa + aBytes;
}

bool isHalfOf(uint32_t dstDim, uint32_t srcDim)
{
    const uint32_t floorHalf = std::max(1u, srcDim / 2u);
    const uint32_t ceilHalf = std::max(1u, (srcDim + 1u) / 2u);
    return dstDim == floorHalf || dstDim == ceilHalf;
}

switch_gm20b_2d_surface makeSurface(const Texture &t, uint32_t fmt2d)
{
    switch_gm20b_2d_surface s = {};
    s.address = t.va;
    s.format = fmt2d;
    s.pitch = !t.blockLinear;
    s.pitch_bytes = t.pitch;
    s.block_height_log2 = t.blockHeight;
    s.width = t.width;
    s.height = t.height;
    s.compressed = t.comptags;
    return s;
}

bool hasConstEqual(std::string_view constants, std::string_view entry)
{
    size_t pos = constants.find(entry);
    while (pos != std::string_view::npos) {
        const bool startOk = pos == 0 || constants[pos - 1] == ' ' || constants[pos - 1] == ',';
        const size_t end = pos + entry.size();
        const bool endOk = end == constants.size() || constants[end] == ' ' || constants[end] == ',';
        if (startOk && endOk)
            return true;
        pos = constants.find(entry, pos + 1);
    }
    return false;
}

bool hasConstPresentAndNot(std::string_view constants, std::string_view prefix, std::string_view expectedFull)
{
    size_t pos = constants.find(prefix);
    while (pos != std::string_view::npos) {
        const bool startOk = pos == 0 || constants[pos - 1] == ' ' || constants[pos - 1] == ',';
        if (startOk) {
            size_t end = pos;
            while (end < constants.size() && constants[end] != ' ' && constants[end] != ',')
                ++end;
            if (constants.substr(pos, end - pos) != expectedFull)
                return true;
        }
        pos = constants.find(prefix, pos + 1);
    }
    return false;
}

}  // namespace

bool isBlurCopyDownsampleShader(const char *name)
{
    if (!name)
        return false;
    constexpr std::string_view kPrefix = "blur_copy_compute";
    const std::string_view sv(name);
    return sv.size() >= kPrefix.size() && sv.substr(0, kPrefix.size()) == kPrefix &&
           (sv.size() == kPrefix.size() || sv[kPrefix.size()] == '_');
}

bool isSimpleBackdropCaptureConstants(std::string_view constants)
{
    if (!hasConstEqual(constants, "fc_backdrop_downsample:53:01") ||
        !hasConstEqual(constants, "fc_single_quad_backdrop:53:01"))
        return false;
    if (hasConstEqual(constants, "fc_backdrop_edge_clear:53:01") ||
        hasConstEqual(constants, "fc_debug_backdrop_magenta:53:01"))
        return false;
    static constexpr std::string_view kForbiddenBool[] = {
        "fc_color_matrix:53:01", "fc_has_edr_factor:53:01",   "fc_has_premultiply:53:01",
        "fc_has_hdr_scale:53:01", "fc_clamp_color:53:01",     "fc_has_color_params:53:01",
        "fc_has_color_trc0:53:01", "fc_has_color_trc1:53:01", "fc_has_color_cube0:53:01",
        "fc_has_color_cube1:53:01", "fc_has_ycbcr_matrix:53:01", "fc_has_gamma_luts:53:01",
        "fc_has_lut_tex:53:01",   "fc_has_noise_tex:53:01",
    };
    for (std::string_view f : kForbiddenBool)
        if (hasConstEqual(constants, f))
            return false;
    if (constants.find("fc_tone_map") != std::string_view::npos ||
        constants.find("fc_mask") != std::string_view::npos)
        return false;
    if (hasConstPresentAndNot(constants, "fc_blend_function:", "fc_blend_function:49:3f") ||
        hasConstPresentAndNot(constants, "fc_color_opcodes0:", "fc_color_opcodes0:52:00000000") ||
        hasConstPresentAndNot(constants, "fc_color_opcodes1:", "fc_color_opcodes1:52:00000000") ||
        hasConstPresentAndNot(constants, "fc_color_opcodes_ext0:", "fc_color_opcodes_ext0:50:0000") ||
        hasConstPresentAndNot(constants, "fc_color_opcodes_ext1:", "fc_color_opcodes_ext1:50:0000"))
        return false;
    return true;
}

uint32_t glassScaleTwodFormat(uint32_t mtlPixelFormat)
{
    switch (mtlPixelFormat) {
    case 80:
        return NV902D_SET_DST_FORMAT_V_A8R8G8B8;  // BGRA8Unorm (0xcf)
    case 70:
        return NV902D_SET_DST_FORMAT_V_A8B8G8R8;  // RGBA8Unorm (0xd5)
    case 115:
        return NV902D_SET_DST_FORMAT_V_RF16_GF16_BF16_AF16;  // RGBA16Float (0xca)
    default:
        return 0;
    }
}

bool glassHalfResEnabled()
{
    int8_t cached = gGlassHalfResEnabled.load(std::memory_order_acquire);
    if (cached >= 0)
        return cached != 0;
    const char *env = std::getenv("SWITCH_DISABLE_GLASS_HALF_RES");
    const bool disabled = env && env[0] && std::strcmp(env, "0") != 0;
    const int8_t val = disabled ? 0 : 1;
    gGlassHalfResEnabled.store(val, std::memory_order_release);
    return val != 0;
}

void setGlassHalfResEnabledForTest(bool enabled)
{
    gGlassHalfResEnabled.store(enabled ? 1 : 0, std::memory_order_release);
}

void resetGlassHalfResEnabledForTest()
{
    gGlassHalfResEnabled.store(-1, std::memory_order_release);
}

GlassScaleDecision planGlassDownsample(const GlassScaleRequest &req, const GlassScalePolicy &policy)
{
    GlassScaleDecision d;
    if (!glassHalfResEnabled()) {
        d.fallback = GlassScaleFallback::Disabled;
        return d;
    }
    if ((req.passKind != BackdropPassKind::BackdropCapture && req.passKind != BackdropPassKind::BlurDownsample) ||
        req.hasEdgeClear || req.hasDebugMagenta || req.hasAuxiliaryWrites) {
        d.fallback = GlassScaleFallback::UnsupportedShader;
        return d;
    }
    if (!req.src || !req.dst) {
        d.fallback = GlassScaleFallback::UnsupportedLayout;
        return d;
    }
    const Texture &src = *req.src;
    const Texture &dst = *req.dst;
    if (isSrgbFormat(src.format) || isSrgbFormat(dst.format)) {
        d.fallback = GlassScaleFallback::SrgbFormat;
        return d;
    }
    const uint32_t fmt2d = glassScaleTwodFormat(src.format);
    if (!fmt2d || src.format != dst.format) {
        d.fallback = GlassScaleFallback::UnsupportedFormat;
        return d;
    }
    if (!validTwodSurface(src) || !validTwodSurface(dst) || storageOverlaps(src, dst)) {
        d.fallback = GlassScaleFallback::UnsupportedLayout;
        return d;
    }

    BackdropRect crop = req.srcCrop;
    if (!crop.width && !crop.height && !crop.x && !crop.y) {
        crop = {0, 0, src.width, src.height};
    }
    if (!crop.width || !crop.height || crop.x > src.width || crop.y > src.height || crop.width > src.width - crop.x ||
        crop.height > src.height - crop.y) {
        d.fallback = GlassScaleFallback::InvalidCrop;
        return d;
    }

    const uint32_t minDim = policy.minDimension ? policy.minDimension : kGlassMinDimension;
    if (crop.width < minDim || crop.height < minDim) {
        d.fallback = GlassScaleFallback::TooSmall;
        return d;
    }

    BackdropRect dstRect = req.dstRect;
    if (!dstRect.width && !dstRect.height && !dstRect.x && !dstRect.y) {
        const uint32_t halfW = std::max(1u, crop.width / 2u);
        const uint32_t halfH = std::max(1u, crop.height / 2u);
        if (isHalfOf(dst.width, crop.width) && isHalfOf(dst.height, crop.height))
            dstRect = {0, 0, dst.width, dst.height};
        else
            dstRect = {0, 0, halfW, halfH};
    }
    if (!dstRect.width || !dstRect.height || dstRect.x > dst.width || dstRect.y > dst.height ||
        dstRect.width > dst.width - dstRect.x || dstRect.height > dst.height - dstRect.y) {
        d.fallback = GlassScaleFallback::InvalidCrop;
        return d;
    }
    if (policy.requireHalfRatio && (!isHalfOf(dstRect.width, crop.width) || !isHalfOf(dstRect.height, crop.height))) {
        d.fallback = GlassScaleFallback::InvalidCrop;
        return d;
    }

    const uint64_t du = (uint64_t(crop.width) << 32) / dstRect.width;
    const uint64_t dv = (uint64_t(crop.height) << 32) / dstRect.height;
    d.eligible = true;
    d.fallback = GlassScaleFallback::None;
    d.twodFormat = fmt2d;
    d.srcCrop = crop;
    d.dstRect = dstRect;
    d.du = du;
    d.dv = dv;
    // Matches fx/fx_mip.cpp kGm20bSampling (corner origin + half-step) so 2:1 bilinear averages exact 2x2 texel quads.
    d.srcX = (uint64_t(crop.x) << 32) + du / 2u;
    d.srcY = (uint64_t(crop.y) << 32) + dv / 2u;
    return d;
}

GlassScaleDecision planBlurCopyDownsample(const Texture &src, const Texture &dst, const void *uniformData,
                                          size_t uniformBytes, const uint32_t grid[3], const uint32_t threads[3],
                                          const GlassScalePolicy &policy)
{
    GlassScaleDecision d;
    if (!glassHalfResEnabled()) {
        d.fallback = GlassScaleFallback::Disabled;
        return d;
    }
    if (!uniformData || uniformBytes < sizeof(ComputeBlurUniforms) || !grid || !threads) {
        d.fallback = GlassScaleFallback::UnsupportedShader;
        return d;
    }
    ComputeBlurUniforms u;
    std::memcpy(&u, uniformData, sizeof(u));
    constexpr uint16_t kHalfOne = 0x3c00u;
    if (u.edrScale != kHalfOne || u.tgOffsetX != 0 || u.tgOffsetY != 0) {
        d.fallback = GlassScaleFallback::UnsupportedShader;
        return d;
    }
    if (grid[2] != 1 || threads[2] != 1 || u.groupSize[0] != threads[0] || u.groupSize[1] != threads[1] ||
        grid[0] < dst.width || grid[1] < dst.height) {
        d.fallback = GlassScaleFallback::UnsupportedShader;
        return d;
    }
    // Every pixel in dst must lie inside tgBounds so blur_copy_compute's edge clamp/zero branches never fire.
    if (u.tgBounds[0] > 0 || u.tgBounds[1] > 0 || u.tgBounds[2] < int32_t(dst.width) ||
        u.tgBounds[3] < int32_t(dst.height)) {
        d.fallback = GlassScaleFallback::UnsupportedShader;
        return d;
    }

    const double sx = double(u.dstVertexToTexScale[0]) * double(u.texMat[0]) * double(u.srcSize[0]) * double(src.width);
    const double sy = double(u.dstVertexToTexScale[1]) * double(u.texMat[1]) * double(u.srcSize[1]) * double(src.height);
    const double ox = (double(u.dstVertexToTexOffset[0]) * double(u.texMat[0]) + double(u.texMat[2])) *
                      double(u.srcSize[0]) * double(src.width);
    const double oy = (double(u.dstVertexToTexOffset[1]) * double(u.texMat[1]) + double(u.texMat[3])) *
                      double(u.srcSize[1]) * double(src.height);
    if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(ox) || !std::isfinite(oy) || sx <= 0.0 ||
        sy <= 0.0 || ox < -1e-3 || oy < -1e-3) {
        d.fallback = GlassScaleFallback::InvalidCrop;
        return d;
    }

    const double cropWf = sx * double(dst.width);
    const double cropHf = sy * double(dst.height);
    const double cropXf = std::round(ox);
    const double cropYf = std::round(oy);
    const double cropWr = std::round(cropWf);
    const double cropHr = std::round(cropHf);
    if (std::fabs(ox - cropXf) > 1e-3 || std::fabs(oy - cropYf) > 1e-3 || std::fabs(cropWf - cropWr) > 1e-2 ||
        std::fabs(cropHf - cropHr) > 1e-2 || cropXf < 0.0 || cropYf < 0.0 || cropWr <= 0.0 || cropHr <= 0.0 ||
        cropXf > double(src.width) || cropYf > double(src.height) || cropWr > double(src.width) ||
        cropHr > double(src.height)) {
        d.fallback = GlassScaleFallback::InvalidCrop;
        return d;
    }

    GlassScaleRequest req;
    req.src = &src;
    req.dst = &dst;
    req.srcCrop = {uint32_t(cropXf), uint32_t(cropYf), uint32_t(cropWr), uint32_t(cropHr)};
    req.dstRect = {0, 0, dst.width, dst.height};
    req.passKind = BackdropPassKind::BlurDownsample;
    return planGlassDownsample(req, policy);
}

bool emitGlassDownsample(Push &p, const Texture &src, const Texture &dst, const GlassScaleDecision &decision,
                         bool emitBrackets)
{
    if (!decision.eligible || !decision.twodFormat || !decision.dstRect.width || !decision.dstRect.height)
        return false;
    if (p.room() < kGlassScalePushWords)
        return false;
    const switch_gm20b_2d_surface srcSurf = makeSurface(src, decision.twodFormat);
    const switch_gm20b_2d_surface dstSurf = makeSurface(dst, decision.twodFormat);
    const switch_gm20b_2d_scale_op op = {
        decision.dstRect.x,
        decision.dstRect.y,
        decision.dstRect.width,
        decision.dstRect.height,
        decision.du,
        decision.dv,
        decision.srcX,
        decision.srcY,
        true,   // bilinear
        true,   // corner origin (kGm20bSampling)
        0,      // SRCCOPY
        false,  // invalidate 2D L1 texture cache before reading source
    };
    if (emitBrackets)
        p.m(NVB197_WAIT_FOR_IDLE, 0, SUBC_3D);
    kit(p, switch_gm20b_2d_scale, &srcSurf, &dstSurf, &op);
    if (emitBrackets) {
        p.m(NV902D_WAIT_FOR_IDLE, 0, SUBC_2D);
        p.m(NVB197_WAIT_FOR_IDLE, 0, SUBC_3D);
        p.m(NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0, SUBC_3D);
    }
    dst.noteWrite();
    return true;
}

void BlitEncoder::downsampleBackdropTwod(const Texture &src, const Texture &dst, const GlassScaleDecision &decision)
{
    if (!decision.eligible)
        return;
    room(kGlassScalePushWords);
    cb_->use(src, false);
    cb_->use(dst, true);
    emitGlassDownsample(p_, src, dst, decision, true);
    usedTwoD_ = true;
}

bool CommandBuffer::downsampleGlassBackdrop(const Texture &src, const Texture &dst, const GlassScaleDecision &decision)
{
    if (!decision.eligible)
        return false;
    BlitEncoder *b = blit();
    if (!b)
        return false;
    b->downsampleBackdropTwod(src, dst, decision);
    b->end();
    return true;
}

}  // namespace gm20b
