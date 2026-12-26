// SPDX-License-Identifier: MIT
#include "backdrop_memo.h"

#include <cstdlib>
#include <cstring>

namespace gm20b {

namespace {

std::atomic<int8_t> gBackdropMemoEnabled{-1};

inline uint64_t mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

inline void hashWord(uint64_t v, uint64_t &lo, uint64_t &hi)
{
    lo ^= v;
    lo *= 0x100000001b3ull;
    hi ^= mix64(v ^ 0x9e3779b97f4a7c15ull);
    hi = (hi << 27 | hi >> 37) * 0x94d049bb133111ebull;
}

inline bool startsWith(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s++ != *prefix++)
            return false;
    }
    return true;
}

bool sameTargetAndSourceIds(const BackdropMemoKey &a, const BackdropMemoKey &b)
{
    if (a.pipelineHash != b.pipelineHash || a.sourceCount != b.sourceCount || !(a.srcCrop == b.srcCrop) ||
        a.dstWidth != b.dstWidth || a.dstHeight != b.dstHeight || a.dstFormat != b.dstFormat)
        return false;
    for (uint8_t i = 0; i < a.sourceCount; ++i)
        if (!a.sources[i].sameSourceIdentity(b.sources[i]))
            return false;
    return true;
}

}  // namespace

void BackdropUniformHasher::feedRaw(const void *data, size_t bytes)
{
    if (!data || !bytes)
        return;
    const auto *p = static_cast<const uint8_t *>(data);
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t word = 0;
        std::memcpy(&word, p + i, 8);
        hashWord(word, lo_, hi_);
    }
    if (i < bytes) {
        uint64_t tail = 0;
        std::memcpy(&tail, p + i, bytes - i);
        hashWord(tail ^ (uint64_t(bytes - i) << 56), lo_, hi_);
    }
    bytes_ += static_cast<uint32_t>(bytes);
}

void BackdropUniformHasher::feed(uint32_t slot, const void *data, size_t bytes)
{
    hashWord((uint64_t(slot) << 32) | uint64_t(bytes), lo_, hi_);
    feedRaw(data, bytes);
}

void BackdropUniformHasher::finalize(uint64_t &lo, uint64_t &hi, uint32_t &totalBytes) const
{
    lo = mix64(lo_ ^ (uint64_t(bytes_) * 0x9e3779b97f4a7c15ull));
    hi = mix64(hi_ ^ (lo_ >> 13) ^ uint64_t(bytes_));
    totalBytes = bytes_;
}

void hashBackdropUniforms(const void *data, size_t bytes, uint64_t &lo, uint64_t &hi)
{
    BackdropUniformHasher h;
    h.feedRaw(data, bytes);
    uint32_t total = 0;
    h.finalize(lo, hi, total);
}

uint64_t hashBackdropMemoKey(const BackdropMemoKey &key)
{
    uint64_t lo = 0xcbf29ce484222325ull;
    uint64_t hi = 0x517cc1b727220a95ull;
    hashWord(key.channelGen, lo, hi);
    hashWord(key.pipelineHash, lo, hi);
    hashWord((uint64_t(key.sourceCount) << 48) | (uint64_t(key.dstFormat) << 16), lo, hi);
    hashWord((uint64_t(key.dstWidth) << 32) | key.dstHeight, lo, hi);
    hashWord((uint64_t(key.srcCrop.x) << 32) | key.srcCrop.y, lo, hi);
    hashWord((uint64_t(key.srcCrop.width) << 32) | key.srcCrop.height, lo, hi);
    hashWord(key.uniformHashLo, lo, hi);
    hashWord(key.uniformHashHi ^ key.uniformBytes, lo, hi);
    for (uint8_t i = 0; i < key.sourceCount && i < kBackdropMemoMaxSources; ++i) {
        const BackdropSourceStamp &s = key.sources[i];
        hashWord(s.textureId, lo, hi);
        hashWord(s.va, lo, hi);
        hashWord(s.writeGen, lo, hi);
        hashWord(s.importWriteGen, lo, hi);
        hashWord(s.nativeGen, lo, hi);
        hashWord((uint64_t(s.surfaceSeed) << 32) | s.format, lo, hi);
        hashWord((uint64_t(s.width) << 32) | s.height, lo, hi);
        hashWord((uint64_t(s.level) << 16) | s.slice, lo, hi);
    }
    const uint64_t h = mix64(lo ^ hi);
    return h ? h : 1ull;
}

