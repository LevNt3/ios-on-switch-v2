// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include "backdrop_memo.h"
#include "push.h"
#include "resources.h"

namespace gm20b {

constexpr uint32_t kGlassMinDimension = 256;
constexpr uint32_t kGlassMaxDimension = 16384;
constexpr uint32_t kGlassScalePushWords = 64u;

enum class GlassScaleFallback : uint8_t {
    None = 0,
    Disabled,
    UnsupportedShader,
    TooSmall,
    SrgbFormat,
    UnsupportedFormat,
    UnsupportedLayout,
    InvalidCrop,
};

struct GlassScalePolicy {
    uint32_t minDimension = kGlassMinDimension;
    bool requireHalfRatio = false;
};

struct GlassScaleRequest {
    const Texture *src = nullptr;
    const Texture *dst = nullptr;
    BackdropRect srcCrop = {};
    BackdropRect dstRect = {};
    BackdropPassKind passKind = BackdropPassKind::BackdropCapture;
    bool hasEdgeClear = false;
    bool hasDebugMagenta = false;
    bool hasAuxiliaryWrites = false;
};

struct GlassScaleDecision {
    bool eligible = false;
    GlassScaleFallback fallback = GlassScaleFallback::None;
    uint32_t twodFormat = 0;
    BackdropRect srcCrop = {};
    BackdropRect dstRect = {};
    uint64_t du = 0;
    uint64_t dv = 0;
    uint64_t srcX = 0;
    uint64_t srcY = 0;
};

uint32_t glassScaleTwodFormat(uint32_t mtlPixelFormat);
bool glassHalfResEnabled();
void setGlassHalfResEnabledForTest(bool enabled);
void resetGlassHalfResEnabledForTest();

struct alignas(16) ComputeBlurUniforms {
    float offset[8][2];
    float weight[2][4];
    int32_t tgBounds[4];
    uint16_t groupSize[2];
    uint16_t divide;
    uint16_t edrScale;
    float dstVertexToTexScale[2];
    float dstVertexToTexOffset[2];
    uint32_t pad0[2];
    float texMat[4];
    float srcSize[2];
    int32_t tgOffsetX;
    int32_t tgOffsetY;
    uint8_t clampEdges;
    uint8_t pad1[3];
    uint32_t blendFunction;
    uint8_t pad2[8];
};

static_assert(sizeof(ComputeBlurUniforms) == 192, "ComputeBlurUniforms layout mismatch");
static_assert(offsetof(ComputeBlurUniforms, tgBounds) == 96 && offsetof(ComputeBlurUniforms, edrScale) == 118 &&
                  offsetof(ComputeBlurUniforms, texMat) == 144 && offsetof(ComputeBlurUniforms, tgOffsetX) == 168 &&
                  offsetof(ComputeBlurUniforms, clampEdges) == 176,
              "ComputeBlurUniforms offsets must match QuartzCore CA::OGL::Metal::ComputeBlurUniforms");

bool isBlurCopyDownsampleShader(const char *name);
bool isSimpleBackdropCaptureConstants(std::string_view constants);

GlassScaleDecision planGlassDownsample(const GlassScaleRequest &req, const GlassScalePolicy &policy = {});
GlassScaleDecision planBlurCopyDownsample(const Texture &src, const Texture &dst, const void *uniformData,
                                          size_t uniformBytes, const uint32_t grid[3], const uint32_t threads[3],
                                          const GlassScalePolicy &policy = {});

bool emitGlassDownsample(Push &p, const Texture &src, const Texture &dst, const GlassScaleDecision &decision,
                         bool emitBrackets = true);

}  // namespace gm20b
