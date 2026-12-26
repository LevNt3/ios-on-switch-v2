// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "grow_list.h"
#include "stats.h"
#include "slot_snapshots.h"
#include "stage_textures.h"

namespace gm20b {

constexpr uint32_t kNoSnapshot = std::numeric_limits<uint32_t>::max();

struct RasterState;
struct KernelState;

template <typename T> struct StateSnapshotDedup {
    uint32_t find(const T &) const
    {
        return kNoSnapshot;
    }

    void remember(const T &, uint32_t)
    {}

    void clear()
    {}
};

template <typename T> class StateSnapshots {
    T current_{};
    uint64_t generation_ = 0;
    uint64_t captured_ = std::numeric_limits<uint64_t>::max();
    uint32_t index_ = kNoSnapshot;
    GrowList<T> values_;
    GrowList<uint32_t> changed_;  // each value's slots that may differ from the value before it
    uint32_t pending_ = ~0u;      // the slots edited since the last capture
    bool dirty_ = false;
    StateSnapshotDedup<T> dedup_;

public:
    const T &current() const
    {
        return current_;
    }

    const T &operator[](uint32_t index) const
    {
        return values_[index];
    }

    // The writer's (and a single reader after commit)
    const T &own(uint32_t index) const
    {
        return values_.own(index);
    }

    const T *valuesData(bool own) const
    {
        return own ? values_.ownData() : values_.data();
    }

    uint64_t generation() const
    {
        return generation_;
    }

    size_t size() const
    {
        return values_.size();
    }

    size_t storageBytes() const
    {
        return values_.capacity() * sizeof(T);
    }

    template <typename Edit> bool update(Edit edit)
    {
        if (!edit(current_))
            return false;
        ++generation_;
        pending_ = ~0u;
        dirty_ = true;
        return true;
    }

    // An edit of slot `slot` alone
    template <typename Edit> bool update(uint32_t slot, Edit edit)
    {
        if (!edit(current_))
            return false;
        ++generation_;
        pending_ |= slot < 32 ? 1u << slot : ~0u;
        dirty_ = true;
        return true;
    }

    uint32_t capture()
    {
        if (captured_ != generation_) {
            const uint32_t hit = dedup_.find(current_);
            if (__builtin_expect(hit != kNoSnapshot, 1)) {
                index_ = hit;
            } else {
                index_ = static_cast<uint32_t>(values_.size());
                values_.push_back(current_);
                changed_.push_back(pending_);
                dedup_.remember(current_, index_);
            }
            pending_ = 0;
            captured_ = generation_;
        }
        return index_;
    }

    // The slots in which value `index` may differ from value `from`: exactly the edited ones where `index` was captured
    // next after `from`, every slot otherwise
    uint32_t changedFrom(uint32_t from, uint32_t index) const
    {
        return index == from + 1 ? changed_[index] : ~0u;
    }

    void resetCurrent()
    {
        if (!dirty_)
            return;
        resetValue(current_);
        ++generation_;
        pending_ = ~0u;
        dirty_ = false;
    }

    static void resetValue(T &value)
    {
        value = {};
    }

    void clear()
    {
        values_.clear();
        changed_.clear();
        dedup_.clear();
        pending_ = ~0u;
        if (generation_ || dirty_)
            current_ = {};
        dirty_ = false;
        generation_ = 0;
        captured_ = std::numeric_limits<uint64_t>::max();
        index_ = kNoSnapshot;
    }

    void swapClean(StateSnapshots &other) noexcept
    {
        values_.swap(other.values_);
        changed_.swap(other.changed_);
    }
};

template <typename T> bool assignState(T &to, const T &from)
{
    if (to == from)
        return false;
    to = from;
    return true;
}

// A bind's attributeStride where it sets none (MTLAttributeStrideStatic)
constexpr uint32_t kStaticStride = UINT32_MAX;

struct BufferBinding {
    enum class Source : uint8_t {
        Unset,
        Buffer,
        Bytes,
        Offset,
        ClockAnchors  // offset: the kernel's clock anchor table's GPU address (OpKernelClockAnchors)
    };
    uint64_t offset = 0;

