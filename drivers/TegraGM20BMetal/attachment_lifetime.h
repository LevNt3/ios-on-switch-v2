// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

#include "format_standin.h"

namespace gm20b {

constexpr uint32_t kTransientColorTag = 9;
// The transient colour tags of every pass the driver makes (PassDesc::metalDraws clear). Backings of one tag share
// memory, and the passes the driver makes after Metal's pass (its resolves, stand-in stores, turn copies) run while
// that pass's memoryless backings at kTransientColorTag's tags still hold what a later one of them reads: at those tags
// a pool-image target's copy-in would overwrite it. Past kPackedLoadTag's eight (packed_plane.h) and below
// kYcbcrLoadTag's (ycbcr_load.h).
constexpr uint32_t kDriverPassColorTag = 88;

inline std::array<uint32_t, 8> transientColorTags(uint8_t scratch, uint32_t first = kTransientColorTag)
{
    std::array<uint32_t, 8> tags{};
    uint32_t next = first;
    for (uint32_t slot = 0; slot < tags.size(); ++slot)
        if (scratch & (1u << slot))
            tags[slot] = next++;
    return tags;
}

struct PassMemorylessHints {
    uint8_t untouchedColorMask = 0;
    bool untouchedZeta = false;
};

constexpr bool canElideMemorylessColor(bool memoryless, bool hintedUntouched, bool loads, bool stores,
                                       bool storageBound, bool drawn)
{
    return memoryless && hintedUntouched && !loads && !stores && !storageBound && !drawn;
}

constexpr bool canElideMemorylessZeta(bool memoryless, bool hintedUntouched, bool separate, bool loads, bool stores,
                                      bool resolves, bool hiddenZeta, bool mixedRaster, bool drawn)
{
    return memoryless && hintedUntouched && !separate && !loads && !stores && !resolves && !hiddenZeta &&
           !mixedRaster && !drawn;
}

template <class Texture> bool fusionTargetEligible(const Texture &texture, uint64_t level)
{
    return texture.va && !texture.memoryless && !texture.sampled && !texture.standIn && !texture.planarStandIn &&
           !formatStandIn(texture.format) && !texture.converted() && !level;
}

template <class Texture> bool fusionTargetEligible(const Texture &texture, uint64_t level, bool untouchedMemoryless)
{
    return (untouchedMemoryless && texture.memoryless) || fusionTargetEligible(texture, level);
}

template <class Texture> uint64_t fusionImageBytes(const Texture &texture)
{
    const auto multiply = [](uint64_t a, uint64_t b) {
        return b && a > UINT64_MAX / b ? UINT64_MAX : a * b;
    };
    const uint64_t rows = multiply(uint64_t(texture.pitch) * texture.height, texture.depth);
    const uint64_t layers = multiply(std::max(rows, texture.layerBytes), texture.layers);
    const uint64_t chain = texture.chain ? texture.chain->layout.bytes : 0;
    return std::max({texture.span.bytes, layers, chain});
}

// A CE shadow cannot use a compressed binding left by a prior memoryless pass.
inline bool backingCompressionMatches(bool compressed, const void *memory, const void *latest,
                                      bool compressionRequested)
{
    return compressionRequested ? compressed && memory == latest : !compressed;
}

template <class Clears>
bool attachmentStartsCleared(uint32_t target, uint32_t width, uint32_t height, const Clears &clears)
{
    return std::any_of(clears.begin(), clears.end(), [&](const auto &clear) {
        return clear.target == target && !clear.x0 && !clear.y0 && clear.x1 >= width && clear.y1 >= height;
    });
}

}  // namespace gm20b