BackdropPassKind classifyBackdropShader(const char *name)
{
    if (!name || !*name)
        return BackdropPassKind::None;
    if (startsWith(name, "backdrop_capture_compute_tile"))
        return BackdropPassKind::BackdropCapture;
    if (startsWith(name, "blur_copy_compute") || startsWith(name, "downsample_blur_") ||
        startsWith(name, "downsample_4_") || startsWith(name, "downsample_6_") || startsWith(name, "downsample_8_") ||
        startsWith(name, "variable_blur_copy_base_mip") || startsWith(name, "variable_blur_downsample"))
        return BackdropPassKind::BlurDownsample;
    if (startsWith(name, "narrow_blur_") || startsWith(name, "single_pass_blur_") ||
        startsWith(name, "variable_blur_frag") || startsWith(name, "variable_blur_vert"))
        return BackdropPassKind::BlurFilter;
    if (startsWith(name, "glass_background_") || startsWith(name, "glass_foreground_"))
        return BackdropPassKind::GlassMaterial;
    return BackdropPassKind::None;
}

bool backdropMemoEnabled()
{
    int8_t cached = gBackdropMemoEnabled.load(std::memory_order_acquire);
    if (cached >= 0)
        return cached != 0;
    const char *env = std::getenv("SWITCH_DISABLE_BACKDROP_MEMO");
    const bool disabled = env && env[0] && std::strcmp(env, "0") != 0;
    const int8_t val = disabled ? 0 : 1;
    gBackdropMemoEnabled.store(val, std::memory_order_release);
    return val != 0;
}

void setBackdropMemoEnabledForTest(bool enabled)
{
    gBackdropMemoEnabled.store(enabled ? 1 : 0, std::memory_order_release);
}

void resetBackdropMemoEnabledForTest()
{
    gBackdropMemoEnabled.store(-1, std::memory_order_release);
}

void BackdropMemoCache::syncEpochUnlocked()
{
    const uint64_t epoch = globalInvalidateEpoch_.load(std::memory_order_acquire);
    if (epoch != seenEpoch_) {
        clearUnlocked();
        seenEpoch_ = epoch;
    }
}

void BackdropMemoCache::clearUnlocked()
{
    for (uint16_t m = validMask_; m; m &= uint16_t(m - 1)) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        slots_[i].valid = false;
        slots_[i].keyHash = 0;
        slots_[i].result = {};
    }
    validMask_ = 0;
}

void BackdropMemoCache::evictSlotUnlocked(uint32_t idx)
{
    slots_[idx].valid = false;
    slots_[idx].keyHash = 0;
    slots_[idx].result = {};
    validMask_ &= static_cast<uint16_t>(~(1u << idx));
}

bool BackdropMemoCache::lookup(const BackdropMemoKey &key, uint64_t targetTextureId, BackdropLiveValidator validator,
                               void *validatorCtx, BackdropMemoHit &hit)
{
    hit = {};
    if (!backdropMemoEnabled() || !key.valid())
        return false;
    if (!tryAcquire())
        return false;
    syncEpochUnlocked();
    const uint64_t h = hashBackdropMemoKey(key);
    bool found = false;
    uint16_t mask = validMask_;
    while (mask) {
        const uint32_t i = uint32_t(__builtin_ctz(mask));
        mask &= uint16_t(mask - 1);
        Slot &slot = slots_[i];
        if (slot.keyHash == h && slot.key == key) {
            if (validator && !validator(slot.result, validatorCtx)) {
                evictSlotUnlocked(i);
#if SWITCH_METAL_DIAGNOSTICS
                ++stats_.invalidations;
#endif
                continue;
            }
            slot.lastUse = ++clock_;
            hit.result = slot.result;
            hit.slot = i;
            hit.inPlace = targetTextureId != 0 && slot.result.textureId == targetTextureId;
            found = true;
#if SWITCH_METAL_DIAGNOSTICS
            ++stats_.hits;
#endif
            break;
        }
        if (sameTargetAndSourceIds(slot.key, key)) {
            evictSlotUnlocked(i);
#if SWITCH_METAL_DIAGNOSTICS
            ++stats_.invalidations;
#endif
        }
    }
#if SWITCH_METAL_DIAGNOSTICS
    if (!found)
        ++stats_.misses;
#endif
    release();
    return found;
}

