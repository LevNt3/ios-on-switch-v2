// SPDX-License-Identifier: MIT
#pragma once
#include "dispatch_regions.h"
#include "grow_list.h"
#include "TegraGM20BMetalArguments.h"
#include "pointer_map.h"
#include "semantic_state.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <unordered_map>
#include <utility>
#include <tuple>

struct SwitchMetalPlanEvent {
    size_t position = 0;
    void *event = nullptr;
    uint64_t value = 0;
    uint32_t timeout = 0;
    bool signal = false;
};

struct SwitchMetalPlanBegin {
    void *descriptor = nullptr;
    uint32_t pass = 0;
    uint32_t dispatchType = 0;
    size_t end = 0;
    uint32_t rasterBegin = 0, rasterCount = 0;
    uint32_t range = gm20b::kNoSnapshot;  // its own prepared range (SwitchMetalCommandPlan::rangeIndex_), once it ended
    uint32_t unfinalDraws = 0;
    uint32_t singleUseSpan = 0;
    uint32_t usesBegin = 0, usesCount = 0;
    bool usesContiguous = false;
    bool hasUpgradedUse = false;
    bool multiUseSpan = false;
    bool hasWaitFence = false;
    bool hasNonDraw = false;
    bool hasZeroDraw = false;
    bool hasPendingCompute = false;
    bool hasNonDispatch = false;
    bool hasSurfaceSlots = false;
};

struct SwitchMetalPlanRasterGroup {
    uint32_t state = 0, draws = 0;
    uint32_t maxScissorPixels = 0;
    bool scissorBounded = false;
};

struct SwitchMetalPlanDraw {
    uint32_t state = 0;
    uint32_t first = 0, count = 0, instances = 1, baseInstance = 0;
    int32_t baseVertex = 0;
    void *indices = nullptr;
    uint64_t indexOffset = 0;
    void *arguments = nullptr;
    uint64_t argumentOffset = 0;
    uint8_t primitive = 0, indexType = 0;
    uint32_t patches = gm20b::kNoSnapshot;  // a patch draw's SwitchMetalPlanPatches
};

// A patch draw's (OpDrawPatches, OpDrawPatchesIndirect): the encoder's factor buffer, offset, instance stride and scale, its
// control points, and its control-point index buffer (its patch index buffer is the draw's `indices`)
struct SwitchMetalPlanPatches {
    void *factors = nullptr, *pointIndices = nullptr;
    uint64_t factorOffset = 0, pointIndexOffset = 0;
    uint32_t factorStride = 0, controlPoints = 0;
    float scale = 1;
};

struct SwitchMetalPlanDispatch {
    uint32_t state = 0;
    uint32_t surfaceSlots = 0;
    const void *kernel = nullptr;
    void *pending = nullptr;
    size_t encoderBegin = 0;
    std::array<uint64_t, 3> grid{}, groups{};
    std::array<uint32_t, 3> threads{};
    std::array<uint32_t, 6> stageIn{};  // setStageInRegion:'s origin and size
    // dispatchThreadgroupsWithIndirectBuffer:'s buffer (null: a grid of the CPU's) and setStageInRegionWithIndirectBuffer:'s
    // (null: stageIn), each an SwitchMetalBuffer, and their offsets
    void *arguments = nullptr, *stageInBuffer = nullptr;
    uint64_t argumentsOffset = 0, stageInOffset = 0;
    bool perThread = false;
    bool maskEdge = false;
    gm20b::ComputeDispatch regions;
};

struct SwitchMetalPlanTransfer {
    void *source = nullptr, *destination = nullptr;
    uint64_t offset = 0, length = 0, parameters = 0;
    uint32_t aspect = 0;
    uint8_t value = 0;
};

struct SwitchMetalPlanControl {
    void *object = nullptr;
    uint64_t value = 0;
    uint32_t scope = 0, before = 0, after = 0;
    uint32_t compute = gm20b::kNoSnapshot;
    uint8_t stage = 0;
};

struct SwitchMetalPlanOperation {
    Op op = OpEnd;
    uint32_t payload = 0;
    uint32_t uses = 0;
};

enum class SwitchMetalPlanError : uint8_t {
    None,
    NestedEncoder,
    EventInsideEncoder,
    UnclosedEncoder,
    CommandAfterEnd,
    // a command recorded on an encoder that had ended once other work began (an encoder of another kind, an event),
    // which an M4 Max with validation off crashes on
    CommandAfterOtherWork
};

enum class SwitchMetalResourceKind : uint8_t {
    Other,
    Buffer,
    Texture,
    Sampler,
    Heap,
    Count
};

struct SwitchMetalResourceFacts {
    enum Role : uint8_t {
        Converted = 1
    };

    void *cpuBuffer = nullptr;
    SwitchMetalResourceKind kind = SwitchMetalResourceKind::Other;
    uint8_t roles = 0;
    void *surfaceWrites =
        nullptr;  // a texture over a surface: the surface's write count (TegraGM20BMetalSurfaceWrites.mm)
};

struct SwitchMetalRangeResource {
    void *object = nullptr;
    SwitchMetalResourceFacts facts;
    uint8_t access = 0;
};

class SwitchMetalCommandPlan {
    struct UseSpan {
        uint32_t begin = 0, count = 0;
    };

    gm20b::GrowList<SwitchMetalPlanOperation> operations_;
    gm20b::GrowList<SwitchMetalPlanBegin> begins_;
    gm20b::GrowList<SwitchMetalPlanDraw> draws_;
    gm20b::GrowList<SwitchMetalPlanRasterGroup> rasterGroups_;
    uint32_t lastRasterGroup_ = gm20b::kNoSnapshot;
    gm20b::GrowList<SwitchMetalPlanDispatch> dispatches_;
    gm20b::GrowList<SwitchMetalPlanPatches> patches_;
    gm20b::GrowList<SwitchMetalPlanTransfer> transfers_;
    gm20b::GrowList<SwitchMetalPlanControl> controls_;
    gm20b::GrowList<SwitchMetalPlanEvent> events_;
    gm20b::GrowList<gm20b::ResourceUse> uses_;
    // [0] the empty span, which the first saveUses makes: a constructed plan allocates nothing (a command buffer's
    // own is replaced by the recording pool's)
    gm20b::GrowList<UseSpan> useSpans_;
    uint64_t renderGeneration_ = 0, kernelGeneration_ = 0, stateEpoch_ = 0;
    uint64_t eligibilityGeneration_ = 0;
    uint64_t savedRender_ = UINT64_MAX, savedKernel_ = UINT64_MAX;
    uint64_t resourceRevision_[2]{}, savedResources_[2]{UINT64_MAX, UINT64_MAX};
    uint32_t resourceUses_[2]{};

    enum TableBit : uint16_t {
        kTabBuf0 = 1u << 0,
        kTabBuf1 = 1u << 1,
        kTabTex0 = 1u << 2,
        kTabTex1 = 1u << 3,
        kTabSamp0 = 1u << 4,
        kTabSamp1 = 1u << 5,
        kTabRaster = 1u << 6,
        kTabBuf2 = 1u << 7,
        kTabKTex = 1u << 8,
        kTabSamp2 = 1u << 9,
        kTabKernel = 1u << 10,
    };

