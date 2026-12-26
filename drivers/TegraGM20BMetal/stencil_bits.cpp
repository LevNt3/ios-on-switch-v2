// SPDX-License-Identifier: MIT
// See stencil_bits.h.
#include "stencil_bits.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "blit_overlap.h"
#include "blit_remap.h"
#include "fx/fx_image.h"
#include "gpu.h"
#include "samples.h"

namespace gm20b {

Pipeline *Device::stencilBitsPipeline(uint32_t format, uint32_t samples, StencilSample pick)
{
    const char *name = stencilBitsState(format, samples, pick);
    return name ? ownPipeline(name) : nullptr;
}

bool CommandBuffer::bindStencilSource(RenderEncoder &e, const Texture &src, Texture &view, uint32_t format, bool depth,
                                      const char **why)
{
    const uint32_t word0 = stencilViewWord0(format);
    if (!word0) {
        *why = "no stencil header for the attachment's format";
        return false;
    }
    if (!src.tic) {
        *why = "a stencil source without a texture header";
        return false;
    }
    view = src;
    view.tic = word0 == kZetaFormatInfo[zetaFormatIndex(format)].tic0 ? src.tic : dev_->viewTic(src, word0);
    if (!view.tic) {
        *why = "no texture header for a stencil source's stencil";
        return false;
    }
    if (depth) {
        e.setTexture(0, &src);  // its depth, read as its float's bits
        e.setTexture(1, &view);
    } else {
        e.setTexture(0, &view);
    }
    return true;
}

bool CommandBuffer::stencilBits(RenderEncoder &e, const Texture &src, Texture &view, uint32_t format,
                                const TurnMap &map, StencilSample pick, const char **why, bool zeroFirst)
{
    static const std::array<DepthStencilState, kStencilBits> states = [] {
        std::array<DepthStencilState, kStencilBits> s;
        for (uint32_t k = 0; k < kStencilBits; k++)
            s[k] = DepthStencilState(stencilBitState(k));
        return s;
    }();
    static const DepthStencilState zero = [] {
        DepthStencilDesc d = stencilBitState(0);
        d.front.writeMask = d.back.writeMask = 0xff;
        return DepthStencilState(d);
    }();
    // the source's state, into any target holding stencil: a Stencil8 of a separate pair takes its pass's
    // Depth32Float_Stencil8's stencil (TegraGM20BMetalRangeForms.mm separateZeta), and an M4 Max resolves a Depth32Float_Stencil8's
    // stencil into a Stencil8 (harness/passformsoracle.mm zeta_resolves)
    Pipeline *pl = zetaHasStencil(format) ? dev_->stencilBitsPipeline(src.format, src.samples, pick) : nullptr;
    if (!pl) {
        *why = "no stencil bits state for the attachment's format";
        return false;
    }
    if (!bindStencilSource(e, src, view, src.format,
                           pick == StencilSample::LeastDepth || pick == StencilSample::GreatestDepth, why))
        return false;
    e.setPipeline(pl);
    e.setStencilReference(kStencilBitReference, kStencilBitReference);
    if (zeroFirst) {
        StencilBitsArgs args = stencilBitsArgs(map, src.samples, pick);
        args.bit = 0;
        e.setStencilReference(0, 0);
        e.setDepthStencil(&zero);
        e.setBytes(2, 0, &args, sizeof args);
        if (!e.draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why))
            return false;
        SWITCH_METAL_DIAGNOSTIC(dev_->stats.stencilBitDraws++);
        e.setStencilReference(kStencilBitReference, kStencilBitReference);
    }
    return forEachStencilBit(stencilBitsArgs(map, src.samples, pick), [&](uint32_t k, const StencilBitsArgs &args) {
        e.setDepthStencil(&states[k]);
        e.setBytes(2, 0, &args, sizeof args);
        SWITCH_METAL_DIAGNOSTIC(dev_->stats.stencilBitDraws++);
        return e.draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why);
    });
}

bool CommandBuffer::stencilResolve(Texture &into, const Texture &from, StencilSample pick, uint32_t width,
                                   uint32_t height, const char **why)
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    const bool probeRoute = dev_->probeStencilBits || dev_->probeZetaDirect;
#else
    constexpr bool probeRoute = false;