    union {
        void *object = nullptr;

        struct {
            uint32_t chunk;
            uint32_t
                shadow;  // setBytes: its bytes' cached copy in the recording, + 1 (SwitchMetalCommandBuffer::_shadow); 0: none
        };
    };

    uint32_t length = 0;
    uint32_t stride =
        kStaticStride;  // the stride forms' attributeStride (setVertexBuffer:offset:attributeStride:atIndex:)
    Source source = Source::Unset;

    bool operator==(const BufferBinding &b) const
    {
        if (offset != b.offset || source != b.source || length != b.length || stride != b.stride)
            return false;
        if (source == Source::Bytes)
            return chunk == b.chunk && shadow == b.shadow;
        if (source == Source::Buffer)
            return object == b.object;
        return true;
    }

    bool operator!=(const BufferBinding &b) const
    {
        return !(*this == b);
    }
};

static_assert(sizeof(BufferBinding) == 32, "BufferBinding packs four per 128-byte chunk");

using BufferBindings = std::array<BufferBinding, 31>;
using BufferSnapshots = SlotSnapshots<BufferBinding, 31>;

using TextureSnapshots = ObjectSnapshots<kStageTextures>;
using KernelTextureSnapshots = ObjectSnapshots<kKernelTextures>;
using SamplerSnapshots = ObjectSnapshots<16>;

struct RasterState {
    enum Field : uint32_t {
        Pipeline = 1u << 0,
        DepthStencil = 1u << 1,
        Scissor = 1u << 2,
        Viewport = 1u << 3,
        Cull = 1u << 4,
        Winding = 1u << 5,
        Fill = 1u << 6,
        Blend = 1u << 7,
        Stencil = 1u << 8,
        DepthBias = 1u << 9,
        Visibility = 1u << 10,
        DepthClip = 1u << 11,
        Amplification = 1u << 12,
    };

