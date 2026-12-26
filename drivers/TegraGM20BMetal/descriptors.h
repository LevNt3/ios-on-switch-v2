// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#include "spill_table.h"

namespace gm20b {

// A render state's set 0 of kPackEntries entries or fewer: its NVK layout's size (PackPipeline::setBytes) in 256-byte blocks,
// at most two (16 bytes an entry at most). The words past a state's own size stay zero, so two builds of a set compare
// whole. A larger set is a WideDescriptors'.
using DescriptorWords = std::array<uint32_t, 128>;
constexpr uint32_t kRenderSetBytes = sizeof(DescriptorWords);

constexpr uint32_t renderSetBytes(uint32_t layoutBytes)
{
    return layoutBytes <= 256 ? 256 : (layoutBytes + 255) & ~255u;
}

// The upload allocations must remain immutable and live until every draw using this encoder has retired.
class DescriptorSnapshot {
public:
    // `bytes`: the upload's size; a set of other bytes is uploaded again whatever its words
    template <typename Upload>
    uint64_t resolve(const DescriptorWords &words, Upload upload, uint32_t bytes = kRenderSetBytes)
    {
        if (!address_ || bytes_ != bytes || memcmp(words_.data(), words.data(), bytes) != 0) {
            const uint64_t address = upload(words);
            if (!address)
                return 0;
            memcpy(words_.data(), words.data(), bytes);
            bytes_ = bytes;
            address_ = address;
        }
        return address_;
    }

    void forget()
    {
        address_ = 0;
    }

private:
    DescriptorWords words_ = {};
    uint32_t bytes_ = 0;
    uint64_t address_ = 0;
};

// What a set's build leaves besides its words: the root push words' bind residuals, and its argument tables'
struct SetResiduals {
    std::array<uint32_t, 32> residuals{};
    uint32_t residualMask = 0;
    SpillResiduals spilled[2];  // the vertex and the fragment argument tables' (spill_table.h)
};

struct PreparedDescriptorWords : SetResiduals {
    DescriptorWords words{};
    uint64_t address = 0;
};

// A pipeline's set 0, built again where its bindings moved. `moved`: the entries whose bindings moved since the last
// resolve (bit k: entry k); the set of another pipeline than the last one's is built whole. `memory`: the entries the GPU
// reads from the set's upload (PackPipeline::memoryEntries): the set is uploaded again only where one of them moved, its
// other entries the CPU's alone (the uniform buffers' constant buffer binds read their words here).
class PreparedDescriptors {
public:
    template <typename Build, typename Upload>
    const PreparedDescriptorWords *resolveTracked(const void *pipeline, uint32_t moved, uint32_t memory, Build build,
                                                  Upload upload, uint32_t bytes = 256)
    {
        const bool same = value_.address && pipeline_ == pipeline && bytes_ == bytes;
        if (same && !moved)
            return &value_;
        if (!same) {
            if (lastLayoutPipeline_ != pipeline || lastLayoutBytes_ < bytes) {
                memset(value_.words.data(), 0, std::max(bytes, lastLayoutBytes_));
                lastLayoutBytes_ = bytes;
            }
            value_.residualMask = 0;
            value_.spilled[0].mask = 0;
            value_.spilled[1].mask = 0;
            value_.address = 0;
        }
        pipeline_ = nullptr;  // until this build succeeds
        bool memoryChanged = !same;
        if (!build(value_, same ? moved : ~0u, memoryChanged)) {
            value_.address = 0;
            lastLayoutPipeline_ = nullptr;
            return nullptr;
        }
        if (!same || ((moved & memory) && memoryChanged)) {
            const uint64_t address = upload(value_.words);
            if (!address) {
                value_.address = 0;
                lastLayoutPipeline_ = nullptr;
                return nullptr;
            }
            value_.address = address;
            bytes_ = bytes;
        }
        pipeline_ = pipeline;
        lastLayoutPipeline_ = pipeline;
        return &value_;
    }

    template <typename Build, typename Upload>
    const PreparedDescriptorWords *resolve(const void *pipeline, uint32_t moved, uint32_t memory, Build build,
                                           Upload upload, uint32_t bytes = 256)
    {
        return resolveTracked(
            pipeline, moved, memory,
            [&](PreparedDescriptorWords &val, uint32_t m, bool &changed) {
                changed = true;
                return build(val, m);
            },
            upload, bytes);
    }

    const PreparedDescriptorWords &last() const
    {
        return value_;
    }

    // Another cache built the encoder's last set, so the bindings that moved since this one's are not all in `moved`: the
    // next resolve builds the set whole
    void leave()
    {
        pipeline_ = nullptr;
    }