    static constexpr uint8_t kRenderAllDirty = 0x7Fu;
    static constexpr uint8_t kKernelAllDirty = 0x0Fu;

    uint32_t currentRender_ = gm20b::kNoSnapshot, currentKernel_ = gm20b::kNoSnapshot;
    gm20b::RenderStateRef currentRenderRef_{};
    gm20b::KernelStateRef currentKernelRef_{};
    uint16_t touchedTables_ = 0;
    uint8_t renderDirty_ = kRenderAllDirty;
    uint8_t kernelDirty_ = kKernelAllDirty;
    bool savedKernelUses_ = false;
    std::array<uint16_t, 4> currentScissor_{};
    uint8_t currentScissorMode_ = 0;
    Op encoder_ = OpEnd;
    SwitchMetalPlanError recordingError_ = SwitchMetalPlanError::None;
    bool hasOutsideEncoder_ = false;
    size_t encoderBegin_ = 0;
    uint32_t encoderBeginPayload_ = 0;

    struct Range {
        size_t from = 0, to = 0;
        uint32_t uses = 0;
        uint8_t roles = 0;
        std::vector<void *> pipelines, variants;
        std::vector<size_t> computes;
        std::vector<SwitchMetalRangeResource> resources;
        std::array<uint32_t, size_t(SwitchMetalResourceKind::Count) + 1> first{};
    };

    // the ranges prepared, the first rangeCount_ of them live: a cleared plan keeps them, their lists' capacity too, for
    // the next command buffer's
    std::deque<Range> ranges_;
    size_t rangeCount_ = 0;
    // the live ranges, which a reader of the tape finds by their encoder's begin (SwitchMetalPlanBegin::range) while the writer
    // prepares more
    gm20b::GrowList<const Range *> rangeIndex_;
    gm20b::PointerMap<SwitchMetalResourceFacts> resourceFacts_;
    std::vector<SwitchMetalResourceFacts> slotFacts_;
    std::vector<uint32_t> slotFactsEpoch_;
    uint32_t factsEpoch_ = 1;
    // prepareRange's and saveUses' working lists, kept from one call to the next
    std::vector<uint32_t> spanMarks_;
    uint32_t spanStamp_ = 0;

    struct UseStamp {
        uint32_t epoch = 0;
        uint32_t index = 0;
    };

    struct EncoderUseStamp {
        uint32_t epoch = 0;
        uint8_t access = 0;
    };

    std::vector<UseStamp> useStamps_;
    uint32_t useStampEpoch_ = 1;
    std::vector<EncoderUseStamp> encoderUseStamps_;
    uint32_t encoderUseEpoch_ = 1;
    uint32_t (*slotOf_)(void *) = nullptr;
    std::vector<void *> mergedPipelines_, mergedVariants_;
    std::vector<size_t> mergedComputes_;
    gm20b::PointerMap<uint32_t> usePositions_;

    static inline void noteUseSpan(SwitchMetalPlanBegin &enc, uint32_t span)
    {
        if (!span)
            return;
        if (!enc.singleUseSpan)
            enc.singleUseSpan = span;
        else if (enc.singleUseSpan != span)
            enc.multiUseSpan = true;
    }

    UseSpan useSpan(uint32_t index) const
    {
        return index ? useSpans_[index] : UseSpan{};
    }

    // The writer's (or the one thread that has the plan after its commit)
    UseSpan ownSpan(uint32_t index) const
    {
        return index ? useSpans_.own(index) : UseSpan{};
    }

    const Range *findRange(size_t from, size_t to) const;
    const Range &rangeAt(size_t from, size_t to) const;
    void classifyRange(Range &range);
    size_t rangeStorageBytes() const;
    void appendDedupedUse(gm20b::ResourceUse use, uint32_t begin, bool &usedMap, uint32_t &unstamped);
    void nextUseStampEpoch();
    void nextEncoderUseEpoch();

    struct DrawUseKey {
        uint32_t base = gm20b::kNoSnapshot;
        void *indices = nullptr;
        void *arguments = nullptr;
        uint32_t span = 0;
    };

    static constexpr uint32_t kRecentDrawUses = 4;
    std::array<DrawUseKey, kRecentDrawUses> recentDrawUses_{};
    uint32_t recentDrawUseAt_ = 0;
    using ResourceKey = std::pair<uint64_t, uintptr_t>;
    static constexpr uint32_t kRecentKernelUses = 4;
    std::array<ResourceKey, kRecentKernelUses> recentKernelKeys_{
        {{UINT64_MAX, 0}, {UINT64_MAX, 0}, {UINT64_MAX, 0}, {UINT64_MAX, 0}}};
    std::array<uint32_t, kRecentKernelUses> recentKernelUses_{};
    uint32_t recentKernelAt_ = 0;
    uint64_t maxRecentKernelRev_ = 0;
    bool hasRecentKernelUse_ = false;

    struct AdmittedKernel {
        const void *kernels = nullptr;
        uint32_t textures = gm20b::kNoSnapshot;
        uint32_t samplers = gm20b::kNoSnapshot;
        uint32_t shadowSlots = 0;
    };

    static constexpr uint32_t kRecentAdmittedKernels = 4;
    std::array<AdmittedKernel, kRecentAdmittedKernels> admittedKernels_{};
    uint32_t admittedKernelAt_ = 0;
    uint32_t maxAdmittedTextures_ = 0;
    bool hasAdmittedKernel_ = false;
    // the use lists merged or built before saveUses takes them, and the recording's own (recordUses), kept from one
    // command buffer to the next
    std::vector<gm20b::ResourceUse> mergeUses_, buildUses_, recordUses_;
    // The render use lists resolved last, by resource revision and pipeline: a revision moves with every bind of
    // another resource, so only draws close together share one (a state switched back to over the same resources)
    static constexpr uint32_t kRecentRenderUses = 4;
    std::array<ResourceKey, kRecentRenderUses> recentRenderKeys_{
        {{UINT64_MAX, 0}, {UINT64_MAX, 0}, {UINT64_MAX, 0}, {UINT64_MAX, 0}}};
    std::array<uint32_t, kRecentRenderUses> recentRenderUses_{};
    uint32_t recentRenderAt_ = 0;
    uint32_t drawUses(uint32_t base, void *indices, void *arguments);
    uint32_t captureRender(bool bindingUses = true);
    void forgetRecentRenderUses();
    void forgetRecentKernelUses();
    uint32_t captureKernel(bool bindingUses = true);
    uint32_t saveUses(const gm20b::ResourceUse *uses, size_t count);
    uint32_t saveUses(const std::vector<gm20b::ResourceUse> &uses);
    void applyRenderUses(uint32_t state, uint32_t span);
    void recordDrawRasterGroup(SwitchMetalPlanBegin &enc, const gm20b::RenderStateRef &stateRef, bool captured);
    bool setter(const Cmd &c, const uint64_t *extra);

    template <typename Apply> void updateRaster(uint32_t bit, Apply &&apply)
    {
        const bool changed = raster.update([&](gm20b::RasterState &state) {
            bool diff = apply(state);
            diff |= !(state.set & bit);
            state.set |= bit;
            return diff;
        });
        if (changed) {
            touchedTables_ |= kTabRaster;
            renderDirty_ |= uint8_t(kTabRaster);
            ++renderGeneration_;
        }
    }

