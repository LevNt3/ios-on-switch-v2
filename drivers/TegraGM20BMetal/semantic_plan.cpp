// SPDX-License-Identifier: MIT
#include "TegraGM20BMetalPlan.h"
#include <cstring>
#include <unordered_set>

namespace {

template <typename List> uint32_t append(List &values, typename List::value_type value)
{
    const auto index = static_cast<uint32_t>(values.size());
    values.push_back(std::move(value));
    return index;
}

// The bound slots alone are visited: a slot never bound holds nil
template <typename Textures>
void appendBindings(std::vector<gm20b::ResourceUse> &uses, const gm20b::BufferBindings &buffers,
                    const Textures &textures, uint8_t access)
{
    for (const auto &binding : buffers)
        if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
            uses.push_back({binding.object, access});
    gm20b::forEachSlot(textures.set, [&](uint32_t slot) {
        if (void *texture = textures.objects[slot])
            uses.push_back({texture, uint8_t(access | gm20b::ResourceUse::Sample)});
    });
}

}  // namespace

void SwitchMetalCommandPlan::nextUseStampEpoch()
{
    if (!++useStampEpoch_) {
        std::fill(useStamps_.begin(), useStamps_.end(), UseStamp{});
        useStampEpoch_ = 1;
    }
}

void SwitchMetalCommandPlan::nextEncoderUseEpoch()
{
    if (!++encoderUseEpoch_) {
        std::fill(encoderUseStamps_.begin(), encoderUseStamps_.end(), EncoderUseStamp{});
        encoderUseEpoch_ = 1;
    }
}

void SwitchMetalCommandPlan::appendDedupedUse(gm20b::ResourceUse use, uint32_t begin, bool &usedMap,
                                              uint32_t &unstamped)
{
    if (!use.object)
        return;
    const uint32_t slot = use.slot ? use.slot : (slotOf_ ? slotOf_(use.object) : 0u);
    if (slot) {
        if (slot >= useStamps_.size())
            useStamps_.resize(size_t(slot) + 64u);
        UseStamp &stamp = useStamps_[slot];
        if (stamp.epoch != useStampEpoch_) {
            stamp = {useStampEpoch_, static_cast<uint32_t>(uses_.size())};
            uses_.push_back({use.object, use.access, slot});
        } else {
            uses_.own(stamp.index).access |= use.access;
        }
        return;
    }
    if (!usedMap && unstamped >= 16) {
        usePositions_.clear();
        for (uint32_t at = begin; at < uses_.size(); ++at) {
            const auto &existing = uses_.own(at);
            if (!existing.slot)
                usePositions_.insert(existing.object, at);
        }
        usedMap = true;
    }
    if (!usedMap) {
        uint32_t at = begin;
        while (at < uses_.size() && uses_.own(at).object != use.object)
            ++at;
        if (at == uses_.size()) {
            uses_.push_back(use);
            ++unstamped;
        } else {
            uses_.own(at).access |= use.access;
        }
        return;
    }
    const auto [position, inserted] = usePositions_.insert(use.object, static_cast<uint32_t>(uses_.size()));
    if (inserted)
        uses_.push_back(use);
    else
        uses_.own(*position).access |= use.access;
}

uint32_t SwitchMetalCommandPlan::saveUses(const gm20b::ResourceUse *uses, size_t count)
{
    if (!count)
        return 0;
    nextUseStampEpoch();
    const uint32_t begin = static_cast<uint32_t>(uses_.size());
    bool usedMap = false;
    uint32_t unstamped = 0;
    for (size_t i = 0; i < count; ++i)
        appendDedupedUse(uses[i], begin, usedMap, unstamped);
    if (uses_.size() == begin)
        return 0;
    if (useSpans_.empty())
        useSpans_.push_back({});
    return append(useSpans_, {begin, static_cast<uint32_t>(uses_.size()) - begin});
}

uint32_t SwitchMetalCommandPlan::saveUses(const std::vector<gm20b::ResourceUse> &uses)
{
    return saveUses(uses.data(), uses.size());
}

uint32_t SwitchMetalCommandPlan::captureRender(bool bindingUses)
{
    if (savedRender_ == renderGeneration_)
        return currentRender_;
    gm20b::RenderStateRef &state = currentRenderRef_;
    state.epoch = stateEpoch_;
    state.resourceRevision = resourceRevision_[0];
    if (const uint8_t dirty = renderDirty_) {
        if (dirty & kTabBuf0)
            state.buffers[0] = buffers[0].capture();
        if (dirty & kTabBuf1)
            state.buffers[1] = buffers[1].capture();
        if (dirty & kTabTex0)
            state.textures[0] = textures[0].capture();
        if (dirty & kTabTex1)
            state.textures[1] = textures[1].capture();
        if (dirty & kTabSamp0)
            state.samplers[0] = samplers[0].capture();
        if (dirty & kTabSamp1)
            state.samplers[1] = samplers[1].capture();
        if (dirty & kTabRaster)
            state.raster = raster.capture();
        renderDirty_ = 0;
    }
    state.scissor = currentScissor_;
    state.scissorMode = currentScissorMode_;
    if (bindingUses && savedResources_[0] != resourceRevision_[0]) {
        mergeUses_.clear();
        for (uint32_t stage = 0; stage < 2; ++stage)
            appendBindings(mergeUses_, buffers[stage].current(), textures[stage].current(), gm20b::ResourceUse::Read);
        resourceUses_[0] = saveUses(mergeUses_.data(), mergeUses_.size());
        savedResources_[0] = resourceRevision_[0];
    }
    state.uses = bindingUses ? resourceUses_[0] : 0;
    state.usesFinal = false;
    currentRender_ = append(renderStates, state);
    savedRender_ = renderGeneration_;
    return currentRender_;
}

