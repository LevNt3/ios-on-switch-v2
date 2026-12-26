// SPDX-License-Identifier: MIT
// Shipping GM20B zcull/discard methods and debug subtiling knob (nvn_probes.h)
#include "nvn_probes.h"
#include "gpu.h"
#include "gm20b_gpu_internal.h"

namespace gm20b {

uint32_t nvnEmitColorDiscards(Push &p, const PassDesc &pass)
{
    uint32_t discards = 0;
    for (uint32_t j = 0; j < pass.count && j < 8; j++)
        if (pass.color[j].texture && pass.color[j].discard) {
            p.m(kDiscardRenderTarget, discardColour(j));
            discards++;
        }
    return discards;
}

uint32_t nvnEmitZetaEnd(Push &p, const PassDesc &pass, ZcullPass &zcull, bool allowDiscard)
{
    const DepthStencilAttachment &zs = pass.depthStencil;
    zcull.stencilOn = zcull.candidate && zs.texture && zetaHasStencil(zs.texture->format) && zs.stencilEnabled;
    uint32_t discards = 0;
    if (allowDiscard && zs.texture && !zs.stored && !zs.resolved && !zcull.store) {
        p.m(kDiscardRenderTarget, kDiscardDepthStencil);
        discards++;
    }
    if (zcull.boundsOpen) {
        p.m(NVB197_SET_ZCULL_BOUNDS, 0);
        zcull.boundsOpen = false;
    }
    if (zcull.stencilOn)
        p.m(NVB197_SET_ZCULL, kZcullDepth);
    return discards;
}

uint32_t nvnEmitPassEnd(Push &p, const PassDesc &pass, ZcullPass &zcull)
{
    return nvnEmitColorDiscards(p, pass) + nvnEmitZetaEnd(p, pass, zcull, true);
}

bool nvnEmitZcullFormats(Push &p, const DepthStencilAttachment &zs, bool stencilOn, uint32_t &regionFormat,
                         uint32_t &zFormat)
{
    regionFormat = kZcullRegionZ4x2;
    if (zs.texture && zs.clearDepth && (zs.depth == 0.0f || zs.depth == 1.0f) && zs.texture->format != 250)
        zFormat = kZcullFormatFp;
    if (stencilOn)
        p.m(NVB197_SET_ZCULL, kZcullDepthAndStencil);
    return regionFormat != 0 || zFormat != ~0u;
}

#if SWITCH_METAL_DIAGNOSTICS
void RenderEncoder::nvnPassEnd()
{
    if (p_.room() < 2 * 11)
        reserve();
    const uint32_t discards = nvnEmitPassEnd(p_, pass_, zcull_);
    dev_->stats.nvnStencilPasses += zcull_.stencilOn;
    dev_->stats.nvnDiscards += discards;
}

// The channel keeps the knob after the probe is cleared: HW Test writes the golden value back through it last
void RenderEncoder::nvnKnob(Push &p)
{
    if (const uint32_t knob = dev_->probeSubtilingKnob.load(std::memory_order_relaxed)) {
        p.m(NVB197_SET_SUBTILING_PERF_KNOB_A, knob);
        dev_->stats.subtileWrites++;
    }
}

void RenderEncoder::nvnZcullFormats(Push &p, const DepthStencilAttachment &zs, uint32_t &regionFormat,
                                    uint32_t &zFormat)
{
    dev_->stats.nvnFormatPasses += nvnEmitZcullFormats(p, zs, zcull_.stencilOn, regionFormat, zFormat);
}
#endif

}  // namespace gm20b
