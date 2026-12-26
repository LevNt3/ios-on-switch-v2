// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "NativePlanes.h"

namespace switch_display_cde {

// Tegra X1 TRM (DP-07225-001_v1.3p) Section 24.12 WINBUF_{AD,BD,CD} CDE register word offsets.
constexpr uint32_t kWinbufABase = 0xbc0u;
constexpr uint32_t kWinbufBBase = 0xdc0u;
constexpr uint32_t kWinbufCBase = 0xfc0u;

constexpr uint32_t kRegControl = native_planes::kCdeControl;              // +0x2f
constexpr uint32_t kRegComptagBaseLo = native_planes::kCdeComptagBaseLo;  // +0x30 (triple-buffered)
constexpr uint32_t kRegComptagBaseHi = native_planes::kCdeComptagBaseHi;  // +0x32 (triple-buffered)
constexpr uint32_t kRegZbcColor = native_planes::kCdeZbcColor;            // +0x34 (double-buffered)
constexpr uint32_t kRegSurfaceOffset = native_planes::kCdeSurfaceOffset;  // +0x35 (double-buffered)
constexpr uint32_t kRegCtbEntry = native_planes::kCdeCtbEntry;            // +0x36 (double-buffered)
constexpr uint32_t kRegCgSwOvr = native_planes::kCdeCgSwOvr;              // +0x37
constexpr uint32_t kRegPmControl = native_planes::kCdePmControl;          // +0x38
constexpr uint32_t kRegPmCounter = native_planes::kCdePmCounter;          // +0x39

constexpr uint32_t kEnableSurface0 = 1u << 0;
constexpr uint32_t kClearRequestOnFrameStart = 1u << 12;
constexpr uint32_t kClearResponseOnFrameStart = 1u << 13;

constexpr uint32_t kComptagBaseHiMask = 0xffu;
constexpr uint32_t kOffsetXMask = 0xfffu;
constexpr uint32_t kOffsetYShift = 16u;
constexpr uint32_t kMaxOffset = 4095u;
constexpr uint32_t kDefaultCtbPairs = 2u;
constexpr uint32_t kMaxCtbPairs = 0xffu;
constexpr uint32_t kCgEnable = 1u << 0;
constexpr uint32_t kPmSelectMask = 0xfu;

// TRM Chapter 25 & Section 15.3.4 hardware constraints.
constexpr uint32_t kMaxWidth = 4096u;
constexpr uint32_t kMaxHeight = 4096u;
constexpr uint32_t kPanelMaxHeight = 2560u;
constexpr uint64_t kComptagAlign = 256ull;
constexpr uint32_t kKindC32_2Cra = 0xdbu;
constexpr uint32_t kVicOffsetShift = 8u;

enum PmCounter : uint32_t {
    kPmCtbLookupHit = 0u,
    kPmCtbLookupMiss = 1u,
    kPmUncomp1To1 = 2u,
    kPmArithmetic2To1 = 3u,
    kPmReduction8To1 = 4u,
    kPmZbc = 5u,
    kPmCsrFetch64B = 6u,
    kPmCtbFetch64B = 7u,
    kPmPixelFetch64B = 8u,
    kPmPixelFetch32B = 9u,
    kPmCtbReadsSampled = 10u,
    kPmCtbReadRspLatency = 11u,
    kPmPixelReadsSampled = 12u,
    kPmPixelReadRspLatency = 13u,
};

constexpr uint32_t wordAddress(uint32_t windowBufferBase, uint32_t regWord)
{
    return windowBufferBase + regWord;
}

constexpr uint32_t byteAddress(uint32_t windowBufferBase, uint32_t regWord)
{
    return (windowBufferBase + regWord) * 4u;
}

struct CdeSurfaceMetadata {
    bool compressed = false;
    uint64_t comptagIova = 0;
    uint32_t zbcColor = 0;
    uint16_t offsetX = 0;
    uint16_t offsetY = 0;
    uint8_t ctbEntryPairs = 0;
    bool hasMultiZbc = false;
    uint32_t compressionKind = 0;
};

enum class CdeFallback : uint8_t {
    None = 0,
    Uncompressed,
    MissingMetadata,
    UnsupportedFormat,
    NotBlockLinear,
    ExceedsMaxDimensions,
    InvalidComptagBase,
    MultiZbcUnsupported,
    UnsupportedCompressionKind,
    InvalidOffset,
};

struct CdeDecision {
    bool admitted = false;
    CdeFallback fallback = CdeFallback::Uncompressed;
    native_planes::CdeState state = {};
};

CdeDecision buildWindowCde(const native_planes::Image &image, uint32_t surfaceWidth, uint32_t surfaceHeight,
                           const CdeSurfaceMetadata *meta);

CdeDecision buildWindowCdeForScanout(uint32_t colorDepth, uint32_t surfaceKind, uint32_t width, uint32_t height,
                                     const CdeSurfaceMetadata *meta);

// TRM 15.3.4: VIC SlotNCompressBitOffset stores the 256-byte-aligned 40-bit compbit IOVA shifted right by 8 bits.
bool vicCdeComptagOffsetWord(uint64_t comptagIova, uint32_t &offsetWord);

const char *cdeFallbackName(CdeFallback fallback);

// Double-buffered CDE state that must wait for a pending flip latch before changing (TRM 24.5.4, 24.12).
inline bool sameCdeGeometry(const native_planes::CdeState &a, const native_planes::CdeState &b)
{
    if (a.enabled() != b.enabled())
        return false;
    if (!a.enabled())
        return true;
    return a.control == b.control && a.zbcColor == b.zbcColor && a.surfaceOffset == b.surfaceOffset &&
           a.ctbEntry == b.ctbEntry;
}

inline bool sameCdeState(const native_planes::CdeState &a, const native_planes::CdeState &b)
{
    if (!sameCdeGeometry(a, b))
        return false;
    if (!a.enabled())
        return true;
    return a.comptagBaseLo == b.comptagBaseLo && a.comptagBaseHi == b.comptagBaseHi;
}

template <typename Words> inline void writeWindowCde(Words buf, const native_planes::CdeState &cde)
{
    // Tegra X1 A02/B01 keeps CG_SW_OVR enabled (L4T dc/window.c); clearing it is A01-only.
    buf[kRegCgSwOvr] = kCgEnable;
    if (!cde.enabled()) {
        buf[kRegControl] = 0u;
        return;
    }
    buf[kRegComptagBaseLo] = cde.comptagBaseLo;
    buf[kRegComptagBaseHi] = cde.comptagBaseHi;
    buf[kRegZbcColor] = cde.zbcColor;
    buf[kRegSurfaceOffset] = cde.surfaceOffset;
    buf[kRegCtbEntry] = cde.ctbEntry;
    buf[kRegControl] = cde.control;
}

template <typename Words> inline bool windowCdeMatches(Words buf, const native_planes::CdeState &cde)
{
    if (!cde.enabled())
        return buf[kRegControl] == 0u;
    return buf[kRegControl] == cde.control && buf[kRegComptagBaseLo] == cde.comptagBaseLo &&
           buf[kRegComptagBaseHi] == cde.comptagBaseHi && buf[kRegZbcColor] == cde.zbcColor &&
           buf[kRegSurfaceOffset] == cde.surfaceOffset && buf[kRegCtbEntry] == cde.ctbEntry;
}

}  // namespace switch_display_cde
