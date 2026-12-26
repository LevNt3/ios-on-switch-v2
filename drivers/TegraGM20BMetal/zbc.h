// SPDX-License-Identifier: MIT
// Zero-bandwidth clears past the boot table: a full clear of a compressed target to a value the GPU's ZBC table lacks asks
// the kernel to add it (TegraGM20BABI.h method 19, nvkm gf100_gr_zbc_color_get / _depth_get as nvgpu's ZBC_SET_TABLE
// fills its table), off the render thread; that clear writes its texels, the next ones to the value write comptags only.
// The table is the GPU's, 15 colour and 15 depth entries shared by every process and never emptied: once it is full a
// value stays an ordinary clear. An entry is the clear's SET_COLOR_CLEAR_VALUE words (what the 3D engine matches) and the
// texel the L2 hands every reader of a tile cleared to it, so a value goes in only where that texel is exactly what the
// ROP writes for it: every unorm channel an exact code (the ROP rounds a tie unlike Apple: HW Test gpu.x1.rop_conversion),
// every sRGB channel the linear value of an exact code (clear.h hands no other), any value of RGBA16Float. HW Test
// gpu.gm20b.compressed_targets reads each packing back (its ZBC arms, CompressedZbcArms.swift, for the formats past the
// 8-bit unorm ones).
#pragma once
#include "lock.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include "TegraGM20BABI.h"
#include "TegraGM20BCdeABI.h"

namespace gm20b {

enum : uint32_t {
    kZbcRf32x4 = 0x04,       // FERMI_A_ZBC_COLOR_V0_FMT_RF32_GF32_BF32_AF32: RGBA32Float's
    kZbcR16x4 = 0x08,        // FERMI_A_ZBC_COLOR_V0_FMT_R16_G16_B16_A16: RGBA16Unorm's
    kZbcRf16x4 = 0x16,       // FERMI_A_ZBC_COLOR_V0_FMT_RF16_GF16_BF16_AF16
    kZbcA8R8G8B8 = 0x18,     // BGRA8Unorm's
    kZbcA8Rl8Gl8Bl8 = 0x1c,  // BGRA8Unorm_sRGB's
    kZbcA2B10G10R10 = 0x20,  // RGB10A2Unorm's
    kZbcA8B8G8R8 = 0x28,     // RGBA8Unorm's
    kZbcA8Bl8Gl8Rl8 = 0x2c,  // RGBA8Unorm_sRGB's
    kZbcDepthFp32 = 1,       // FERMI_A_ZBC_DEPTH_V0_FMT_FP32
};

inline float zbcFloat(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// The code of `bits` as a float in a unorm channel of `max`, false where it is not exactly one
inline bool zbcUnorm(uint32_t bits, uint32_t max, uint32_t &code)
{
    const double v = double(zbcFloat(bits)) * max;
    if (!(v >= 0 && v <= max) || std::fabs(v - std::nearbyint(v)) > 1e-3)
        return false;
    code = uint32_t(std::nearbyint(v));
    return true;
}

// The 8-bit sRGB code whose linear value `bits` is, false where it is not one's
inline bool zbcSrgb(uint32_t bits, uint32_t &code)
{
    const double v = zbcFloat(bits);
    if (!(v >= 0 && v <= 1))
        return false;
    const double s = (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055) * 255;
    if (std::fabs(s - std::nearbyint(s)) > 1e-3)
        return false;
    code = uint32_t(std::nearbyint(s));
    return true;
}

// IEEE half of a float, rounded to nearest even as the ROP stores RGBA16Float (HW Test gpu.x1.rop_conversion: exact)
inline uint32_t zbcHalf(uint32_t bits)
{
    const uint32_t sign = bits >> 16 & 0x8000;
    const int32_t exponent = int32_t(bits >> 23 & 0xff) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffff;
    if ((bits & 0x7fffffff) > 0x7f800000)
        return sign | 0x7e00;
    if (exponent >= 31)
        return sign | 0x7c00;
    if (exponent <= 0) {
        if (exponent < -10)
            return sign;
        mantissa |= 0x800000;
        const uint32_t shift = uint32_t(14 - exponent);
        uint32_t half = mantissa >> shift;
        const uint32_t rest = mantissa & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rest > mid || (rest == mid && (half & 1)))
            half++;
        return sign | half;
    }
    uint32_t half = uint32_t(exponent) << 10 | mantissa >> 13;
    const uint32_t rest = mantissa & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (half & 1)))
        half++;
    return sign | half;
}

