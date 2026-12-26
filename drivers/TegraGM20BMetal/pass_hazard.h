// SPDX-License-Identifier: MIT
// Maxwell GM20B 3D pass-to-pass hazard rule: after the previous pass flushes the tiled cache (TILED_CACHE_FLUSH),
// PIXEL_SHADER_BARRIER followed by INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED (0x0f74) orders ROP->FS reads,
// FS->ROP WAR overwrites, and ROP->ROP writes of plain color targets (including single-sample block-linear mip
// chains) regardless of format, dimensions or sample pattern. Full WAIT_FOR_IDLE is kept for cross-stage reads
// (VS/TS/GS, unnamed useResource), depth/stencil, non-plain WAR over earlier sampled textures, unknown passes
// (heaps, fence waits, storage/shader/buffer writes), non-plain targets (volatile pitch, memoryless, zeta, planar,
// multisample, layered/3D), and scratch-vs-real overlap.
#pragma once
#include <cstdint>
#include <iterator>
#include "attachment_lifetime.h"

namespace gm20b {

enum class HazardLayout : uint8_t {
    BlockLinear,
    Pitch,
    Compressed
};

constexpr uint32_t kHazardBgra8 = 80, kHazardRgba16f = 115;

// One image a pass reads or writes. `plain`: single-sample, single-layer, non-volatile, non-zeta,
// non-planar, non-memoryless color target (including block-linear mip chains).
struct HazardImage {
    uint64_t va = 0, bytes = 0;
    uint64_t importBase = 0, importBytes = 0;
    uint32_t format = 0, width = 0, height = 0;
    HazardLayout layout = HazardLayout::BlockLinear;
    bool plain = false;
};

template <class Layout> constexpr uint64_t mipLevelRangeBytes(const Layout &c, uint32_t baseLevel, uint32_t levels)
{
    if (c.layers != 1 || baseLevel >= c.levels || !levels || baseLevel + levels > c.levels)
        return 0;
    const uint64_t end = baseLevel + levels < c.levels ? c.level[baseLevel + levels].offset : c.bytes;
    return end > c.level[baseLevel].offset ? end - c.level[baseLevel].offset : 0;
}

template <class Texture> HazardImage hazardImage(const Texture &t)
{
    HazardImage i;
    i.va = t.va;
    i.bytes = fusionImageBytes(t);
    if (t.import) {
        i.importBase = t.import->base;
        i.importBytes = t.import->bytes;
    }
    i.format = t.format;
    i.width = t.width;
    i.height = t.height;
    i.layout = t.comptags ? HazardLayout::Compressed : t.blockLinear ? HazardLayout::BlockLinear : HazardLayout::Pitch;
    i.plain = t.va && !t.memoryless && !t.storage.gpuVolatile && t.samples == 1 && t.layers == 1 && t.depth == 1 &&
              (!t.chain || t.blockLinear) && !t.zeta && !t.planar;
    return i;
}

constexpr bool rangesOverlap(uint64_t a, uint64_t bytesA, uint64_t b, uint64_t bytesB)
{
    return a && b && bytesA && bytesB && (a <= b ? b - a < bytesA : a - b < bytesB);
}

constexpr bool overlaps(const HazardImage &x, const HazardImage &y)
{
    return rangesOverlap(x.va, x.bytes, y.va, y.bytes) ||
           rangesOverlap(x.importBase, x.importBytes, y.importBase, y.importBytes);
}

constexpr bool heldRead(const HazardImage &read)
{
    return read.plain;
}

constexpr bool heldWrite(const HazardImage &written)
{
    return written.plain;
}

constexpr uint32_t kPassImages = 64, kChainImages = 128;

enum class DrainCause : uint8_t {
    None,
    Unknown,
    Chain,
    Depth,
    Read,
    Write,
    WriteSampled,
    Scratch
};

struct PassUses {
    bool known = false, vertexSamples = false;
    bool shaderWrites = false, bufferWrites = false;
    bool hasColorWriteBytes = false;
    uint32_t areaWidth = 0, areaHeight = 0;
    HazardImage written[8];
    uint64_t colorWriteBytes[8] = {};
    uint8_t writtenCount = 0;
    HazardImage scratch[8];
    uint8_t scratchCount = 0;
    bool depthStencil = false;
    HazardImage depth;
    HazardImage sampled[kPassImages];
    bool named[kPassImages] = {};
    uint8_t sampledCount = 0;