    // The GPU loaded words into the set it uploaded last: the next resolve builds and uploads one of its own
    void forget()
    {
        value_ = {};
        pipeline_ = nullptr;
        lastLayoutPipeline_ = nullptr;
        bytes_ = 0;
        lastLayoutBytes_ = 0;
    }

    void resetLight()
    {
        pipeline_ = nullptr;
        value_.address = 0;
        bytes_ = 0;
    }

private:
    PreparedDescriptorWords value_;
    const void *pipeline_ = nullptr;
    const void *lastLayoutPipeline_ = nullptr;
    uint32_t bytes_ = 0;
    uint32_t lastLayoutBytes_ = 0;
};

struct WideDescriptorWords : SetResiduals {
    std::vector<uint32_t> words;
    uint64_t address = 0;
};

// A pipeline's set 0 of more than kPackEntries entries or past kRenderSetBytes (no shipped state has one), built whole where
// it is another pipeline's or any of its bindings moved, and uploaded again where its words differ from its last upload
class WideDescriptors {
public:
    template <typename Build, typename Upload>
    const WideDescriptorWords *resolve(const void *pipeline, bool moved, uint32_t bytes, Build build, Upload upload)
    {
        const bool same = value_.address && pipeline_ == pipeline;
        if (same && !moved)
            return &value_;
        pipeline_ = nullptr;  // until this build succeeds
        static_cast<SetResiduals &>(next_) = {};
        next_.words.assign(bytes / sizeof(uint32_t), 0);
        if (!build(next_))
            return nullptr;
        next_.address = same && next_.words == value_.words ? value_.address : upload(next_.words);
        if (!next_.address)
            return nullptr;
        std::swap(value_, next_);
        pipeline_ = pipeline;
        return &value_;
    }

    void forget()
    {
        value_.address = 0;
        pipeline_ = nullptr;
    }

private:
    WideDescriptorWords value_, next_;
    const void *pipeline_ = nullptr;
};

// What the last draw bound of set 0: its address, and each uniform buffer's constant buffer (the descriptor's base and
// range). A draw of another pipeline binds all of them again; one of the same pipeline only those that moved.
class DescriptorBinding {
public:
    static constexpr uint32_t kUbos = 32;

    bool samePipeline(const void *pipeline) const
    {
        return pipeline_ == pipeline;
    }

    bool changed(const void *pipeline, uint64_t address)
    {
        if (pipeline_ != pipeline) {
            ubosBound_ = 0;
            heapBindPipeline_ = nullptr;
            heapBindVa_ = 0;
            heapBindBytes_ = 0;
        }
        if (pipeline_ == pipeline && address_ == address)
            return false;
        pipeline_ = pipeline;
        address_ = address;
        return true;
    }

    bool heapRootChanged(uint64_t heapVa, uint32_t heapBytes)
    {
        if (heapBound_ && heapVa_ == heapVa && heapBytes_ == heapBytes)
            return false;
        heapBound_ = true;
        heapVa_ = heapVa;
        heapBytes_ = heapBytes;
        return true;
    }

    bool heapBindChanged(const void *pipeline, uint64_t heapVa, uint32_t heapBytes)
    {
        if (heapBindPipeline_ == pipeline && heapBindVa_ == heapVa && heapBindBytes_ == heapBytes)
            return false;
        heapBindPipeline_ = pipeline;
        heapBindVa_ = heapVa;
        heapBindBytes_ = heapBytes;
        return true;
    }

    bool uboMoved(uint32_t ubo, const uint32_t *descriptor)
    {
        const std::array<uint32_t, 3> bound = {descriptor[0], descriptor[1], descriptor[2]};
        if (ubo >= kUbos)
            return true;
        if ((ubosBound_ >> ubo & 1) && ubos_[ubo] == bound)
            return false;
        ubos_[ubo] = bound;
        ubosBound_ |= 1u << ubo;
        return true;
    }

    void reset()
    {
        if (!pipeline_ && !heapBound_)
            return;
        pipeline_ = nullptr;
        address_ = 0;
        heapBound_ = false;
        heapVa_ = 0;
        heapBytes_ = 0;
        heapBindPipeline_ = nullptr;
        heapBindVa_ = 0;
        heapBindBytes_ = 0;
        ubosBound_ = 0;
    }

private:
    const void *pipeline_ = nullptr;
    uint64_t address_ = 0;
    bool heapBound_ = false;
    uint64_t heapVa_ = 0;
    uint32_t heapBytes_ = 0;
    const void *heapBindPipeline_ = nullptr;
    uint64_t heapBindVa_ = 0;
    uint32_t heapBindBytes_ = 0;
    uint32_t ubosBound_ = 0;
    std::array<std::array<uint32_t, 3>, kUbos> ubos_{};
};

}  // namespace gm20b