// The entry for a clear of Metal colour format `mtl` to SET_COLOR_CLEAR_VALUE words `ds`; false where none may be added
inline bool zbcColorEntry(uint32_t mtl, const uint32_t ds[4], TegraGM20BAbiZbc &out)
{
    out = {};
    out.type = TegraGM20BZbcColor;
    memcpy(out.ds, ds, sizeof out.ds);
    uint32_t c[4];
    const auto unorm = [&](uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
        return zbcUnorm(ds[0], r, c[0]) && zbcUnorm(ds[1], g, c[1]) && zbcUnorm(ds[2], b, c[2]) &&
               zbcUnorm(ds[3], a, c[3]);
    };
    const auto srgb = [&] {
        return zbcSrgb(ds[0], c[0]) && zbcSrgb(ds[1], c[1]) && zbcSrgb(ds[2], c[2]) && zbcUnorm(ds[3], 255, c[3]);
    };
    switch (mtl) {
    case 70:  // RGBA8Unorm
        out.format = kZbcA8B8G8R8;
        if (!unorm(255, 255, 255, 255))
            return false;
        out.l2[0] = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
        return true;
    case 80:  // BGRA8Unorm
        out.format = kZbcA8R8G8B8;
        if (!unorm(255, 255, 255, 255))
            return false;
        out.l2[0] = c[2] | c[1] << 8 | c[0] << 16 | c[3] << 24;
        return true;
    case 71:  // RGBA8Unorm_sRGB: the encoded codes
        out.format = kZbcA8Bl8Gl8Rl8;
        if (!srgb())
            return false;
        out.l2[0] = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
        return true;
    case 81:  // BGRA8Unorm_sRGB
        out.format = kZbcA8Rl8Gl8Bl8;
        if (!srgb())
            return false;
        out.l2[0] = c[2] | c[1] << 8 | c[0] << 16 | c[3] << 24;
        return true;
    case 90:  // RGB10A2Unorm
        out.format = kZbcA2B10G10R10;
        if (!unorm(1023, 1023, 1023, 3))
            return false;
        out.l2[0] = c[0] | c[1] << 10 | c[2] << 20 | c[3] << 30;
        return true;
    case 110:  // RGBA16Unorm
        out.format = kZbcR16x4;
        if (!unorm(65535, 65535, 65535, 65535))
            return false;
        out.l2[0] = c[0] | c[1] << 16;
        out.l2[1] = c[2] | c[3] << 16;
        return true;
    case 125:  // RGBA32Float: the words themselves; a NaN's bits are the clear's to choose, so it stays a plain clear
        out.format = kZbcRf32x4;
        for (int i = 0; i < 4; i++)
            if (std::isnan(zbcFloat(ds[i])))
                return false;
        memcpy(out.l2, ds, sizeof out.l2);
        return true;
    case 115:  // RGBA16Float
        out.format = kZbcRf16x4;
        out.l2[0] = zbcHalf(ds[0]) | zbcHalf(ds[1]) << 16;
        out.l2[1] = zbcHalf(ds[2]) | zbcHalf(ds[3]) << 16;
        return true;
    default:
        return false;
    }
}

inline bool zbcBootColorL2(uint32_t mtl, const uint32_t ds[4], uint32_t &l2_0)
{
    const uint32_t one = 0x3f800000u;
    if (!(ds[0] | ds[1] | ds[2] | ds[3])) {
        l2_0 = 0;
        return true;
    }
    const bool white = ds[0] == one && ds[1] == one && ds[2] == one && ds[3] == one;
    const bool black = !(ds[0] | ds[1] | ds[2]) && ds[3] == one;
    if (mtl == 70 || mtl == 71 || mtl == 80 || mtl == 81) {
        if (white) {
            l2_0 = 0xffffffffu;
            return true;
        }
        if (black) {
            l2_0 = 0xff000000u;
            return true;
        }
        return false;
    }
    if (mtl == 125 && white) {
        l2_0 = one;
        return true;
    }
    return false;
}

inline bool zbcClearColorL2(uint32_t mtl, const uint32_t ds[4], uint32_t &l2_0)
{
    if (zbcBootColorL2(mtl, ds, l2_0))
        return true;
    TegraGM20BAbiZbc e;
    if (!zbcColorEntry(mtl, ds, e))
        return false;
    l2_0 = e.l2[0];
    return true;
}

struct ZbcClearRecord {
    uint64_t handle = 0;
    uint32_t color = 0;
    uint8_t state = TegraGM20BZbcStateNone;
    uint8_t flags = TegraGM20BZbcEntryMerge;
};

// Any clear color representable in the ZBC table is tracked regardless of local ZbcTable state
// because the GPU's 15-entry ZBC table is global across processes and populated asynchronously.
inline void zbcNoteSurfaceClear(ZbcClearRecord &rec, bool full, bool hasColor, uint32_t l2_0)
{
    if (full) {
        rec.flags = TegraGM20BZbcEntryReset;
        rec.state = hasColor ? uint8_t(TegraGM20BZbcStateSingle) : uint8_t(TegraGM20BZbcStateNone);
        rec.color = hasColor ? l2_0 : 0u;
        return;
    }
    if (!hasColor)
        return;
    if (rec.state == TegraGM20BZbcStateNone) {
        rec.state = TegraGM20BZbcStateSingle;
        rec.color = l2_0;
    } else if (rec.state == TegraGM20BZbcStateSingle && rec.color != l2_0) {
        rec.state = TegraGM20BZbcStateMulti;
        rec.color = 0;
    }
}