    bool write(const HazardImage &image)
    {
        if (writtenCount == std::size(written))
            return known = false;
        written[writtenCount++] = image;
        return true;
    }

    bool scratchWrite(const HazardImage &image)
    {
        if (scratchCount == std::size(scratch))
            return known = false;
        scratch[scratchCount++] = image;
        return true;
    }

    bool sample(const HazardImage &image, bool throughUse)
    {
        if (sampledCount == kPassImages)
            return known = false;
        named[sampledCount] = throughUse;
        sampled[sampledCount++] = image;
        return true;
    }

    void reset()
    {
        known = vertexSamples = shaderWrites = bufferWrites = depthStencil = false;
        areaWidth = areaHeight = 0;
        writtenCount = scratchCount = sampledCount = 0;
        if (__builtin_expect(hasColorWriteBytes, 0)) {
            for (uint64_t &b : colorWriteBytes)
                b = 0;
            hasColorWriteBytes = false;
        }
    }

    void copyFrom(const PassUses &src)
    {
        known = src.known;
        vertexSamples = src.vertexSamples;
        shaderWrites = src.shaderWrites;
        bufferWrites = src.bufferWrites;
        areaWidth = src.areaWidth;
        areaHeight = src.areaHeight;
        writtenCount = src.writtenCount;
        for (uint8_t i = 0; i < writtenCount; ++i)
            written[i] = src.written[i];
        if (src.hasColorWriteBytes || hasColorWriteBytes) {
            for (size_t i = 0; i < std::size(colorWriteBytes); ++i)
                colorWriteBytes[i] = src.colorWriteBytes[i];
            hasColorWriteBytes = src.hasColorWriteBytes;
        }
        scratchCount = src.scratchCount;
        for (uint8_t i = 0; i < scratchCount; ++i)
            scratch[i] = src.scratch[i];
        depthStencil = src.depthStencil;
        if (depthStencil)
            depth = src.depth;
        sampledCount = src.sampledCount;
        for (uint8_t i = 0; i < sampledCount; ++i) {
            sampled[i] = src.sampled[i];
            named[i] = src.named[i];
        }
    }
};

struct PassChain {
    static constexpr uint32_t kHashSlots = 256;

    struct HashSlot {
        uint16_t gen = 0;
        uint8_t idx = 0;
    };

    struct VaInterval {
        uint64_t lo = 0, hi = 0;
    };

    bool valid = false;
    HazardImage written[kChainImages], sampled[kChainImages], scratch[kChainImages], depths[kChainImages];
    uint8_t writtenCount = 0, sampledCount = 0, scratchCount = 0, depthCount = 0;
    bool depth = false;
    bool unknownDepth = false;
    bool allWrittenPlain = true;
    bool allSampledPlain = true;
    bool intervalsValid = false;
    bool anyImport = false;
    uint8_t writtenIntervalCount = 0, sampledIntervalCount = 0;
    VaInterval writtenIntervals[kChainImages]{};
    VaInterval sampledIntervals[kChainImages]{};
    uint16_t hashGen = 1;
    HashSlot writtenHash[kHashSlots]{};
    HashSlot sampledHash[kHashSlots]{};