uint32_t SwitchMetalCommandPlan::captureKernel(bool bindingUses)
{
    if (savedKernel_ == kernelGeneration_) {
        if (!bindingUses || savedKernelUses_)
            return currentKernel_;
        if (savedResources_[1] != resourceRevision_[1]) {
            mergeUses_.clear();
            appendBindings(mergeUses_, buffers[2].current(), kernelTextures.current(),
                           gm20b::ResourceUse::Read | gm20b::ResourceUse::Write);
            resourceUses_[1] = saveUses(mergeUses_);
            savedResources_[1] = resourceRevision_[1];
        }
        kernelStates.own(currentKernel_).uses = resourceUses_[1];
        currentKernelRef_.uses = resourceUses_[1];
        savedKernelUses_ = true;
        return currentKernel_;
    }
    gm20b::KernelStateRef &state = currentKernelRef_;
    state.epoch = stateEpoch_;
    state.resourceRevision = resourceRevision_[1];
    if (const uint8_t dirty = kernelDirty_) {
        if (dirty & uint8_t(kTabBuf2 >> 7))
            state.buffers = buffers[2].capture();
        if (dirty & uint8_t(kTabKTex >> 7))
            state.textures = kernelTextures.capture();
        if (dirty & uint8_t(kTabSamp2 >> 7))
            state.samplers = samplers[2].capture();
        if (dirty & uint8_t(kTabKernel >> 7))
            state.state = kernel.capture();
        kernelDirty_ = 0;
    }
    if (bindingUses && savedResources_[1] != resourceRevision_[1]) {
        mergeUses_.clear();
        appendBindings(mergeUses_, buffers[2].current(), kernelTextures.current(),
                       gm20b::ResourceUse::Read | gm20b::ResourceUse::Write);
        resourceUses_[1] = saveUses(mergeUses_);
        savedResources_[1] = resourceRevision_[1];
    }
    state.uses = bindingUses ? resourceUses_[1] : 0;
    currentKernel_ = append(kernelStates, state);
    savedKernel_ = kernelGeneration_;
    savedKernelUses_ = bindingUses;
    return currentKernel_;
}