#endif
    const auto copyEngineResolve = [&]() -> bool {
        if ((pick != StencilSample::Zero && pick != StencilSample::Last) || (from.samples != 2 && from.samples != 4) ||
            into.samples > 1 || !from.blockLinear || !into.blockLinear || (from.format != 253 && from.format != 260) ||
            (into.format != 253 && into.format != 260) || (from.format == 253 && into.format == 260))
            return false;
        const uint32_t w = std::min({width, from.width, into.width});
        const uint32_t h = std::min({height, from.height, into.height});
        if (!w || !h)
            return true;

        uint32_t gx = 0, gy = 0;
        sampleGrid(from.samples, gx, gy);
        const uint32_t sample = pick == StencilSample::Last ? from.samples - 1 : 0;
        const uint8_t cell = fx::sampleCell(from.samples, sample);
        const uint32_t sx = cell & 3u, sy = cell >> 2;

        Texture grid = from;
        grid.width <<= gx;
        grid.height <<= gy;
        grid.samples = 1;
        const CopySide srcSide = sideOf(grid, 0, 0, 0);
        const CopySide dstSide = sideOf(into, 0, 0, 0);
        const bool fromZeta = from.format == 260;
        const bool intoZeta = into.format == 260;

        if (!gy && fromZeta == intoZeta) {
            BlitEncoder *be = blit();
            if (!be)
                return false;
            use(from, false);
            use(into, true);
            const uint32_t remap = fromZeta ? remapOf(kRemapNoWrite, 2 * sx + 1, kRemapNoWrite, kRemapNoWrite, 4, 4, 2)
                                            : remapOf(sx, kRemapNoWrite, kRemapNoWrite, kRemapNoWrite, 1, 2, 1);
            be->copyElements(srcSide, dstSide, w, h, remap, fromZeta ? 4u : 1u);
            be->end();
            return true;
        }

        const uint32_t stageBpp = fromZeta ? 4u : 1u;
        const uint32_t stageRows = h << gy;
        uint32_t stagePitch = 0;
        uint64_t planeBytes = 0, totalBytes = 0;
        if (!overlapStageLayout(w, stageRows, stageBpp, 1, stagePitch, planeBytes, totalBytes))
            return false;
        Texture *scratch = copyScratch(totalBytes);
        if (!scratch)
            return false;
        BlitEncoder *be = blit();
        if (!be)
            return false;
        use(from, false);
        use(into, true);
        use(*scratch, true);

        const CopySide stage{scratch->va, stagePitch};
        const uint32_t extractRemap = fromZeta
                                          ? remapOf(2 * sx + 1, kRemapNoWrite, kRemapNoWrite, kRemapNoWrite, 4, 4, 1)
                                          : remapOf(sx, kRemapNoWrite, kRemapNoWrite, kRemapNoWrite, 1, 2, 1);
        be->copyElements(srcSide, stage, w, stageRows, extractRemap, stageBpp, true);

        const CopySide stageOut{scratch->va + uint64_t(sy) * stagePitch, stagePitch << gy};
        const uint32_t storeRemap = intoZeta   ? remapOf(kRemapNoWrite, 0, kRemapNoWrite, kRemapNoWrite, 4, 1, 2)
                                    : fromZeta ? remapOf(0, kRemapNoWrite, kRemapNoWrite, kRemapNoWrite, 1, 4, 1)
                                               : texelRemap(1);
        be->copyElements(stageOut, dstSide, w, h, storeRemap, intoZeta ? 4u : 1u, true);
        be->barrier();
        be->end();
        return true;
    };
    if (!probeRoute && copyEngineResolve())
        return true;
    if (from.samples > 1 && zetaColourTakes(into, from, pick))
        return zetaColour(into, from, pick, TurnMap{}, width, height, why);
    PassDesc p;
    p.depthStencil.texture = &into;
    p.depthStencil.clearStencil = true;
    p.width = width;
    p.height = height;
    RenderEncoder *e = from.samples > 1 ? render(p) : nullptr;
    if (!e) {
        *why = "a stencil resolve texture the driver cannot render";
        return false;
    }
    Texture view;
    if (!stencilBits(*e, from, view, into.format, TurnMap{}, pick, why))
        return false;
    e->end();
    return true;
}

}  // namespace gm20b
