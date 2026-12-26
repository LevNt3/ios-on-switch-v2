// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchDisplayCde.h"

namespace switch_display_cde {

namespace {

bool isFourBppRgbDepth(uint32_t colorDepth)
{
    return colorDepth == native_planes::kDepthB8G8R8A8 || colorDepth == native_planes::kDepthR8G8B8A8;
}

bool isValidBlockKind(uint32_t surfaceKind)
{
    const uint32_t kind = surfaceKind & 0x3u;
    const uint32_t blockHeight = (surfaceKind >> native_planes::kSurfaceKindBlockHeightShift) & 0x7u;
    return kind == native_planes::kSurfaceKindBlock && blockHeight <= 5u;
}

bool isValidComptagIova(uint64_t iova)
{
    return iova != 0ull && (iova & (kComptagAlign - 1ull)) == 0ull && (iova >> 40) == 0ull;
}

}  // namespace

CdeDecision buildWindowCdeForScanout(uint32_t colorDepth, uint32_t surfaceKind, uint32_t width, uint32_t height,
                                     const CdeSurfaceMetadata *meta)
{
    CdeDecision d = {};
    if (!meta) {
        d.fallback = CdeFallback::MissingMetadata;
        return d;
    }
    if (!meta->compressed) {
        d.admitted = true;
        d.fallback = CdeFallback::Uncompressed;
        return d;
    }
    if (!isFourBppRgbDepth(colorDepth)) {
        d.fallback = CdeFallback::UnsupportedFormat;
        return d;
    }
    if (!isValidBlockKind(surfaceKind)) {
        d.fallback = CdeFallback::NotBlockLinear;
        return d;
    }
    if (!width || !height || width > kMaxWidth || height > kMaxHeight) {
        d.fallback = CdeFallback::ExceedsMaxDimensions;
        return d;
    }
    if (meta->compressionKind != 0u && meta->compressionKind != kKindC32_2Cra) {
        d.fallback = CdeFallback::UnsupportedCompressionKind;
        return d;
    }
    if (meta->hasMultiZbc) {
        d.fallback = CdeFallback::MultiZbcUnsupported;
        return d;
    }
    if (!isValidComptagIova(meta->comptagIova)) {
        d.fallback = CdeFallback::InvalidComptagBase;
        return d;
    }
    if (meta->offsetX > kMaxOffset || meta->offsetY > kMaxOffset) {
        d.fallback = CdeFallback::InvalidOffset;
        return d;
    }

    const uint32_t ctbPairs = meta->ctbEntryPairs ? uint32_t(meta->ctbEntryPairs) : kDefaultCtbPairs;
    d.admitted = true;
    d.fallback = CdeFallback::None;
    d.state.control = static_cast<uint16_t>(kEnableSurface0);
    d.state.comptagBaseLo = static_cast<uint32_t>(meta->comptagIova & 0xffffffffull);
    d.state.comptagBaseHi = static_cast<uint8_t>((meta->comptagIova >> 32) & kComptagBaseHiMask);
    d.state.zbcColor = meta->zbcColor;
    d.state.surfaceOffset =
        ((uint32_t(meta->offsetY) & kOffsetXMask) << kOffsetYShift) | (uint32_t(meta->offsetX) & kOffsetXMask);
    d.state.ctbEntry = static_cast<uint8_t>(ctbPairs & kMaxCtbPairs);
    return d;
}

CdeDecision buildWindowCde(const native_planes::Image &image, uint32_t surfaceWidth, uint32_t surfaceHeight,
                           const CdeSurfaceMetadata *meta)
{
    if (!meta || !meta->compressed) {
        CdeDecision d = {};
        d.admitted = true;
        d.fallback = CdeFallback::Uncompressed;
        return d;
    }
    if (image.yuv) {
        CdeDecision d = {};
        d.fallback = CdeFallback::UnsupportedFormat;
        return d;
    }
    return buildWindowCdeForScanout(image.colorDepth, image.surfaceKind, surfaceWidth, surfaceHeight, meta);
}

bool vicCdeComptagOffsetWord(uint64_t comptagIova, uint32_t &offsetWord)
{
    if (!isValidComptagIova(comptagIova)) {
        offsetWord = 0u;
        return false;
    }
    offsetWord = static_cast<uint32_t>(comptagIova >> kVicOffsetShift);
    return true;
}

const char *cdeFallbackName(CdeFallback fallback)
{
    switch (fallback) {
    case CdeFallback::None:
        return "none";
    case CdeFallback::Uncompressed:
        return "uncompressed";
    case CdeFallback::MissingMetadata:
        return "missing_metadata";
    case CdeFallback::UnsupportedFormat:
        return "unsupported_format";
    case CdeFallback::NotBlockLinear:
        return "not_block_linear";
    case CdeFallback::ExceedsMaxDimensions:
        return "exceeds_max_dimensions";
    case CdeFallback::InvalidComptagBase:
        return "invalid_comptag_base";
    case CdeFallback::MultiZbcUnsupported:
        return "multi_zbc_unsupported";
    case CdeFallback::UnsupportedCompressionKind:
        return "unsupported_compression_kind";
    case CdeFallback::InvalidOffset:
        return "invalid_offset";
    }
    return "unknown";
}

}  // namespace switch_display_cde
