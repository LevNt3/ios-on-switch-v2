// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "ycbcr.h"

namespace gm20b {

// Matches drivers/TegraVIC/TegraVICRequest.h (selector 1 of AppleM2ScalerCSCDriver, 0x1b0 bytes).
struct SwitchVicComm {
    uint32_t in_type, pad0;
    uint64_t in_ptr;
    uint32_t in_size, out_type;
    uint64_t out_ptr;
    uint32_t out_size, pad1;
};

struct SwitchVicRequest {
    uint32_t src_id, dst_id;
    uint64_t cb_fn, cb_refcon, cb_info;
    uint64_t flags;
    uint64_t src_x, src_y, src_w, src_h;
    uint32_t est_src_w, est_src_h;
    uint64_t rsvd50, rsvd58;
    uint32_t dst_x, dst_y, dst_w, dst_h;
    uint32_t est_dst_w, est_dst_h;
    uint32_t src_event_port, pad7c;
    uint64_t src_wait, src_signal;
    uint32_t dst_event_port, pad94;
    uint64_t dst_wait, dst_signal;
    uint32_t alpha_override;
    uint32_t border_x, border_y, border_w, border_h;
    uint32_t border_alpha;
    uint32_t border_r_y, border_g_cb, border_b_cr;
    uint16_t wo_alpha, wo_r_y, wo_g_cb, wo_b_cr;
    uint32_t rsvd_d4, rsvd_d8;
    uint32_t hist_bin_mode;
    uint32_t hist_x, hist_y, hist_w, hist_h;
    uint32_t hist_bins[8];
    SwitchVicComm comm[4];
};

static_assert(sizeof(SwitchVicRequest) == 0x1b0, "TegraVICRequest ABI size");
static_assert(offsetof(SwitchVicRequest, flags) == 0x20, "flags offset");
static_assert(offsetof(SwitchVicRequest, dst_x) == 0x60, "dst_x offset");
static_assert(offsetof(SwitchVicRequest, src_event_port) == 0x78, "src_event_port offset");
static_assert(offsetof(SwitchVicRequest, dst_event_port) == 0x90, "dst_event_port offset");
static_assert(offsetof(SwitchVicRequest, dst_signal) == 0xa0, "dst_signal offset");
static_assert(offsetof(SwitchVicRequest, alpha_override) == 0xa8, "alpha_override offset");
static_assert(offsetof(SwitchVicRequest, comm) == 0x110, "comm offset");

constexpr uint32_t kSwitchVicSelectorTransform = 1;
constexpr uint64_t kSwitchVicFlagSkipCallback = 1ull << 10;
constexpr uint64_t kSwitchVicFlagAlphaOverride = 1ull << 18;
constexpr uint32_t kSwitchVicMinDim = 4;
constexpr uint32_t kSwitchVicMaxDim = 8192;

constexpr uint32_t vicFourcc(char a, char b, char c, char d)
{
    return uint32_t(uint8_t(a)) << 24 | uint32_t(uint8_t(b)) << 16 | uint32_t(uint8_t(c)) << 8 | uint8_t(d);
}

inline bool vicYcbcrEligible(const YcbcrFacts &, const YcbcrPlan &)
{
    // Disabled: TegraVIC writes 8-bit RGBA without Metal's planar views or IOSurfaceYCbCrMatrix, breaking YCbCr
    // contracts and submitting extra VIC jobs in backboardd.
    return false;
}

inline SwitchVicRequest makeVicConvertRequest(uint32_t srcId, uint32_t dstId, uint32_t width, uint32_t height,
                                              uint32_t dstEventPort, uint64_t dstSignal)
{
    SwitchVicRequest req = {};
    req.src_id = srcId;
    req.dst_id = dstId;
    req.flags = kSwitchVicFlagSkipCallback | kSwitchVicFlagAlphaOverride;
    req.src_w = uint64_t(width) << 16;
    req.src_h = uint64_t(height) << 16;
    req.dst_w = width;
    req.dst_h = height;
    req.dst_event_port = dstEventPort;
    req.dst_signal = dstSignal;
    req.alpha_override = 0xff;
    return req;
}

using SwitchVicSubmitHook = int (*)(const SwitchVicRequest &req);
void setSwitchVicSubmitHookForTest(SwitchVicSubmitHook hook);

}  // namespace gm20b