    void resetEncoderTables()
    {
        const uint16_t touched = touchedTables_;
        if (!touched)
            return;
        if (touched & kTabBuf0)
            buffers[0].resetCurrent();
        if (touched & kTabBuf1)
            buffers[1].resetCurrent();
        if (touched & kTabTex0)
            textures[0].resetCurrent();
        if (touched & kTabTex1)
            textures[1].resetCurrent();
        if (touched & kTabSamp0)
            samplers[0].resetCurrent();
        if (touched & kTabSamp1)
            samplers[1].resetCurrent();
        if (touched & kTabRaster)
            raster.resetCurrent();
        if (touched & kTabBuf2)
            buffers[2].resetCurrent();
        if (touched & kTabKTex)
            kernelTextures.resetCurrent();
        if (touched & kTabSamp2)
            samplers[2].resetCurrent();
        if (touched & kTabKernel)
            kernel.resetCurrent();
        renderDirty_ |= uint8_t(touched & kRenderAllDirty);
        kernelDirty_ |= uint8_t((touched >> 7) & kKernelAllDirty);
        touchedTables_ = 0;
    }

public:
    static bool isEncoderBegin(Op op)
    {
        return op == OpRender || op == OpCompute || op == OpBlit;
    }

    gm20b::BufferSnapshots buffers[3];
    gm20b::TextureSnapshots textures[2];  // vertex, fragment
    gm20b::KernelTextureSnapshots kernelTextures;
    gm20b::SamplerSnapshots samplers[3];
    gm20b::StateSnapshots<gm20b::RasterState> raster;
    gm20b::StateSnapshots<gm20b::KernelState> kernel;
    gm20b::GrowList<gm20b::RenderStateRef> renderStates;
    gm20b::GrowList<gm20b::KernelStateRef> kernelStates;
    gm20b::GrowList<uint64_t> viewArrays;  // gm20b::RasterState's viewport and scissor arrays

    // `extraWords`: how many words `extra` holds (a dispatch's indirect words are read only where its record has them).
    // `resolvesUses`: a draw's caller resolves its uses (resolveRenderUses) right after, so its state's uses of every
    // bound resource are not listed
    bool record(const Cmd &c, const uint64_t *extra, size_t extraWords = 0, bool resolvesUses = false);
    void recordDraw(uint8_t primitive, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance,
                    bool resolvesUses, bool emptyUses = false);
    void recordDrawIndexed(uint8_t primitive, uint32_t count, uint8_t indexType, void *indices, uint64_t indexOffset,
                           uint32_t instances, int32_t baseVertex, uint32_t baseInstance, bool resolvesUses);
    void recordComputeBegin(uint32_t dispatchType);
    void recordDispatch(const std::array<uint64_t, 3> &grid, const std::array<uint64_t, 3> &groups,
                        const std::array<uint32_t, 3> &threads, const std::array<uint32_t, 6> &stageIn, void *arguments,
                        uint64_t argumentsOffset, void *stageInBuffer, uint64_t stageInOffset, bool perThread,
                        bool maskEdge, const gm20b::ComputeDispatch &regions, void *pending, const void *kernel);

    // A binding or raster command (record's setters, one that takes no operation), as record takes it
    void bind(const Cmd &c, const uint64_t *extra)
    {
        setter(c, extra);
    }

    template <uint32_t kStage>
    void bindBytesFast(uint32_t slot, uint32_t chunk, uint32_t offset, uint32_t length, uint32_t shadow, bool wasBuffer)
    {
        static_assert(kStage < 2, "render buffer stage");
        buffers[kStage].setSlotFast(slot, [&](gm20b::BufferBinding &dst) {
            dst.offset = offset;
            dst.chunk = chunk;
            dst.shadow = shadow;
            dst.length = length;
            dst.stride = gm20b::kStaticStride;
            dst.source = gm20b::BufferBinding::Source::Bytes;
        });
        constexpr uint16_t kBit = kStage == 0 ? kTabBuf0 : kTabBuf1;
        touchedTables_ |= kBit;
        renderDirty_ |= uint8_t(kBit);
        if (__builtin_expect(wasBuffer, 0))
            ++resourceRevision_[0];
        ++renderGeneration_;
        ++eligibilityGeneration_;
    }

    void bindBytes(uint32_t stage, uint32_t slot, uint32_t chunk, uint32_t offset, uint32_t length, uint32_t shadow)
    {
        if (stage >= 2 || slot >= 31)
            return;
        bool resourcesChanged = false;
        buffers[stage].setSlotFast(slot, [&](gm20b::BufferBinding &dst) {
            resourcesChanged = dst.source == gm20b::BufferBinding::Source::Buffer && dst.object != nullptr;
            dst.offset = offset;
            dst.chunk = chunk;
            dst.shadow = shadow;
            dst.length = length;
            dst.stride = gm20b::kStaticStride;
            dst.source = gm20b::BufferBinding::Source::Bytes;
        });
        const uint16_t bit = stage == 0 ? kTabBuf0 : kTabBuf1;
        touchedTables_ |= bit;
        renderDirty_ |= uint8_t(bit);
        if (resourcesChanged)
            ++resourceRevision_[0];
        ++renderGeneration_;
        ++eligibilityGeneration_;
    }

    void bindBuffer(uint32_t stage, uint32_t slot, void *object, uint64_t offset)
    {
        if (stage >= 2 || slot >= 31)
            return;
        bool resourcesChanged = false;
        const bool changed = buffers[stage].update(slot, [&](auto &bindings) {
            gm20b::BufferBinding value;
            value.source = gm20b::BufferBinding::Source::Buffer;
            value.object = object;
            value.offset = offset;
            value.length = 0;
            value.stride = gm20b::kStaticStride;
            void *prev =
                bindings[slot].source == gm20b::BufferBinding::Source::Buffer ? bindings[slot].object : nullptr;
            resourcesChanged = prev != object;
            return gm20b::assignState(bindings[slot], value);
        });
        if (changed) {
            const uint16_t bit = stage == 0 ? kTabBuf0 : kTabBuf1;
            touchedTables_ |= bit;
            renderDirty_ |= uint8_t(bit);
            if (resourcesChanged)
                ++resourceRevision_[0];
            ++renderGeneration_;
            ++eligibilityGeneration_;
        }
    }

    void bindBufferOffset(uint32_t stage, uint32_t slot, uint64_t offset)
    {
        if (stage >= 2 || slot >= 31)
            return;
        const bool changed = buffers[stage].update(slot, [&](auto &bindings) {
            auto &cur = bindings[slot];
            if (cur.source == gm20b::BufferBinding::Source::Buffer ||
                cur.source == gm20b::BufferBinding::Source::Offset) {
                bool diff = gm20b::assignState(cur.offset, offset);
                diff |= gm20b::assignState(cur.stride, gm20b::kStaticStride);
                return diff;
            }
            cur.source = gm20b::BufferBinding::Source::Offset;
            cur.object = nullptr;
            cur.offset = offset;
            cur.length = 0;
            cur.stride = gm20b::kStaticStride;
            return true;
        });
        if (changed) {
            const uint16_t bit = stage == 0 ? kTabBuf0 : kTabBuf1;
            touchedTables_ |= bit;
            renderDirty_ |= uint8_t(bit);
            ++renderGeneration_;
            ++eligibilityGeneration_;
        }
    }

