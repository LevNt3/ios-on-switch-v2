// SPDX-License-Identifier: MIT
// Copyright © 2025 Valve Corporation (zcullRegion: Mesa src/nouveau/nil/zcull.rs, nil_zcull_new)
// Copyright © 2022 Collabora Ltd. and Red Hat Inc. (zcullRegionWords: Mesa src/nouveau/vulkan/nvk_cmd_draw.c,
// nvk_CmdBeginRendering)
//
// Zcull, the GPU's coarse depth rejection, for the driver's passes. The kernel reports its layout (TegraGM20BZcullABI.h)
// and gives every channel a zcull image of its own, so a region holds across context switches. A pass gets one when it
// has a depth target it clears at its start, as NVK does without a zcull plane: the clear sets the region, which a
// loaded depth's would not match. Its direction is the pass's first depth-testing state's (LESS and LEQUAL less,
// GREATER and GEQUAL greater; NVK, which has no such state at its begin, keeps LESS), set in the pass's prologue, which
// is written once its draws are known.
//
// A draw whose state zcull cannot keep in step with invalidates the region for the rest of the pass (INVALIDATE_ZCULL),
// decided as the depth/stencil state or the program changes, never per draw:
//  - a depth write under ALWAYS or NOT_EQUAL, or a depth test or write of the other direction;
//  - a stencil test whose fail or depth-fail operation writes: a fragment zcull rejects would skip it;
//  - a program that writes depth (its output is not the depth zcull tested), or the shader's emulated tests;
//  - a program that can write memory (program_stores.h): Metal runs it for every fragment unless it asks for early
//    tests (SET_API_MANDATED_EARLY_Z, 0x0210), and a tile zcull rejects is never shaded, so its stores would be lost
//    when early tests are not mandated.
// Discard needs nothing: zcull rejects only fragments the depth test would fail, and the region follows the depth the ROP
// writes. NVK's sources gate none of these per draw; they are the hardware's documented zcull conditions mapped to the
// states raw draws, kept conservative where the GM20B's behaviour is unmeasured.
#pragma once
#include <cstddef>
#include <cstdint>
#include "TegraGM20BZcullABI.h"
#include "kernel.h"
#include "push.h"
#include "zeta.h"