bool SwitchMetalCommandPlan::record(const Cmd &c, const uint64_t *extra, size_t extraWords, bool resolvesUses)
{
    // A visibility mode set on a pass with a result buffer is also an operation: the raw encode emits each one in order
    // (visibility.h), sets that no draw follows included
    if (setter(c, extra) && !(c.op == OpVisibility && c.obj))
        return false;
    SwitchMetalPlanOperation operation;
    operation.op = c.op;
    if (encoder_ == OpEnd && c.op != OpRender && c.op != OpBlit && c.op != OpCompute && c.op != OpSignalEvent &&
        c.op != OpWaitEvent)
        hasOutsideEncoder_ = true;
    switch (c.op) {
    case OpRender:
    case OpBlit:
    case OpCompute:
        if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None)
            recordingError_ = SwitchMetalPlanError::NestedEncoder;
        encoder_ = c.op;
        encoderBegin_ = size();
        ++stateEpoch_;
        ++eligibilityGeneration_;
        ++resourceRevision_[0];
        ++resourceRevision_[1];
        if (c.op == OpRender || c.op == OpCompute)
            nextEncoderUseEpoch();
        resetEncoderTables();
        currentScissor_ = {};
        currentScissorMode_ = 0;
        ++renderGeneration_;
        ++kernelGeneration_;
        operation.payload = append(begins_, {c.obj, uint32_t(c.x), c.a});
        encoderBeginPayload_ = operation.payload;
        begins_.back().rasterBegin = uint32_t(rasterGroups_.size());
        lastRasterGroup_ = gm20b::kNoSnapshot;
        break;
    case OpDraw:
    case OpDrawIndexed:
    case OpDrawIndirect:
    case OpDrawIndexedIndirect:
    case OpExecuteCommands:
    case OpDrawPatches:
    case OpDrawPatchesIndirect: {
        SwitchMetalPlanDraw draw;
        draw.state = captureRender(!resolvesUses);
        draw.primitive = c.stage;
        if (c.op == OpDrawPatches || c.op == OpDrawPatchesIndirect) {
            const uint64_t *e = extra + c.x;
            if (c.op == OpDrawPatches) {
                draw.first = c.a;
                draw.count = c.b;
                draw.instances = uint32_t(c.c >> 32);
                draw.baseInstance = uint32_t(c.c);
            }
            draw.indices = c.obj;
            draw.indexOffset = e[PatchIndexOffset];
            draw.arguments = c.obj2;
            draw.argumentOffset = e[PatchArgumentOffset];
            SwitchMetalPlanPatches patches;
            patches.factors = reinterpret_cast<void *>(uintptr_t(e[PatchFactors]));
            patches.pointIndices = reinterpret_cast<void *>(uintptr_t(e[PatchPointIndices]));
            patches.factorOffset = e[PatchFactorOffset];
            patches.pointIndexOffset = e[PatchPointIndexOffset];
            patches.factorStride = uint32_t(e[PatchFactorStride]);
            patches.controlPoints = uint32_t(e[PatchControlPoints]);
            const uint32_t scale = uint32_t(e[PatchScale]);
            memcpy(&patches.scale, &scale, sizeof scale);
            draw.patches = append(patches_, patches);
        } else if (c.op == OpDraw) {
            draw.first = c.a;
            draw.count = c.b;
            draw.instances = uint32_t(c.c >> 32);
            draw.baseInstance = uint32_t(c.c);
        } else if (c.op == OpDrawIndexed) {
            draw.count = c.a;
            draw.indexType = uint8_t(c.b);
            draw.indices = c.obj;
            draw.indexOffset = c.c;
            draw.instances = uint32_t(extra[c.x]);
            draw.baseVertex = int32_t(extra[c.x + 1]);
            draw.baseInstance = uint32_t(extra[c.x + 2]);
        } else {
            draw.indices = c.obj;
            draw.indexType = uint8_t(c.a);
            draw.indexOffset = c.c;
            draw.arguments = c.obj2;
            draw.argumentOffset = c.x;
            if (c.op == OpExecuteCommands)
                draw.first = c.b;  // the range buffer's offset (TegraGM20BMetalIndirect.mm)
        }
        operation.uses = renderStates.own(draw.state).uses;
        if (encoder_ == OpRender) {
            SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
            if (!renderStates.own(draw.state).usesFinal)
                ++enc.unfinalDraws;
            if (draw.count && draw.instances) {
                const auto &ref = renderStates.own(draw.state);
                const uint32_t state = ref.raster;
                const bool bounded = ref.scissorMode == 1;
                const uint32_t pixels = bounded ? uint32_t(ref.scissor[2]) * uint32_t(ref.scissor[3]) : 0u;
                // a raster snapshot is captured after every one before it: a state other than the last group's is new
                if (lastRasterGroup_ == gm20b::kNoSnapshot || rasterGroups_.own(lastRasterGroup_).state != state) {
                    lastRasterGroup_ = uint32_t(rasterGroups_.size());
                    rasterGroups_.push_back({state, 0, pixels, bounded});
                    ++enc.rasterCount;
                } else {
                    auto &group = rasterGroups_.own(lastRasterGroup_);
                    if (group.scissorBounded) {
                        if (bounded) {
                            if (pixels > group.maxScissorPixels)
                                group.maxScissorPixels = pixels;
                        } else {
                            group.scissorBounded = false;
                        }
                    }
                }
                ++rasterGroups_.own(lastRasterGroup_).draws;
            } else {
                enc.hasZeroDraw = true;
            }
        } else if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None) {
            // a draw of a render encoder that had ended, recorded inside the blit or compute encoder begun since
            recordingError_ = SwitchMetalPlanError::CommandAfterOtherWork;
        }
        operation.payload = append(draws_, draw);
        break;
    }
    case OpDispatch: {
        SwitchMetalPlanDispatch dispatch;
        dispatch.state = captureKernel(!resolvesUses);
        dispatch.surfaceSlots = c.a;
        dispatch.kernel = c.obj2;
        dispatch.pending = c.obj;
        dispatch.encoderBegin = encoderBegin_;
        dispatch.perThread = (c.index & 1u) != 0;
        dispatch.maskEdge = (c.index & 2u) != 0;
        dispatch.threads = {uint32_t(c.c & 0xffff), uint32_t((c.c >> 16) & 0xffff), uint32_t(c.c >> 32)};
        std::copy_n(extra + c.x, 3, dispatch.grid.begin());
        std::copy_n(extra + c.x + 3, 3, dispatch.groups.begin());
        std::copy_n(extra + c.x + 6, 6, dispatch.stageIn.begin());
        if (extraWords >=
            c.x + 16) {  // the indirect forms' words (SwitchMetalComputeEncoder records them with every dispatch)
            dispatch.arguments = reinterpret_cast<void *>(uintptr_t(extra[c.x + 12]));
            dispatch.argumentsOffset = extra[c.x + 13];
            dispatch.stageInBuffer = reinterpret_cast<void *>(uintptr_t(extra[c.x + 14]));
            dispatch.stageInOffset = extra[c.x + 15];
        }
        dispatch.regions =
            gm20b::computeDispatch(dispatch.grid, dispatch.threads, dispatch.perThread, 1024, dispatch.maskEdge);
        operation.uses = kernelStates.own(dispatch.state).uses;
        if (encoder_ == OpCompute) {
            SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
            if (dispatch.pending)
                enc.hasPendingCompute = true;
            if (dispatch.surfaceSlots)
                enc.hasSurfaceSlots = true;
            if (operation.uses) {
                noteUseSpan(enc, operation.uses);
                enc.usesContiguous = false;
                enc.hasUpgradedUse = true;
            }
        }
        operation.payload = append(dispatches_, dispatch);
        break;
    }
    case OpSignalEvent:
    case OpWaitEvent:
        if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None)
            recordingError_ = SwitchMetalPlanError::EventInsideEncoder;
        operation.payload = append(events_, {size(), c.obj, c.c, c.a, c.op == OpSignalEvent});
        break;
    case OpCopyTexture:
    case OpCopyBuffer:
    case OpCopyBufferToTexture:
    case OpCopyTextureToBuffer:
    case OpFillBuffer:
    case OpFillTexture:
    case OpMipmaps:
    case OpResetCommands:
    case OpCopyCommands: {
        const bool writes =
            c.op == OpFillBuffer || c.op == OpFillTexture || c.op == OpMipmaps || c.op == OpResetCommands;
        operation.payload = append(transfers_, {c.obj, c.obj2, c.c, 0, c.x, c.a, uint8_t(c.a)});
        const gm20b::ResourceUse transferUses[2] = {
            {c.obj, uint8_t(writes ? gm20b::ResourceUse::Write : gm20b::ResourceUse::Read)},
            {c.obj2, gm20b::ResourceUse::Write},
        };
        operation.uses = saveUses(transferUses, c.obj2 ? 2u : 1u);
        break;
    }
    case OpEnd:
        if (encoder_ != OpEnd)
            begins_.own(encoderBeginPayload_).end = size() + 1;
        encoder_ = OpEnd;
        break;
    default: {
        SwitchMetalPlanControl control{c.obj, c.c, c.a, uint32_t(c.c), c.b, gm20b::kNoSnapshot, c.stage};
        // what a buffer of dispatches inherits: the encoder's pipeline and buffers
        if (c.op == OpExecuteKernels && encoder_ == OpCompute) {
            control.compute = captureKernel();
            operation.uses = kernelStates.own(control.compute).uses;
        }
        operation.payload = append(controls_, control);
        if (encoder_ == OpRender) {
            SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
            if (c.op == OpWaitFence)
                enc.hasWaitFence = true;
            if (c.op != OpBarrier)
                enc.hasNonDraw = true;
        } else if (encoder_ == OpCompute) {
            SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
            enc.hasNonDispatch = true;
            enc.usesContiguous = false;
        }
        if (c.op == OpUse || c.op == OpKernelUse) {
            const uint32_t usage = c.op == OpUse ? c.a : uint32_t(c.c);
            const gm20b::ResourceUse use = {
                c.obj,
                uint8_t((usage & 2 ? gm20b::ResourceUse::Write : 0) | (usage & 5 ? gm20b::ResourceUse::Read : 0) |
                        (usage & 4 ? gm20b::ResourceUse::Sample : 0) | gm20b::ResourceUse::Explicit)};
            operation.uses = saveUses(&use, 1u);
        }
        break;
    }
    }
    operations_.push_back(operation);
    if (c.op == OpDispatch) {
        const auto &last = dispatch(size() - 1);
        if (last.arguments || last.stageInBuffer) {
            const gm20b::ResourceUse extraUses[2] = {{last.arguments, gm20b::ResourceUse::Read},
                                                     {last.stageInBuffer, gm20b::ResourceUse::Read}};
            addUses(size() - 1, extraUses, 2u);
        }
    }
    if (isPlanDraw(c.op)) {
        const SwitchMetalPlanDraw &last = draws_.own(operation.payload);
        const bool resolvedAfter =
            resolvesUses && !renderStates.own(last.state).usesFinal && last.patches == gm20b::kNoSnapshot;
        if (!resolvedAfter)
            operations_.back().uses = drawUses(operations_.back().uses, last.indices, last.arguments);
        if (encoder_ == OpRender)
            noteUseSpan(begins_.own(encoderBeginPayload_), operations_.back().uses);
        if (last.patches != gm20b::kNoSnapshot) {
            const gm20b::ResourceUse patchUses[2] = {
                {patches_.own(last.patches).factors, gm20b::ResourceUse::Read},
                {patches_.own(last.patches).pointIndices, gm20b::ResourceUse::Read}};
            addUses(size() - 1, patchUses, 2u);
        }
    }
    return true;
}

