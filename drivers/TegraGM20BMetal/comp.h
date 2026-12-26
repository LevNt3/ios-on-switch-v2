// SPDX-License-Identifier: MIT
// GM20B colour and depth compression for the driver's pass backings (Device::backing: the zeta and memoryless colour
// targets, one sample or several, and the block-linear image a pass renders a pitch target through). The kernel gives comptags only to BoAlloc memory in physically contiguous, 128 KiB-aligned runs, bound
// with a compressible kind at 128 KiB granularity (TegraGM20BABI.h, drivers/TegraGM20B/TegraGM20BComp.h): a Compressible
// BO, 128 KiB chunks of the kernel's GPU pool, which a fragmented pool serves as well as an empty one. Every engine
// reaching memory through such a binding sees plain texels (the L2 decompresses); anything else (the CPU, the display,
// another binding of the same pages) would see compressed bytes. These targets are written and read only by the 3D engine,
// the texture unit and the copy engine (copyEngineReadsCompressed), through their one compressed binding: never CPU-mapped,
// never scanned out. So none of them is ever resolved. Private textures the app made qualify on the same terms
// (private_comp.h).
//
// Kinds are NVN's on the Tegra X1 (deko3d pickImageMemoryKind; NIL nvc0_choose_pte_kind for the depth formats and sample
// counts it adds), numbered as Maxwell's dev_mmu.h; the kernel's table (nvkm gm200_mmu_kind) demotes each to the kind an
// uncompressed binding of the same layout takes.
//
// A full-target clear of a compressed target to a value the GPU's ZBC table holds writes comptags and no texels. The table
// is the boot one (nvkm gf100_gr_zbc_init and the kernel's opaque black) and what processes added (zbc.h).
#pragma once
#include <atomic>
#include <IOKit/IOReturn.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>
#include "kernel.h"
#include "zbc.h"

