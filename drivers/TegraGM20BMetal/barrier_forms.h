// SPDX-License-Identifier: MIT
// The barrier each encoder of a command buffer opens with, by the engine of the work encoded before it: today's drain
// (switch_gm20b_pass_barrier, WAIT_FOR_IDLE) or a relaxed form where a HW Test probe proved the chip orders the change
// without it. Production takes each rule's form (Rule); hw_test_app's barrier probes force the others (probe_forms.h).
//  - rule barrier.switch_drain: a change of subchannel waits for the engine left behind (nvk_cmd_buffer.c:678-687), so
//    no WAIT_FOR_IDLE goes in at 3D to copy or 2D, copy or 2D to 3D, and 3D to compute; the tiled flush that ends a pass
//    and the NO_WFI invalidates stay. gpu.x1.subchannel_switch_drain held in all 13 cells on boots 8, 14, 15, 19 and 21
//    (hazard arm differing in every cell, 30,646 switches on boot 21). Nothing compute wrote was read after a switch
//    there, and no copy fed compute: those changes keep the drain.
//  - rule barrier.entry_no_drain: a job opens with the planner's invalidates (what it reads: headers, samplers,
//    constants, shader and texture data) and no flush or wait, and its first encoder with nothing, after the job before
//    it ended with its fence's RELEASE_WFI on the same channel (event_release.h). Judged by gpu.x1.job_boundary_idle
//    against entry_none, the first arm there that can see a hazard at a job's entry.
//  - rule barrier.pass_pixel: between two passes, PIXEL_SHADER_BARRIER and the texture invalidate it orders (0x0f74),
//    where pass_hazard.h finds every dependency on the passes since the last drain in a cell gpu.x1.pass_pixel_barrier
//    held in.
#pragma once
#include <cstdint>
#include "../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../../kits/SwitchGM20BEmit/SwitchGM20BEmitBarrier.h"
#include "compute_opening.h"
#include "push.h"