uint32_t SwitchMetalCommandPlan::drawUses(uint32_t base, void *indices, void *arguments)
{
    if (!indices && !arguments)
        return base;
    for (uint32_t i = 0, at = recentDrawUseAt_; i < kRecentDrawUses;
         ++i, at = (at + kRecentDrawUses - 1) % kRecentDrawUses) {
        const DrawUseKey &k = recentDrawUses_[at];
        if (k.base == base && k.indices == indices && k.arguments == arguments)
            return k.span;
    }
    const UseSpan span = ownSpan(base);
    mergeUses_.assign(uses_.ownData() + span.begin, uses_.ownData() + span.begin + span.count);
    mergeUses_.push_back({indices, gm20b::ResourceUse::Read});
    mergeUses_.push_back({arguments, gm20b::ResourceUse::Read});
    const uint32_t result = saveUses(mergeUses_);
    recentDrawUseAt_ = (recentDrawUseAt_ + 1) % kRecentDrawUses;
    recentDrawUses_[recentDrawUseAt_] = {base, indices, arguments, result};
    return result;
}

void SwitchMetalCommandPlan::addUses(size_t at, const gm20b::ResourceUse *uses, size_t count)
{
    const uint32_t prev = operations_.own(at).uses;
    const UseSpan old = ownSpan(prev);
    mergeUses_.assign(uses_.ownData() + old.begin, uses_.ownData() + old.begin + old.count);
    mergeUses_.insert(mergeUses_.end(), uses, uses + count);
    const uint32_t next = saveUses(mergeUses_.data(), mergeUses_.size());
    operations_.own(at).uses = next;
    if (operations_.own(at).op == OpRender) {
        auto &enc = begins_.own(operations_.own(at).payload);
        enc.usesContiguous = false;
        if (prev && prev != next)
            enc.multiUseSpan = true;
        else
            noteUseSpan(enc, next);
    } else if (encoder_ == OpRender && at >= encoderBegin_) {
        auto &enc = begins_.own(encoderBeginPayload_);
        enc.usesContiguous = false;
        if (prev && prev != next)
            enc.multiUseSpan = true;
        else
            noteUseSpan(enc, next);
    } else if (encoder_ == OpCompute && at >= encoderBegin_) {
        auto &enc = begins_.own(encoderBeginPayload_);
        enc.usesContiguous = false;
        enc.hasUpgradedUse = true;
        if (prev && prev != next)
            enc.multiUseSpan = true;
        else
            noteUseSpan(enc, next);
    }
}

