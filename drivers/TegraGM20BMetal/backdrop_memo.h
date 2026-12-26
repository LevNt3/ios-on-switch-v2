// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "resources.h"
#include "stats.h"

namespace gm20b {

constexpr uint32_t kBackdropMemoSlots = 16;
constexpr uint32_t kBackdropMemoMaxSources = 2;

enum class BackdropPassKind : uint8_t {
    None = 0,
    BackdropCapture,
    BlurDownsample,
    BlurFilter,
    GlassMaterial,
};

struct BackdropRect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;

    bool operator==(const BackdropRect &o) const
    {
        return x == o.x && y == o.y && width == o.width && height == o.height;
    }
};

struct BackdropSourceStamp {
    uint64_t textureId = 0;
    uint64_t va = 0;
    uint64_t writeGen = 0;
    uint64_t importWriteGen = 0;
    uint64_t nativeGen = 0;
    uint32_t surfaceSeed = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint16_t level = 0;
    uint16_t slice = 0;

    bool sameSourceIdentity(const BackdropSourceStamp &o) const
    {
        return textureId == o.textureId && level == o.level && slice == o.slice;
    }

    bool operator==(const BackdropSourceStamp &o) const
    {
        return textureId == o.textureId && va == o.va && writeGen == o.writeGen && importWriteGen == o.importWriteGen &&
               nativeGen == o.nativeGen && surfaceSeed == o.surfaceSeed && width == o.width && height == o.height &&
               format == o.format && level == o.level && slice == o.slice;
    }
};

inline BackdropSourceStamp makeBackdropSourceStamp(const Texture &tex, uint64_t textureId, uint64_t ownerWriteGen = 0,
                                                   uint32_t surfaceSeed = 0, uint64_t nativeGen = 0, uint16_t level = 0,
                                                   uint16_t slice = 0)
{
    BackdropSourceStamp s;
    s.textureId = textureId;
    s.va = tex.va;
    s.writeGen = tex.readWriteGeneration() + ownerWriteGen;
    s.importWriteGen = tex.import ? tex.import->readWriteGeneration() : 0;
    s.nativeGen = nativeGen ? nativeGen : tex.nativeGeneration;
    s.surfaceSeed = surfaceSeed;
    s.width = tex.width;
    s.height = tex.height;
    s.format = tex.format;
    s.level = level;
    s.slice = slice;
    return s;
}

struct BackdropMemoKey {
    uint64_t channelGen = 0;
    uint64_t pipelineHash = 0;
    BackdropSourceStamp sources[kBackdropMemoMaxSources] = {};
    uint8_t sourceCount = 0;
    BackdropRect srcCrop = {};
    uint32_t dstWidth = 0;
    uint32_t dstHeight = 0;
    uint32_t dstFormat = 0;
    uint32_t uniformBytes = 0;
    uint64_t uniformHashLo = 0;
    uint64_t uniformHashHi = 0;

    bool valid() const
    {
        if (!pipelineHash || !sourceCount || sourceCount > kBackdropMemoMaxSources || !dstWidth || !dstHeight ||
            !dstFormat)
            return false;
        for (uint8_t i = 0; i < sourceCount; ++i)
            if (!sources[i].textureId || !sources[i].va || !sources[i].width || !sources[i].height)
                return false;
        return true;
    }

    bool operator==(const BackdropMemoKey &o) const
    {
        if (channelGen != o.channelGen || pipelineHash != o.pipelineHash || sourceCount != o.sourceCount ||
            !(srcCrop == o.srcCrop) || dstWidth != o.dstWidth || dstHeight != o.dstHeight || dstFormat != o.dstFormat ||
            uniformBytes != o.uniformBytes || uniformHashLo != o.uniformHashLo || uniformHashHi != o.uniformHashHi)
            return false;
        for (uint8_t i = 0; i < sourceCount; ++i)
            if (!(sources[i] == o.sources[i]))
                return false;
        return true;
    }
};