namespace gm20b {

enum class BarrierEngine : uint8_t {
    None,  // nothing yet: the job's first work
    ThreeD,
    Copy,  // a blit encoder: the copy and 2D engines
    Compute
};

enum class PassForm : uint8_t {
    Rule,
    Today,
    PixelOrdered,  // PIXEL_SHADER_BARRIER, then the texture invalidate it orders (0x0f74)
    None
};

enum class EntryForm : uint8_t {
    Rule,
    Today,
    Planner,  // headers, samplers, constants, shader and texture data invalidated, nothing flushed or waited for
    Bare,     // headers and samplers only (and the instructions where the heap grew, as today)
    None      // the instructions where the heap grew alone: what job 0 left in every other cache stays
};

enum class SwitchForm : uint8_t {
    Rule,
    Today,
    NoWfi,         // the engine change instead of the wait; the tiled flush and the invalidates stay (NO_WFI forms)
    NoWfiNoFlush,  // and no tiled flush at the end of a pass
    None           // no wait, flush or data invalidate at an engine change
};

struct BarrierForms {
    PassForm pass = PassForm::Rule;
    EntryForm entry = EntryForm::Rule;
    SwitchForm switchForm = SwitchForm::Rule;
};

// What an opening emitted: today's drain, nothing (a relaxed entry's first encoder), a relaxed pass or engine change
enum class Opened : uint8_t {
    Today,
    First,
    Pass,
    Switch
};

constexpr bool switchDrainProven(BarrierEngine before, BarrierEngine next)
{
    return (before == BarrierEngine::ThreeD && (next == BarrierEngine::Copy || next == BarrierEngine::Compute)) ||
           (before == BarrierEngine::Copy && next == BarrierEngine::ThreeD) ||
           (before == BarrierEngine::Compute && (next == BarrierEngine::ThreeD || next == BarrierEngine::Copy));
}

constexpr SwitchForm switchFormFor(SwitchForm asked, BarrierEngine before, BarrierEngine next)
{
    if (asked != SwitchForm::Rule)
        return asked;
    return switchDrainProven(before, next) ? SwitchForm::NoWfi : SwitchForm::Today;
}

constexpr bool relaxed(SwitchForm f)
{
    return f != SwitchForm::Rule && f != SwitchForm::Today;
}

constexpr bool relaxed(EntryForm f)
{
    return f != EntryForm::Rule && f != EntryForm::Today;
}

constexpr EntryForm entryFormFor(EntryForm asked)
{
    return asked != EntryForm::Rule ? asked : EntryForm::Planner;
}

constexpr bool keepsTiledFlush(SwitchForm f)
{
    return f != SwitchForm::NoWfiNoFlush && f != SwitchForm::None;
}

namespace barrier_forms_detail {

// kit.h's kit(), which this header cannot include beside the host tests (transfer.h needs the kernel's ABI)
template <typename Emit, typename... Args> void barrier(Push &p, Emit emit, Args &&...args)
{
    nv_push n;
    nv_push_init(&n, p.at, size_t(p.end - p.at), SUBC_MASK_ALL);
    emit(&n, static_cast<Args &&>(args)...);
    p.at = n.end;
}

}  // namespace barrier_forms_detail

// A submission's prologue after its stamp, for an entry form other than today's: what the job reads invalidated by the
// form, nothing flushed or waited for (the job before ended with its fence's RELEASE_WFI). Answers the
// INVALIDATE_SHADER_CACHES_NO_WFI data word commit gives the INSTRUCTION bit where the heap grew. When `samplerSlot` or
// `headerSlot` is non-null, a 1-word NOP placeholder is reserved for commit() to patch only if the pool was written.
inline uint32_t *entryOpening(Push &p, EntryForm f, uint32_t **samplerSlot = nullptr, uint32_t **headerSlot = nullptr,
                              uint32_t **texDataSlot = nullptr)
{
    if (f != EntryForm::None) {
        if (samplerSlot) {
            *samplerSlot = p.at;
            *p.at++ = Push::hdr(4, SUBC_3D, NVB197_NO_OPERATION, 0);
        } else {
            p.m(NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI, 0);
        }
        if (headerSlot) {
            *headerSlot = p.at;
            *p.at++ = Push::hdr(4, SUBC_3D, NVB197_NO_OPERATION, 0);
        } else {
            p.m(NVB197_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, 0);
        }
    }
    constexpr uint32_t data = NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE),
                       constant = NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE);
    const bool eagerData = f == EntryForm::Planner && !texDataSlot;
    p.inc(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI, {eagerData ? data | constant : 0u});
    uint32_t *word = p.at - 1;
    if (f == EntryForm::Planner) {
        if (texDataSlot) {
            *texDataSlot = p.at;
            *p.at++ = Push::hdr(4, SUBC_3D, NVB197_NO_OPERATION, 0);
        } else {
            barrier_forms_detail::barrier(p, switch_gm20b_invalidate_texture_data);
        }
    }
    return word;
}