void SwitchMetalCommandPlan::addUses(size_t at, const std::vector<gm20b::ResourceUse> &uses)
{
    addUses(at, uses.data(), uses.size());
}

void SwitchMetalCommandPlan::setRenderUses(uint32_t state, const std::vector<gm20b::ResourceUse> &uses)
{
    applyRenderUses(state, saveUses(uses));
}

void SwitchMetalCommandPlan::recordDrawRasterGroup(SwitchMetalPlanBegin &enc, const gm20b::RenderStateRef &stateRef,
                                                   bool captured)
{
    if (!captured && lastRasterGroup_ != gm20b::kNoSnapshot &&
        rasterGroups_.own(lastRasterGroup_).state == stateRef.raster) {
        ++rasterGroups_.own(lastRasterGroup_).draws;
        return;
    }
    const uint32_t rasterIndex = stateRef.raster;
    const bool bounded = stateRef.scissorMode == 1;
    const uint32_t pixels = bounded ? uint32_t(stateRef.scissor[2]) * uint32_t(stateRef.scissor[3]) : 0u;
    if (lastRasterGroup_ == gm20b::kNoSnapshot || rasterGroups_.own(lastRasterGroup_).state != rasterIndex) {
        lastRasterGroup_ = uint32_t(rasterGroups_.size());
        rasterGroups_.push_back({rasterIndex, 0, pixels, bounded});
        ++enc.rasterCount;
    } else {
        auto &group = rasterGroups_.own(lastRasterGroup_);
        if (group.scissorBounded) {
            if (bounded) {
                if (pixels > group.maxScissorPixels)
                    group.maxScissorPixels = pixels;
            } else {
                group.scissorBounded = false;
            }
        }
    }
    ++rasterGroups_.own(lastRasterGroup_).draws;
}

void SwitchMetalCommandPlan::recordDraw(uint8_t primitive, uint32_t first, uint32_t count, uint32_t instances,
                                        uint32_t baseInstance, bool resolvesUses, bool emptyUses)
{
    const bool captured = savedRender_ != renderGeneration_;
    const uint32_t stateIndex = captureRender(!resolvesUses && !emptyUses);
    auto &stateRef = renderStates.own(stateIndex);
    if (emptyUses && !stateRef.usesFinal) {
        stateRef.uses = 0;
        stateRef.usesFinal = true;
    }
    SwitchMetalPlanOperation operation;
    operation.op = OpDraw;
    operation.uses = stateRef.uses;
    if (encoder_ == OpRender) {
        SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
        if (!stateRef.usesFinal)
            ++enc.unfinalDraws;
        if (operation.uses)
            noteUseSpan(enc, operation.uses);
        if (count && instances)
            recordDrawRasterGroup(enc, stateRef, captured);
        else
            enc.hasZeroDraw = true;
    } else if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None) {
        recordingError_ = SwitchMetalPlanError::CommandAfterOtherWork;
    } else if (encoder_ == OpEnd) {
        hasOutsideEncoder_ = true;
    }
    const uint32_t payload = static_cast<uint32_t>(draws_.size());
    SwitchMetalPlanDraw *draw = draws_.emplaceUninit();
    draw->state = stateIndex;
    draw->first = first;
    draw->count = count;
    draw->instances = instances;
    draw->baseInstance = baseInstance;
    draw->baseVertex = 0;
    draw->indices = nullptr;
    draw->indexOffset = 0;
    draw->arguments = nullptr;
    draw->argumentOffset = 0;
    draw->primitive = primitive;
    draw->indexType = 0;
    draw->patches = gm20b::kNoSnapshot;
    operation.payload = payload;
    operations_.push_back(operation);
}

