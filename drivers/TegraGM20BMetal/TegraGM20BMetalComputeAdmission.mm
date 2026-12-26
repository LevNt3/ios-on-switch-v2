// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalIndirectCompute.h"
#include "compute.h"
#include "compute_lookup.h"
#include "kernel_shadow.h"
#include "kernel_texture.h"
#include "sampler_map.h"
#include "texel_rows.h"
#include "view.h"
#include "xr_pools.h"

namespace {

// Which of a texture's terms refused it: compute.image's b, named in its first line
enum ImageTerm : uint8_t {
    // RGB10A8_2P_XR10 through a view neither its planes' nor its stand-in's: its kernel is keyed by which it reads
    // (heldInPlanes), so a record that reads neither breaks what the key promises
    TermTwoPlanesBare = 2,
    // a converted texture beside a sampler its address map changes, in a record not made under the maps its key states
    // (PackKernel::mapsStated 0: its headers were made under its texture formats' maps, not Texture::addressMap)
    TermConvertedSampler,
};

const char *imageTermName(uint64_t term)
{
    switch (term) {
    case TermTwoPlanesBare:
        return "a kernel record that reads an RGB10A8_2P_XR10 texture through neither its planes nor its stand-in";
    case TermConvertedSampler:
        return "a converted texture's sampler whose modes its address map changes, in a kernel compiled without "
               "the map";
    }
    return "?";
}

NSString *textureFacts(SwitchMetalTexture *t)
{
    MTLTextureDescriptor *d = t->_descriptor;
    const gm20b::Texture &x = t->_raw;
    NSMutableString *s = [NSMutableString
        stringWithFormat:@"%lux%lu format %lu type %lu levels %lu array %lu usage 0x%lx storage %lu kind %d pitch %u "
                         @"va&31 %llu form %s",
                         (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat,
                         (unsigned long)d.textureType, (unsigned long)d.mipmapLevelCount, (unsigned long)d.arrayLength,
                         (unsigned long)d.usage, (unsigned long)d.storageMode, int(t->_kind), x.pitch,
                         (unsigned long long)(x.va & 31), gm20b::kernelTextureFormName(gm20b::kernelTextureForm(x))];
    if (IOSurfaceRef surface = t->_surface) {
        const OSType f = IOSurfaceGetPixelFormat(surface);
        [s appendFormat:@" surface '%c%c%c%c' plane %lu of %zu rows %zu", char(f >> 24), char(f >> 16), char(f >> 8),
                        char(f), (unsigned long)t->_plane, IOSurfaceGetPlaneCount(surface),
                        IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetBytesPerRowOfPlane(surface, t->_plane)
                                                        : IOSurfaceGetBytesPerRow(surface)];
    }
    return s;
}

// A kernel's texture the dispatch cannot bind as its record reads it fails the command buffer with the driver's error;
// the process's first names the texture and the kernel (key) at `slot`
void imageRefused(SwitchMetalCommandBuffer *cb, uint32_t slot, uint64_t term, SwitchMetalTexture *t, uint64_t key)
{
    if (!predLogged(PredComputeImage))
        logPred(PredComputeImage, slot, term,
                [NSString stringWithFormat:@"(%s; texture %@; kernel %016llx)", imageTermName(term), textureFacts(t),
                                           (unsigned long long)key]);
    gm20bComputeFails(cb, gm20b::ComputeFailure::Internal, PredComputeImage, slot, imageTermName(term));
}

// Whether a kernel's samplers can take address map `map` of the converted texture at `slot`. A sampler entry that holds
// its pairs and samples that texture is compiled with its own modes, so only where the map leaves them (sampler_map.h);
// the others where the map changes none of them, or where every texture the kernel binds is under that map.
template <typename Plan, typename State, typename Objects>
bool kernelSamplersMapped(Plan &plan, const State &state, const gm20b::PackKernel &record, const Objects &textures,
                          uint32_t slot, uint8_t map)
{
    bool allMapped = true, unchanged = true, constant = false, kept = true;
    const auto &samplers = plan.samplers[2][state.samplers].objects;
    for (uint32_t i = 0; i < record.entries; ++i) {
        const gm20b::PackKernelEntry &e = record.entry[i];
        __unsafe_unretained SwitchMetalSampler *s = gm20b::kernelEntryKind(e) == gm20b::KernelSampler && e.slot < 16
                                                        ? (__bridge SwitchMetalSampler *)samplers[e.slot]
                                                        : nil;
        const bool leaves =
            !s || gm20b::mapLeavesModes(s->_raw.desc.sAddress, s->_raw.desc.tAddress, s->_raw.desc.rAddress, map);
        if (gm20b::kernelEntryKind(e) == gm20b::KernelTexture && gm20b::kernelTextureSlot(e) < 31 &&
            textures[gm20b::kernelTextureSlot(e)]) {
            __unsafe_unretained SwitchMetalTexture *t =
                (__bridge SwitchMetalTexture *)textures[gm20b::kernelTextureSlot(e)];
            allMapped = allMapped && t->_gm20bOk && t->_raw.addressMap == map;
        } else if (gm20b::kernelEntryKind(e) == gm20b::KernelSampler && gm20b::kernelSamplerPairsKnown(e)) {
            if (gm20b::kernelSamplerPairs(e) >> slot & 1)
                kept = kept && ((e.slot & 0x80) ? gRM->raw->constexprLeaves(e.slot & 0x7f, map) : leaves);
        } else if (gm20b::kernelEntryKind(e) == gm20b::KernelSampler) {
            constant = constant || (e.slot & 0x80);  // a constexpr sampler: its record's header, never mapped
            unchanged = unchanged && leaves;
        }
    }
    return kept && !constant && (unchanged || allMapped);
}

// The record's view of header `b` at its texture entry `x` (view.h)
gm20b::SlotView entryView(const gm20b::PackKernelEntry &x, const gm20b::Texture &b)
{
    if (!x.window)
        return gm20b::SlotView::Own;
    const gm20b::FormatInfo *f = gm20b::formatInfo(b.format);
    return f ? gm20b::slotView(x.window, f->tic0, gm20b::swizzledWord0(f->tic0, b.swizzle), f->bpp,
                               gm20b::blockCompressed(f), f->srgb)
             : gm20b::SlotView::Own;
}

gm20b::SlotView entryViewFast(const gm20b::PackKernelEntry &x, __unsafe_unretained SwitchMetalTexture *t)
{
    if (!x.window)
        return gm20b::SlotView::Own;
    if (__builtin_expect(t->_computeMetaReady.load(std::memory_order_acquire), 1)) {
        const SwitchMetalComputeTexMeta &m = t->_computeMeta;
        return m.hasFormatInfo ? gm20b::slotView(x.window, m.tic0, m.swizzledTic0, m.bpp, m.blockCompressed, m.srgb)
                               : gm20b::SlotView::Own;
    }
    return entryView(x, t->_raw);
}

// Whether the record's entry `x` reads `t` through its stand-in: a load of an extended-range texture whose record views
// the slot as the stand-in's own format (compute.cpp); else it reads the texture's codes
bool readsStandIn(const gm20b::PackKernelEntry &x, __unsafe_unretained SwitchMetalTexture *t, bool writes)
{
    return t && !writes && gm20b::kernelEntryKind(x) == gm20b::KernelTexture && t->_raw.standIn &&
           entryView(x, *t->_raw.standIn) == gm20b::SlotView::Own;
}

// `standIn`: the dispatch reads the texture through its stand-in, drawn from texels a write leaves stale. A two-plane
// texture over pools (xr_pools.h) is a use a plane: its kernels read and store both pools, which need not lie side by side
void addTextureUses(__unsafe_unretained SwitchMetalTexture *t, bool writes, bool standIn,
                    std::vector<gm20b::KernelUse> &uses)
{
    const void *object = (__bridge const void *)t;
    if (gm20b::xrPlanesPooled(t->_raw)) {
        uses.push_back({object, gm20b::kernelTextureSpan(*t->_raw.luma), true, writes, standIn});
        if (t->_raw.chroma && !t->_raw.chroma->memoryless)
            uses.push_back({object, gm20b::kernelTextureSpan(*t->_raw.chroma), true, writes, standIn});
        return;
    }
    if (const gm20b::TexelRows *rows = t->_raw.texelRows) {  // its texels lie in its surface's image (texel_rows.h)
        uses.push_back({object, {rows->import->bo.va, rows->import->layout.bytes}, true, writes, standIn});
        return;
    }
    const gm20b::KernelTextureForm form = gm20b::kernelTextureForm(t->_raw, standIn);
    uses.push_back(
        {object, gm20b::kernelTextureSpan(t->_raw), form == gm20b::KernelTextureForm::Shadow, writes, standIn});
}

gm20b::KernelUse bufferUse(__unsafe_unretained SwitchMetalBuffer *b, uint64_t offset, bool writes)
{
    const uint64_t length = b->_raw.length;
    return {(__bridge const void *)b,
            {b->_raw.va + std::min(offset, length), length - std::min(offset, length)},
            false,
            writes};
}

inline bool textureAdmitSimple(__unsafe_unretained SwitchMetalTexture *t)
{
    const uint8_t state = t->_admitSimple.load(std::memory_order_relaxed);
    if (__builtin_expect(state != 0, 1))
        return state == 1;
    const gm20b::Texture &raw = t->_raw;
    if (!raw.tic)
        return false;
    const bool simple = t->_gm20bOk && !raw.standIn && !raw.xrPlanes && !raw.sampled && !raw.texelRows &&
                        raw.addressMap == 0 && !raw.memoryless && !raw.converted() && !raw.planar && !raw.ycbcr &&
                        !t->_movableBytes;
    t->_admitSimple.store(simple ? 1 : 2, std::memory_order_relaxed);
    return simple;
}

}  // namespace

void kernelUses(SwitchMetalCommandBuffer *cb, size_t at, std::vector<gm20b::KernelUse> &uses)
{
    auto &plan = cb->_plan;
    const auto &dispatch = plan.dispatch(at);
    const auto *kernels = static_cast<const gm20b::ComputeKernelSet<gm20b::ComputeState> *>(dispatch.kernel);
    const auto &state = plan.kernelStates[dispatch.state];
    const auto &bindings = plan.buffers[2][state.buffers];
    const auto &textures = plan.kernelTextures[state.textures].objects;
    uses.clear();
    for (uint8_t region = 0; kernels && region < kernels->count; ++region) {
        const auto &record = *kernels->jobs[region]->value()->rec;
        for (uint32_t i = 0; i < record.entries; ++i) {
            const auto &e = record.entry[i];
            const bool writes = gm20b::kernelEntryWrites(record, i);
            if ((gm20b::kernelEntryKind(e) == gm20b::KernelTexture ||
                 gm20b::kernelEntryKind(e) == gm20b::KernelTexturePlane) &&
                gm20b::kernelTextureSlot(e) < 31 && textures[gm20b::kernelTextureSlot(e)]) {
                __unsafe_unretained SwitchMetalTexture *t =
                    (__bridge SwitchMetalTexture *)textures[gm20b::kernelTextureSlot(e)];
                addTextureUses(t, writes, readsStandIn(e, t, writes), uses);
            } else if (gm20b::kernelEntryKind(e) == gm20b::KernelBuffer && e.slot < 31 &&
                       bindings[e.slot].source == gm20b::BufferBinding::Source::Buffer && bindings[e.slot].object)
                uses.push_back(
                    bufferUse((__bridge SwitchMetalBuffer *)bindings[e.slot].object, bindings[e.slot].offset, writes));
        }
    }
    for (size_t use = dispatch.encoderBegin; use < at; ++use) {
        if (plan.operation(use).op != OpKernelUse)
            continue;
        const SwitchMetalPlanControl &control = plan.control(use);
        __unsafe_unretained id resource = (__bridge id)control.object;
        const bool writes = control.value & MTLResourceUsageWrite;
        if ([resource isKindOfClass:[SwitchMetalTexture class]]) {
            __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)resource;
            addTextureUses(t, writes, !writes && t->_raw.standIn, uses);
        } else if (SwitchMetalBuffer *buffer = cpuBufferOfResource(resource))
            uses.push_back(bufferUse(buffer, 0, writes));
    }
}