// A pass's opening (today switch_gm20b_pass_drain without the tiled flush, which the pass before ends with).
// When `alreadyIdle` is true (previous 3D pass body ended with implicit-WFI INVALIDATE_SHADER_CACHES), skip a second WFI
// and emit only the NO_WFI consumer invalidates. When `flushShader` is true (a prior 3D pass deferred its SM data flush),
// emit one implicit-WFI INVALIDATE_SHADER_CACHES(FLUSH_DATA | DATA) plus NO_WFI consumer invalidates instead of a separate
// WAIT_FOR_IDLE.
inline Opened passOpening(Push &p, PassForm pass, SwitchForm switchForm, EntryForm entry, BarrierEngine before,
                          bool invalidateConstants = false, bool alreadyIdle = false, bool flushShader = false)
{
    constexpr uint32_t kFlushData = NVDEF(NVB197, INVALIDATE_SHADER_CACHES, FLUSH_DATA, TRUE),
                       kData = NVDEF(NVB197, INVALIDATE_SHADER_CACHES, DATA, TRUE),
                       kDataNoWfi = NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE),
                       kConstNoWfi = NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE);
    if (before == BarrierEngine::None && relaxed(entry))
        return Opened::First;
    if (before == BarrierEngine::ThreeD && (pass == PassForm::PixelOrdered || pass == PassForm::None)) {
        if (pass == PassForm::PixelOrdered) {
            p.m(NVB197_PIXEL_SHADER_BARRIER, 0);
            p.m(SWITCH_NVB197_INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED, 0);
        }
        return Opened::Pass;
    }
    if ((before == BarrierEngine::Copy || before == BarrierEngine::Compute) && relaxed(switchForm)) {
        if (switchForm != SwitchForm::None) {
            p.m(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI, kDataNoWfi | kConstNoWfi);
            p.m(NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
        }
        return Opened::Switch;
    }
    if (before == BarrierEngine::ThreeD && (alreadyIdle || flushShader)) {
        if (flushShader)
            p.m(NVB197_INVALIDATE_SHADER_CACHES, kFlushData | kData);
        p.m(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI, kDataNoWfi | (invalidateConstants ? kConstNoWfi : 0u));
        p.m(NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
        return Opened::Today;
    }
    const bool invConst = invalidateConstants || before != BarrierEngine::ThreeD;
    p.m(NVB197_WAIT_FOR_IDLE, 0);
    p.m(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI, kDataNoWfi | (invConst ? kConstNoWfi : 0u));
    p.m(NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
    return Opened::Today;
}

// A blit encoder's opening: what the render work before wrote is complete before the copy engine reads it (NVK: a WFI on
// the 3D subchannel; the switch to the copy subchannel then waits for the 3D engine anyway)
inline Opened blitOpening(Push &p, SwitchForm switchForm, EntryForm entry, BarrierEngine before,
                          bool flushShader = false)
{
    if (before == BarrierEngine::None && relaxed(entry))
        return Opened::First;
    if (flushShader) {
        barrier_forms_detail::barrier(p, switch_gm20b_invalidate_shader_caches,
                                      uint32_t(SWITCH_GM20B_SHADER_FLUSH_DATA | SWITCH_GM20B_SHADER_DATA));
        return before != BarrierEngine::None && before != BarrierEngine::Copy && relaxed(switchForm) ? Opened::Switch
                                                                                                     : Opened::Today;
    }
    if (before != BarrierEngine::None && before != BarrierEngine::Copy && relaxed(switchForm))
        return Opened::Switch;
    p.m(NVB197_WAIT_FOR_IDLE, 0);
    return Opened::Today;
}

// A compute encoder's opening: the scheduler's cache always, and header/sampler caches when dirty; the flush and
// data invalidates by the form. When `alreadyIdle` is true (previous compute encoder ended with implicit-WFI
// computeRelease), skip a second WFI and emit NO_WFI consumer invalidates.
inline Opened computeEncoderOpening(Push &p, SwitchForm switchForm, EntryForm entry, BarrierEngine before,
                                    bool alreadyIdle = false, bool invalidateSamplers = true,
                                    bool invalidateHeaders = true, bool flushShader = false)
{
    constexpr uint32_t flushData = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, FLUSH_DATA, TRUE),
                       data = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, DATA, TRUE),
                       constant = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, CONSTANT, TRUE);
    constexpr uint32_t dataNoWfi = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE),
                       constantNoWfi = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE);
    const auto emitHeaders = [&] {
        p.m(NVB1C0_INVALIDATE_SKED_CACHES, 0, SUBC_COMPUTE);
        if (invalidateSamplers)
            p.m(NVB1C0_INVALIDATE_SAMPLER_CACHE_NO_WFI, 0, SUBC_COMPUTE);
        if (invalidateHeaders)
            p.m(NVB1C0_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, 0, SUBC_COMPUTE);
    };
    const bool first = before == BarrierEngine::None && relaxed(entry);
    const bool switched = (before != BarrierEngine::None && before != BarrierEngine::Compute && relaxed(switchForm)) ||
                          (before == BarrierEngine::Compute && alreadyIdle);
    if (!first && !switched) {
        p.m(NVB1C0_INVALIDATE_SHADER_CACHES, flushData | data | constant, SUBC_COMPUTE);
        p.m(NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0, SUBC_COMPUTE);
        emitHeaders();
        return Opened::Today;
    }
    if (switched && flushShader) {
        p.m(NVB1C0_INVALIDATE_SHADER_CACHES, flushData | data | constant, SUBC_COMPUTE);
        p.m(NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0, SUBC_COMPUTE);
    } else if (switched && switchForm != SwitchForm::None) {
        p.m(NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI, dataNoWfi | constantNoWfi, SUBC_COMPUTE);
        p.m(NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0, SUBC_COMPUTE);
    }
    emitHeaders();
    return first ? Opened::First : Opened::Switch;
}

}  // namespace gm20b