namespace gm20b {

constexpr uint64_t kCompGranule = 1ull << 16;
constexpr uint32_t kCompAlignLog2 = 16;

enum : uint32_t {
    kCompKindC32 = 0xdb,   // NV_MMU_PTE_KIND_C32_2CRA
    kCompKindC64 = 0xe9,   // NV_MMU_PTE_KIND_C64_2CRA
    kCompKindC128 = 0xf5,  // NV_MMU_PTE_KIND_C128_2CR
    kCompKindZeta = 0xce,  // NV_MMU_PTE_KIND_ZF32_X24S8_2CSZV
    kCompKindZF32 = 0x86,  // NV_MMU_PTE_KIND_ZF32_2CZ
    kCompKindZ16 = 0x02,   // NV_MMU_PTE_KIND_Z16_2C
};

// Whether the copy engine reads and writes kind `kind`'s texels through that binding as plain ones. Proven for one-sample
// C32_2CRA and C64_2CRA by HW Test gpu.x1.ce_compressed (rule copy.ce_compressed; boot 6, stack-F-v1, 11 Nov): BGRA8 and
// RGBA16Float at 256x256, 320x180 and 1280x720, 24 repeats, every case exact: rendered tiles, ZBC and other full clears and
// clear-plus-half-draw tiles read by it; its whole and half-height writes over rendered and ZBC-cleared tiles read by it and
// the texture unit; copies both ways between a compressed and a plain target. Its rectangles started at the origin, as a
// shadow's do. One-sample ZF32_2CZ by gpu.x1.ce_compressed_depth (boot 19 and boot 21, the context as shipped: d32f_1x=0
// over 16 compressed rounds of shader-test copies both ways). One-sample Z16_2C and ZF32_X24S8_2CSZV (its depth and stencil
// aspect copies too) ship on unread: gpu.gm20b.stored_depth's d16_compressed and d32fs8_compressed arms judge them; so does
// one-sample C128_2CR, which gpu.x1.ce_compressed's RGBA32Float cases judge, and the 2x and 4x colour kinds, whose sample
// grid the copy engine copies when a stored multisampled target moves to plain memory (gpu.x1.ce_compressed's ms cases).
// The multisampled shader-tested zetas, ZF32_MS2/MS4_2CZ and ZF32_X24S8_MS2/MS4_2CSZV, under the context's CSAA_ENABLE
// (0x15b4) of 0 (context.tsv): gpu.x1.ce_compressed_depth's csaa_off arm on boots 19 and 21, d32f_4x, d32s8_2x and
// d32s8_4x each 0 wrong over 16 compressed rounds; d32f_2x is the same kind family, asked by the probe's d32f_2x case.
constexpr bool copyEngineReadsCompressed(uint32_t kind)
{
    switch (kind) {
    case kCompKindC32:
    case kCompKindC64:
    case kCompKindC128:
    case 0xcc:  // C32_MS2_2CRA
    case 0xe2:  // C32_MS4_2CRA
    case 0xcd:  // C64_MS2_2CRA
    case 0xf0:  // C64_MS4_2CRA
    case 0xf7:  // C128_MS2_2CR
    case 0xf9:  // C128_MS4_2CR
    case kCompKindZF32:
    case kCompKindZ16:
    case kCompKindZeta:
    case kCompKindZF32 + 1:  // ZF32_MS2_2CZ
    case kCompKindZF32 + 2:  // ZF32_MS4_2CZ
    case kCompKindZeta + 1:  // ZF32_X24S8_MS2_2CSZV
    case kCompKindZeta + 2:  // ZF32_X24S8_MS4_2CSZV
        return true;
    default:
        return false;
    }
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
// 4x private colour textures made while set take NVN's C32_MS4_2CBR and C64_MS4_2CBR (deko3d image_formats.cpp) in
// place of 2CRA: gpu.perf.nvn's A/B (TegraGM20BMetalProbe.mm, private_comp.h privateCompressedKind)
inline std::atomic<bool> probeMs4Cbr{false};
#endif

// The 2CBR kinds only that probe binds
constexpr bool probeOnlyKind(uint32_t kind)
{
    return kind == 0xe0 || kind == 0xee;
}

// The compressible kind of a block-linear colour target of `bpp`-byte texels at `samples` samples, or of the depth/stencil
// target of Metal format `zeta` (0: colour); 0 when it has none
inline uint32_t compressedKind(uint32_t bpp, uint32_t zeta, uint32_t samples = 1)
{
    const uint32_t ms = samples == 1 ? 0 : samples == 2 ? 1 : samples == 4 ? 2 : 3;
    if (ms > 2)
        return 0;
    switch (zeta) {
    case 0:
        break;
    case 250:  // Depth16Unorm: Z16_2C, _MS2_2C, _MS4_2C
        return 0x02 + ms;
    case 252:  // Depth32Float: ZF32_2CZ, _MS2_2CZ, _MS4_2CZ
        return 0x86 + ms;
    case 260:  // Depth32Float_Stencil8: ZF32_X24S8_2CSZV, _MS2_2CSZV, _MS4_2CSZV
        return kCompKindZeta + ms;
    default:
        return 0;
    }
    static constexpr uint32_t kColour[3][3] = {
        {kCompKindC32, 0xcc, 0xe2},   // C32_2CRA, C32_MS2_2CRA, C32_MS4_2CRA
        {kCompKindC64, 0xcd, 0xf0},   // C64_2CRA, C64_MS2_2CRA, C64_MS4_2CRA
        {kCompKindC128, 0xf7, 0xf9},  // C128_2CR, C128_MS2_2CR, C128_MS4_2CR
    };
    switch (bpp) {
    case 4:
        return kColour[0][ms];
    case 8:
        return kColour[1][ms];
    case 16:
        return kColour[2][ms];
    default:
        return 0;
    }
}

// The compressible kind a stored depth/stencil texture of Metal format `zeta` binds (Device::createOwnedZeta), or 0: one
// sample and one layer, where the copy engine reads that kind as plain texels, as its readback and aspect copies are the
// copy engine's. Depth32Float: gpu.gm20b.stored_depth read compressed_readback_wrong=0 with comptags=1 on boot 19 and 21;
// Depth16Unorm and Depth32Float_Stencil8: its d16_compressed and d32fs8_compressed arms.
inline uint32_t storedZetaKind(bool compression, uint32_t zeta, uint32_t samples, uint32_t layers)
{
    const uint32_t kind = compression && samples == 1 && layers == 1 ? compressedKind(0, zeta) : 0;
    return copyEngineReadsCompressed(kind) ? kind : 0;
}

// The kind gm200_mmu_kind demotes a compressible one to: the zeta format's plain kind (zeta.h kZetaFormatInfo), else
// block-linear colour's
inline uint32_t demotedKind(uint32_t kind)
{
    if (kind >= 0x02 && kind <= 0x04)
        return 0x01;  // Z16
    if (kind >= 0x86 && kind <= 0x88)
        return 0x7b;  // ZF32
    if (kind >= kCompKindZeta && kind <= kCompKindZeta + 2)
        return 0xc3;  // ZF32_X24S8
    return 0xfe;
}

inline uint64_t compBytes(uint64_t bytes)
{
    return (bytes + kCompGranule - 1) & ~(kCompGranule - 1);
}

// The compressible kind of a Device::backing of `bpp`-byte texels with the kernel's compression on: a memoryless zeta's of
// Metal format `zeta`, or a colour target's. The copy engine fills and drains a shadow (`copied`) and the zeta of a pass
// whose draws test in the shader (Depth32Float and multisampled Depth32Float_Stencil8: shader_tests.h), so those
// compress only where copyEngineReadsCompressed holds for their kind. A pitch backing has no compressible kind.
// `zetaProbe`: a debug build's probe of those zetas (gpu.x1.ce_compressed_depth) gives them their kind.
inline uint32_t backingKind(bool compression, bool blockLinear, uint32_t zeta, uint32_t bpp, uint32_t samples,
                            bool copied, bool zetaProbe = false)
{
    if (!compression || !blockLinear)
        return 0;
    const uint32_t kind = compressedKind(bpp, zeta, samples);
    const bool shaderTestCopied = zeta == 252 || (zeta == 260 && samples > 1);
    if (shaderTestCopied && zetaProbe)
        return kind;
    return (copied || shaderTestCopied) && !copyEngineReadsCompressed(kind) ? 0 : kind;
}

// A refusal of compressed memory (the BoAlloc's or the VmBind's kern_return_t, kIOReturnNoSpace for no VA) for want of
// memory: the kernel's pool (its floor, or no whole clean 128 KiB chunk), the comptags or the VA. Only memory given back
// changes that answer. Any other refusal is the request's own fault and has never fired (boot 19 and 21 logged none).
inline bool compShortage(int kr)
{
    return kr == kIOReturnNoMemory || kr == kIOReturnNoResources || kr == kIOReturnNoSpace;
}

// A colour clear's SET_COLOR_CLEAR_VALUE words (clearWords) for a target of Metal format `mtl`: one of the boot ZBC table's
// values. All zero (FERMI_A_ZBC_COLOR_V0_FMT_ZERO) for any format; for 8-bit RGBA and BGRA unorm, opaque white
// (UNORM_ONE) and opaque black (the kernel's A8B8G8R8 and A8R8G8B8 entries); for RGBA32Float, 0 and 1 (RF32_GF32_BF32_AF32).
inline bool zbcBootColor(uint32_t mtl, const uint32_t words[4])
{
    const uint32_t one = 0x3f800000;
    if (!(words[0] | words[1] | words[2] | words[3]))
        return true;
    const bool white = words[0] == one && words[1] == one && words[2] == one && words[3] == one;
    const bool black = !(words[0] | words[1] | words[2]) && words[3] == one;
    if (mtl == 70 || mtl == 71 || mtl == 80 || mtl == 81)  // RGBA8Unorm(_sRGB), BGRA8Unorm(_sRGB)
        return white || black;
    return mtl == 125 && white;  // RGBA32Float
}

// A depth clear's value: the boot table holds 0.0 and 1.0
inline bool zbcBootDepth(float depth)
{
    return depth == 0.0f || depth == 1.0f;
}

// `bytes` in whole `granule`s, rounded up in quarter steps between powers of two, so the next few larger sizes fit what one
// grows to and a class wastes under a quarter of itself
inline uint64_t sizeClassBytes(uint64_t bytes, uint64_t granule)
{
    const uint64_t units = (bytes + granule - 1) / granule;
    uint64_t top = 1;
    while (top * 2 <= units)
        top *= 2;
    const uint64_t step = std::max<uint64_t>(top / 4, 1);
    return (units + step - 1) / step * step * granule;
}

// The compressed memory asked for an image of `bytes`: whole comptag lines in size classes
inline uint64_t compClassBytes(uint64_t bytes)
{
    return sizeClassBytes(bytes, kCompGranule);
}

// Unused this long (command buffers, or time for the backings that hold compressed memory), a backing or a made buffer no
// backing took goes: the commit rule alone keeps everything an idle process made
constexpr uint64_t kCompIdleCommits = 600, kCompIdleNs = 10'000'000'000;
// The compressed-memory thread's soonest look again: what was due and could not go yet (the command buffer being encoded
// holds it, or the GPU has not finished with it)
constexpr uint64_t kCompRecheckNs = 1'000'000'000;

// The earlier of two times something is due, 0 being never
inline uint64_t compSooner(uint64_t a, uint64_t b)
{
    return !a ? b : !b ? a : std::min(a, b);
}

// The compressed-memory thread's sleep, under the device's lock. Memory that will be idle at `due` wakes it only where
// it would sleep past that, and the thread then sleeps until the earlier of what it finds due and what it was woken
// for, even where it finds nothing nearer: memory that empties and fills again between two looks (a compositor's
// intermediates, every frame, handed back by other threads) costs one wake a kCompIdleNs, and backings retired one
// after another one a kCompRecheckNs, not one each time.
struct CompIdleSleep {
    uint64_t armed = 0;  // what it sleeps until; 0: until asked
    uint64_t asked = 0;  // the earliest time a wake asked it to look at
    bool waiting = false;

    // Whether memory idle at `due` (0: none will be) must wake the thread
    bool wakes(uint64_t due)
    {
        if (!waiting || !due || (armed && due >= armed))
            return false;
        asked = compSooner(asked, due);
        armed = asked;
        return true;
    }

    // The thread about to sleep, with `found` the earliest it found due (0: nothing): until when (0: until asked)
    uint64_t sleeps(uint64_t found)
    {
        armed = compSooner(found, asked);
        asked = 0;
        waiting = true;
        return armed;
    }

    void woke()
    {
        waiting = false;
        armed = 0;
    }
};

inline uint64_t compClock()
{
    return uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Whether a backing is stale `now`, with `commits` command buffers committed and `closed` committed or abandoned: last asked
// for at commit count `lastCommit` and closed count `lastClosed`, last committed at `usedNs`. A retired one (no pass takes it
// again) is at once; any after 600 command buffers; one on memory its tag's backings share (compressed, or a memoryless one's
// plain memory: Device::PlainMem) after kCompIdleNs too. One asked for since the last close is in the command buffer being
// encoded: never stale.
inline bool backingStale(uint64_t commits, uint64_t lastCommit, uint64_t closed, uint64_t lastClosed, uint64_t now,
                         uint64_t usedNs, bool retired, bool shared)
{
    if (lastClosed >= closed)
        return false;
    return retired || commits - lastCommit > kCompIdleCommits || (shared && now - usedNs > kCompIdleNs);
}

// Whether a backing a release gives back: none asked for since the last close (in the command buffer being encoded)
inline bool backingIdle(uint64_t closed, uint64_t lastClosed)
{
    return lastClosed < closed;
}

// Whether a made buffer no backing took, made at commit count `madeAt` and `readyNs`, is stale
inline bool readyStale(uint64_t commits, uint64_t madeAt, uint64_t now, uint64_t readyNs)
{
    return commits - madeAt > kCompIdleCommits || now - readyNs > kCompIdleNs;
}

// Compressed memory made off the render thread (Device::compThread_) for the backings that asked for it
struct CompWant {
    uint64_t bytes = 0;
    uint32_t kind = 0;
    bool chunk = false;

    bool operator==(const CompWant &o) const
    {
        return bytes == o.bytes && kind == o.kind && chunk == o.chunk;
    }
};

struct CompBo {
    Bo bo;
    uint32_t kind = 0;
    uint64_t madeAt = 0;   // Device::commitCount_ when it became ready
    uint64_t readyNs = 0;  // and compClock()
};

// Compressed memory under the backings of one tag and kind whose image fits it, each its own view (texture header, layout)
// of the same bytes. Memoryless contents do not outlive their pass, a pass starts behind a wait for idle
// (RenderEncoder::end's prologue) and a device has one channel, so no two passes use it at once; two backings of one pass
// have different tags. Its buffer goes back to the kernel when the last view does.
struct CompMem {
    Bo bo;
    uint32_t kind = 0;
    uint32_t tag = 0;
    uint32_t views = 0;
};

struct CompQueue {
    std::vector<CompWant> wanted;  // asked for, not made yet
    std::vector<CompBo> ready;     // made and bound, no backing took it yet
    // refused for a shortage since this process last gave compressed memory back, which alone may change the answer
    std::vector<CompWant> refused;
    std::vector<std::unique_ptr<CompMem>> mems;

    // Not to be asked for: asked already or made at least as large, or refused for a shortage nothing has eased since
    bool asked(const CompWant &w) const
    {
        if (w.chunk) {
            return std::any_of(wanted.begin(), wanted.end(),
                               [&](const CompWant &x) {
                                   return x.chunk && x.kind == w.kind && x.bytes >= w.bytes;
                               }) ||
                   std::find(refused.begin(), refused.end(), w) != refused.end();
        }
        const auto covers = [&](uint64_t bytes, uint32_t kind) {
            return kind == w.kind && bytes >= w.bytes;
        };
        return std::any_of(wanted.begin(), wanted.end(),
                           [&](const CompWant &x) {
                               return !x.chunk && covers(x.bytes, x.kind);
                           }) ||
               std::any_of(ready.begin(), ready.end(),
                           [&](const CompBo &b) {
                               return covers(b.bo.bytes, b.kind);
                           }) ||
               std::find(refused.begin(), refused.end(), w) != refused.end();
    }

    // The memory new backings of `tag` and `kind` go on: the largest of them; null with none
    CompMem *largest(uint32_t tag, uint32_t kind) const
    {
        CompMem *best = nullptr;
        for (const auto &m : mems)
            if (m->tag == tag && m->kind == kind && (!best || m->bo.bytes > best->bo.bytes))
                best = m.get();
        return best;
    }

    // The smallest made buffer of `kind` holding `bytes`, or ready.end()
    std::vector<CompBo>::iterator fit(uint64_t bytes, uint32_t kind)
    {
        auto best = ready.end();
        for (auto it = ready.begin(); it != ready.end(); ++it)
            if (it->kind == kind && it->bo.bytes >= bytes && (best == ready.end() || it->bo.bytes < best->bo.bytes))
                best = it;
        return best;
    }

    // The kernel refused `w`: a shortage's want waits for memory given back; any other is forgotten, its backing plain
    // and the next want of it a new ask. True: the refusal to log (a shortage's first since memory came back)
    bool refuse(const CompWant &w, bool shortage)
    {
        if (!shortage)
            return true;
        if (std::find(refused.begin(), refused.end(), w) != refused.end())
            return false;
        refused.push_back(w);
        return true;
    }

    // Whether `bytes` of `kind` kept made serves every want refused for a shortage: keeping it then holds back no other
    // ask that giving it back would let through
    bool servesRefusals(uint64_t bytes, uint32_t kind) const
    {
        return std::all_of(refused.begin(), refused.end(), [&](const CompWant &w) {
            return w.kind == kind && w.bytes <= bytes;
        });
    }

    // This process gave compressed memory back: the wants refused for a shortage may be asked again
    void freed()
    {
        refused.clear();
    }
};

}  // namespace gm20b