bool admitComputeDispatch(__unsafe_unretained SwitchMetalCommandBuffer *cb, size_t at,
                          const gm20b::ComputeKernelSet<gm20b::ComputeState> *kernels, const char **why,
                          bool alreadyReady)
{
    auto &plan = cb->_plan;
    const auto &dispatch = plan.ownDispatch(at);
    const auto &state = plan.kernelStates.own(dispatch.state);
    // each refusal has failed the command buffer first, at the recording and at readiness alike
    auto refuse = [&](const char *message) {
        if (why)
            *why = message;
        return false;
    };
    // the recording admits a dispatch whose kernels are made, and readiness one whose kernels it found made
    if (__builtin_expect(!kernels || (!alreadyReady &&
                                      kernels->state() != gm20b::ComputeKernelSet<gm20b::ComputeState>::State::Ready),
                         0)) {
        constexpr const char *unmade = "a dispatch admitted before its kernels were made: the driver's error";
        gm20bComputeFails(cb, gm20b::ComputeFailure::Internal, PredComputeKernel, 0, unmade);
        return refuse(unmade);
    }
    uint32_t shadowSlots = 0;
    bool admitted = plan.lookupAdmittedKernel(kernels, state.textures, state.samplers, shadowSlots);
    if (__builtin_expect(kernels->count == 1, 1)) {
        const gm20b::ComputeState &cs = *kernels->jobs[0]->value();
        if (__builtin_expect(cs.metaReady && !cs.hasTexPlane, 1)) {
            const auto texAt = [&](uint32_t slot) -> void * {
                return alreadyReady ? plan.kernelTextures.current().objects[slot]
                                    : plan.kernelTextures[state.textures].objects[slot];
            };
            if (!admitted) {
                bool allSimple = true;
                for (uint32_t m = cs.texReadMask | cs.texWriteMask; m; m &= m - 1) {
                    const uint32_t slot = uint32_t(__builtin_ctz(m));
                    __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)texAt(slot);
                    if (t && __builtin_expect(!textureAdmitSimple(t), 0)) {
                        allSimple = false;
                        break;
                    }
                }
                if (__builtin_expect(allSimple, 1)) {
                    if (__builtin_expect(cs.texWindowMask != 0, 0)) {
                        if (__builtin_expect(cs.windowChecksExact, 1)) {
                            for (uint8_t i = 0; i < cs.windowCheckCount; ++i) {
                                const auto &wc = cs.windowChecks[i];
                                __unsafe_unretained SwitchMetalTexture *t =
                                    (__bridge SwitchMetalTexture *)texAt(wc.slot);
                                if (!t)
                                    continue;
                                bool ok = true;
                                if (__builtin_expect(t->_computeMetaReady.load(std::memory_order_acquire), 1)) {
                                    const SwitchMetalComputeTexMeta &m = t->_computeMeta;
                                    if (m.hasFormatInfo) {
                                        const bool ownView =
                                            (wc.word0 == m.tic0 || wc.word0 == m.swizzledTic0) && wc.wantSrgb == m.srgb;
                                        ok = ownView || (!wc.wantSrgb && !m.blockCompressed && wc.texelBytes == m.bpp);
                                    }
                                } else {
                                    const uint32_t win = wc.word0 | (wc.wantSrgb ? gm20b::kKernelWindowSrgb : 0u);
                                    const gm20b::FormatInfo *f = gm20b::formatInfo(t->_raw.format);
                                    ok = !f ||
                                         gm20b::slotView(win, f->tic0, gm20b::swizzledWord0(f->tic0, t->_raw.swizzle),
                                                         f->bpp, gm20b::blockCompressed(f), f->srgb) !=
                                             gm20b::SlotView::None;
                                }
                                if (__builtin_expect(!ok, 0)) {
                                    const uint32_t win = wc.word0 | (wc.wantSrgb ? gm20b::kKernelWindowSrgb : 0u);
                                    NSString *reason = [NSString
                                        stringWithFormat:@"Kernel %016llx's record views texture slot %u in "
                                                         @"texels of another size (header word 0 %08x): %@",
                                                         (unsigned long long)cs.rec->keyHash, wc.slot, win,
                                                         textureFacts(t)];
                                    failCommandBuffer(cb, reason, MTLCommandBufferErrorInternal);
                                    if (why)
                                        *why = "a kernel record that views a texture slot in texels of another size";
                                    return false;
                                }
                            }
                        } else {
                            const gm20b::PackKernel &rec = *cs.rec;
                            for (uint32_t e = 0; e < rec.entries; ++e) {
                                const gm20b::PackKernelEntry &x = rec.entry[e];
                                if (!x.window || gm20b::kernelEntryKind(x) != gm20b::KernelTexture)
                                    continue;
                                const uint8_t slot = gm20b::kernelTextureSlot(x);
                                if (slot >= 31)
                                    continue;
                                __unsafe_unretained SwitchMetalTexture *t = (__bridge SwitchMetalTexture *)texAt(slot);
                                if (t && __builtin_expect(entryViewFast(x, t) == gm20b::SlotView::None, 0)) {
                                    NSString *reason = [NSString
                                        stringWithFormat:@"Kernel %016llx's record views texture slot %u in "
                                                         @"texels of another size (header word 0 %08x): %@",
                                                         (unsigned long long)rec.keyHash, slot, x.window,
                                                         textureFacts(t)];
                                    failCommandBuffer(cb, reason, MTLCommandBufferErrorInternal);
                                    if (why)
                                        *why = "a kernel record that views a texture slot in texels of another size";
                                    return false;
                                }
                            }
                        }
                    }
                    shadowSlots = 0;
                    plan.rememberAdmittedKernel(kernels, state.textures, state.samplers, 0);
                    admitted = true;
                }
            }
            if (__builtin_expect(admitted, 1)) {
                if (!plan.reuseRecentKernelUses(at, kernels)) {
                    const auto slotOf = [](void *ptr) -> uint32_t {
                        return ((__bridge SwitchMetalObject *)ptr)->_stampSlot.load(std::memory_order_relaxed);
                    };
                    gm20b::ResourceUse local[16];
                    size_t count = 0;
                    bool overflow = false;
                    const auto addLocal = [&](void *obj, uint8_t access) {
                        for (size_t i = 0; i < count; ++i) {
                            if (local[i].object == obj) {
                                local[i].access |= access;
                                return;
                            }
                        }
                        if (__builtin_expect(count < 16, 1))
                            local[count++] = {obj, access, slotOf(obj)};
                        else
                            overflow = true;
                    };
                    if (const uint32_t bufMask = cs.bufReadMask | cs.bufWriteMask) {
                        const auto visitBuf = [&](const auto &bindings) {
                            for (uint32_t m = bufMask; m; m &= m - 1) {
                                const uint32_t slot = uint32_t(__builtin_ctz(m));
                                const auto &binding = bindings[slot];
                                if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object) {
                                    const uint8_t access = gm20b::ResourceUse::Read | ((cs.bufWriteMask >> slot & 1u)
                                                                                           ? gm20b::ResourceUse::Write
                                                                                           : 0u);
                                    addLocal(binding.object, access);
                                }
                            }
                        };
                        if (alreadyReady)
                            visitBuf(plan.buffers[2].current());
                        else
                            visitBuf(plan.buffers[2][state.buffers]);
                    }
                    if (const uint32_t texMask = cs.texReadMask | cs.texWriteMask) {
                        for (uint32_t m = texMask; m; m &= m - 1) {
                            const uint32_t slot = uint32_t(__builtin_ctz(m));
                            if (void *tex = texAt(slot)) {
                                const uint8_t access =
                                    gm20b::ResourceUse::Read | gm20b::ResourceUse::Sample |
                                    ((cs.texWriteMask >> slot & 1u) ? gm20b::ResourceUse::Write : 0u);
                                addLocal(tex, access);
                            }
                        }
                    }
                    if (const uint16_t sampMask = cs.sampSlotMask) {
                        const auto visitSamp = [&](const auto &sampObjects) {
                            for (uint16_t m = sampMask; m; m &= uint16_t(m - 1)) {
                                const uint32_t slot = uint32_t(__builtin_ctz(m));
                                if (void *samp = sampObjects[slot])
                                    addLocal(samp, gm20b::ResourceUse::Read);
                            }
                        };
                        if (alreadyReady)
                            visitSamp(plan.samplers[2].current().objects);
                        else
                            visitSamp(plan.samplers[2][state.samplers].objects);
                    }
                    if (__builtin_expect(!overflow, 1)) {
                        plan.setSimpleKernelUses(at, kernels, local, count);
                    } else {
                        plan.setKernelUsesDirect(at, kernels, [&](auto &&emit) {
                            const auto &bindings = plan.buffers[2][state.buffers];
                            for (uint32_t m = cs.bufReadMask | cs.bufWriteMask; m; m &= m - 1) {
                                const uint32_t slot = uint32_t(__builtin_ctz(m));
                                const auto &binding = bindings[slot];
                                if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                                    emit(binding.object,
                                         uint8_t(gm20b::ResourceUse::Read | ((cs.bufWriteMask >> slot & 1u)
                                                                                 ? gm20b::ResourceUse::Write
                                                                                 : 0u)),
                                         slotOf(binding.object));
                            }
                            const auto &texObjects = plan.kernelTextures[state.textures].objects;
                            for (uint32_t m = cs.texReadMask | cs.texWriteMask; m; m &= m - 1) {
                                const uint32_t slot = uint32_t(__builtin_ctz(m));
                                if (void *tex = texObjects[slot])
                                    emit(tex,
                                         uint8_t(gm20b::ResourceUse::Read | gm20b::ResourceUse::Sample |
                                                 ((cs.texWriteMask >> slot & 1u) ? gm20b::ResourceUse::Write : 0u)),
                                         slotOf(tex));
                            }
                            const auto &sampObjects = plan.samplers[2][state.samplers].objects;
                            for (uint16_t m = cs.sampSlotMask; m; m &= uint16_t(m - 1)) {
                                const uint32_t slot = uint32_t(__builtin_ctz(m));
                                if (void *samp = sampObjects[slot])
                                    emit(samp, gm20b::ResourceUse::Read, slotOf(samp));
                            }
                        });
                    }
                }
                if (__builtin_expect(dispatch.arguments != nullptr || dispatch.stageInBuffer != nullptr, 0))
                    plan.addUses(at, {{dispatch.arguments, gm20b::ResourceUse::Read},
                                      {dispatch.stageInBuffer, gm20b::ResourceUse::Read}});
                plan.resolveDispatch(at, kernels, shadowSlots);
                return true;
            }
        }
    }
    if (!admitted) {
        const auto &textures = plan.kernelTextures[state.textures].objects;
        for (uint8_t region = 0; region < kernels->count; ++region) {
            const auto *k = kernels->jobs[region]->value();
            const gm20b::PackKernel &rec = *k->rec;
            for (uint32_t e = 0; e < rec.entries; e++) {
                const gm20b::PackKernelEntry &x = rec.entry[e];
                const bool texture = gm20b::kernelEntryKind(x) == gm20b::KernelTexture ||
                                     gm20b::kernelEntryKind(x) == gm20b::KernelTexturePlane;
                if (!texture)
                    continue;
                const uint8_t slot = gm20b::kernelTextureSlot(x);
                __unsafe_unretained SwitchMetalTexture *t =
                    slot < 31 ? (__bridge SwitchMetalTexture *)textures[slot] : nil;
                if (!t)
                    continue;
                if (__builtin_expect(textureAdmitSimple(t), 1)) {
                    if (__builtin_expect(x.window != 0 && entryViewFast(x, t) == gm20b::SlotView::None, 0)) {
                        NSString *reason =
                            [NSString stringWithFormat:@"Kernel %016llx's record views texture slot %u in "
                                                       @"texels of another size (header word 0 %08x): %@",
                                                       (unsigned long long)rec.keyHash, slot, x.window, textureFacts(t)];
                        failCommandBuffer(cb, reason, MTLCommandBufferErrorInternal);
                        if (why)
                            *why = "a kernel record that views a texture slot in texels of another size";
                        return false;
                    }
                    continue;
                }
                const bool writes = gm20b::kernelEntryWrites(rec, e);
                // a load of an extended-range texture binds its stand-in where the record's view is the stand-in's own,
                // else its codes (compute.cpp)
                const bool standIn = readsStandIn(x, t, writes);
                const gm20b::KernelTextureForm form = gm20b::kernelTextureForm(t->_raw, standIn);
                if (form == gm20b::KernelTextureForm::Shadow || gm20b::xrPlanesPooled(t->_raw))
                    shadowSlots |= 1u << slot;
                // a sampler entry that holds its pairs samples a converted texture with the modes its kernel was compiled
                // with, right where the texture's map leaves them; the others, not paired with a texture as a draw's
                // handles are, take its map where it changes none of them, or where every texture the kernel binds is
                // under that one map. A record made under the maps its key states (mapsStated: the key holds each
                // texture's own) is right as made.
                if (__builtin_expect(form == gm20b::KernelTextureForm::Converted && t->_raw.addressMap &&
                                         !rec.mapsStated &&
                                         !kernelSamplersMapped(plan, state, rec, textures, slot, t->_raw.addressMap),
                                     0)) {
                    imageRefused(cb, slot, TermConvertedSampler, t, rec.keyHash);
                    return refuse(imageTermName(TermConvertedSampler));
                }
                if (__builtin_expect(form == gm20b::KernelTextureForm::NoHeader && writes, 0)) {
                    failCommandBuffer(
                        cb,
                        [NSString stringWithFormat:@"A kernel stores a texture with no memory a shader can "
                                                   @"address (memoryless, or a depth texture without "
                                                   @"MTLTextureUsageShaderRead): %@",
                                                   textureFacts(t)],
                        MTLCommandBufferErrorInvalidResource);
                    if (why)
                        *why = "a kernel stores a texture with no memory a shader can address";
                    return false;
                }
                const bool twoPlanes = form == gm20b::KernelTextureForm::TwoPlanes;
                // a load of a texture made without ShaderRead, which Metal's validation stops
                if (__builtin_expect(twoPlanes && !writes && !(t->_descriptor.usage & MTLTextureUsageShaderRead), 0)) {
                    NSString *reason = [NSString
                        stringWithFormat:@"A kernel loads an RGB10A8_2P_XR10 texture made without ShaderRead: %@",
                                         textureFacts(t)];
                    failCommandBuffer(cb, reason, MTLCommandBufferErrorInvalidResource);
                    if (why)
                        *why = "a kernel loads an RGB10A8_2P_XR10 texture made without ShaderRead";
                    return false;
                }
                // a two-plane texture is reached through its planes (compute.cpp): its color words at the slot's entry,
                // its alpha bytes at its plane entry, each through a view of its own texel size
                const gm20b::Texture *plane = !twoPlanes                                               ? nullptr
                                              : gm20b::kernelEntryKind(x) == gm20b::KernelTexturePlane ? t->_raw.chroma
                                                                                                       : t->_raw.luma;
                if (__builtin_expect(twoPlanes && !standIn && (!plane || entryView(x, *plane) == gm20b::SlotView::None),
                                     0)) {
                    imageRefused(cb, slot, TermTwoPlanesBare, t, rec.keyHash);
                    return refuse(imageTermName(TermTwoPlanesBare));
                }
                // drawn from its codes as the encoder begins (encodeRaw's standIns), and again before a dispatch of it
                // that a write since reached (kernel_shadow.h KernelUse::derived)
                if (__builtin_expect(standIn, 0)) {
                    shadowSlots |= 1u << slot;
                    cb->_standIns.raise();
                    if (t->_raw.xrPlanes)
                        cb->_xrStandIns.insert(t);
                }
                const gm20b::SlotView view = !t->_raw.tic || standIn ? gm20b::SlotView::Own
                                             : twoPlanes             ? entryView(x, *plane)
                                                                     : entryViewFast(x, t);
                // a record that views a slot in texels of another size is a pack or compiler defect (neither pack holds
                // one): the command buffer fails, naming it
                if (__builtin_expect(view == gm20b::SlotView::None, 0)) {
                    NSString *reason =
                        [NSString stringWithFormat:@"Kernel %016llx's record views texture slot %u in "
                                                   @"texels of another size (header word 0 %08x): %@",
                                                   (unsigned long long)rec.keyHash, slot, x.window, textureFacts(t)];
                    failCommandBuffer(cb, reason, MTLCommandBufferErrorInternal);
                    if (why)
                        *why = "a kernel record that views a texture slot in texels of another size";
                    return false;
                }
            }
        }
        plan.rememberAdmittedKernel(kernels, state.textures, state.samplers, shadowSlots);
    }
    plan.setKernelUsesDirect(at, kernels, [&](auto &&emit) {
        const auto slotOf = [](void *ptr) -> uint32_t {
            return ptr ? ((__bridge SwitchMetalObject *)ptr)->_stampSlot.load(std::memory_order_relaxed) : 0u;
        };
        const auto &bindings = plan.buffers[2][state.buffers];
        const auto &texObjects = plan.kernelTextures[state.textures].objects;
        const auto &sampObjects = plan.samplers[2][state.samplers].objects;
        for (uint8_t region = 0; region < kernels->count; ++region) {
            const auto &record = *kernels->jobs[region]->value()->rec;
            for (uint32_t i = 0; i < record.entries; ++i) {
                const auto &entry = record.entry[i];
                const uint8_t access =
                    gm20b::ResourceUse::Read | (gm20b::kernelEntryWrites(record, i) ? gm20b::ResourceUse::Write : 0);
                if (gm20b::kernelEntryKind(entry) == gm20b::KernelBuffer && entry.slot < 31) {
                    const auto &binding = bindings[entry.slot];
                    if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                        emit(binding.object, access, slotOf(binding.object));
                } else if ((gm20b::kernelEntryKind(entry) == gm20b::KernelTexture ||
                            gm20b::kernelEntryKind(entry) == gm20b::KernelTexturePlane) &&
                           gm20b::kernelTextureSlot(entry) < 31) {
                    if (void *tex = texObjects[gm20b::kernelTextureSlot(entry)])
                        emit(tex, uint8_t(access | gm20b::ResourceUse::Sample), slotOf(tex));
                } else if (gm20b::kernelEntryKind(entry) == gm20b::KernelSampler && entry.slot < 16) {
                    if (void *samp = sampObjects[entry.slot])
                        emit(samp, gm20b::ResourceUse::Read, slotOf(samp));
                }
            }
        }
    });
    if (__builtin_expect(dispatch.arguments != nullptr || dispatch.stageInBuffer != nullptr, 0))
        plan.addUses(
            at, {{dispatch.arguments, gm20b::ResourceUse::Read}, {dispatch.stageInBuffer, gm20b::ResourceUse::Read}});
    plan.resolveDispatch(at, kernels, shadowSlots);
    return true;
}

