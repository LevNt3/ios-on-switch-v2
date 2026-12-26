// SPDX-License-Identifier: MIT
#include "TegraGM20BMetalPlan.h"

// A binding command's attributeStride: its x holds the stride + 1 (0: a form of none, MTLAttributeStrideStatic)
static uint32_t bindStride(const Cmd &c)
{
    return c.x && c.x <= gm20b::kStaticStride ? uint32_t(c.x - 1) : gm20b::kStaticStride;
}

bool SwitchMetalCommandPlan::setter(const Cmd &c, const uint64_t *extra)
{
    const bool compute = c.op >= OpKernelState && c.op <= OpKernelMemory;
    const uint32_t stage = compute ? 2 : c.stage ? c.stage - 1 : 0;
    bool changed = false;
    bool resourcesChanged = false;
    switch (c.op) {
    case OpBuffer:
    case OpKernelBuffer:
    case OpBytes:
    case OpKernelBytes:
        if (stage < 3 && c.index < 31) {
            changed = buffers[stage].update(c.index, [&](auto &bindings) {
                gm20b::BufferBinding value;
                value.source = c.op == OpBytes || c.op == OpKernelBytes ? gm20b::BufferBinding::Source::Bytes
                                                                        : gm20b::BufferBinding::Source::Buffer;
                if (value.source == gm20b::BufferBinding::Source::Buffer) {
                    value.object = c.obj;
                    value.offset = c.c;
                } else {
                    value.offset = c.a;
                    value.chunk = static_cast<uint32_t>(c.c);
                    value.shadow = c.shadow;
                }
                value.length = c.b;
                value.stride = bindStride(c);
                const auto resource = [](const auto &binding) {
                    return binding.source == gm20b::BufferBinding::Source::Buffer ? binding.object : nullptr;
                };
                resourcesChanged = resource(bindings[c.index]) != resource(value);
                return gm20b::assignState(bindings[c.index], value);
            });
            if (changed) {
                const uint16_t bit = stage == 0 ? kTabBuf0 : stage == 1 ? kTabBuf1 : kTabBuf2;
                touchedTables_ |= bit;
                if (stage < 2)
                    renderDirty_ |= uint8_t(bit);
                else
                    kernelDirty_ |= uint8_t(bit >> 7);
            }
        }
        break;
    case OpKernelClockAnchors:
        if (stage < 3 && c.index < 31) {
            changed = buffers[stage].update(c.index, [&](auto &bindings) {
                gm20b::BufferBinding value;
                value.source = gm20b::BufferBinding::Source::ClockAnchors;
                value.offset = c.c;
                value.length = c.b;
                resourcesChanged =
                    bindings[c.index].source == gm20b::BufferBinding::Source::Buffer && bindings[c.index].object;
                return gm20b::assignState(bindings[c.index], value);
            });
            if (changed) {
                const uint16_t bit = stage == 0 ? kTabBuf0 : stage == 1 ? kTabBuf1 : kTabBuf2;
                touchedTables_ |= bit;
                if (stage < 2)
                    renderDirty_ |= uint8_t(bit);
                else
                    kernelDirty_ |= uint8_t(bit >> 7);
            }
        }
        break;
    case OpBufferOffset:
    case OpKernelBufferOffset:
        if (stage < 3 && c.index < 31) {
            changed = buffers[stage].update(c.index, [&](auto &bindings) {
                bool changed = gm20b::assignState(bindings[c.index].offset, c.c);
                changed |= gm20b::assignState(bindings[c.index].stride, bindStride(c));
                if (bindings[c.index].source == gm20b::BufferBinding::Source::Unset) {
                    bindings[c.index].source = gm20b::BufferBinding::Source::Offset;
                    changed = true;
                }
                return changed;
            });
            if (changed) {
                const uint16_t bit = stage == 0 ? kTabBuf0 : stage == 1 ? kTabBuf1 : kTabBuf2;
                touchedTables_ |= bit;
                if (stage < 2)
                    renderDirty_ |= uint8_t(bit);
                else
                    kernelDirty_ |= uint8_t(bit >> 7);
            }
        }
        break;
    case OpTexture:
    case OpKernelTexture:
        if (stage < 2)
            changed = textures[stage].bind(c.index, c.obj);
        else if (stage == 2)
            changed = kernelTextures.bind(c.index, c.obj);
        if (changed) {
            const uint16_t bit = stage == 0 ? kTabTex0 : stage == 1 ? kTabTex1 : kTabKTex;
            touchedTables_ |= bit;
            if (stage < 2)
                renderDirty_ |= uint8_t(bit);
            else
                kernelDirty_ |= uint8_t(bit >> 7);
        }
        resourcesChanged = changed;
        break;
    case OpSampler:
    case OpKernelSampler:
        if (stage < 3)
            changed = samplers[stage].bind(c.index, c.obj);
        if (changed) {
            const uint16_t bit = stage == 0 ? kTabSamp0 : stage == 1 ? kTabSamp1 : kTabSamp2;
            touchedTables_ |= bit;
            if (stage < 2)
                renderDirty_ |= uint8_t(bit);
            else
                kernelDirty_ |= uint8_t(bit >> 7);
        }
        resourcesChanged = changed;
        break;
    case OpKernelState:
        changed = kernel.update([&](auto &state) {
            if (state.pipelineSet && state.pipeline == c.obj)
                return false;
            state.pipelineSet = true;
            state.pipeline = c.obj;
            return true;
        });
        if (changed) {
            touchedTables_ |= kTabKernel;
            kernelDirty_ |= uint8_t(kTabKernel >> 7);
        }
        break;
    case OpKernelMemory:
        if (c.index < 31) {
            changed = kernel.update([&](auto &state) {
                const uint32_t bit = 1u << c.index;
                if ((state.memorySet & bit) && state.memory[c.index] == c.a)
                    return false;
                state.memorySet |= bit;
                state.memory[c.index] = c.a;
                return true;
            });
            if (changed) {
                touchedTables_ |= kTabKernel;
                kernelDirty_ |= uint8_t(kTabKernel >> 7);
            }
        }
        break;
    case OpScissor: {
        const uint16_t count = std::max<uint16_t>(c.index, 1);
        const uint32_t sx = c.a, sy = c.b, sw = uint32_t(c.c >> 32), sh = uint32_t(c.c);
        if (count == 1 && (sx | sy | sw | sh) <= 0xFFFFu) {
            const std::array<uint16_t, 4> value{uint16_t(sx), uint16_t(sy), uint16_t(sw), uint16_t(sh)};
            if (currentScissorMode_ == 1 && currentScissor_ == value)
                break;
            if (currentScissorMode_ == 2) {
                if (raster.update([&](gm20b::RasterState &state) {
                        if (!(state.set & gm20b::RasterState::Scissor))
                            return false;
                        state.set &= ~gm20b::RasterState::Scissor;
                        state.scissor = {};
                        state.scissors = 1;
                        state.scissorsAt = 0;
                        return true;
                    })) {
                    touchedTables_ |= kTabRaster;
                    renderDirty_ |= uint8_t(kTabRaster);
                }
            }
            currentScissor_ = value;
            currentScissorMode_ = 1;
            changed = true;
            break;
        }
        currentScissorMode_ = 2;
        [[fallthrough]];
    }
    case OpPipeline:
    case OpDepthStencil:
    case OpViewport:
    case OpCull:
    case OpWinding:
    case OpFillMode:
    case OpDepthClip:
    case OpBlendColor:
    case OpStencilRef:
    case OpDepthBias:
    case OpVisibility:
    case OpAmplification:
        changed = raster.update([&](gm20b::RasterState &state) {
            using R = gm20b::RasterState;
            uint32_t bit = 0;
            bool difference = false;
            switch (c.op) {
            case OpPipeline:
                bit = R::Pipeline;
                difference = gm20b::assignState(state.pipeline, c.obj);
                difference |= gm20b::assignState(state.nativePipeline, reinterpret_cast<void *>(uintptr_t(c.c)));
                difference |= gm20b::assignState(state.nativeVariant, c.obj2);
                break;
            case OpDepthStencil:
                bit = R::DepthStencil;
                difference = gm20b::assignState(state.depthStencil, c.obj);
                break;
            case OpScissor: {
                bit = R::Scissor;
                const uint16_t count = std::max<uint16_t>(c.index, 1);
                std::array<uint32_t, 4> value{c.a, c.b, uint32_t(c.c >> 32), uint32_t(c.c)};
                uint32_t at = 0;
                if (count > 1) {
                    for (size_t i = 0; i < value.size(); ++i)
                        value[i] = uint32_t(extra[c.x + i]);
                    at = uint32_t(viewArrays.size());
                    viewArrays.append(extra + c.x, extra + c.x + 4 * count);
                }
                difference = gm20b::assignState(state.scissor, value);
                difference |= gm20b::assignState(state.scissors, count);
                difference |= gm20b::assignState(state.scissorsAt, at);
                break;
            }
            case OpViewport: {
                bit = R::Viewport;
                const uint16_t count = std::max<uint16_t>(c.index, 1);
                std::array<uint64_t, 6> value;
                std::copy_n(extra + c.x, value.size(), value.begin());
                uint32_t at = 0;
                if (count > 1) {
                    at = uint32_t(viewArrays.size());
                    viewArrays.append(extra + c.x, extra + c.x + 6 * count);
                }
                difference = gm20b::assignState(state.viewport, value);
                difference |= gm20b::assignState(state.viewports, count);
                difference |= gm20b::assignState(state.viewportsAt, at);
                break;
            }
            case OpCull:
                bit = R::Cull;
                difference = gm20b::assignState(state.cull, c.a);
                break;
            case OpWinding:
                bit = R::Winding;
                difference = gm20b::assignState(state.winding, c.a);
                break;
            case OpFillMode:
                bit = R::Fill;
                difference = gm20b::assignState(state.fill, c.a);
                break;
            case OpDepthClip:
                bit = R::DepthClip;
                difference = gm20b::assignState(state.depthClip, c.a);
                break;
            case OpBlendColor: {
                bit = R::Blend;
                std::array<uint32_t, 4> value;
                for (size_t i = 0; i < value.size(); ++i)
                    value[i] = uint32_t(extra[c.x + i]);
                difference = gm20b::assignState(state.blend, value);
                break;
            }
            case OpStencilRef:
                bit = R::Stencil;
                difference = gm20b::assignState(state.stencil, std::array<uint32_t, 2>{c.a, c.b});
                break;
            case OpDepthBias: {
                bit = R::DepthBias;
                std::array<uint32_t, 3> value;
                for (size_t i = 0; i < value.size(); ++i)
                    value[i] = uint32_t(extra[c.x + i]);
                difference = gm20b::assignState(state.depthBias, value);
                break;
            }
            case OpVisibility:
                bit = R::Visibility;
                difference = gm20b::assignState(state.visibility, c.a);
                difference |= gm20b::assignState(state.visibilityOffset, c.c);
                break;
            case OpAmplification: {
                bit = R::Amplification;
                std::array<uint32_t, 17> value{c.a};
                for (size_t i = 0; i < kAmplificationExtraWords; ++i)
                    value[1 + i] = uint32_t(extra[c.x + i]);
                difference = gm20b::assignState(state.amplification, value);
                break;
            }
            default:
                break;
            }
            difference |= !(state.set & bit);
            state.set |= bit;
            return difference;
        });
        if (changed) {
            touchedTables_ |= kTabRaster;
            renderDirty_ |= uint8_t(kTabRaster);
        }
        break;
    default:
        return false;
    }
    if (changed) {
        if (resourcesChanged)
            ++resourceRevision_[compute ? 1 : 0];
        ++(compute ? kernelGeneration_ : renderGeneration_);
        if (!compute && (c.op == OpPipeline || c.op == OpDepthStencil || c.op == OpBuffer || c.op == OpBufferOffset ||
                         c.op == OpBytes || c.op == OpTexture || c.op == OpSampler))
            ++eligibilityGeneration_;
    }
    return true;
}