void SwitchMetalCommandPlan::recordDrawIndexed(uint8_t primitive, uint32_t count, uint8_t indexType, void *indices,
                                               uint64_t indexOffset, uint32_t instances, int32_t baseVertex,
                                               uint32_t baseInstance, bool resolvesUses)
{
    const bool captured = savedRender_ != renderGeneration_;
    const uint32_t stateIndex = captureRender(!resolvesUses);
    const auto &stateRef = renderStates.own(stateIndex);
    SwitchMetalPlanOperation operation;
    operation.op = OpDrawIndexed;
    operation.uses = stateRef.uses;
    if (encoder_ == OpRender) {
        SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
        if (!stateRef.usesFinal)
            ++enc.unfinalDraws;
        if (count && instances)
            recordDrawRasterGroup(enc, stateRef, captured);
        else
            enc.hasZeroDraw = true;
    } else if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None) {
        recordingError_ = SwitchMetalPlanError::CommandAfterOtherWork;
    } else if (encoder_ == OpEnd) {
        hasOutsideEncoder_ = true;
    }
    const uint32_t payload = static_cast<uint32_t>(draws_.size());
    SwitchMetalPlanDraw *draw = draws_.emplaceUninit();
    draw->state = stateIndex;
    draw->first = 0;
    draw->count = count;
    draw->instances = instances;
    draw->baseInstance = baseInstance;
    draw->baseVertex = baseVertex;
    draw->indices = indices;
    draw->indexOffset = indexOffset;
    draw->arguments = nullptr;
    draw->argumentOffset = 0;
    draw->primitive = primitive;
    draw->indexType = indexType;
    draw->patches = gm20b::kNoSnapshot;
    operation.payload = payload;
    const bool resolvedAfter = resolvesUses && !stateRef.usesFinal;
    if (!resolvedAfter)
        operation.uses = drawUses(operation.uses, indices, nullptr);
    if (encoder_ == OpRender)
        noteUseSpan(begins_.own(encoderBeginPayload_), operation.uses);
    operations_.push_back(operation);
}

void SwitchMetalCommandPlan::recordComputeBegin(uint32_t dispatchType)
{
    if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None)
        recordingError_ = SwitchMetalPlanError::NestedEncoder;
    encoder_ = OpCompute;
    encoderBegin_ = size();
    ++stateEpoch_;
    ++eligibilityGeneration_;
    ++resourceRevision_[0];
    ++resourceRevision_[1];
    nextEncoderUseEpoch();
    resetEncoderTables();
    currentScissor_ = {};
    currentScissorMode_ = 0;
    ++renderGeneration_;
    ++kernelGeneration_;
    const uint32_t payload = static_cast<uint32_t>(begins_.size());
    encoderBeginPayload_ = payload;
    SwitchMetalPlanBegin *begin = begins_.emplaceUninit();
    *begin = SwitchMetalPlanBegin{nullptr, 0, dispatchType};
    begin->rasterBegin = uint32_t(rasterGroups_.size());
    lastRasterGroup_ = gm20b::kNoSnapshot;
    operations_.push_back({OpCompute, payload, 0});
}

void SwitchMetalCommandPlan::recordDispatch(const std::array<uint64_t, 3> &grid, const std::array<uint64_t, 3> &groups,
                                            const std::array<uint32_t, 3> &threads,
                                            const std::array<uint32_t, 6> &stageIn, void *arguments,
                                            uint64_t argumentsOffset, void *stageInBuffer, uint64_t stageInOffset,
                                            bool perThread, bool maskEdge, const gm20b::ComputeDispatch &regions,
                                            void *pending, const void *kernel)
{
    if (encoder_ == OpEnd)
        hasOutsideEncoder_ = true;
    const uint32_t stateIndex = captureKernel(kernel == nullptr);
    const uint32_t payload = static_cast<uint32_t>(dispatches_.size());
    SwitchMetalPlanDispatch *d = dispatches_.emplaceUninit();
    d->state = stateIndex;
    d->surfaceSlots = 0;
    d->kernel = kernel;
    d->pending = pending;
    d->encoderBegin = encoderBegin_;
    d->grid = grid;
    d->groups = groups;
    d->threads = threads;
    d->stageIn = stageIn;
    d->arguments = arguments;
    d->stageInBuffer = stageInBuffer;
    d->argumentsOffset = argumentsOffset;
    d->stageInOffset = stageInOffset;
    d->perThread = perThread;
    d->maskEdge = maskEdge;
    gm20b::copyComputeDispatch(d->regions, regions);
    const uint32_t opUses = kernel ? 0u : kernelStates.own(stateIndex).uses;
    operations_.push_back({OpDispatch, payload, opUses});
    if (__builtin_expect(encoder_ == OpCompute, 1)) {
        SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
        if (__builtin_expect(pending != nullptr, 0))
            enc.hasPendingCompute = true;
        if (__builtin_expect(opUses != 0, 0)) {
            noteUseSpan(enc, opUses);
            enc.usesContiguous = false;
            enc.hasUpgradedUse = true;
        }
    }
    if (__builtin_expect(arguments != nullptr || stageInBuffer != nullptr, 0)) {
        const gm20b::ResourceUse extraUses[2] = {{arguments, gm20b::ResourceUse::Read},
                                                 {stageInBuffer, gm20b::ResourceUse::Read}};
        addUses(size() - 1, extraUses, 2u);
    }
}