int computeReadiness(SwitchMetalCommandBuffer *cb, const SwitchMetalSegment &range, const char **why,
                     std::vector<std::function<bool()>> &compileWaits)
{
    using Job = gm20b::ComputeKernelSet<gm20b::ComputeState>;
    const auto &dispatches = cb->_plan.pendingComputes(range.from, range.to);
    if (dispatches.empty())
        return 1;
    bool pending = false;
    for (size_t at : dispatches) {
        auto *job = static_cast<Job *>(cb->_plan.dispatch(at).pending);
        std::function<void()> observer;
        const bool firstSeen = cb->_variantObserved.insert(job).second;
        if (firstSeen) {
            void *queue = (__bridge void *)cb->_queue;
            observer = [queue] {
                wakeSubmit(queue);
            };
        }
        const auto state = job->observe(std::move(observer));
        if (state == Job::State::Failed)
            return -2;
        if (state == Job::State::Refused) {
            hit(cb, PredComputeKernel, at);
            nameFailure(cb, PredComputeKernel);
            *why = "a compute kernel the shader compiler refused";
            return -1;
        }
        if (state == Job::State::Pending) {
            pending = true;
            if (firstSeen) {
                __weak SwitchMetalCommandBuffer *weakCb = cb;
                job->observeWait([weakCb] {
                    if (SwitchMetalCommandBuffer *strong = weakCb)
                        gm20bNoteCompileWaitReady(strong);
                });
            }
            for (const auto &held : cb->_computeJobs)
                if (held.get() == job) {
                    compileWaits.push_back([keep = held] {
                        return keep->waitPending();
                    });
                    break;
                }
        }
    }
    if (pending)
        return 0;
    bool accepted = true;
    for (size_t at : dispatches) {
        auto *job = static_cast<Job *>(cb->_plan.dispatch(at).pending);
        if (!admitComputeDispatch(cb, at, job, why)) {
            accepted = false;
            break;
        }
    }
    cb->_plan.invalidateUses();
    cb->_plan.prepareRange(range.from, range.to);
    return accepted ? 1 : -1;
}