// The entry for a depth clear to `depth`: the table holds 32-bit float depths, which a Depth16Unorm tile cleared to one
// reads as the ZROP converts its clear (gpu.gm20b.compressed_targets zbc_depth16)
inline bool zbcDepthEntry(uint32_t mtl, float depth, TegraGM20BAbiZbc &out)
{
    out = {};
    if (mtl != 250 && mtl != 252 && mtl != 260)
        return false;
    out.type = TegraGM20BZbcDepth;
    out.format = kZbcDepthFp32;
    memcpy(&out.ds[0], &depth, 4);
    out.l2[0] = out.ds[0];
    return true;
}

// The values this process cleared compressed targets to, by state; its own lock, as clears are encoded on many threads. A
// value is asked for at its kZbcRepeats-th full clear: the GPU's few entries are every process's, and a clear colour an
// animation changes every frame would fill them.
class ZbcTable {
public:
    enum State : uint8_t {
        Seen,
        Wanted,
        Asking,
        Held,     // in the GPU's table
        Refused,  // the table was full, or the kernel took no such entry
    };

    static constexpr uint8_t kZbcRepeats = 3;

    bool isHeld(const TegraGM20BAbiZbc &e) const
    {
        const uint32_t held = heldCount_.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < held; i++)
            if (!memcmp(&held_[i], &e, sizeof e))
                return true;
        return false;
    }

    // Whether a clear to `e` writes comptags only; true in `wanted` when it just became wanted (the caller wakes the
    // thread that asks)
    bool lookup(const TegraGM20BAbiZbc &e, bool &wanted)
    {
        wanted = false;
        if (isHeld(e))
            return true;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        Entry *x = find(e);
        if (!x) {
            if (!(x = slot()))
                return false;
            *x = {e, Seen, 0};
        }
        if (x->state == Seen && ++x->seen >= kZbcRepeats) {
            x->state = Wanted;
            wanted = true;
        }
        return x->state == Held;
    }

    // The next entry to ask the kernel for, now Asking
    bool next(TegraGM20BAbiZbc &e)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        for (uint32_t i = 0; i < count_; i++)
            if (entries_[i].state == Wanted) {
                entries_[i].state = Asking;
                e = entries_[i].key;
                return true;
            }
        return false;
    }

    void answer(const TegraGM20BAbiZbc &e, bool held)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        if (Entry *x = find(e)) {
            const bool newlyHeld = held && x->state != Held;
            x->state = held ? Held : Refused;
            if (newlyHeld) {
                const uint32_t n = heldCount_.load(std::memory_order_relaxed);
                if (n < kHeldMax) {
                    held_[n] = e;
                    heldCount_.store(n + 1, std::memory_order_release);
                }
            }
        }
    }

    // Whether a refusal of an entry of `type` (TegraGM20BZbcColor or Depth) for want of room is the first this process
    // met: the table is never emptied, so that one alone is worth a line
    bool firstFull(uint32_t type)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        bool &said = fullSaid_[type == TegraGM20BZbcDepth];
        const bool first = !said;
        said = true;
        return first;
    }

    bool pending()
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        for (uint32_t i = 0; i < count_; i++)
            if (entries_[i].state == Wanted)
                return true;
        return false;
    }

    // An entry wanted or in the kernel's hands, not yet added or refused
    bool unanswered()
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        for (uint32_t i = 0; i < count_; i++)
            if (entries_[i].state == Wanted || entries_[i].state == Asking)
                return true;
        return false;
    }

private:
    // the GPU's 15 colour and 15 depth entries, plus headroom for seen, in-flight and refused values
    static constexpr uint32_t kEntries = 64, kHeldMax = 32;

    struct Entry {
        TegraGM20BAbiZbc key;
        State state;
        uint8_t seen;
    };

    // A new entry's place: a free one, else the next value only seen so far in turn, else the next refused one in turn
    // (it holds no GPU entry); null only when every slot is Held, Wanted or Asking
    Entry *slot()
    {
        if (count_ < kEntries)
            return &entries_[count_++];
        for (const State victim : {Seen, Refused}) {
            uint32_t &cursor = victim == Seen ? evict_ : evictRefused_;
            for (uint32_t i = 0; i < kEntries; i++) {
                Entry &x = entries_[(cursor + i) % kEntries];
                if (x.state == victim) {
                    cursor = (cursor + i + 1) % kEntries;
                    return &x;
                }
            }
        }
        return nullptr;
    }

    Entry *find(const TegraGM20BAbiZbc &e)
    {
        for (uint32_t i = 0; i < count_; i++)
            if (!memcmp(&entries_[i].key, &e, sizeof e))
                return &entries_[i];
        return nullptr;
    }

    gm20b::UnfairMutex lock_;
    Entry entries_[kEntries] = {};
    // Append-only publication of Held entries (never removed once in the GPU table) so steady-state clears avoid lock_.
    TegraGM20BAbiZbc held_[kHeldMax] = {};
    std::atomic<uint32_t> heldCount_{0};
    uint32_t count_ = 0, evict_ = 0, evictRefused_ = 0;
    bool fullSaid_[2] = {};
};

}  // namespace gm20b
