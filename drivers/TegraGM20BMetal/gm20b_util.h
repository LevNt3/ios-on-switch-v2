// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace gm20b {

inline constexpr uint64_t kFnvOffset = 0xcbf29ce484222325ull;
inline constexpr uint64_t kFnvPrime = 0x100000001b3ull;

inline uint64_t fnv1a(const void *p, size_t n, uint64_t h = kFnvOffset)
{
    const auto *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * kFnvPrime;
    return h;
}

inline constexpr uint64_t fnv1aView(std::string_view text, uint64_t h = kFnvOffset)
{
    for (const char c : text)
        h = (h ^ uint8_t(c)) * kFnvPrime;
    return h;
}

inline constexpr uint64_t fnv1aWord(uint64_t h, uint64_t word)
{
    return (h ^ word) * kFnvPrime;
}

inline uint64_t fnv1aStr(const char *s, uint64_t h = kFnvOffset)
{
    for (; *s; s++)
        h = (h ^ uint8_t(*s)) * kFnvPrime;
    return h;
}

template <class T> inline uint64_t fnv1aVal(const T &v, uint64_t h = kFnvOffset)
{
    return fnv1a(&v, sizeof v, h);
}

inline constexpr uint64_t alignUpPow2(uint64_t value, uint64_t align)
{
    return (value + align - 1) & ~(align - 1);
}

inline constexpr uint64_t alignUp(uint64_t value, uint64_t align)
{
    return align > 1 ? ((value + align - 1) / align) * align : value;
}

inline constexpr uint64_t divUp(uint64_t value, uint64_t divisor)
{
    return (value + divisor - 1) / divisor;
}

// MTLPixelFormats whose texels are finite unorm, snorm or sRGB codes (never NaN).
inline bool fixedPointTexels(uint32_t format)
{
    switch (format) {
    case 1:    // A8Unorm
    case 10:   // R8Unorm
    case 11:   // R8Unorm_sRGB
    case 12:   // R8Snorm
    case 20:   // R16Unorm
    case 22:   // R16Snorm
    case 30:   // RG8Unorm
    case 31:   // RG8Unorm_sRGB
    case 32:   // RG8Snorm
    case 40:   // B5G6R5Unorm
    case 41:   // A1BGR5Unorm
    case 42:   // ABGR4Unorm
    case 43:   // BGR5A1Unorm
    case 60:   // RG16Unorm
    case 62:   // RG16Snorm
    case 70:   // RGBA8Unorm
    case 71:   // RGBA8Unorm_sRGB
    case 72:   // RGBA8Snorm
    case 80:   // BGRA8Unorm
    case 81:   // BGRA8Unorm_sRGB
    case 90:   // RGB10A2Unorm
    case 94:   // BGR10A2Unorm
    case 110:  // RGBA16Unorm
    case 112:  // RGBA16Snorm
        return true;
    default:
        return false;
    }
}

inline std::vector<std::string> splitSpaces(const std::string &s)
{
    std::vector<std::string> out;
    size_t at = 0;
    while (at < s.size()) {
        size_t e = s.find(' ', at);
        if (e == std::string::npos)
            e = s.size();
        if (e > at)
            out.push_back(s.substr(at, e - at));
        at = e + 1;
    }
    return out;
}

}  // namespace gm20b