namespace gm20b {

constexpr uint32_t kZcullMaxSubregions = 16;
constexpr uint32_t kZcullRegionWords = 64;
constexpr uint8_t kZcullLess = 1, kZcullGreater = 2;

inline int Kernel::zcullInfo(TegraGM20BAbiZcullInfo &out)
{
    return call(TegraGM20BMethodZcullInfo, nullptr, 0, &out, sizeof out);
}

struct ZcullRegion {
    uint32_t x = 0, y = 0, width = 0, height = 0, layers = 1;
    uint32_t normalizedAliquots = 0, aliquotCount = 0;
    uint32_t subregions[kZcullMaxSubregions] = {};
    uint32_t subregionCount = 0;
    uint32_t algorithm = 0;  // ASSIGN_ZCULL_SUBREGIONS: 0 static, 1 adaptive
};

inline uint64_t zcullCeil(uint64_t a, uint64_t b)
{
    return (a + b - 1) / b;
}

// nil_zcull_new: the region over [x, x + width) x [y, y + height), its subregions' aliquots and formats from the
// densest that fits the GPU's zcull RAM. `layers` deep (SET_ZCULL_REGION_SIZE_C), each layer its share of the RAM
// (SET_ZCULL_REGION_ALIQUOTS is per layer). False: a layout this cannot take.
inline bool zcullRegion(const TegraGM20BAbiZcullInfo &dev, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                        ZcullRegion &out, uint32_t layers = 1)
{
    out = ZcullRegion();
    const uint32_t xAlign = dev.subregion_width_align_pixels, yAlign = dev.subregion_height_align_pixels;
    if (!xAlign || !yAlign || !dev.pixel_squares_by_aliquots || !dev.subregion_count ||
        dev.subregion_count > kZcullMaxSubregions || !width || !height || !layers)
        return false;
    out.layers = layers;
    const uint32_t x0 = x / xAlign * xAlign, y0 = y / yAlign * yAlign;
    const uint32_t x1 = uint32_t(zcullCeil(x + width, xAlign) * xAlign);
    const uint32_t y1 = uint32_t(zcullCeil(y + height, yAlign) * yAlign);
    out.x = x0;
    out.y = y0;
    out.width = x1 - x0;
    out.height = y1 - y0;
    const uint64_t perRegion =
        zcullCeil(zcullCeil(uint64_t(out.width) * out.height, dev.pixel_squares_by_aliquots), dev.subregion_count);
    out.normalizedAliquots = uint32_t(perRegion * dev.subregion_count);
    // SET_ZCULL_SUBREGION_ALLOCATION formats Z_4X8_2X2, Z_8X8_4X2, Z_16X16_4X2, Z_16X16X2_4X4 and the aliquots each takes
    static constexpr uint32_t kFormats[4][2] = {{8, 8}, {5, 4}, {2, 2}, {0, 1}};
    constexpr uint32_t kNone = 0xf;
    uint32_t formats[kZcullMaxSubregions], aliquots[kZcullMaxSubregions] = {};
    uint64_t remaining = dev.aliquot_total / layers;
    for (uint32_t i = dev.subregion_count; i-- > 0;) {
        formats[i] = kNone;
        for (const auto &[format, factor] : kFormats) {
            const uint64_t count = zcullCeil(factor * perRegion, 2);
            if ((i + 1) * count <= remaining) {
                aliquots[i] = uint32_t(count);
                formats[i] = format;
                remaining -= count;
                break;
            }
        }
        out.subregions[i] = i | (aliquots[i] & 0xffff) << 8 | formats[i] << 24;
        out.aliquotCount += aliquots[i];
    }
    for (uint32_t i = 1; i < dev.subregion_count; i++)
        out.algorithm |= formats[i] != formats[0];
    out.subregionCount = dev.subregion_count;
    return uint64_t(out.aliquotCount) * layers <= dev.aliquot_total && out.aliquotCount;
}

// SET_ZCULL_DIR_FORMAT's ZFORMAT of a depth format, as NVK takes it (nvk_vk_format_to_zcull_format)
inline uint32_t zcullZFormat(uint32_t metal)
{
    return metal == 250 ? 1u : 3u;  // Depth16Unorm: FP; Depth32Float and _Stencil8: ZF32_1
}

// SET_ZCULL_CRITERION's word of a stencil criterion: its SFUNC (NEVER .. ALWAYS), SREF and SMASK; NO_INVALIDATE and
// FORCE_MATCH clear, so writing it invalidates the region (clb197.h), which is why it is set with the region, not by
// a draw
constexpr uint32_t zcullCriterion(uint32_t sfunc, uint32_t sref, uint32_t smask)
{
    return (sfunc & 7) | (sref & 0xff) << 16 | (smask & 0xff) << 24;
}

// nvk_CmdBeginRendering's zcull region, its direction `dir`, the region's storage [storage, storage + storageBytes)
// where a pass stores or loads it (zcull_planes.h), else none; `criterion` its stencil criterion (NEVER: NVK's)
inline void zcullRegionWords(Push &p, const ZcullRegion &r, uint32_t zetaFormat, uint8_t dir, uint64_t storage = 0,
                             uint64_t storageBytes = 0, uint32_t criterion = 0, uint32_t regionFormat = 0,
                             uint32_t zFormat = ~0u)
{
    const uint64_t end = storage ? storage + storageBytes : 0;
    p.m(0x1590, 0);                                                    // SET_ACTIVE_ZCULL_REGION
    p.inc(0x07e0, {r.aliquotCount * r.layers << 16, r.aliquotCount});  // SET_ZCULL_REGION_LOCATION, _ALIQUOTS
    p.inc(0x07e8, {uint32_t(storage >> 32), uint32_t(storage), uint32_t(end >> 32), uint32_t(end)});  // _STORAGE_A..D
    p.m(0x15c8, regionFormat);                                // SET_ZCULL_REGION_FORMAT, Z_4X4 unless a probe asks
    p.inc(0x07c0, {r.width, r.height, r.layers, 0});          // SET_ZCULL_REGION_SIZE_A..C, _PIXEL_OFFSET_C
    p.inc(0x15fc, {r.x, r.y});                                // SET_ZCULL_REGION_PIXEL_OFFSET_A, _B
    p.m(0x02e8, 1 | (r.normalizedAliquots & 0xffffff) << 4);  // SET_ZCULL_SUBREGION
    p.m(0x0dd8, criterion);                                   // SET_ZCULL_CRITERION
    p.m(0x0dbc, (dir == kZcullGreater ? 1u : 0u) | (zFormat != ~0u ? zFormat : zcullZFormat(zetaFormat))
                                                       << 16);  // SET_ZCULL_DIR_FORMAT
    p.nonInc(0x02f8, r.subregions, r.subregionCount);           // SET_ZCULL_SUBREGION_ALLOCATION
    p.m(0x02fc, r.algorithm);                                   // ASSIGN_ZCULL_SUBREGIONS
    p.m(0x0370, 1);                                             // SET_ZCULL_SUBREGION_REPORT_TYPE: DEPTH_TEST
}

inline void zcullOffWords(Push &p)
{
    p.m(0x1590, 0x3f);  // SET_ACTIVE_ZCULL_REGION: none
}

constexpr uint32_t kInvalidateZcull = 0x1958;
constexpr uint32_t kEarlyFragmentTestsMethod = 0x0210;  // NVB197_SET_API_MANDATED_EARLY_Z

// Decode a pipeline's push words for SET_API_MANDATED_EARLY_Z (0x0210) bit 0: last write wins, false if absent.
inline bool zcullEarlyFragmentTests(const uint32_t *words, size_t count)
{
    bool early = false;
    for (size_t i = 0; i < count;) {
        const uint32_t hdr = words[i];
        const uint32_t op = hdr >> 29;
        const uint32_t arg = (hdr >> 16) & 0x1fffu;
        const uint32_t subc = (hdr >> 13) & 7u;
        const uint32_t mthd = (hdr & 0xfffu) << 2;
        if (op == 4) {  // IMMD
            if (subc == SUBC_3D && mthd == kEarlyFragmentTestsMethod)
                early = (arg & 1u) != 0;
            i += 1;
        } else if (op == 1) {  // INC
            if (subc == SUBC_3D && mthd <= kEarlyFragmentTestsMethod) {
                const uint32_t step = (kEarlyFragmentTestsMethod - mthd) >> 2;
                if (step < arg && i + 1 + step < count)
                    early = (words[i + 1 + step] & 1u) != 0;
            }
            i += 1 + arg;
        } else if (op == 3) {  // NON_INC
            if (subc == SUBC_3D && mthd == kEarlyFragmentTestsMethod && arg > 0 && i + arg < count)
                early = (words[i + arg] & 1u) != 0;
            i += 1 + arg;
        } else if (op == 5) {  // ONE_INC
            if (subc == SUBC_3D && arg > 0) {
                if (mthd == kEarlyFragmentTestsMethod && i + 1 < count)
                    early = (words[i + 1] & 1u) != 0;
                else if (mthd + 4 == kEarlyFragmentTestsMethod && arg > 1 && i + arg < count)
                    early = (words[i + arg] & 1u) != 0;
            }
            i += 1 + arg;
        } else {
            i += 1;
        }
    }
    return early;
}

// What zcull's region rule reads of a pass and its depth target
struct ZcullAsk {
    bool on = false;            // the kernel reported zcull's layout
    bool depth = false;         // the pass has a zeta with a depth aspect
    bool cleared = false;       // its depth is cleared at the pass start
    uint32_t layers = 1;        // the pass renders layers [0, layers)
    uint32_t zetaLayers = 1;    // the zeta's
    bool atStorageBase = true;  // the zeta starts at its memory's base (not a layer view of an array)
    // its depth is loaded, and an earlier pass of the command buffer stored its region over this pass's
    // (zcull_planes.h)
    bool loadedRegion = false;
};

// A pass takes a region when its depth target is cleared at its start, as NVK's begin does, or loaded with the region an
// earlier pass stored, as NVK's begin loads its plane; NVK's region is the render area's pixels at any sample count. A
// layered pass's region is as deep as its layers, from the zeta's first
constexpr bool zcullCandidate(const ZcullAsk &a)
{
    return a.on && a.depth && (a.cleared || (a.loadedRegion && a.layers == 1)) && a.layers <= a.zetaLayers &&
           a.atStorageBase;
}

// A pass's zcull: whether it takes a region, the direction its depth tests go, and whether a draw already invalidated it
struct ZcullPass {
    bool candidate = false;
    uint8_t dir = 0;
    bool invalidated = false;
    // gpu.perf.nvn's probes (nvn_probes.h): the bounds a depth-writing program opened, SET_ZCULL with stencil on; each
    // put back at the pass end, as the channel keeps them
    bool boundsOpen = false, stencilOn = false;
    uint32_t criterion = 0;
    bool criterionSeen = false, criterionConflict = false;
    ZcullRegion region;  // the region's layout, from the pass's begin
    bool load = false;   // LOAD_ZCULL from `storage` in the prologue, in place of the depth clear's region
    bool store = false;  // STORE_ZCULL into `storage` at the end
    uint64_t storage = 0, storageBytes = 0;
    int slot = -1;  // the ZcullSlots slot `storage` is
};

inline uint8_t zcullDirection(uint8_t compare)
{
    switch (compare) {  // MTLCompareFunction
    case 1:             // Less
    case 3:             // LessEqual
        return kZcullLess;
    case 4:  // Greater
    case 6:  // GreaterEqual
        return kZcullGreater;
    default:
        return 0;
    }
}

inline bool zcullStencilWrites(const StencilFace &s)
{
    return (s.compare != 7 && s.fail != 0) || s.depthFail != 0;  // a test that can fail, Keep
}

// gpu.perf.nvn's zcull rule probes (Device::probeZcullKeep, debug builds): each bit keeps the region past one rule below.
// Always and NotEqual are the rules under test; FragmentDepth is known to be needed, the probe's positive control.
enum : uint32_t {
    kZcullKeepAlways = 1u << 0,
    kZcullKeepNotEqual = 1u << 1,
    kZcullKeepFragmentDepth = 1u << 2,
};

// Whether INVALIDATE_ZCULL goes before a draw under depth/stencil state `ds` (the pass's targets have depth `depth` and
// stencil `stencil`) of a program that writes depth (`fragmentDepth`) or memory (`fragmentStores`, unless
// `earlyFragmentTests` mandates early depth/stencil tests), or under the shader's tests; once per pass. `keep`: the
// rules a probe skips (kZcullKeep*)
inline bool zcullInvalidates(ZcullPass &z, const DepthStencilDesc &ds, bool depth, bool stencil, bool fragmentDepth,
                             bool shaderTests, bool fragmentStores, bool earlyFragmentTests = false, uint32_t keep = 0)
{
    if (!z.candidate || z.invalidated)
        return false;
    bool unsafe =
        (fragmentDepth && !(keep & kZcullKeepFragmentDepth)) || shaderTests || (fragmentStores && !earlyFragmentTests);
    if (stencil)
        unsafe |= zcullStencilWrites(ds.front) || zcullStencilWrites(ds.back);
    if (depth) {
        unsafe |= ds.depthWrite && ((ds.depthCompare == 7 && !(keep & kZcullKeepAlways)) ||
                                    (ds.depthCompare == 5 && !(keep & kZcullKeepNotEqual)));
        if (const uint8_t dir = zcullDirection(ds.depthCompare)) {
            unsafe |= z.dir && z.dir != dir;
            z.dir = z.dir ? z.dir : dir;
        }
    }
    z.invalidated = unsafe;
    return unsafe;
}

// Track a single pass-wide SET_ZCULL_CRITERION across stencil-testing draws; any draw that can pass
// under ALWAYS, writes stencil on pass, or differs in (func, ref, readMask) disables auto-criterion.
inline void zcullNoteStencilCriterion(ZcullPass &z, const DepthStencilDesc &ds, uint32_t frontRef, uint32_t backRef,
                                      bool stencilOn, bool shaderTests, uint8_t cullMode = 0)
{
    if (!z.candidate || z.invalidated || !stencilOn || z.criterionConflict)
        return;
    if (shaderTests) {
        z.criterionConflict = true;
        z.criterion = 0;
        return;
    }
    const bool checkFront = cullMode != 1;
    const bool checkBack = cullMode != 2;
    if (!checkFront && !checkBack)
        return;
    const auto faceWrites = [](const StencilFace &f) {
        return (f.writeMask & 0xffu) != 0 && (f.fail || f.depthFail || f.pass);
    };
    uint32_t c = 0;
    bool have = false;
    const auto inspect = [&](const StencilFace &f, uint32_t ref) -> bool {
        if (f.compare == 7 || faceWrites(f))
            return false;
        const uint32_t next = zcullCriterion(f.compare, ref & 0xffu, f.readMask & 0xffu);
        if (have && next != c)
            return false;
        c = next;
        have = true;
        return true;
    };
    if ((checkFront && !inspect(ds.front, frontRef)) || (checkBack && !inspect(ds.back, backRef)) || !have) {
        z.criterionConflict = true;
        z.criterion = 0;
        return;
    }
    if (!z.criterionSeen) {
        z.criterion = c;
        z.criterionSeen = true;
    } else if (z.criterion != c) {
        z.criterionConflict = true;
        z.criterion = 0;
    }
}

}  // namespace gm20b
