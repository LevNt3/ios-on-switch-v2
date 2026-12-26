// SPDX-License-Identifier: MIT
// A pass's sample layout as NVK leaves it for a state of that many samples: SET_ANTI_ALIAS (nvk_cmd_set_sample_layout at begin
// rendering), the SET_ANTI_ALIAS_SAMPLE_POSITIONS words and the root table's draw.sample_locations (nvk_flush_ms_state), and
// draw.sample_masks (NVK_MME_SET_ANTI_ALIAS for one shading pass a pixel), which NAK's sample position and sample mask
// lowering read. Metal's default positions are Vulkan's standard ones.
#pragma once
#include <cstdint>
#include "sample_shading.h"

namespace gm20b {

constexpr uint32_t kRootSampleInfo = 0x1c;  // offsetof(nvk_root_descriptor_table, draw.sample_locations)
constexpr uint32_t kRootSampleInfoWords = 6;

struct SampleLayout {
    uint32_t antiAlias = 0;  // NV9097_SET_ANTI_ALIAS_SAMPLES_MODE
    uint32_t positions[4] = {};
    uint32_t root[kRootSampleInfoWords] = {};  // eight u4 x | y << 4 locations, then eight 16-bit masks
};

inline bool sampleLayout(uint32_t samples, SampleLayout &out)
{
    // x | y << 4 in sixteenths of a pixel (vk_standard_sample_locations.c)
    static const uint8_t k1[] = {0x88};
    static const uint8_t k2[] = {0xcc, 0x44};
    static const uint8_t k4[] = {0x26, 0x6e, 0xa2, 0xea};
    static const uint8_t k8[] = {0x59, 0xb7, 0x9d, 0x35, 0xd3, 0x71, 0xfb, 0x1f};
    out = SampleLayout();
    const uint8_t *loc;
    switch (samples) {
    case 1:
        loc = k1;  // 1X1
        break;
    case 2:
        loc = k2, out.antiAlias = 5;  // 2X1_D3D
        break;
    case 4:
        loc = k4, out.antiAlias = 2;  // 2X2
        break;
    case 8:
        loc = k8, out.antiAlias = 4;  // 4X2_D3D
        break;
    default:
        return false;
    }
    // the hardware's sixteen positions: the pattern repeated (the standard grid is one pixel)
    for (uint32_t n = 0; n < 16; n++)
        out.positions[n / 4] |= uint32_t(loc[n % samples]) << (8 * (n % 4));
    uint8_t bytes[4 * kRootSampleInfoWords] = {};
    for (uint32_t s = 0; s < samples; s++)
        bytes[s] = loc[s];
    // one sample a pass where a pixel has one, else every sample in the one pass
    for (uint32_t s = 0; s < 8; s++) {
        const uint16_t mask = samples == 1 ? uint16_t(1u << s) : 0xffff;
        bytes[8 + 2 * s] = uint8_t(mask);
        bytes[9 + 2 * s] = uint8_t(mask >> 8);
    }
    for (uint32_t w = 0; w < kRootSampleInfoWords; w++)
        out.root[w] = uint32_t(bytes[4 * w]) | uint32_t(bytes[4 * w + 1]) << 8 | uint32_t(bytes[4 * w + 2]) << 16 |
                      uint32_t(bytes[4 * w + 3]) << 24;
    return true;
}

// The pack's resolve state into a target of MTLPixelFormat `format` from `samples` samples (pack/resolve.metal), keyed
// "raw.resolve.<fragment function>"; null for a format it has none for. 8-bit unorm and sRGB at 2 and 4 samples have
// entries of their own with the count built in; every other takes the count from buffer 0. An 8-bit sRGB target's state
// writes codes, into its UNORM twin (resolveTargetFormat). The 8-bit signed normalized formats resolve here, not on the
// 2D engine (attachment_target.h codesResolvedByTwod).
inline const char *resolveState(uint32_t format, uint32_t samples)
{
    const bool two = samples == 2, four = samples == 4;
    switch (format) {
    case 70:
        return four  ? "raw.resolve.resolve_rgba8_4x_frag"
               : two ? "raw.resolve.resolve_rgba8_2x_frag"
                     : "raw.resolve.resolve_rgba8_frag";
    case 80:
        return four  ? "raw.resolve.resolve_bgra8_4x_frag"
               : two ? "raw.resolve.resolve_bgra8_2x_frag"
                     : "raw.resolve.resolve_bgra8_frag";
    case 71:
        return four  ? "raw.resolve.resolve_rgba8_srgb_4x_frag"
               : two ? "raw.resolve.resolve_rgba8_srgb_2x_frag"
                     : "raw.resolve.resolve_rgba8_srgb_frag";
    case 81:
        return four  ? "raw.resolve.resolve_bgra8_srgb_4x_frag"
               : two ? "raw.resolve.resolve_bgra8_srgb_2x_frag"
                     : "raw.resolve.resolve_bgra8_srgb_frag";
    default:
        break;
    }
    switch (format) {
    case 70:
        return "raw.resolve.resolve_rgba8_frag";
    case 71:
        return "raw.resolve.resolve_rgba8_srgb_frag";
    case 80:
        return "raw.resolve.resolve_bgra8_frag";
    case 81:
        return "raw.resolve.resolve_bgra8_srgb_frag";
    case 92:
        return "raw.resolve.resolve_rg11b10f_frag";
    case 115:
        return "raw.resolve.resolve_rgba16f_frag";
    case 1:
        return "raw.resolve.resolve_a8_frag";
    case 10:
        return "raw.resolve.resolve_r8_frag";
    case 12:
        return "raw.resolve.resolve_r8snorm_frag";
    case 32:
        return "raw.resolve.resolve_rg8snorm_frag";
    case 72:
        return "raw.resolve.resolve_rgba8snorm_frag";
    case 20:
        return "raw.resolve.resolve_r16_frag";
    case 25:
        return "raw.resolve.resolve_r16f_frag";
    case 30:
        return "raw.resolve.resolve_rg8_frag";
    case 40:
        return "raw.resolve.resolve_b5g6r5_frag";
    case 43:
        return "raw.resolve.resolve_bgr5a1_frag";
    case 55:
        return "raw.resolve.resolve_r32f_frag";
    case 60:
        return "raw.resolve.resolve_rg16_frag";
    case 65:
        return "raw.resolve.resolve_rg16f_frag";
    case 90:
        return "raw.resolve.resolve_rgb10a2_frag";
    case 94:
        return "raw.resolve.resolve_bgr10a2_frag";
    case 105:
        return "raw.resolve.resolve_rg32f_frag";
    case 110:
        return "raw.resolve.resolve_rgba16_frag";
    case 125:
        return "raw.resolve.resolve_rgba32f_frag";
    default:
        return nullptr;
    }
}

inline const char *resolveSrgbRopState(uint32_t format, uint32_t samples)
{
    if (samples != 4)
        return nullptr;
    return format == 71   ? "raw.resolve.resolve_rgba8_srgb_4x_rop_frag"
           : format == 81 ? "raw.resolve.resolve_bgra8_srgb_4x_rop_frag"
                          : nullptr;
}

// The pack's depth resolve state into a depth/stencil target of MTLPixelFormat `format` under MTLMultisampleDepthResolveFilter
// `filter` (pack/resolve.metal: sample 0, the minimum, the maximum), keyed as resolveState's; null for none
inline const char *depthResolveState(uint32_t format, uint32_t filter)
{
    static const char *const names[3][3] = {
        {"raw.resolve.resolve_depth16_sample0_frag", "raw.resolve.resolve_depth16_min_frag",
         "raw.resolve.resolve_depth16_max_frag"},
        {"raw.resolve.resolve_depth32f_sample0_frag", "raw.resolve.resolve_depth32f_min_frag",
         "raw.resolve.resolve_depth32f_max_frag"},
        {"raw.resolve.resolve_depth32fs8_sample0_frag", "raw.resolve.resolve_depth32fs8_min_frag",
         "raw.resolve.resolve_depth32fs8_max_frag"}};
    const int row = format == 250 ? 0 : format == 252 ? 1 : format == 260 ? 2 : -1;
    return row < 0 || filter > 2 ? nullptr : names[row][filter];
}

// The rows of a multisampled target's sample grid (NIL's px_extent_sa: two down for 4 and 8 samples), as NVK's HEIGHT counts
template <class Image> inline uint32_t sampleRows(const Image &t)
{
    return t.samples >= 4 ? t.height * 2 : t.height;
}

inline uint32_t resolveTargetFormat(uint32_t format)
{
    return format == 71 ? 70 : format == 81 ? 80 : format;
}

}  // namespace gm20b