    constexpr void reset()
    {
        valid = depth = unknownDepth = false;
        writtenCount = sampledCount = scratchCount = depthCount = 0;
        allWrittenPlain = allSampledPlain = true;
        intervalsValid = true;
        anyImport = false;
        writtenIntervalCount = sampledIntervalCount = 0;
        if (++hashGen == 0) {
            for (uint32_t i = 0; i < kHashSlots; ++i) {
                writtenHash[i] = {};
                sampledHash[i] = {};
            }
            hashGen = 1;
        }
    }
};

constexpr bool overlapsIntervals(uint64_t va, uint64_t bytes, const PassChain::VaInterval *iv, uint8_t count)
{
    if (!va || !bytes || !count)
        return false;
    const uint64_t hi = va <= ~uint64_t(0) - bytes ? va + bytes : ~uint64_t(0);
    uint32_t loIdx = 0, hiIdx = count;
    while (loIdx < hiIdx) {
        const uint32_t mid = (loIdx + hiIdx) >> 1;
        if (iv[mid].hi <= va)
            loIdx = mid + 1;
        else
            hiIdx = mid;
    }
    return loIdx < count && iv[loIdx].lo < hi;
}

constexpr bool overlapsAny(const HazardImage &image, const HazardImage *list, uint8_t count)
{
    for (uint8_t j = 0; j < count; j++)
        if (overlaps(image, list[j]))
            return true;
    return false;
}

constexpr DrainCause drainCause(const PassChain &chain, const PassUses &next)
{
    if (!next.known)
        return DrainCause::Unknown;
    if (!chain.valid)
        return DrainCause::Chain;
    if (next.depthStencil) {
        if (!next.depth.va || !next.depth.bytes || chain.unknownDepth)
            return DrainCause::Depth;
        if (overlapsAny(next.depth, chain.depths, chain.depthCount) ||
            overlapsAny(next.depth, chain.written, chain.writtenCount) ||
            overlapsAny(next.depth, chain.sampled, chain.sampledCount) ||
            overlapsAny(next.depth, chain.scratch, chain.scratchCount))
            return DrainCause::Depth;
    } else if (chain.unknownDepth) {
        return DrainCause::Depth;
    }
    for (uint8_t w = 0; w < next.writtenCount; w++) {
        const HazardImage &target = next.written[w];
        if (overlapsAny(target, chain.depths, chain.depthCount))
            return DrainCause::Depth;
        for (uint8_t j = 0; j < chain.sampledCount; j++)
            if (overlaps(target, chain.sampled[j]) && !(heldWrite(target) && heldRead(chain.sampled[j])))
                return DrainCause::WriteSampled;
        if (overlapsAny(target, chain.scratch, chain.scratchCount))
            return DrainCause::Scratch;
        for (uint8_t j = 0; j < chain.writtenCount; j++)
            if (overlaps(target, chain.written[j]) && !(heldWrite(target) && heldWrite(chain.written[j])))
                return DrainCause::Write;
    }
    for (uint8_t k = 0; k < next.scratchCount; k++) {
        if (overlapsAny(next.scratch[k], chain.depths, chain.depthCount))
            return DrainCause::Depth;
        if (overlapsAny(next.scratch[k], chain.written, chain.writtenCount) ||
            overlapsAny(next.scratch[k], chain.sampled, chain.sampledCount))
            return DrainCause::Scratch;
    }
    for (uint8_t s = 0; s < next.sampledCount; s++) {
        const HazardImage &read = next.sampled[s];
        if (overlapsAny(read, chain.depths, chain.depthCount))
            return DrainCause::Depth;
        if (overlapsAny(read, chain.scratch, chain.scratchCount))
            return DrainCause::Scratch;
        for (uint8_t j = 0; j < chain.writtenCount; j++) {
            if (!overlaps(read, chain.written[j]))
                continue;
            if (next.named[s] || next.vertexSamples || !heldRead(read) || !heldRead(chain.written[j]))
                return DrainCause::Read;
        }
    }
    return DrainCause::None;
}

constexpr bool pixelBarrierHolds(const PassChain &chain, const PassUses &next)
{
    return drainCause(chain, next) == DrainCause::None;
}

constexpr bool passesIndependent(const PassChain &chain, const PassUses &next)
{
    if (!next.known || !chain.valid || chain.unknownDepth)
        return false;
    if (next.depthStencil) {
        if (!next.depth.va || !next.depth.bytes)
            return false;
        if (overlapsAny(next.depth, chain.depths, chain.depthCount) ||
            overlapsAny(next.depth, chain.written, chain.writtenCount) ||
            overlapsAny(next.depth, chain.sampled, chain.sampledCount) ||
            overlapsAny(next.depth, chain.scratch, chain.scratchCount))
            return false;
    }
    for (uint8_t w = 0; w < next.writtenCount; w++) {
        const HazardImage &target = next.written[w];
        if (overlapsAny(target, chain.depths, chain.depthCount) ||
            overlapsAny(target, chain.written, chain.writtenCount) ||
            overlapsAny(target, chain.sampled, chain.sampledCount) ||
            overlapsAny(target, chain.scratch, chain.scratchCount))
            return false;
    }
    for (uint8_t k = 0; k < next.scratchCount; k++) {
        const HazardImage &scratch = next.scratch[k];
        if (overlapsAny(scratch, chain.depths, chain.depthCount) ||
            overlapsAny(scratch, chain.written, chain.writtenCount) ||
            overlapsAny(scratch, chain.sampled, chain.sampledCount) ||
            overlapsAny(scratch, chain.scratch, chain.scratchCount))
            return false;
    }
    for (uint8_t s = 0; s < next.sampledCount; s++) {
        const HazardImage &read = next.sampled[s];
        if (overlapsAny(read, chain.depths, chain.depthCount) || overlapsAny(read, chain.written, chain.writtenCount) ||
            overlapsAny(read, chain.scratch, chain.scratchCount))
            return false;
    }
    return true;
}

enum class PassBarrier : uint8_t {
    Independent,
    PixelOrdered,
    Drain
};

constexpr PassBarrier passBarrierResult(const PassChain &chain, const PassUses &next)
{
    if (!next.known || !chain.valid || chain.unknownDepth)
        return PassBarrier::Drain;
    if (__builtin_expect(!next.depthStencil && !chain.depthCount && !chain.scratchCount && !next.scratchCount &&
                             !next.vertexSamples && chain.allWrittenPlain && chain.allSampledPlain,
                         1)) {
        bool nextAllPlain = true;
        for (uint8_t w = 0; w < next.writtenCount; w++)
            if (!next.written[w].plain) {
                nextAllPlain = false;
                break;
            }
        if (nextAllPlain) {
            for (uint8_t s = 0; s < next.sampledCount; s++)
                if (next.named[s] || !next.sampled[s].plain) {
                    nextAllPlain = false;
                    break;
                }
        }
        if (__builtin_expect(nextAllPlain, 1)) {
            if (__builtin_expect(chain.intervalsValid && !chain.anyImport, 1)) {
                for (uint8_t s = 0; s < next.sampledCount; s++)
                    if (overlapsIntervals(next.sampled[s].va, next.sampled[s].bytes, chain.writtenIntervals,
                                          chain.writtenIntervalCount))
                        return PassBarrier::PixelOrdered;
                for (uint8_t w = 0; w < next.writtenCount; w++) {
                    const HazardImage &target = next.written[w];
                    if (overlapsIntervals(target.va, target.bytes, chain.writtenIntervals,
                                          chain.writtenIntervalCount) ||
                        overlapsIntervals(target.va, target.bytes, chain.sampledIntervals,
                                          chain.sampledIntervalCount))
                        return PassBarrier::PixelOrdered;
                }
                return PassBarrier::Independent;
            }
            // Every image in both chain and next is plain with no depth/scratch/VS/explicit hazards, so Drain is
            // unreachable; reverse scan hits the previous pass's target on iteration 0 in chained blur/glass passes.
            for (uint8_t s = 0; s < next.sampledCount; s++) {
                const HazardImage &read = next.sampled[s];
                for (uint8_t j = chain.writtenCount; j-- > 0;)
                    if (overlaps(read, chain.written[j]))
                        return PassBarrier::PixelOrdered;
            }
            for (uint8_t w = 0; w < next.writtenCount; w++) {
                const HazardImage &target = next.written[w];
                for (uint8_t j = chain.writtenCount; j-- > 0;)
                    if (overlaps(target, chain.written[j]))
                        return PassBarrier::PixelOrdered;
                for (uint8_t j = chain.sampledCount; j-- > 0;)
                    if (overlaps(target, chain.sampled[j]))
                        return PassBarrier::PixelOrdered;
            }
            return PassBarrier::Independent;
        }
    }
    if (next.depthStencil) {
        if (!next.depth.va || !next.depth.bytes)
            return PassBarrier::Drain;
        if (overlapsAny(next.depth, chain.depths, chain.depthCount) ||
            overlapsAny(next.depth, chain.written, chain.writtenCount) ||
            overlapsAny(next.depth, chain.sampled, chain.sampledCount) ||
            overlapsAny(next.depth, chain.scratch, chain.scratchCount))
            return PassBarrier::Drain;
    }
    bool independent = true;
    for (uint8_t w = 0; w < next.writtenCount; w++) {
        const HazardImage &target = next.written[w];
        if (overlapsAny(target, chain.depths, chain.depthCount) ||
            overlapsAny(target, chain.scratch, chain.scratchCount))
            return PassBarrier::Drain;
        for (uint8_t j = 0; j < chain.sampledCount; j++) {
            if (!overlaps(target, chain.sampled[j]))
                continue;
            if (!(heldWrite(target) && heldRead(chain.sampled[j])))
                return PassBarrier::Drain;
            independent = false;
        }
        for (uint8_t j = 0; j < chain.writtenCount; j++) {
            if (!overlaps(target, chain.written[j]))
                continue;
            if (!(heldWrite(target) && heldWrite(chain.written[j])))
                return PassBarrier::Drain;
            independent = false;
        }
    }
    for (uint8_t k = 0; k < next.scratchCount; k++) {
        const HazardImage &scratch = next.scratch[k];
        if (overlapsAny(scratch, chain.depths, chain.depthCount) ||
            overlapsAny(scratch, chain.written, chain.writtenCount) ||
            overlapsAny(scratch, chain.sampled, chain.sampledCount))
            return PassBarrier::Drain;
        if (independent && overlapsAny(scratch, chain.scratch, chain.scratchCount))
            independent = false;
    }
    for (uint8_t s = 0; s < next.sampledCount; s++) {
        const HazardImage &read = next.sampled[s];
        if (overlapsAny(read, chain.depths, chain.depthCount) || overlapsAny(read, chain.scratch, chain.scratchCount))
            return PassBarrier::Drain;
        for (uint8_t j = 0; j < chain.writtenCount; j++) {
            if (!overlaps(read, chain.written[j]))
                continue;
            if (next.named[s] || next.vertexSamples || !heldRead(read) || !heldRead(chain.written[j]))
                return PassBarrier::Drain;
            independent = false;
        }
    }
    return independent ? PassBarrier::Independent : PassBarrier::PixelOrdered;
}

namespace pass_hazard_detail {

inline bool addOnce(HazardImage *list, uint8_t &count, const HazardImage &image)
{
    for (uint8_t j = 0; j < count; j++)
        if (list[j].va == image.va && list[j].bytes == image.bytes && list[j].importBase == image.importBase) {
            list[j].plain = list[j].plain && image.plain;
            return true;
        }
    if (count == kChainImages)
        return false;
    list[count++] = image;
    return true;
}

inline bool insertInterval(PassChain::VaInterval *iv, uint8_t &count, uint64_t va, uint64_t bytes)
{
    if (!va || !bytes)
        return true;
    if (va > ~uint64_t(0) - bytes)
        return false;
    uint64_t lo = va, hi = va + bytes;
    uint8_t first = 0;
    while (first < count && iv[first].hi < lo)
        ++first;
    uint8_t last = first;
    while (last < count && iv[last].lo <= hi) {
        if (iv[last].lo < lo)
            lo = iv[last].lo;
        if (iv[last].hi > hi)
            hi = iv[last].hi;
        ++last;
    }
    if (first == last) {
        if (count == kChainImages)
            return false;
        for (uint8_t i = count; i > first; --i)
            iv[i] = iv[i - 1];
        iv[first] = {lo, hi};
        ++count;
        return true;
    }
    iv[first] = {lo, hi};
    const uint8_t drop = uint8_t(last - first - 1);
    if (drop) {
        for (uint8_t i = uint8_t(first + 1); i + drop < count; ++i)
            iv[i] = iv[i + drop];
        count = uint8_t(count - drop);
    }
    return true;
}

inline bool addOnceHashed(HazardImage *list, uint8_t &count, PassChain::HashSlot (&table)[PassChain::kHashSlots],
                          uint16_t gen, const HazardImage &image, bool &inserted)
{
    inserted = false;
    uint64_t h = (image.va >> 12) ^ (image.bytes * 0x9e3779b97f4a7c15ull) ^ (image.importBase >> 12);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    uint32_t slot = uint32_t(h >> 56) & (PassChain::kHashSlots - 1);
    while (table[slot].gen == gen) {
        HazardImage &e = list[table[slot].idx];
        if (e.va == image.va && e.bytes == image.bytes && e.importBase == image.importBase) {
            e.plain = e.plain && image.plain;
            return true;
        }
        slot = (slot + 1) & (PassChain::kHashSlots - 1);
    }
    if (count == kChainImages)
        return false;
    const uint8_t idx = count++;
    list[idx] = image;
    table[slot] = {gen, idx};
    inserted = true;
    return true;
}

}  // namespace pass_hazard_detail

inline void advanceChain(PassChain &chain, const PassUses &next, bool drained)
{
    using pass_hazard_detail::addOnce;
    using pass_hazard_detail::addOnceHashed;
    using pass_hazard_detail::insertInterval;
    if (drained)
        chain.reset();
    chain.valid = next.known && (drained || chain.valid);
    if (next.depthStencil) {
        if (!next.depth.va || !next.depth.bytes)
            chain.unknownDepth = true;
        else if (chain.valid)
            chain.valid = addOnce(chain.depths, chain.depthCount, next.depth);
    }
    chain.depth = chain.unknownDepth || chain.depthCount > 0;
    for (uint8_t w = 0; w < next.writtenCount && chain.valid; w++) {
        const HazardImage &img = next.written[w];
        chain.allWrittenPlain &= img.plain;
        bool inserted = false;
        chain.valid = addOnceHashed(chain.written, chain.writtenCount, chain.writtenHash, chain.hashGen, img, inserted);
        if (inserted && chain.intervalsValid) {
            if (img.importBase && img.importBytes)
                chain.anyImport = true;
            else if (!insertInterval(chain.writtenIntervals, chain.writtenIntervalCount, img.va, img.bytes))
                chain.intervalsValid = false;
        }
    }
    for (uint8_t s = 0; s < next.sampledCount && chain.valid; s++) {
        HazardImage sampled = next.sampled[s];
        if (next.vertexSamples || next.named[s])
            sampled.plain = false;
        chain.allSampledPlain &= sampled.plain;
        bool inserted = false;
        chain.valid =
            addOnceHashed(chain.sampled, chain.sampledCount, chain.sampledHash, chain.hashGen, sampled, inserted);
        if (inserted && chain.intervalsValid) {
            if (sampled.importBase && sampled.importBytes)
                chain.anyImport = true;
            else if (!insertInterval(chain.sampledIntervals, chain.sampledIntervalCount, sampled.va, sampled.bytes))
                chain.intervalsValid = false;
        }
    }
    for (uint8_t k = 0; k < next.scratchCount && chain.valid; k++)
        chain.valid = addOnce(chain.scratch, chain.scratchCount, next.scratch[k]);
}

}  // namespace gm20b