    uint32_t set = 0;
    void *pipeline = nullptr;
    void *nativePipeline = nullptr;
    void *nativeVariant = nullptr;
    void *depthStencil = nullptr;
    std::array<uint32_t, 4> scissor{};
    std::array<uint64_t, 6> viewport{};
    // setViewports:count: and setScissorRects:count: past one: their count and where the plan's viewArrays hold them
    // (six words a viewport from viewportsAt, four a rectangle from scissorsAt); index 0 is viewport and scissor
    uint16_t viewports = 1, scissors = 1;
    uint32_t viewportsAt = 0, scissorsAt = 0;
    std::array<uint32_t, 4> blend{};
    std::array<uint32_t, 3> depthBias{};
    std::array<uint32_t, 2> stencil{};
    uint32_t cull = 0, winding = 0, fill = 0, visibility = 0, depthClip = 0;
    uint64_t visibilityOffset = 0;
    // the vertex amplification count, then its view mappings' viewport and render target offsets
    std::array<uint32_t, 17> amplification{1};
};

template <> struct StateSnapshotDedup<RasterState> {
    struct Entry {
        void *pipeline = nullptr;
        void *nativePipeline = nullptr;
        void *nativeVariant = nullptr;
        uint32_t index = kNoSnapshot;
    };

    static constexpr uint32_t kCap = 12;
    Entry entries[kCap]{};
    uint32_t count = 0;
    uint32_t next = 0;
    uint32_t emptyIndex = kNoSnapshot;

    uint32_t find(const RasterState &s) const
    {
        if (__builtin_expect(s.set == RasterState::Pipeline, 1)) {
            for (uint32_t i = 0; i < count; ++i)
                if (entries[i].pipeline == s.pipeline && entries[i].nativePipeline == s.nativePipeline &&
                    entries[i].nativeVariant == s.nativeVariant)
                    return entries[i].index;
            return kNoSnapshot;
        }
        return s.set == 0 ? emptyIndex : kNoSnapshot;
    }

    void remember(const RasterState &s, uint32_t index)
    {
        if (s.set == RasterState::Pipeline) {
            const uint32_t slot = count < kCap ? count++ : (next++ % kCap);
            entries[slot] = {s.pipeline, s.nativePipeline, s.nativeVariant, index};
        } else if (s.set == 0) {
            emptyIndex = index;
        }
    }

    void clear()
    {
        count = 0;
        next = 0;
        emptyIndex = kNoSnapshot;
    }
};

template <> inline void StateSnapshots<RasterState>::resetValue(RasterState &value)
{
    if (__builtin_expect(value.set == RasterState::Pipeline, 1)) {
        value.set = 0;
        value.pipeline = nullptr;
        value.nativePipeline = nullptr;
        value.nativeVariant = nullptr;
        return;
    }
    value = {};
}

static_assert(
    [] {
        constexpr uint32_t fields[] = {
            RasterState::Pipeline,      RasterState::DepthStencil, RasterState::Scissor,    RasterState::Viewport,
            RasterState::Cull,          RasterState::Winding,      RasterState::Fill,       RasterState::Blend,
            RasterState::Stencil,       RasterState::DepthBias,    RasterState::Visibility, RasterState::DepthClip,
            RasterState::Amplification,
        };
        uint32_t seen = 0;
        for (uint32_t f : fields) {
            if (f == 0 || (f & (f - 1)) != 0 || (seen & f) != 0)
                return false;
            seen |= f;
        }
        return true;
    }(),
    "each RasterState::Field is its own bit");

struct KernelState {
    void *pipeline = nullptr;
    bool pipelineSet = false;
    std::array<uint32_t, 31> memory{};
    uint32_t memorySet = 0;
};

template <> struct StateSnapshotDedup<KernelState> {
    struct Entry {
        void *pipeline = nullptr;
        bool pipelineSet = false;
        uint32_t index = kNoSnapshot;
    };

    static constexpr uint32_t kCap = 8;
    Entry entries[kCap]{};
    uint32_t count = 0;
    uint32_t next = 0;

    uint32_t find(const KernelState &s) const
    {
        if (__builtin_expect(s.memorySet == 0, 1)) {
            for (uint32_t i = 0; i < count; ++i)
                if (entries[i].pipeline == s.pipeline && entries[i].pipelineSet == s.pipelineSet)
                    return entries[i].index;
        }
        return kNoSnapshot;
    }

    void remember(const KernelState &s, uint32_t index)
    {
        if (s.memorySet == 0) {
            const uint32_t slot = count < kCap ? count++ : (next++ % kCap);
            entries[slot] = {s.pipeline, s.pipelineSet, index};
        }
    }

    void clear()
    {
        count = 0;
        next = 0;
    }
};

template <> inline void StateSnapshots<KernelState>::resetValue(KernelState &value)
{
    if (__builtin_expect(value.memorySet == 0, 1)) {
        value.pipeline = nullptr;
        value.pipelineSet = false;
        return;
    }
    value = {};
}

struct RenderStateRef {
    uint64_t epoch = 0;
    uint64_t resourceRevision = 0;
    uint32_t buffers[2]{};
    uint32_t textures[2]{};
    uint32_t samplers[2]{};
    uint32_t raster = 0;
    uint32_t uses = 0;
    std::array<uint16_t, 4> scissor{};
    uint8_t scissorMode = 0;
    bool usesFinal = false;
};

struct KernelStateRef {
    uint32_t buffers = 0, textures = 0, samplers = 0, state = 0, uses = 0;
    uint64_t epoch = 0;
    uint64_t resourceRevision = 0;
};

struct ResourceUse {
    enum : uint8_t {
        Read = 1,
        Write = 2,
        Sample = 4,
        Explicit = 8
    };

    void *object = nullptr;
    uint8_t access = 0;
    uint32_t slot = 0;
};

struct StateCursor {
    uint32_t render = kNoSnapshot;
    uint32_t compute = kNoSnapshot;
#if SWITCH_METAL_DIAGNOSTICS
    // binding slots compared since the cursor was made, and the slots of the tables compared (a full comparison's)
    uint64_t slotsCompared = 0, slotsInTables = 0;
#endif

    void reset()
    {
        render = compute = kNoSnapshot;
    }
};

}  // namespace gm20b