    void bindPipeline(void *pipeline, void *nativePipeline)
    {
        const bool changed = raster.update([&](gm20b::RasterState &state) {
            using R = gm20b::RasterState;
            bool diff = !(state.set & R::Pipeline);
            diff |= gm20b::assignState(state.pipeline, pipeline);
            diff |= gm20b::assignState(state.nativePipeline, nativePipeline);
            diff |= gm20b::assignState(state.nativeVariant, static_cast<void *>(nullptr));
            state.set |= R::Pipeline;
            return diff;
        });
        if (changed) {
            touchedTables_ |= kTabRaster;
            renderDirty_ |= uint8_t(kTabRaster);
            ++renderGeneration_;
            ++eligibilityGeneration_;
        }
    }

    void setSlotLookup(uint32_t (*lookup)(void *))
    {
        slotOf_ = lookup;
    }

    bool inRenderEncoder() const
    {
        return encoder_ == OpRender;
    }

    void recordRenderBegin(void *descriptor, uint32_t pass)
    {
        if (encoder_ != OpEnd && recordingError_ == SwitchMetalPlanError::None)
            recordingError_ = SwitchMetalPlanError::NestedEncoder;
        encoder_ = OpRender;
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
        *begin = SwitchMetalPlanBegin{descriptor, pass, 0};
        begin->rasterBegin = uint32_t(rasterGroups_.size());
        lastRasterGroup_ = gm20b::kNoSnapshot;
        operations_.push_back({OpRender, payload, 0});
    }

    void recordEnd()
    {
        if (encoder_ != OpEnd)
            begins_.own(encoderBeginPayload_).end = size() + 1;
        else
            hasOutsideEncoder_ = true;
        encoder_ = OpEnd;
        operations_.push_back({OpEnd, 0, 0});
    }

    void bindScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        if ((x | y | w | h) <= 0xFFFFu) {
            const std::array<uint16_t, 4> value{uint16_t(x), uint16_t(y), uint16_t(w), uint16_t(h)};
            if (currentScissorMode_ == 1 && currentScissor_ == value)
                return;
            if (__builtin_expect(currentScissorMode_ == 2, 0)) {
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
            ++renderGeneration_;
            return;
        }
        const bool changed = raster.update([&](gm20b::RasterState &state) {
            const std::array<uint32_t, 4> value{x, y, w, h};
            bool diff = !(state.set & gm20b::RasterState::Scissor);
            diff |= gm20b::assignState(state.scissor, value);
            diff |= gm20b::assignState(state.scissors, uint16_t(1));
            diff |= gm20b::assignState(state.scissorsAt, uint32_t(0));
            state.set |= gm20b::RasterState::Scissor;
            return diff;
        });
        currentScissorMode_ = 2;
        if (changed) {
            touchedTables_ |= kTabRaster;
            renderDirty_ |= uint8_t(kTabRaster);
            ++renderGeneration_;
        }
    }

    void bindViewport(double originX, double originY, double width, double height, double znear, double zfar)
    {
        const double d[6] = {originX, originY, width, height, znear, zfar};
        std::array<uint64_t, 6> value;
        memcpy(value.data(), d, sizeof value);
        updateRaster(gm20b::RasterState::Viewport, [&](gm20b::RasterState &state) {
            bool diff = gm20b::assignState(state.viewport, value);
            diff |= gm20b::assignState(state.viewports, uint16_t(1));
            diff |= gm20b::assignState(state.viewportsAt, uint32_t(0));
            return diff;
        });
    }