void SwitchMetalCommandPlan::applyRenderUses(uint32_t state, uint32_t span)
{
    auto &ref = renderStates.own(state);
    const bool wasUnfinal = !ref.usesFinal;
    ref.uses = span;
    ref.usesFinal = true;
    if (wasUnfinal && encoder_ == OpRender) {
        auto &enc = begins_.own(encoderBeginPayload_);
        if (enc.unfinalDraws)
            --enc.unfinalDraws;
    }
    const SwitchMetalPlanDraw &last = draws_.own(operations_.back().payload);
    const uint32_t prevUses = operations_.back().uses;
    const uint32_t nextUses = drawUses(span, last.indices, last.arguments);
    operations_.back().uses = nextUses;
    if (encoder_ == OpRender) {
        auto &enc = begins_.own(encoderBeginPayload_);
        if (prevUses && prevUses != nextUses)
            enc.multiUseSpan = true;
        else
            noteUseSpan(enc, nextUses);
    }
}

Cmd SwitchMetalCommandPlan::legacy(size_t at) const
{
    const auto &operation = operations_[at];
    Cmd c = cmd(operation.op);
    switch (c.op) {
    case OpRender:
    case OpBlit:
    case OpCompute: {
        const auto &begin = begins_[operation.payload];
        c.obj = begin.descriptor;
        c.x = begin.pass;
        c.a = begin.dispatchType;
        break;
    }
    case OpDraw:
    case OpDrawIndexed:
    case OpDrawIndirect:
    case OpDrawIndexedIndirect:
    case OpExecuteCommands:
    case OpDrawPatches:
    case OpDrawPatchesIndirect: {
        const auto &draw = draws_[operation.payload];
        c.stage = draw.primitive;
        c.a = c.op == OpDraw ? draw.first : draw.count;
        c.b = c.op == OpDraw ? draw.count : draw.indexType;
        c.c = c.op == OpDraw ? uint64_t(draw.instances) << 32 | draw.baseInstance : draw.indexOffset;
        c.obj = draw.indices;
        c.x = operation.payload;
        break;
    }
    case OpDispatch: {
        const auto &dispatch = dispatches_[operation.payload];
        c.a = dispatch.surfaceSlots;
        c.index = uint16_t((dispatch.perThread ? 1u : 0u) | (dispatch.maskEdge ? 2u : 0u));
        c.obj2 = const_cast<void *>(dispatch.kernel);
        c.x = operation.payload;
        break;
    }
    case OpSignalEvent:
    case OpWaitEvent: {
        const auto &event = events_[operation.payload];
        c.obj = event.event;
        c.c = event.value;
        c.a = event.timeout;
        break;
    }
    case OpCopyTexture:
    case OpCopyBuffer:
    case OpCopyBufferToTexture:
    case OpCopyTextureToBuffer:
    case OpFillBuffer:
    case OpFillTexture:
    case OpMipmaps:
    case OpResetCommands:
    case OpCopyCommands: {
        const auto &transfer = transfers_[operation.payload];
        c.obj = transfer.source;
        c.obj2 = transfer.destination;
        c.c = transfer.offset;
        c.x = transfer.parameters;
        c.a = transfer.aspect;
        break;
    }
    case OpEnd:
        break;
    default: {
        const auto &control = controls_[operation.payload];
        c.obj = control.object;
        c.c = control.value;
        c.a = control.scope;
        c.b = control.after;
        c.stage = control.stage;
        break;
    }
    }
    return c;
}

size_t SwitchMetalCommandPlan::storageBytes() const
{
    size_t snapshots = raster.storageBytes() + kernel.storageBytes();
    for (const auto &state : buffers)
        snapshots += state.storageBytes();
    for (const auto &state : textures)
        snapshots += state.storageBytes();
    snapshots += kernelTextures.storageBytes();
    for (const auto &state : samplers)
        snapshots += state.storageBytes();
    snapshots += renderStates.capacity() * sizeof(gm20b::RenderStateRef) +
                 kernelStates.capacity() * sizeof(gm20b::KernelStateRef);
    return snapshots + operations_.capacity() * sizeof(SwitchMetalPlanOperation) +
           draws_.capacity() * sizeof(SwitchMetalPlanDraw) + dispatches_.capacity() * sizeof(SwitchMetalPlanDispatch) +
           patches_.capacity() * sizeof(SwitchMetalPlanPatches) +
           transfers_.capacity() * sizeof(SwitchMetalPlanTransfer) +
           controls_.capacity() * sizeof(SwitchMetalPlanControl) + begins_.capacity() * sizeof(SwitchMetalPlanBegin) +
           events_.capacity() * sizeof(SwitchMetalPlanEvent) + uses_.capacity() * sizeof(gm20b::ResourceUse) +
           useSpans_.capacity() * sizeof(UseSpan) + rasterGroups_.capacity() * sizeof(SwitchMetalPlanRasterGroup) +
           rangeStorageBytes() +
           (mergeUses_.capacity() + buildUses_.capacity() + recordUses_.capacity()) * sizeof(gm20b::ResourceUse);
}

