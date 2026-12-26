// SPDX-License-Identifier: MIT
#pragma once
#import "TegraGM20BMetalInternal.h"
#include "TegraGM20BMetalPlanApply.h"

void encodePlannedState(SwitchMetalCommandBuffer *cb, size_t at, gm20b::CommandBuffer &commands,
                        gm20b::RenderEncoder *render, gm20b::ComputeEncoder *compute, gm20b::StateCursor &cursor,
                        bool own = false, uint32_t *namedBytesChunk = nullptr);
void encodePlannedDrawState(SwitchMetalCommandBuffer *cb, uint32_t stateIndex, gm20b::CommandBuffer &commands,
                            gm20b::RenderEncoder *render, gm20b::StateCursor &cursor, bool own = false,
                            uint32_t *namedBytesChunk = nullptr);
void encodePlannedKernelState(SwitchMetalCommandBuffer *cb, uint32_t stateIndex, gm20b::CommandBuffer &commands,
                              gm20b::ComputeEncoder *compute, gm20b::StateCursor &cursor, bool own = false,
                              uint32_t *namedBytesChunk = nullptr);

template <class ResolvePipeline>
inline void applyNativeRasterState(gm20b::RenderEncoder *render, const gm20b::RasterState &next,
                                   const gm20b::RasterState *previous, const uint64_t *viewArrays,
                                   ResolvePipeline &&resolvePipeline)
{
    using R = gm20b::RasterState;
    using gm20b::rasterChanged;
    using gm20b::rasterCleared;
    if (rasterChanged(next, previous, R::Pipeline, &R::pipeline) ||
        rasterChanged(next, previous, R::Pipeline, &R::nativePipeline) ||
        rasterChanged(next, previous, R::Pipeline, &R::nativeVariant) || rasterCleared(next, previous, R::Pipeline)) {
        __unsafe_unretained SwitchMetalPipeline *pipeline = (__bridge SwitchMetalPipeline *)next.pipeline;
        render->setPipeline((next.set & R::Pipeline) ? resolvePipeline(next, pipeline) : nullptr);
        render->setAlphaControl((next.set & R::Pipeline) && pipeline ? pipeline->_alphaControl : 0);
    }
    if (rasterChanged(next, previous, R::Scissor, &R::scissor) ||
        rasterChanged(next, previous, R::Scissor, &R::scissors) ||
        rasterChanged(next, previous, R::Scissor, &R::scissorsAt)) {
        if (next.scissors > 1) {
            uint32_t rects[gm20b::kMaxViewports][4];
            const uint32_t count = std::min<uint32_t>(next.scissors, gm20b::kMaxViewports);
            for (uint32_t j = 0; j < count; j++)
                for (uint32_t i = 0; i < 4; i++)
                    rects[j][i] = uint32_t(viewArrays[next.scissorsAt + 4 * j + i]);
            render->setScissors(rects, count);
        } else {
            render->setScissor(next.scissor[0], next.scissor[1], next.scissor[2], next.scissor[3]);
        }
    } else if (rasterCleared(next, previous, R::Scissor)) {
        render->setScissor(0, 0, render->areaWidth(), render->areaHeight());
    }
    const uint32_t active = next.set | (previous ? previous->set : 0u);
    if (!(active & ~(R::Pipeline | R::Scissor)))
        return;
    if (rasterChanged(next, previous, R::DepthStencil, &R::depthStencil) ||
        rasterCleared(next, previous, R::DepthStencil)) {
        __unsafe_unretained SwitchMetalDepthStencil *depth = (__bridge SwitchMetalDepthStencil *)next.depthStencil;
        render->setDepthStencil((next.set & R::DepthStencil) && depth ? &depth->_raw : nullptr);
    }
    if (rasterChanged(next, previous, R::Viewport, &R::viewport) ||
        rasterChanged(next, previous, R::Viewport, &R::viewports) ||
        rasterChanged(next, previous, R::Viewport, &R::viewportsAt)) {
        if (next.viewports > 1) {
            double viewports[gm20b::kMaxViewports][6];
            const uint32_t count = std::min<uint32_t>(next.viewports, gm20b::kMaxViewports);
            for (uint32_t j = 0; j < count; j++)
                for (uint32_t i = 0; i < 6; i++)
                    viewports[j][i] = gm20b::stateDouble(viewArrays[next.viewportsAt + 6 * j + i]);
            render->setViewports(viewports, count);
        } else {
            render->setViewport(gm20b::stateDouble(next.viewport[0]), gm20b::stateDouble(next.viewport[1]),
                                gm20b::stateDouble(next.viewport[2]), gm20b::stateDouble(next.viewport[3]),
                                gm20b::stateDouble(next.viewport[4]), gm20b::stateDouble(next.viewport[5]));
        }
    } else if (rasterCleared(next, previous, R::Viewport)) {
        render->setViewport(0, 0, double(render->areaWidth()), double(render->areaHeight()), 0, 1);
    }
    if (rasterChanged(next, previous, R::Cull, &R::cull) || rasterCleared(next, previous, R::Cull))
        render->setCullMode(uint8_t(next.cull));
    if (rasterChanged(next, previous, R::Winding, &R::winding) || rasterCleared(next, previous, R::Winding))
        render->setWinding(uint8_t(next.winding));
    if (rasterChanged(next, previous, R::Fill, &R::fill) || rasterCleared(next, previous, R::Fill))
        render->setFillMode(uint8_t(next.fill));
    if (rasterChanged(next, previous, R::DepthClip, &R::depthClip) || rasterCleared(next, previous, R::DepthClip))
        render->setDepthClamp(next.depthClip == MTLDepthClipModeClamp);
    if (rasterChanged(next, previous, R::Blend, &R::blend) || rasterCleared(next, previous, R::Blend)) {
        const float values[4] = {gm20b::stateFloat(next.blend[0]), gm20b::stateFloat(next.blend[1]),
                                 gm20b::stateFloat(next.blend[2]), gm20b::stateFloat(next.blend[3])};
        render->setBlendColor(values);
    }
    if (rasterChanged(next, previous, R::Stencil, &R::stencil) || rasterCleared(next, previous, R::Stencil))
        render->setStencilReference(next.stencil[0], next.stencil[1]);
    if (rasterChanged(next, previous, R::DepthBias, &R::depthBias) || rasterCleared(next, previous, R::DepthBias))
        render->setDepthBias(gm20b::stateFloat(next.depthBias[0]), gm20b::stateFloat(next.depthBias[1]),
                             gm20b::stateFloat(next.depthBias[2]));
    if (rasterChanged(next, previous, R::Amplification, &R::amplification) ||
        rasterCleared(next, previous, R::Amplification)) {
        uint32_t viewports[kAmplificationMappings], layers[kAmplificationMappings];
        for (uint32_t k = 0; k < kAmplificationMappings; k++) {
            viewports[k] = next.amplification[1 + 2 * k];
            layers[k] = next.amplification[2 + 2 * k];
        }
        render->setAmplification(next.amplification[0], viewports, layers);
    }
}