    void bindCull(uint32_t mode)
    {
        updateRaster(gm20b::RasterState::Cull, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.cull, mode);
        });
    }

    void bindWinding(uint32_t winding)
    {
        updateRaster(gm20b::RasterState::Winding, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.winding, winding);
        });
    }

    void bindFillMode(uint32_t mode)
    {
        updateRaster(gm20b::RasterState::Fill, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.fill, mode);
        });
    }

    void bindDepthClip(uint32_t mode)
    {
        updateRaster(gm20b::RasterState::DepthClip, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.depthClip, mode);
        });
    }

    void bindBlendColor(float r, float g, float b, float a)
    {
        const float f[4] = {r, g, b, a};
        std::array<uint32_t, 4> value;
        memcpy(value.data(), f, sizeof value);
        updateRaster(gm20b::RasterState::Blend, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.blend, value);
        });
    }

    void bindStencilRef(uint32_t front, uint32_t back)
    {
        updateRaster(gm20b::RasterState::Stencil, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.stencil, std::array<uint32_t, 2>{front, back});
        });
    }

    void bindDepthBias(float bias, float slope, float clamp)
    {
        const float f[3] = {bias, slope, clamp};
        std::array<uint32_t, 3> value;
        memcpy(value.data(), f, sizeof value);
        updateRaster(gm20b::RasterState::DepthBias, [&](gm20b::RasterState &state) {
            return gm20b::assignState(state.depthBias, value);
        });
    }

    void bindTexture(uint32_t stage, uint32_t slot, void *object)
    {
        if (stage >= 2)
            return;
        if (textures[stage].bind(slot, object)) {
            const uint16_t bit = stage == 0 ? kTabTex0 : kTabTex1;
            touchedTables_ |= bit;
            renderDirty_ |= uint8_t(bit);
            ++resourceRevision_[0];
            ++renderGeneration_;
            ++eligibilityGeneration_;
        }
    }

    void bindSampler(uint32_t stage, uint32_t slot, void *object)
    {
        if (stage >= 2)
            return;
        if (samplers[stage].bind(slot, object)) {
            const uint16_t bit = stage == 0 ? kTabSamp0 : kTabSamp1;
            touchedTables_ |= bit;
            renderDirty_ |= uint8_t(bit);
            ++resourceRevision_[0];
            ++renderGeneration_;
            ++eligibilityGeneration_;
        }
    }

    void bindKernelState(void *state)
    {
        if (kernel.update([&](gm20b::KernelState &s) {
                if (s.pipelineSet && s.pipeline == state)
                    return false;
                s.pipelineSet = true;
                s.pipeline = state;
                return true;
            })) {
            touchedTables_ |= kTabKernel;
            kernelDirty_ |= uint8_t(kTabKernel >> 7);
            ++kernelGeneration_;
        }
    }

    void bindKernelBuffer(uint32_t slot, void *object, uint64_t offset)
    {
        if (slot >= 31)
            return;
        bool resourcesChanged = false;
        const bool changed = buffers[2].update(slot, [&](auto &bindings) {
            gm20b::BufferBinding value;
            value.source = gm20b::BufferBinding::Source::Buffer;
            value.object = object;
            value.offset = offset;
            value.length = 0;
            value.stride = gm20b::kStaticStride;
            void *prev =
                bindings[slot].source == gm20b::BufferBinding::Source::Buffer ? bindings[slot].object : nullptr;
            resourcesChanged = prev != object;
            return gm20b::assignState(bindings[slot], value);
        });
        if (changed) {
            touchedTables_ |= kTabBuf2;
            kernelDirty_ |= uint8_t(kTabBuf2 >> 7);
            if (resourcesChanged)
                ++resourceRevision_[1];
            ++kernelGeneration_;
        }
    }

    void bindKernelTexture(uint32_t slot, void *object)
    {
        if (kernelTextures.bind(slot, object)) {
            touchedTables_ |= kTabKTex;
            kernelDirty_ |= uint8_t(kTabKTex >> 7);
            ++resourceRevision_[1];
            ++kernelGeneration_;
        }
    }

    void bindKernelSampler(uint32_t slot, void *object)
    {
        if (samplers[2].bind(slot, object)) {
            touchedTables_ |= kTabSamp2;
            kernelDirty_ |= uint8_t(kTabSamp2 >> 7);
            ++resourceRevision_[1];
            ++kernelGeneration_;
        }
    }

    bool lookupAdmittedKernel(const void *kernels, uint32_t textures, uint32_t samplers, uint32_t &shadowSlots) const
    {
        if (!hasAdmittedKernel_ || textures > maxAdmittedTextures_)
            return false;
        for (uint32_t i = 0, at = admittedKernelAt_; i < kRecentAdmittedKernels;
             ++i, at = (at + kRecentAdmittedKernels - 1) % kRecentAdmittedKernels) {
            const AdmittedKernel &e = admittedKernels_[at];
            if (e.kernels == kernels && e.textures == textures && e.samplers == samplers) {
                shadowSlots = e.shadowSlots;
                return true;
            }
        }
        return false;
    }

    void rememberAdmittedKernel(const void *kernels, uint32_t textures, uint32_t samplers, uint32_t shadowSlots)
    {
        admittedKernelAt_ = (admittedKernelAt_ + 1) % kRecentAdmittedKernels;
        admittedKernels_[admittedKernelAt_] = {kernels, textures, samplers, shadowSlots};
        if (!hasAdmittedKernel_ || textures > maxAdmittedTextures_)
            maxAdmittedTextures_ = textures;
        hasAdmittedKernel_ = true;
    }

    // `build` fills the list it is handed with the dispatch's uses, where the kernel and resource revision are new
    template <typename Build> void setKernelUses(size_t at, const void *nativeKernel, Build build)
    {
        auto &operation = operations_.own(at);
        const auto &state = kernelStates.own(dispatches_.own(operation.payload).state);
        const ResourceKey key{state.resourceRevision, reinterpret_cast<uintptr_t>(nativeKernel)};
        for (uint32_t i = 0, slot = recentKernelAt_; i < kRecentKernelUses;
             ++i, slot = (slot + kRecentKernelUses - 1) % kRecentKernelUses) {
            if (recentKernelKeys_[slot] == key) {
                const uint32_t span = recentKernelUses_[slot];
                operation.uses = span;
                if (encoder_ == OpCompute && at >= encoderBegin_) {
                    auto &enc = begins_.own(encoderBeginPayload_);
                    noteUseSpan(enc, span);
                    enc.usesContiguous = false;
                    enc.hasUpgradedUse = true;
                }
                return;
            }
        }
        buildUses_.clear();
        build(buildUses_);
        const uint32_t span = saveUses(buildUses_);
        recentKernelAt_ = (recentKernelAt_ + 1) % kRecentKernelUses;
        recentKernelKeys_[recentKernelAt_] = key;
        recentKernelUses_[recentKernelAt_] = span;
        if (!hasRecentKernelUse_ || state.resourceRevision > maxRecentKernelRev_)
            maxRecentKernelRev_ = state.resourceRevision;
        hasRecentKernelUse_ = true;
        operation.uses = span;
        if (encoder_ == OpCompute && at >= encoderBegin_) {
            auto &enc = begins_.own(encoderBeginPayload_);
            noteUseSpan(enc, span);
            enc.usesContiguous = false;
            enc.hasUpgradedUse = true;
        }
    }

    template <typename Build> void setKernelUsesDirect(size_t at, const void *nativeKernel, Build build)
    {
        auto &operation = operations_.own(at);
        const auto &state = kernelStates.own(dispatches_.own(operation.payload).state);
        const ResourceKey key{state.resourceRevision, reinterpret_cast<uintptr_t>(nativeKernel)};
        for (uint32_t i = 0, slot = recentKernelAt_; i < kRecentKernelUses;
             ++i, slot = (slot + kRecentKernelUses - 1) % kRecentKernelUses) {
            if (recentKernelKeys_[slot] == key) {
                const uint32_t span = recentKernelUses_[slot];
                operation.uses = span;
                if (encoder_ == OpCompute && at >= encoderBegin_) {
                    auto &enc = begins_.own(encoderBeginPayload_);
                    noteUseSpan(enc, span);
                    enc.usesContiguous = false;
                    enc.hasUpgradedUse = true;
                }
                return;
            }
        }
        nextUseStampEpoch();
        const uint32_t begin = static_cast<uint32_t>(uses_.size());
        bool usedMap = false;
        uint32_t unstamped = 0;
        build([&](void *object, uint8_t access, uint32_t slot) {
            appendDedupedUse({object, access, slot}, begin, usedMap, unstamped);
        });
        uint32_t span = 0;
        if (uses_.size() > begin) {
            if (useSpans_.empty())
                useSpans_.push_back({});
            span = static_cast<uint32_t>(useSpans_.size());
            useSpans_.push_back({begin, static_cast<uint32_t>(uses_.size()) - begin});
        }
        recentKernelAt_ = (recentKernelAt_ + 1) % kRecentKernelUses;
        recentKernelKeys_[recentKernelAt_] = key;
        recentKernelUses_[recentKernelAt_] = span;
        if (!hasRecentKernelUse_ || state.resourceRevision > maxRecentKernelRev_)
            maxRecentKernelRev_ = state.resourceRevision;
        hasRecentKernelUse_ = true;
        operation.uses = span;
        if (encoder_ == OpCompute && at >= encoderBegin_) {
            auto &enc = begins_.own(encoderBeginPayload_);
            noteUseSpan(enc, span);
            enc.usesContiguous = false;
            enc.hasUpgradedUse = true;
        }
    }

    bool reuseRecentKernelUses(size_t at, const void *nativeKernel)
    {
        auto &operation = operations_.own(at);
        const auto &state = kernelStates.own(dispatches_.own(operation.payload).state);
        if (!hasRecentKernelUse_ || state.resourceRevision > maxRecentKernelRev_)
            return false;
        const ResourceKey key{state.resourceRevision, reinterpret_cast<uintptr_t>(nativeKernel)};
        for (uint32_t i = 0, slot = recentKernelAt_; i < kRecentKernelUses;
             ++i, slot = (slot + kRecentKernelUses - 1) % kRecentKernelUses) {
            if (recentKernelKeys_[slot] == key) {
                const uint32_t span = recentKernelUses_[slot];
                operation.uses = span;
                if (__builtin_expect(encoder_ == OpCompute && at >= encoderBegin_, 1)) {
                    auto &enc = begins_.own(encoderBeginPayload_);
                    noteUseSpan(enc, span);
                    const bool withinContiguous =
                        enc.usesContiguous && !enc.hasUpgradedUse &&
                        (!span || useSpans_.own(span).begin >= enc.usesBegin);
                    if (!withinContiguous) {
                        if (enc.multiUseSpan)
                            enc.usesContiguous = false;
                        enc.hasUpgradedUse = true;
                    }
                }
                return true;
            }
        }
        return false;
    }

    void setSimpleKernelUses(size_t at, const void *nativeKernel, const gm20b::ResourceUse *items, size_t count)
    {
        auto &operation = operations_.own(at);
        const auto &state = kernelStates.own(dispatches_.own(operation.payload).state);
        const ResourceKey key{state.resourceRevision, reinterpret_cast<uintptr_t>(nativeKernel)};
        const uint32_t begin = static_cast<uint32_t>(uses_.size());
        for (size_t i = 0; i < count; ++i)
            uses_.push_back(items[i]);
        uint32_t span = 0;
        if (count) {
            if (useSpans_.empty())
                useSpans_.push_back({});
            span = static_cast<uint32_t>(useSpans_.size());
            useSpans_.push_back({begin, static_cast<uint32_t>(count)});
        }
        recentKernelAt_ = (recentKernelAt_ + 1) % kRecentKernelUses;
        recentKernelKeys_[recentKernelAt_] = key;
        recentKernelUses_[recentKernelAt_] = span;
        if (!hasRecentKernelUse_ || state.resourceRevision > maxRecentKernelRev_)
            maxRecentKernelRev_ = state.resourceRevision;
        hasRecentKernelUse_ = true;
        operation.uses = span;
        if (__builtin_expect(encoder_ == OpCompute && at >= encoderBegin_, 1)) {
            SwitchMetalPlanBegin &enc = begins_.own(encoderBeginPayload_);
            noteUseSpan(enc, span);
            if (count) {
                if (enc.usesCount == 0 && !enc.hasUpgradedUse) {
                    bool allStamped = true;
                    for (size_t i = 0; i < count; ++i) {
                        const uint32_t slot = items[i].slot;
                        if (!slot) {
                            allStamped = false;
                            break;
                        }
                        if (slot >= encoderUseStamps_.size())
                            encoderUseStamps_.resize(size_t(slot) + 64u);
                        encoderUseStamps_[slot] = {encoderUseEpoch_, items[i].access};
                    }
                    if (allStamped) {
                        enc.usesBegin = begin;
                        enc.usesCount = static_cast<uint32_t>(count);
                        enc.usesContiguous = true;
                    } else {
                        enc.hasUpgradedUse = true;
                    }
                } else if (enc.usesContiguous) {
                    for (size_t i = 0; i < count; ++i) {
                        const uint32_t slot = items[i].slot;
                        if (!slot || slot >= encoderUseStamps_.size()) {
                            enc.usesContiguous = false;
                            break;
                        }
                        const EncoderUseStamp &stamp = encoderUseStamps_[slot];
                        if (stamp.epoch != encoderUseEpoch_ || (stamp.access & items[i].access) != items[i].access) {
                            enc.usesContiguous = false;
                            break;
                        }
                    }
                }
            }
        }
    }

    // O(1) encoder-scoped draw use stamping: skips resources already recorded in this render encoder with superset
    // access, emitting only new or upgraded entries directly into `uses_`.
    template <typename Emit> void resolveRenderDrawUses(uint32_t state, Emit emit, uint32_t indexSlot = 0)
    {
        const uint32_t begin = static_cast<uint32_t>(uses_.size());
        bool allStamped = true;
        bool upgraded = false;
        const auto add = [&](void *object, uint8_t access, uint32_t slot) {
            if (!object)
                return;
            if (!slot && slotOf_)
                slot = slotOf_(object);
            if (slot) {
                if (slot >= encoderUseStamps_.size())
                    encoderUseStamps_.resize(size_t(slot) + 64u);
                EncoderUseStamp &stamp = encoderUseStamps_[slot];
                if (stamp.epoch == encoderUseEpoch_) {
                    if ((stamp.access & access) == access)
                        return;
                    stamp.access |= access;
                    upgraded = true;
                } else {
                    stamp = {encoderUseEpoch_, access};
                }
            } else {
                allStamped = false;
            }
            uses_.push_back({object, access, slot});
        };
        if (const uint32_t existing = operations_.back().uses) {
            const UseSpan old = ownSpan(existing);
            for (uint32_t i = 0; i < old.count; ++i) {
                const auto u = uses_.own(old.begin + i);
                add(u.object, u.access, u.slot);
            }
        }
        emit(add);
        const SwitchMetalPlanDraw &last = draws_.own(operations_.back().payload);
        if (last.indices)
            add(last.indices, gm20b::ResourceUse::Read, indexSlot);
        if (last.arguments)
            add(last.arguments, gm20b::ResourceUse::Read, 0u);
        const uint32_t added = static_cast<uint32_t>(uses_.size()) - begin;
        uint32_t span = 0;
        if (added) {
            if (useSpans_.empty())
                useSpans_.push_back({});
            span = static_cast<uint32_t>(useSpans_.size());
            useSpans_.push_back({begin, added});
        }
        auto &ref = renderStates.own(state);
        const bool wasUnfinal = !ref.usesFinal;
        ref.uses = span;
        ref.usesFinal = true;
        if (wasUnfinal && encoder_ == OpRender) {
            auto &enc = begins_.own(encoderBeginPayload_);
            if (enc.unfinalDraws)
                --enc.unfinalDraws;
        }
        const uint32_t prevUses = operations_.back().uses;
        operations_.back().uses = span;
        if (encoder_ == OpRender) {
            auto &enc = begins_.own(encoderBeginPayload_);
            if (prevUses && prevUses != span)
                enc.multiUseSpan = true;
            else
                noteUseSpan(enc, span);
            if (upgraded)
                enc.hasUpgradedUse = true;
            if (!allStamped) {
                enc.usesContiguous = false;
            } else if (added) {
                if (enc.usesContiguous && begin == enc.usesBegin + enc.usesCount) {
                    enc.usesCount += added;
                } else if (!enc.usesContiguous && !enc.usesCount && !enc.singleUseSpan) {
                    enc.usesBegin = begin;
                    enc.usesCount = added;
                    enc.usesContiguous = true;
                } else if (enc.usesContiguous) {
                    enc.usesContiguous = false;
                }
            }
        }
    }

    void stampSingleRenderPassUse(size_t at, void *object, uint8_t access, uint32_t slot)
    {
        if (!object)
            return;
        if (!slot && slotOf_)
            slot = slotOf_(object);
        const uint32_t begin = static_cast<uint32_t>(uses_.size());
        if (slot) {
            if (slot >= encoderUseStamps_.size())
                encoderUseStamps_.resize(size_t(slot) + 64u);
            encoderUseStamps_[slot] = {encoderUseEpoch_, access};
        }
        uses_.push_back({object, access, slot});
        if (useSpans_.empty())
            useSpans_.push_back({});
        const uint32_t span = static_cast<uint32_t>(useSpans_.size());
        useSpans_.push_back({begin, 1u});
        operations_.own(at).uses = span;
        auto &enc = begins_.own(operations_.own(at).payload);
        noteUseSpan(enc, span);
        if (slot) {
            enc.usesBegin = begin;
            enc.usesCount = 1u;
            enc.usesContiguous = true;
        }
    }

    void stampNewRenderPassUses(size_t at, const gm20b::ResourceUse *uses, size_t count)
    {
        if (!count)
            return;
        const uint32_t begin = static_cast<uint32_t>(uses_.size());
        bool allStamped = true;
        for (size_t i = 0; i < count; ++i) {
            const gm20b::ResourceUse &use = uses[i];
            if (!use.object)
                continue;
            const uint32_t slot = use.slot ? use.slot : (slotOf_ ? slotOf_(use.object) : 0u);
            if (slot) {
                if (slot >= encoderUseStamps_.size())
                    encoderUseStamps_.resize(size_t(slot) + 64u);
                EncoderUseStamp &stamp = encoderUseStamps_[slot];
                if (stamp.epoch == encoderUseEpoch_) {
                    stamp.access |= use.access;
                    for (uint32_t k = begin; k < uses_.size(); ++k)
                        if (uses_.own(k).slot == slot) {
                            uses_.own(k).access |= use.access;
                            break;
                        }
                    continue;
                }
                stamp = {encoderUseEpoch_, use.access};
                uses_.push_back({use.object, use.access, slot});
            } else {
                allStamped = false;
                uint32_t k = begin;
                while (k < uses_.size() && uses_.own(k).object != use.object)
                    ++k;
                if (k == uses_.size())
                    uses_.push_back(use);
                else
                    uses_.own(k).access |= use.access;
            }
        }
        const uint32_t added = static_cast<uint32_t>(uses_.size()) - begin;
        if (!added)
            return;
        if (useSpans_.empty())
            useSpans_.push_back({});
        const uint32_t span = static_cast<uint32_t>(useSpans_.size());
        useSpans_.push_back({begin, added});
        const uint32_t prev = operations_.own(at).uses;
        operations_.own(at).uses = span;
        if (operations_.own(at).op == OpRender) {
            auto &enc = begins_.own(operations_.own(at).payload);
            if (prev && prev != span) {
                enc.multiUseSpan = true;
                enc.usesContiguous = false;
            } else {
                noteUseSpan(enc, span);
                if (allStamped && !prev) {
                    enc.usesBegin = begin;
                    enc.usesCount = added;
                    enc.usesContiguous = true;
                }
            }
        }
    }

    void stampRenderPassUses(size_t at, const std::vector<gm20b::ResourceUse> &uses)
    {
        if (uses.empty())
            return;
        for (const auto &use : uses) {
            if (!use.object)
                continue;
            const uint32_t slot = use.slot ? use.slot : (slotOf_ ? slotOf_(use.object) : 0u);
            if (!slot)
                continue;
            if (slot >= encoderUseStamps_.size())
                encoderUseStamps_.resize(size_t(slot) + 64u);
            EncoderUseStamp &stamp = encoderUseStamps_[slot];
            if (stamp.epoch == encoderUseEpoch_)
                stamp.access |= use.access;
            else
                stamp = {encoderUseEpoch_, use.access};
        }
        addUses(at, uses);
    }

    // `build` fills the list it is handed with the draw's uses, where the pipeline and resource revision are new
    template <typename Build> void resolveRenderUses(uint32_t state, const void *nativePipeline, Build build)
    {
        const ResourceKey key{renderStates.own(state).resourceRevision, reinterpret_cast<uintptr_t>(nativePipeline)};
        for (uint32_t i = 0, at = recentRenderAt_; i < kRecentRenderUses;
             ++i, at = (at + kRecentRenderUses - 1) % kRecentRenderUses)
            if (recentRenderKeys_[at] == key)
                return applyRenderUses(state, recentRenderUses_[at]);
        buildUses_.clear();
        build(buildUses_);
        const uint32_t uses = saveUses(buildUses_);
        recentRenderAt_ = (recentRenderAt_ + 1) % kRecentRenderUses;
        recentRenderKeys_[recentRenderAt_] = key;
        recentRenderUses_[recentRenderAt_] = uses;
        applyRenderUses(state, uses);
    }

    // An empty list for the recording's uses of one command, its capacity the largest one's so far
    std::vector<gm20b::ResourceUse> &recordUses()
    {
        recordUses_.clear();
        return recordUses_;
    }

    // whether a draw recorded now captures a new render state (a binding or the raster state moved since the last)
    bool capturesRender() const
    {
        return savedRender_ != renderGeneration_;
    }

    size_t size() const
    {
        return operations_.size();
    }

    bool empty() const
    {
        return operations_.empty();
    }

    const SwitchMetalPlanOperation &operation(size_t at) const
    {
        return operations_[at];
    }

    const SwitchMetalPlanOperation &ownOperation(size_t at) const
    {
        return operations_.own(at);
    }

    SwitchMetalPlanError recordingError() const
    {
        return recordingError_ != SwitchMetalPlanError::None ? recordingError_
               : encoder_ != OpEnd                           ? SwitchMetalPlanError::UnclosedEncoder
                                                             : SwitchMetalPlanError::None;
    }

    bool hasOutsideEncoder() const
    {
        return hasOutsideEncoder_;
    }

    const SwitchMetalPlanBegin &begin(size_t at) const
    {
        return begins_[operations_[at].payload];
    }

    const SwitchMetalPlanBegin &ownBegin(size_t at) const
    {
        return begins_.own(operations_.own(at).payload);
    }

    const SwitchMetalPlanEvent &event(size_t at) const
    {
        return events_[operations_[at].payload];
    }

    const SwitchMetalPlanDraw &draw(size_t at) const
    {
        return draws_[operations_[at].payload];
    }

    const SwitchMetalPlanDraw &drawAt(uint32_t payload, bool own = false) const
    {
        return own ? draws_.own(payload) : draws_[payload];
    }

    // The writer's (as the draw is recorded)
    const SwitchMetalPlanDraw &ownDraw(size_t at)
    {
        return draws_.own(operations_.own(at).payload);
    }

    const SwitchMetalPlanPatches &patches(size_t at) const
    {
        return patches_[draw(at).patches];
    }

    template <typename F> void forEachRasterGroup(size_t begin, F visit, bool own = false) const
    {
        const auto &pass = own ? begins_.own(operations_.own(begin).payload) : begins_[operations_[begin].payload];
        if (!pass.rasterCount)
            return;
        const SwitchMetalPlanRasterGroup *groups = own ? rasterGroups_.ownData() : rasterGroups_.data();
        const gm20b::RasterState *states = raster.valuesData(own);
        for (uint32_t i = 0; i < pass.rasterCount; ++i) {
            const auto &group = groups[pass.rasterBegin + i];
            visit(states[group.state], group.draws);
        }
    }

    template <typename F> void forEachRasterGroupArea(size_t begin, F visit, bool own = false) const
    {
        const auto &pass = own ? begins_.own(operations_.own(begin).payload) : begins_[operations_[begin].payload];
        if (!pass.rasterCount)
            return;
        const SwitchMetalPlanRasterGroup *groups = own ? rasterGroups_.ownData() : rasterGroups_.data();
        const gm20b::RasterState *states = raster.valuesData(own);
        for (uint32_t i = 0; i < pass.rasterCount; ++i) {
            const auto &group = groups[pass.rasterBegin + i];
            visit(states[group.state], group.draws, group.scissorBounded, group.maxScissorPixels);
        }
    }

    const SwitchMetalPlanDispatch &dispatch(size_t at) const
    {
        return dispatches_[operations_[at].payload];
    }

    const SwitchMetalPlanDispatch &ownDispatch(size_t at) const
    {
        return dispatches_.own(operations_.own(at).payload);
    }

    void resolveDispatch(size_t at, const void *kernel, uint32_t surfaceSlots)
    {
        auto &dispatch = dispatches_.own(operations_.own(at).payload);
        dispatch.kernel = kernel;
        dispatch.surfaceSlots = surfaceSlots;
        dispatch.pending = nullptr;
        if (__builtin_expect(surfaceSlots != 0, 0) && dispatch.encoderBegin < operations_.size() &&
            operations_.own(dispatch.encoderBegin).op == OpCompute)
            begins_.own(operations_.own(dispatch.encoderBegin).payload).hasSurfaceSlots = true;
    }

    void invalidateUses()
    {
        rangeCount_ = 0;
        rangeIndex_.clear();
        for (size_t i = 0; i < begins_.size(); ++i) {
            auto &b = begins_.own(i);
            b.range = gm20b::kNoSnapshot;
            b.usesContiguous = false;
            b.hasPendingCompute = true;
            b.hasNonDraw = true;
        }
    }

    const SwitchMetalPlanControl &control(size_t at) const
    {
        return controls_[operations_[at].payload];
    }

    const gm20b::GrowList<SwitchMetalPlanEvent> &events() const
    {
        return events_;
    }

    Cmd legacy(size_t at) const;

    void registerResource(void *object, SwitchMetalResourceFacts facts, uint32_t slot = 0);

    const SwitchMetalResourceFacts *factsOf(void *object, uint32_t slot = 0) const
    {
        if (!slot && slotOf_ && object)
            slot = slotOf_(object);
        if (slot) {
            if (slot < slotFactsEpoch_.size() && slotFactsEpoch_[slot] == factsEpoch_)
                return &slotFacts_[slot];
            return nullptr;
        }
        return resourceFacts_.find(object);
    }

    template <typename F> void forEachResource(size_t from, size_t to, SwitchMetalResourceKind kind, F visit) const
    {
        const auto &range = rangeAt(from, to);
        const size_t index = size_t(kind);
        for (uint32_t i = range.first[index]; i < range.first[index + 1]; ++i)
            visit(range.resources[i]);
    }

    uint8_t rangeRoles(size_t from, size_t to) const
    {
        const Range *found = findRange(from, to);
        return found ? found->roles : 0;
    }

    // every resource of the range [from, to) prepareRange cached, with its facts; false: none cached
    template <typename F> bool forEachRangeResource(size_t from, size_t to, F visit) const
    {
        const Range *found = findRange(from, to);
        if (!found)
            return false;
        for (const SwitchMetalRangeResource &resource : found->resources)
            visit(resource);
        return true;
    }

    void addUses(size_t at, const gm20b::ResourceUse *uses, size_t count);
    void addUses(size_t at, const std::vector<gm20b::ResourceUse> &uses);
    void setRenderUses(uint32_t state, const std::vector<gm20b::ResourceUse> &uses);
    void prepareRange(size_t from, size_t to);
    void joinEnded(size_t begin, size_t to);

    size_t encoderEnd(size_t begin) const
    {
        return begins_[operations_[begin].payload].end;
    }

    uint64_t renderGeneration() const
    {
        return renderGeneration_;
    }

    uint64_t eligibilityGeneration() const
    {
        return eligibilityGeneration_;
    }

    // moves where the encoder's bindings start over: a new encoder, an opaque call
    uint64_t stateEpoch() const
    {
        return stateEpoch_;
    }

    const std::vector<void *> &renderPipelines(size_t from, size_t to) const
    {
        return rangeAt(from, to).pipelines;
    }

    const std::vector<void *> &renderVariants(size_t from, size_t to) const
    {
        return rangeAt(from, to).variants;
    }

    const std::vector<size_t> &pendingComputes(size_t from, size_t to) const
    {
        return rangeAt(from, to).computes;
    }

    size_t storageBytes() const;
    void trimStampStorage(size_t maxSlots);
    void clear();
    void swapClean(SwitchMetalCommandPlan &other) noexcept;

    template <typename F> void forEachOwnOpUse(size_t at, F visit) const
    {
        const UseSpan span = ownSpan(operations_.own(at).uses);
        for (uint32_t i = 0; i < span.count; ++i)
            visit(uses_.own(span.begin + i));
    }

    template <typename F> void forEachOpUse(size_t at, bool own, F visit) const
    {
        if (own) {
            forEachOwnOpUse(at, visit);
            return;
        }
        const UseSpan span = useSpan(operations_[at].uses);
        for (uint32_t i = 0; i < span.count; ++i)
            visit(uses_[span.begin + i]);
    }

    template <typename F> void forEachOperationUseSlot(size_t from, size_t to, F visit) const
    {
        if (const Range *found = findRange(from, to)) {
            const UseSpan span = useSpan(found->uses);
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                visit(use.object, use.access, use.slot);
            }
            return;
        }
        const size_t limit = std::min(to, size());
        for (size_t at = from; at < limit; ++at) {
            const uint32_t idx = operations_[at].uses;
            if (!idx)
                continue;
            const UseSpan span = useSpans_[idx];
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                if (use.object)
                    visit(use.object, use.access, use.slot);
            }
        }
    }

    template <typename F> void forEachOperationUse(size_t from, size_t to, F visit) const
    {
        if (const Range *found = findRange(from, to)) {
            const UseSpan span = useSpan(found->uses);
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                visit(use.object, use.access);
            }
            return;
        }
        for (size_t at = from; at < std::min(to, size()); ++at) {
            const UseSpan span = useSpan(operations_[at].uses);
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                if (use.object)
                    visit(use.object, use.access);
            }
        }
    }

    template <typename F> void forEachUse(size_t from, size_t to, F visit) const
    {
        if (const Range *found = findRange(from, to)) {
            const UseSpan span = useSpan(found->uses);
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                visit(use.object, use.access);
            }
            return;
        }
        std::unordered_map<void *, uint8_t> unioned;
        for (size_t at = from; at < std::min(to, size()); ++at) {
            const UseSpan span = useSpan(operations_[at].uses);
            for (uint32_t i = 0; i < span.count; ++i) {
                const auto &use = uses_[span.begin + i];
                if (use.object)
                    unioned[use.object] |= use.access;
            }
        }
        for (const auto &use : unioned)
            visit(use.first, use.second);
    }

    template <typename F> void forEachWritten(size_t from, size_t to, F visit) const
    {
        forEachUse(from, to, [&](void *object, uint8_t access) {
            if (access & gm20b::ResourceUse::Write)
                visit(object);
        });
    }
};