void SwitchMetalCommandPlan::clear()
{
    operations_.clear();
    begins_.clear();
    draws_.clear();
    rasterGroups_.clear();
    lastRasterGroup_ = gm20b::kNoSnapshot;
    dispatches_.clear();
    patches_.clear();
    transfers_.clear();
    controls_.clear();
    events_.clear();
    uses_.clear();
    useSpans_.clear();
    renderStates.clear();
    kernelStates.clear();
    viewArrays.clear();
    for (auto &state : buffers)
        state.clear();
    for (auto &state : textures)
        state.clear();
    kernelTextures.clear();
    for (auto &state : samplers)
        state.clear();
    raster.clear();
    kernel.clear();
    renderGeneration_ = kernelGeneration_ = stateEpoch_ = eligibilityGeneration_ = 0;
    savedRender_ = savedKernel_ = UINT64_MAX;
    resourceRevision_[0] = resourceRevision_[1] = 0;
    savedResources_[0] = savedResources_[1] = UINT64_MAX;
    resourceUses_[0] = resourceUses_[1] = 0;
    forgetRecentRenderUses();
    forgetRecentKernelUses();
    currentRender_ = currentKernel_ = gm20b::kNoSnapshot;
    currentRenderRef_ = {};
    currentKernelRef_ = {};
    touchedTables_ = 0;
    renderDirty_ = kRenderAllDirty;
    kernelDirty_ = kKernelAllDirty;
    savedKernelUses_ = false;
    currentScissor_ = {};
    currentScissorMode_ = 0;
    encoder_ = OpEnd;
    recordingError_ = SwitchMetalPlanError::None;
    hasOutsideEncoder_ = false;
    encoderBegin_ = 0;
    encoderBeginPayload_ = 0;
    rangeCount_ = 0;
    rangeIndex_.clear();
    resourceFacts_.clear();
    if (!++factsEpoch_) {
        std::fill(slotFactsEpoch_.begin(), slotFactsEpoch_.end(), 0u);
        factsEpoch_ = 1;
    }
    nextUseStampEpoch();
    nextEncoderUseEpoch();
    recentDrawUses_.fill({});
    recentDrawUseAt_ = 0;
    admittedKernels_.fill({});
    admittedKernelAt_ = 0;
    maxAdmittedTextures_ = 0;
    hasAdmittedKernel_ = false;
}

void SwitchMetalCommandPlan::swapClean(SwitchMetalCommandPlan &other) noexcept
{
    operations_.swap(other.operations_);
    begins_.swap(other.begins_);
    draws_.swap(other.draws_);
    rasterGroups_.swap(other.rasterGroups_);
    dispatches_.swap(other.dispatches_);
    patches_.swap(other.patches_);
    transfers_.swap(other.transfers_);
    controls_.swap(other.controls_);
    events_.swap(other.events_);
    uses_.swap(other.uses_);
    useSpans_.swap(other.useSpans_);
    ranges_.swap(other.ranges_);
    rangeIndex_.swap(other.rangeIndex_);
    resourceFacts_.swap(other.resourceFacts_);
    slotFacts_.swap(other.slotFacts_);
    slotFactsEpoch_.swap(other.slotFactsEpoch_);
    std::swap(factsEpoch_, other.factsEpoch_);
    spanMarks_.swap(other.spanMarks_);
    std::swap(spanStamp_, other.spanStamp_);
    useStamps_.swap(other.useStamps_);
    std::swap(useStampEpoch_, other.useStampEpoch_);
    encoderUseStamps_.swap(other.encoderUseStamps_);
    std::swap(encoderUseEpoch_, other.encoderUseEpoch_);
    if (!slotOf_)
        slotOf_ = other.slotOf_;
    else if (!other.slotOf_)
        other.slotOf_ = slotOf_;
    mergedPipelines_.swap(other.mergedPipelines_);
    mergedVariants_.swap(other.mergedVariants_);
    mergedComputes_.swap(other.mergedComputes_);
    usePositions_.swap(other.usePositions_);
    mergeUses_.swap(other.mergeUses_);
    buildUses_.swap(other.buildUses_);
    recordUses_.swap(other.recordUses_);
    for (size_t i = 0; i < 3; ++i)
        buffers[i].swapClean(other.buffers[i]);
    for (size_t i = 0; i < 2; ++i)
        textures[i].swapClean(other.textures[i]);
    kernelTextures.swapClean(other.kernelTextures);
    for (size_t i = 0; i < 3; ++i)
        samplers[i].swapClean(other.samplers[i]);
    raster.swapClean(other.raster);
    kernel.swapClean(other.kernel);
    renderStates.swap(other.renderStates);
    kernelStates.swap(other.kernelStates);
    viewArrays.swap(other.viewArrays);
}

void SwitchMetalCommandPlan::forgetRecentRenderUses()
{
    recentRenderKeys_.fill({UINT64_MAX, 0});
    recentRenderUses_.fill(0);
    recentRenderAt_ = 0;
}

void SwitchMetalCommandPlan::forgetRecentKernelUses()
{
    recentKernelKeys_.fill({UINT64_MAX, 0});
    recentKernelUses_.fill(0);
    recentKernelAt_ = 0;
    maxRecentKernelRev_ = 0;
    hasRecentKernelUse_ = false;
}