// AGX runs none of a compute unit's dispatches once a predication Start or an EndDoWhile in it names no buffer, and
// completes the command buffer (an M4 Max: c38-audit/m2v-compute/probe): the dispatches before it too, and those of
// the unit's other compute encoders. A blit, a pass, an event signal or wait, or another dispatch type between
// encoders ends the unit, as gm20b::CommandBuffer::endPredicationUnit ends it.
bool gm20bComputeUnitWithheld(SwitchMetalCommandBuffer *cb, size_t at, bool serial)
{
    const SwitchMetalCommandPlan &plan = cb->_plan;
    const auto ends = [serial](const Cmd &c) {
        return c.op == OpBlit || c.op == OpRender || c.op == OpSignalEvent || c.op == OpWaitEvent ||
               (c.op == OpCompute && (c.a == MTLDispatchTypeSerial) != serial);
    };
    const auto withholds = [](const Cmd &c) {
        return c.op == OpPredicate && !c.obj &&
               (c.stage == gm20b::PredicateRecords::StartIf || c.stage == gm20b::PredicateRecords::StartWhile ||
                c.stage == gm20b::PredicateRecords::EndDoWhile);
    };
    for (size_t k = at; k < plan.size() && !ends(plan.legacy(k)); ++k)
        if (withholds(plan.legacy(k)))
            return true;
    // back from `at` an encoder's commands come before the OpCompute that says whether they are of the unit: each run
    // back to an OpCompute counts only where that OpCompute is of the unit's dispatch type, other work stopping the scan
    for (size_t k = at; k > 0;) {
        size_t open = k;
        bool withheld = false;
        while (open > 0 && plan.legacy(open - 1).op != OpCompute && !ends(plan.legacy(open - 1)))
            withheld = withholds(plan.legacy(--open)) || withheld;
        if (open == 0 || ends(plan.legacy(open - 1)))
            return false;
        if (withheld)
            return true;
        k = open - 1;
    }
    return false;
}