bool BackdropMemoCache::store(const BackdropMemoKey &key, const BackdropMemoResult &result, uint32_t *storedSlot,
                              uint64_t *evictedResultTextureId)
{
    if (evictedResultTextureId)
        *evictedResultTextureId = 0;
    if (!backdropMemoEnabled() || !key.valid() || !result.textureId || !result.va)
        return false;
    if (!tryAcquire())
        return false;
    syncEpochUnlocked();
    const uint64_t h = hashBackdropMemoKey(key);

    uint32_t pick = kBackdropMemoSlots;
    uint32_t emptySlot = kBackdropMemoSlots;
    uint32_t lruSlot = 0;
    uint64_t lruClock = UINT64_MAX;

    for (uint32_t i = 0; i < kBackdropMemoSlots; ++i) {
        Slot &slot = slots_[i];
        if (!slot.valid) {
            if (emptySlot == kBackdropMemoSlots)
                emptySlot = i;
            continue;
        }
        if ((slot.keyHash == h && slot.key == key) || slot.result.textureId == result.textureId) {
            pick = i;
            break;
        }
        if (slot.lastUse < lruClock) {
            lruClock = slot.lastUse;
            lruSlot = i;
        }
    }

    if (pick == kBackdropMemoSlots) {
        if (emptySlot != kBackdropMemoSlots) {
            pick = emptySlot;
        } else {
            pick = lruSlot;
            if (evictedResultTextureId)
                *evictedResultTextureId = slots_[pick].result.textureId;
#if SWITCH_METAL_DIAGNOSTICS
            ++stats_.evictions;
#endif
        }
    } else if (slots_[pick].valid && slots_[pick].result.textureId != result.textureId && evictedResultTextureId) {
        *evictedResultTextureId = slots_[pick].result.textureId;
    }

    Slot &dst = slots_[pick];
    dst.key = key;
    dst.result = result;
    dst.keyHash = h;
    dst.lastUse = ++clock_;
    dst.valid = true;
    validMask_ |= static_cast<uint16_t>(1u << pick);
    if (storedSlot)
        *storedSlot = pick;
#if SWITCH_METAL_DIAGNOSTICS
    ++stats_.stores;
#endif
    release();
    return true;
}

template <typename Pred> void BackdropMemoCache::invalidateIf(Pred &&pred)
{
    if (!tryAcquire()) {
        globalInvalidateEpoch_.fetch_add(1u, std::memory_order_acq_rel);
        return;
    }
    syncEpochUnlocked();
    uint16_t mask = validMask_;
    while (mask) {
        const uint32_t i = uint32_t(__builtin_ctz(mask));
        mask &= uint16_t(mask - 1);
        if (pred(slots_[i])) {
            evictSlotUnlocked(i);
#if SWITCH_METAL_DIAGNOSTICS
            ++stats_.invalidations;
#endif
        }
    }
    release();
}

void BackdropMemoCache::invalidateTexture(uint64_t textureId)
{
    if (!textureId)
        return;
    invalidateIf([textureId](const Slot &slot) {
        if (slot.result.textureId == textureId)
            return true;
        for (uint8_t s = 0; s < slot.key.sourceCount && s < kBackdropMemoMaxSources; ++s)
            if (slot.key.sources[s].textureId == textureId)
                return true;
        return false;
    });
}

void BackdropMemoCache::invalidateVa(uint64_t va)
{
    if (!va)
        return;
    invalidateIf([va](const Slot &slot) {
        if (slot.result.va == va)
            return true;
        for (uint8_t s = 0; s < slot.key.sourceCount && s < kBackdropMemoMaxSources; ++s)
            if (slot.key.sources[s].va == va)
                return true;
        return false;
    });
}

void BackdropMemoCache::invalidateChannel(uint64_t channelGen)
{
    invalidateIf([channelGen](const Slot &slot) {
        return slot.key.channelGen != channelGen;
    });
}

void BackdropMemoCache::invalidateAll()
{
    if (!tryAcquire()) {
        globalInvalidateEpoch_.fetch_add(1u, std::memory_order_acq_rel);
        return;
    }
    clearUnlocked();
    seenEpoch_ = globalInvalidateEpoch_.load(std::memory_order_acquire);
#if SWITCH_METAL_DIAGNOSTICS
    ++stats_.invalidations;
#endif
    release();
}

uint32_t BackdropMemoCache::liveCount() const
{
    if (globalInvalidateEpoch_.load(std::memory_order_acquire) != seenEpoch_)
        return 0u;
    return uint32_t(__builtin_popcount(validMask_));
}

#if SWITCH_METAL_DIAGNOSTICS
BackdropMemoStats BackdropMemoCache::stats() const
{
    return stats_;
}
#endif

}  // namespace gm20b