struct BackdropMemoResult {
    uint64_t textureId = 0;
    uint64_t va = 0;
    uint64_t writeGen = 0;
    uint64_t importWriteGen = 0;
    uint64_t nativeGen = 0;
    uint32_t surfaceSeed = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint8_t blockHeight = 0;
    bool blockLinear = false;
    bool comptags = false;
    bool retainableForCopy = false;

    bool matchesLive(const BackdropSourceStamp &live) const
    {
        return textureId != 0 && textureId == live.textureId && va == live.va && writeGen == live.writeGen &&
               importWriteGen == live.importWriteGen && nativeGen == live.nativeGen &&
               surfaceSeed == live.surfaceSeed && width == live.width && height == live.height && format == live.format;
    }
};

struct BackdropMemoHit {
    BackdropMemoResult result = {};
    uint32_t slot = 0;
    bool inPlace = false;
};

using BackdropLiveValidator = bool (*)(const BackdropMemoResult &candidate, void *ctx);

class BackdropUniformHasher {
public:
    void feed(uint32_t slot, const void *data, size_t bytes);
    void feedRaw(const void *data, size_t bytes);
    void finalize(uint64_t &lo, uint64_t &hi, uint32_t &totalBytes) const;

private:
    uint64_t lo_ = 0xcbf29ce484222325ull;
    uint64_t hi_ = 0x84222325cbf29ce4ull;
    uint32_t bytes_ = 0;
};

void hashBackdropUniforms(const void *data, size_t bytes, uint64_t &lo, uint64_t &hi);
uint64_t hashBackdropMemoKey(const BackdropMemoKey &key);
BackdropPassKind classifyBackdropShader(const char *name);

inline bool isBackdropOrBlurShader(const char *name)
{
    return classifyBackdropShader(name) != BackdropPassKind::None;
}

bool backdropMemoEnabled();
void setBackdropMemoEnabledForTest(bool enabled);
void resetBackdropMemoEnabledForTest();

#if SWITCH_METAL_DIAGNOSTICS
struct BackdropMemoStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t stores = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;
};
#endif

// Lock-free bounded per-queue LRU cache for identical backdrop capture/blur passes.
// Contended invalidations bump globalInvalidateEpoch_ rather than spinning or dropping invalidations.
class BackdropMemoCache {
public:
    BackdropMemoCache() = default;
    BackdropMemoCache(const BackdropMemoCache &) = delete;
    BackdropMemoCache &operator=(const BackdropMemoCache &) = delete;

    bool lookup(const BackdropMemoKey &key, uint64_t targetTextureId, BackdropLiveValidator validator,
                void *validatorCtx, BackdropMemoHit &hit);

    bool store(const BackdropMemoKey &key, const BackdropMemoResult &result, uint32_t *storedSlot = nullptr,
               uint64_t *evictedResultTextureId = nullptr);

    void invalidateTexture(uint64_t textureId);
    void invalidateVa(uint64_t va);
    void invalidateChannel(uint64_t channelGen);
    void invalidateAll();

    uint32_t liveCount() const;
#if SWITCH_METAL_DIAGNOSTICS
    BackdropMemoStats stats() const;
#endif

private:
    struct Slot {
        BackdropMemoKey key = {};
        BackdropMemoResult result = {};
        uint64_t keyHash = 0;
        uint64_t lastUse = 0;
        bool valid = false;
    };

    bool tryAcquire()
    {
        return busy_.exchange(1u, std::memory_order_acquire) == 0u;
    }

    void release()
    {
        busy_.store(0u, std::memory_order_release);
    }

    void syncEpochUnlocked();
    void clearUnlocked();
    void evictSlotUnlocked(uint32_t idx);
    template <typename Pred> void invalidateIf(Pred &&pred);

    std::atomic<uint32_t> busy_{0};
    std::atomic<uint64_t> globalInvalidateEpoch_{0};
    uint64_t seenEpoch_ = 0;
    uint64_t clock_ = 0;
    uint16_t validMask_ = 0;
    Slot slots_[kBackdropMemoSlots] = {};
#if SWITCH_METAL_DIAGNOSTICS
    BackdropMemoStats stats_ = {};
#endif
};

}  // namespace gm20b
