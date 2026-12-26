// SPDX-License-Identifier: MIT
// See render_encoder.h (RenderEncoder::prepare: a draw's state, set 0 and barriers).
#include "nvn_probes.h"
#include "lock.h"
#include "clear_box.h"
#include "icb.h"
#include "dynamic_push.h"
#include "bound_texture.h"
#include "gpu.h"
#include "layers.h"
#include "kit.h"
#include "mme.h"
#include "cbuf.h"
#include "residual.h"
#include "sampler_map.h"
#include "mixed_samples.h"
#include "multisample.h"
#include "rotated_pass.h"
#include "fragment_tests.h"
#include "shader_tests.h"
#include "shader_test_push.h"
#include "srgb_table.h"
#include "storage.h"
#include "tiled_cache.h"
#include "view.h"
#include "xr_pass.h"
#include "written_textures.h"

#include <mach/mach_time.h>
#include <os/log.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "gm20b_gpu_internal.h"

namespace gm20b {

namespace {
// The viewport's words (scale X Y Z, offset X Y Z as floats' bits, then each clip's x | width << 16) as the kit's state
switch_gm20b_viewport_state viewportState(const uint32_t w[8])
{
    switch_gm20b_viewport_state v = {};
    memcpy(v.scale, w, sizeof v.scale);
    memcpy(v.offset, w + 3, sizeof v.offset);
    v.clip_x = uint16_t(w[6]);
    v.clip_width = uint16_t(w[6] >> 16);
    v.clip_y = uint16_t(w[7]);
    v.clip_height = uint16_t(w[7] >> 16);
    return v;
}

constexpr uint32_t kRtLayerFromShader = NVDEF(NVB197, SET_RT_LAYER, CONTROL, GEOMETRY_SHADER_SELECTS_LAYER);

// Whether a draw may store into `t` through a record whose programs were compiled for `compiled`: its own format, or an
// RGB10A8_2P_XR10 (_sRGB) texel buffer over a surface's plane, held as BGR10_XR's (BGR10_XR_sRGB's) words, which its
// format's programs store alone
bool storesAs(const Texture &t, uint32_t compiled)
{
    constexpr uint32_t kBgr10Xr = 554, kBgr10XrSrgb = 555;
    return t.format == compiled || (t.type == kTexelBufferType && twoPlaneXr(compiled) &&
                                    t.format == (compiled == kRgb10A8XrSrgb ? kBgr10XrSrgb : kBgr10Xr));
}
}  // namespace

uint32_t nvTopology(uint32_t mtl)
{
    return icb::topology(mtl);
}

// Viewports and scissors 1 .. count - 1 as NVK writes viewport j (nvk_emit_viewport, nvk_emit_scissor), through a turned
// pass's transform and its clip-space swizzle at each index (index 0's is the pass's prologue's)
void RenderEncoder::emitViewports(Push &p)
{
    if (!views_.extra) {
        views_.dirtyViewports = views_.dirtyScissors = 0;
        return;
    }
    const ViewportArray::Extra &extra = *views_.extra;
    for (uint32_t dirty = views_.dirtyViewports; dirty; dirty &= dirty - 1) {
        const uint32_t j = uint32_t(__builtin_ctz(dirty));
        switch_gm20b_viewport_state v = viewportState(extra.viewport[j]);
        turnViewport(rot_, v);
        kit(p, switch_gm20b_viewport, j, &v);
        if (rot_.turned() && !(views_.swizzled >> j & 1)) {
            kit(p, switch_gm20b_viewport_swizzle, j, rot_.swizzle());
            views_.swizzled |= 1u << j;
        }
    }
    for (uint32_t dirty = views_.dirtyScissors; dirty; dirty &= dirty - 1) {
        const uint32_t j = uint32_t(__builtin_ctz(dirty));
        const ScissorBox &b = extra.scissor[j];
        const Rect s = planeRect(b.x0, b.y0, b.x1, b.y1);
        kit(p, switch_gm20b_scissor, j, uint16_t(s.x0), uint16_t(s.x1), uint16_t(s.y0), uint16_t(s.y1));
    }
    views_.dirtyViewports = views_.dirtyScissors = 0;
}

// The colour targets the pass binds: through its last attachment (CommandBuffer::render's targets)
uint32_t RenderEncoder::colorTargets() const
{
    uint32_t count = 0;
    for (uint32_t j = 0; j < pass_.count && j < 8; j++)
        if (pass_.color[j].texture)
            count = j + 1;
    return count;
}

// Set-0 entry `e` of `pl` into `set`, its buffer's bind residual into `prepared`; false: the draw is refused (`why`)
__attribute__((always_inline)) inline bool RenderEncoder::writeSetEntry(Pipeline *pl, const PackEntry &e, uint32_t *set,
                                                                        SetResiduals &prepared, const char **why,
                                                                        bool *memoryChanged)
{
    Device &d = *dev_;
    const PackPipeline &r = *pl->rec;
    uint32_t *at = set + e.offset / 4;
    const auto write4 = [&](uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        if (memoryChanged && !*memoryChanged && (at[0] != w0 || at[1] != w1 || at[2] != w2 || at[3] != w3))
            *memoryChanged = true;
        at[0] = w0;
        at[1] = w1;
        at[2] = w2;
        at[3] = w3;
    };
    if (__builtin_expect(e.kind == EntryUbo, 1)) {
        const Bound &b = bufs_[e.stage - 1][e.slot];
        if (__builtin_expect(b.named && !b.buffer && !bufferStorage(e), 1)) {
            if (b.va) {
                cb_->noteVolatileShaderInput();
                if (__builtin_expect((b.va & 255u) == 0, 1)) {
                    uint32_t range = (b.size + 15u) & ~15u;
                    if (range > 0x10000u)
                        range = 0x10000u;
                    if (const uint32_t window = (uint32_t(e.sampler) | uint32_t(e.pad) << 8) * 16u;
                        window && window < range)
                        range = window;
                    range = (range + 255u) & ~255u;
                    if (__builtin_expect(
                            (prepared.residualMask | prepared.spilled[0].mask | prepared.spilled[1].mask) != 0, 0)) {
                        if (const int word = bufferResidualWord(e); word >= 0) {
                            if (spilledWord(word)) {
                                prepared.spilled[e.stage == 1 ? 0 : 1].set(word, 0);
                            } else if (prepared.residualMask >> word & 1) {
                                prepared.residuals[word] = 0;
                            }
                        }
                    }
                    write4(uint32_t(b.va), uint32_t(b.va >> 32), range, 0);
                    return true;
                }
            }
            BufferDescriptor desc;
            if (!bufferDescriptor(e, b.va, b.size, desc))
                desc.residual = 0;
            if (const int word = bufferResidualWord(e); __builtin_expect(word >= 0, 0)) {
                if (spilledWord(word)) {
                    prepared.spilled[e.stage == 1 ? 0 : 1].set(word, desc.residual);
                } else if (desc.residual || (prepared.residualMask >> word & 1)) {
                    prepared.residuals[word] = desc.residual;
                    prepared.residualMask |= 1u << word;
                }
            }
            const uint64_t base = b.va ? desc.base : d.zero_.va;
            write4(uint32_t(base), uint32_t(base >> 32), b.va ? desc.range : 0, 0);
            return true;
        }
    }
    if (e.kind == EntrySpillTable)
        return true;
    if (e.kind == EntryColorTable) {
        write4(uint32_t(d.colorTable_.va), uint32_t(d.colorTable_.va >> 32), kColorTableBytes, 0);
        return true;
    }
    if (e.kind == EntryTextureTable || e.kind == EntrySamplerTable) {
        const bool textures = e.kind == EntryTextureTable;
        const uint64_t va = textures ? d.heapTables_.textureTableVa() : d.heapTables_.samplerTableVa();
        write4(uint32_t(va), uint32_t(va >> 32),
               textures ? d.heapTables_.textureTableBytes() : d.heapTables_.samplerTableBytes(), 0);
        return true;
    }
    if (e.kind == EntryUbo || e.kind == EntryTessBuffer) {
        Bound tess;
        const Bound &b = e.kind == EntryUbo ? bufs_[e.stage - 1][e.slot] : (tess = tessBuffer(e.slot));
        if (b.va && (!b.buffer || b.buffer->gpuVolatile))
            cb_->noteVolatileShaderInput();
        if (bufferStorage(e))
            cb_->scratch_->bufferWrites.note(b.va, b.size);
        if (b.buffer)
            cb_->use(*b.buffer, bufferStorage(e));
        else if (!b.named || bufferStorage(e))
            cb_->useAddress(b.va, b.size, bufferStorage(e));
        // A slot whose record names no residual word is one its programs read through the root table's address, never
        // its descriptor: the translation gives each slot it reads through a view its SlotBindOffset residual
        // (translate/NativeMetalDirectWrites.rs residual_words; a slot read by address has none), and every record is
        // the direct compile's, which places them. That descriptor takes the base aligned down.
        BufferDescriptor desc;
        if (!bufferDescriptor(e, b.va, b.size, desc))
            desc.residual = 0;
        // a word that held a residual takes the slot's next one even where it is 0: the set keeps its
        // words from the draws before
        if (const int word = bufferResidualWord(e); spilledWord(word)) {
            prepared.spilled[e.stage == 1 ? 0 : 1].set(word, desc.residual);
        } else if (word >= 0 && (desc.residual || (prepared.residualMask >> word & 1))) {
            prepared.residuals[word] = desc.residual;
            prepared.residualMask |= 1u << word;
        }
        if (b.buffer && b.buffer->hostVisible && !b.buffer->wc)
            cb_->clean(b.buffer->cpu + b.offset, std::min<uint64_t>(desc.range - desc.residual, b.size));
        // a slot bound to nothing reads the zero page: no buffer load is bounds-checked (nak_target.h)
        const uint64_t base = b.va ? desc.base : d.zero_.va;
        write4(uint32_t(base), uint32_t(base >> 32), b.va ? desc.range : 0, 0);
        return true;
    }
    SWITCH_METAL_ENCODE_SPAN(Textures);
    uint32_t tic = 0, tsc = 0;
    if (e.kind == EntryStencilTest && shadowStencil(r.shaderTests) && !(r.shaderTests.flags & kShaderTestStencil)) {
        tic = 0;  // a shader-side stencil's program in a pass with no stencil tests none (m2v's neutral)
    } else if (e.kind == EntryDepthTest || e.kind == EntryStencilTest) {
        const bool depth = e.kind == EntryDepthTest;
        const Texture *t = depth ? shaderDepth_ : shaderStencil_;
        const uint32_t view = depth ? r.shaderTests.depthTic : r.shaderTests.stencilTic;
        if (t && layeredRecord(r.arrayLengthWord) && pass_.layers > 1) {
            AttachmentView layers;
            layers.word0 = view;
            layers.layers = pass_.layers;
            layers.arrayed = true;
            tic = texelBytes(view) == t->bpp ? passViewTic(*t, layers, why) : 0;
        } else if (t && texelBytes(view) == t->bpp) {
            tic = passViewTic(*t, view);
        }
        if (!t || t->samples != samples_) {
            *why = "a shader depth/stencil test's stand-in missing or of other samples than the pass's";
            cb_->refusal = {RefTestsInvariant, e.kind, t ? t->format : 0, samples_};
            return false;
        }
        if (!tic) {
            *why = "no texture header left for a shader depth/stencil test's stand-in view";
            cb_->refusal = {RefTestsMemory, e.kind, t->format, samples_};
            return false;
        }
        cb_->use(*t, true);
    } else if (e.kind == EntryTexture) {
        const Texture *t = boundTexture(e);
        if (__builtin_expect(t != nullptr && t->tic != 0 && !pl->xrSlots && !pl->writtenSlots && !entryArrayView(e) &&
                                 !entryRawUnorm(e) && !t->xrPlanes && !t->standIn && !t->sampled && !t->addressMap &&
                                 !t->levelZero && !t->ycbcr && !t->planar && drawsBound(*t),
                             1)) {
            cb_->use(*t, false);
            if (__builtin_expect(t->storage.gpuVolatile, 0))
                cb_->noteVolatileTexInput();
            tic = t->tic;
            if (__builtin_expect(e.samplerKind == SamplerSlot, 1)) {
                const Sampler *s = boundSampler(e);
                if (__builtin_expect(s != nullptr && !s->desc.border && !entryCompares(e), 1)) {
                    tsc = s->tsc;
                    if (__builtin_expect(tsc != 0, 1)) {
                        const uint32_t handle = tic | tsc << 20;
                        if (memoryChanged && !*memoryChanged && at[0] != handle)
                            *memoryChanged = true;
                        at[0] = handle;
                        return true;
                    }
                }
            }
        } else {
            if (t && !t->tic) {
                *why = "a sampled texture with no header: memoryless, or made without MTLTextureUsageShaderRead";
                cb_->refusal = {RefNoTic, e.slot, t->format, t->width};
                return false;
            }
            // a two-plane texture's header pair where the program reads it so, else its stand-in
            const bool xrSlot = e.stage == 2 && xrPairSlot(pl->xrSlots, e.slot);
            const bool pair = t && t->xrPlanes && xrSlot;
            if (!pair && xrSlot) {
                *why = "a state that reads a two-plane texture's header pair drawn without one";
                cb_->refusal = {RefNoTic, e.slot, t ? t->format : 0, t ? t->width : 0};
                return false;
            }
            const bool written = handleStage(e) == 1 && writtenSlot(pl->writtenSlots, e.slot);
            const Texture *image = written && t && t->xrPlanes ? pass_.writtenImage(*t) : nullptr;
            if (written && t && t->xrPlanes && !image) {
                *why = "a written RGB10A8_2P_XR10 texture held in its two planes with no image";
                cb_->refusal = {RefWrittenPlanes, e.slot};
                return false;
            }
            if (written && t && !storesAs(*t, pl->rec->writtenFormat[e.slot])) {
                *why = "a written texture of another format than its program stores";
                cb_->refusal = {RefWrittenTexture, e.slot, t->format, pl->rec->writtenFormat[e.slot]};
                return false;
            }
            if (t && !written && !pair && !drawsBound(*t) && !pipeline_->own) {
                *why = "a sampled texture whose codes a draw reads through a stand-in, bound with none";
                cb_->refusal = {RefNoStandIn, e.slot, t->format};
                return false;
            }
            // A written texture is stored through tic: its own memory, or the sampled shadow that stands for
            // rows its header cannot address, which the frontend copies back after the pass; its stand-in is
            // drawn again from the codes before work after the pass samples it (TegraGM20BMetalEncode.mm)
            if (pair) {
                for (const Texture *plane : {t->luma, t->chroma})
                    cb_->use(plane->sampled ? *plane->sampled : *plane, false);
                SWITCH_METAL_DIAGNOSTIC(cb_->counts_.xrPairBinds++);
            } else if (image) {
                cb_->use(*image, true);
            } else if (t && written) {
                cb_->use(t->sampled ? *t->sampled : *t, true);
            } else if (t) {
                const Texture &src = t->standIn ? *t->standIn : t->sampled ? *t->sampled : *t;
                cb_->use(src, false);
                if (src.storageRange().gpuVolatile)
                    cb_->noteVolatileTexInput();
            }
            const Texture *bound = !t ? nullptr : image ? image : pair ? t : t->standIn && !written ? t->standIn : t;
            tic = bound ? bound->tic : 0;
            const bool cubeAsArray = bound && !image && !pair && entryArrayView(e) &&
                                     (bound->type == fx::kTexCube || bound->type == fx::kTexCubeArray);
            if (const FormatInfo *rawFormat =
                    bound && !image && !pair && entryRawUnorm(e) ? formatInfo(bound->format) : nullptr;
                rawFormat && rawFormat->srgb) {
                tic = dev_->viewTic(*bound, swizzledWord0(rawFormat->tic0, bound->swizzle), ViewAccess::Texture,
                                    cubeAsArray);
                if (!tic) {
                    *why = "no texture header left for a raw UNORM view of an sRGB texture";
                    cb_->refusal = {RefViewHeader, e.slot, bound->format, bound->width};
                    return false;
                }
            } else if (cubeAsArray) {
                tic = dev_->arrayViewTic(*bound);
                if (!tic) {
                    *why = "no texture header left for a cube's 2D array view";
                    cb_->refusal = {RefViewHeader, e.slot, bound->format, bound->width};
                    return false;
                }
            }
        }
    } else if (e.kind == EntryFetch) {
        const ColorAttachment &a = pass_.color[e.slot];
        const Texture *t = a.texture;
        const bool storage = t && (pl->storageBits >> e.slot & 1);
        if (const StorageFallback mismatch =
                storage ? storageViewMismatch(texelBytes(pl->storageTic[e.slot]), pl->rec->storageSamples, *t,
                                              dev_->storageCompressedOk())
                        : StorageFallback::None;
            mismatch != StorageFallback::None) {
            const bool samples = mismatch == StorageFallback::Samples;
            *why = samples ? "a fetching state's storage form drawn into an attachment of another sample count"
                           : "a storage form whose view's texel size is not its attachment's";
            cb_->refusal = {samples ? RefStorageSamples : RefStorageView, e.slot, t->format,
                            samples ? uint32_t(t->samples) : t->width};
            return false;
        }
        if (t) {
            cb_->use(*t, pl->storageWriteBits >> e.slot & 1);
            tic = fetchTic(a, storage ? pl->storageTic[e.slot] : 0, layeredRecord(pl->rec->arrayLengthWord), why);
            if (!tic) {
                cb_->refusal = {RefViewHeader, e.slot, t->format, t->width};
                return false;
            }
        }
    } else if (e.kind == EntryTexture3d) {
        // a texture of another type there is no binding of the argument: m2v writes its neutral, raw an empty handle
        const Texture *bound = boundTexture(e);
        const Texture *t = bound && bound->type == fx::kTexThreeD ? bound : nullptr;
        if (t && !t->tic) {
            *why = "a sampled texture with no header: memoryless, or made without MTLTextureUsageShaderRead";
            cb_->refusal = {RefNoTic, e.slot, t->format, t->width};
            return false;
        }
        const bool written = handleStage(e) == 1 && writtenSlot(pl->writtenSlots, e.slot);
        if (written && t && t->format != pl->rec->writtenFormat[e.slot]) {
            *why = "a written texture of another format than its program stores";
            cb_->refusal = {RefWrittenTexture, e.slot, t->format, pl->rec->writtenFormat[e.slot]};
            return false;
        }
        if (t) {
            const Texture &src = t->standIn && !written ? *t->standIn : *t;
            cb_->use(src, written);
            if (!written && src.storageRange().gpuVolatile)
                cb_->noteVolatileTexInput();
        }
        const Texture *sampled = t ? (t->standIn && !written ? t->standIn : t) : nullptr;
        tic = sampled ? sampled->tic : 0;
        if (const FormatInfo *rawFormat = sampled && entryRawUnorm(e) ? formatInfo(sampled->format) : nullptr;
            rawFormat && rawFormat->srgb) {
            tic = dev_->viewTic(*sampled, swizzledWord0(rawFormat->tic0, sampled->swizzle), ViewAccess::Texture, false);
            if (!tic) {
                *why = "no texture header left for a raw UNORM view of an sRGB texture";
                cb_->refusal = {RefViewHeader, e.slot, sampled->format, sampled->width};
                return false;
            }
        }
    }
    const Texture *mapped = e.kind == EntryTexture ? boundTexture(e) : nullptr;
    const uint8_t map = !mapped ? 0 : mapped->levelZero ? kLevelZeroMap : mapped->addressMap;
    if (e.samplerKind == SamplerSlot) {
        const Sampler *s = boundSampler(e);
        const bool compares = entryCompares(e);
        tsc = s          ? (map        ? (compares ? s->compareMapped[map] : s->mapped[map])
                            : compares ? s->compareTsc
                                       : borderedTsc(*s, mapped))
              : compares ? d.neutralCompareTsc_
                         : d.neutralTsc_;
        if (s && !tsc) {
            *why = map == kLevelZeroMap ? "a sampler without its header for a texture whose every lod reads level 0"
                   : map                ? "a planar texture's sampler without its address map"
                   : compares           ? "a sampler without its compare header"
                                        : "a sampler without its opaque border's header for the texture";
            cb_->refusal = {RefSamplerHeader, e.sampler, map, compares};
            return false;
        }
    } else if (e.samplerKind == SamplerConstexpr) {
        tsc = map ? d.constexprMapped_[e.sampler][map] : d.constexprTsc_[e.sampler];
        if (!tsc) {
            *why = map == kLevelZeroMap
                       ? "a constexpr sampler without its header for a texture whose every lod reads level 0"
                   : map ? "a planar texture's constexpr sampler without its address map"
                         : "a constexpr sampler the device placed no header of";
            cb_->refusal = {RefSamplerHeader, e.sampler, map, 2};
            return false;
        }
    }
    const uint32_t handle = tic | tsc << 20;
    if (memoryChanged && !*memoryChanged && at[0] != handle)
        *memoryChanged = true;
    at[0] = handle;
    return true;
}

bool RenderEncoder::prepare(Pipeline *pl, uint32_t primitive, int32_t first, uint32_t vFirst, uint32_t vCount,
                            bool indexed, const char **why, const PrecomputedDrawGeometry *pre)
{
    SWITCH_METAL_ENCODE_SPAN(Prepare);
    if (pl->strideTwin && bindStridePastStream(*pl->rec))
        pl = pl->strideTwin;
    if (tessellates(*pl->rec) != (primitive == icb::kPatchPrimitive)) {
        *why = primitive == icb::kPatchPrimitive ? "patches drawn with a state of no post-tessellation vertex function"
                                                 : "primitives drawn with a tessellation state";
        cb_->refusal = {RefTessellationDraw, primitive, tessellates(*pl->rec)};
        return false;
    }
    if (const char *refused = drawnWordsRefusal(*pl->rec, cb_->refusal)) {
        *why = refused;
        return false;
    }
    // A record of a vertex function that chooses its slice writes Layer below the pass's length (arrayLengthWord) and
    // one that chooses its viewport ViewportIndex below the encoder's count (viewportCountWord); a record of one layer
    // draws layer 0, and a record made before the viewport word viewport 0
    if (const char *missing = layeredDrawMissing(pl->rec->arrayLengthWord, pass_.layers, kLayerDropped)) {
        *why = missing;
        cb_->refusal = {RefLayerDropped, pass_.layers};
        return false;
    }
    if (views_.viewports > 1 && pl->viewportIndex && !pl->rec->viewportCountWord) {
        *why = "a vertex function choosing among several viewports: its record draws viewport 0";
        cb_->refusal = {RefViewports, views_.viewports, 0, 0};
        return false;
    }
    const uint32_t count = vCount;
    const bool firstDraw = !drew_;
    drew_ = true;
    written_.setLastNonOverlappingQuad(false);
    ++passDraws_;
    readBits_ |= pl->readBits | pl->fetchBits;
    // the pixels it may write: its scissor within its viewport's pixels (m2v vk_scissors, viewport_pixels), over each
    // viewport its vertex function may choose
    uint32_t x[2], y[2];
    if (pre && pre->hasVp0Limit) {
        x[0] = pre->vp0Limit.x0;
        y[0] = pre->vp0Limit.y0;
        x[1] = pre->vp0Limit.x1;
        y[1] = pre->vp0Limit.y1;
    } else if (__builtin_expect(defaultViewport_, 1)) {
        if (__builtin_expect(areaW_ == 0 || areaH_ == 0, 0)) {
            x[0] = x[1] = sc_[0];
            y[0] = y[1] = sc_[1];
        } else {
            x[0] = sc_[0];
            x[1] = sc_[0] + sc_[2];
            y[0] = sc_[1];
            y[1] = sc_[1] + sc_[3];
        }
    } else {
        viewportPixels(vp_, {sc_[0], sc_[1], sc_[0] + sc_[2], sc_[1] + sc_[3]}, areaW_, areaH_, x, y);
    }
    for (uint32_t j = 1; pl->viewportIndex && j < views_.viewports && views_.extra; j++) {
        uint32_t xj[2], yj[2];
        viewportPixels(views_.extra->vp[j],
                       j < views_.scissors ? views_.extra->scissor[j] : ScissorBox{0, 0, areaW_, areaH_}, areaW_,
                       areaH_, xj, yj);
        if (xj[1] <= xj[0] || yj[1] <= yj[0])
            continue;
        if (x[1] <= x[0] || y[1] <= y[0]) {
            x[0] = xj[0], x[1] = xj[1], y[0] = yj[0], y[1] = yj[1];
            continue;
        }
        x[0] = std::min(x[0], xj[0]), x[1] = std::max(x[1], xj[1]);
        y[0] = std::min(y[0], yj[0]), y[1] = std::max(y[1], yj[1]);
    }
    const VariantTable *variants = nullptr;
    if (pl == lastVariantInput_) {
        variants = lastVariantTable_;
    } else {
        variants = __atomic_load_n(&pl->variantTable, __ATOMIC_ACQUIRE);
        lastVariantInput_ = pl;
        lastVariantTable_ = variants;
    }
    Pipeline *prepared = pl;
    if (variants) {
        const uint32_t facts = bindingFacts(*pl, variants);
        SWITCH_METAL_ENCODE_BEGIN(lookupSpan, VariantLookup);
        prepared = dev_->variant(*pl, variants, facts | (rot_.turned() ? AssumeTurned : 0u));
        SWITCH_METAL_ENCODE_END(lookupSpan);
    }
    Pipeline *splitBase = pl;
    if (rot_.turned()) {
        if (pl->turnedSource) {
            Pipeline *turned = __atomic_load_n(&pl->turnedTwin, __ATOMIC_ACQUIRE);
            if (!turned && !(turned = dev_->makeTurned(*pl))) {
                *why = rotatedRefusalText(RotatedRefusal::Variant);
                cb_->refusal = {RefRotated, uint32_t(RotatedRefusal::Variant), rot_.turn};
                return false;
            }
            splitBase = turned;
            prepared = turned;
        } else if (pl->turnedVariant) {
            splitBase = prepared;
        } else if (prepared != pl && __atomic_load_n(&prepared->splitSource, __ATOMIC_RELAXED) != nullptr) {
            splitBase = prepared;
        }
    } else if (prepared != pl && __atomic_load_n(&prepared->splitSource, __ATOMIC_RELAXED) != nullptr) {
        splitBase = prepared;
    }
    SWITCH_METAL_ENCODE_BEGIN(geometrySpan, Geometry);
    const PixelBox limit = {x[0], y[0], x[1], y[1]};
    // splitTwin() re-loads splitSource with acquire before dereferencing; a relaxed null check avoids a per-draw barrier.
    const bool hasSplit = !indirectGeometry_ && __atomic_load_n(&splitBase->splitSource, __ATOMIC_RELAXED) != nullptr;
    const uint32_t drawCount = indexed ? drawIndexCount_ : count;
    const bool limitCoversArea = limit.x0 == 0 && limit.y0 == 0 && limit.x1 >= areaW_ && limit.y1 >= areaH_;
    const bool needCover =
        firstDraw && !indirectGeometry_ && clearableMask_ != 0 && limitCoversArea &&
        drawCount == (primitive == 3 ? 6u : 4u) && !(alphaWanted_ & kAlphaToCoverage) &&
        ((!hasSplit && !rot_.turned())
             ? (!prepared->dropsPixels &&
                ((prepared->writeBits & ~(prepared->readBits | prepared->fetchBits | prepared->storageBits)) &
                 clearableMask_) != 0)
             : (((splitBase->writeBits | prepared->writeBits) & clearableMask_) != 0));
    const bool needGeometry = needCover || mayFetch_ || hasSplit || splitBase->fetchBits != 0;
    std::optional<WrittenRegion::Analysis> geometryAnalysis;
    Pipeline *twin = splitBase;
    if (needGeometry) {
        const bool reusePre =
            !indexed && pre && pre->analysis && pre->geomPipe && pre->vp0Limit.x0 == limit.x0 &&
            pre->vp0Limit.y0 == limit.y0 && pre->vp0Limit.x1 == limit.x1 && pre->vp0Limit.y1 == limit.y1 &&
            (needCover || hasSplit || splitBase->writeBits || (splitBase->fetchBits & ~splitBase->storageBits)) &&
            (pre->geomPipe == splitBase || (pre->geomPipe->caTransform == splitBase->caTransform &&
                                            pre->geomPipe->positionComponents == splitBase->positionComponents &&
                                            pre->geomPipe->positionOffset == splitBase->positionOffset &&
                                            pre->geomPipe->rec->vertexSlot == splitBase->rec->vertexSlot &&
                                            pre->geomPipe->rec->vertexStride == splitBase->rec->vertexStride));
        if (reusePre) {
            geometryAnalysis.emplace(*pre->analysis);
        } else {
            DrawGeometry g;
            if (needCover || hasSplit || splitBase->writeBits || (splitBase->fetchBits & ~splitBase->storageBits))
                g = geometry(*splitBase, primitive, first, indexed ? drawIndexCount_ : count, limit);
            else
                g.limit = limit;
            geometryAnalysis.emplace(
                geometryCache_.analysis(g, bindingRevision_, cb_->geometryBudget_, &cb_->scratch_->geometryPool));
        }
    }
    SWITCH_METAL_ENCODE_BEGIN(variantSpan, Variant);
    if (hasSplit)
        twin = splitTwin(splitBase, *geometryAnalysis);
    const Pipeline *launchOnly = nullptr;
    bool generic = false;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (twin->splitOf && cb_->splitProbe_ == SplitProbe::LaunchOnly)
        launchOnly = twin;
    generic = twin->splitOf && (cb_->splitProbe_ == SplitProbe::Generic || launchOnly);
#endif
    pl = generic ? splitBase : twin;
    if (!pl->splitOf && !generic)
        pl = prepared;
    SWITCH_METAL_ENCODE_END(variantSpan);
    if (!whole_ && x[1] > x[0] && y[1] > y[0]) {
        growReached(reached_, limit);
        if (trackRects_) {
            const std::array<uint32_t, 4> r = {x[0], y[0], x[1], y[1]};
            if (std::find(rects_.begin(), rects_.end(), r) == rects_.end())
                rects_.push_back(r);
            if (rects_.size() > 1024) {
                whole_ = true;
                trackRects_ = false;
                rects_.clear();
            }
        }
    }
    SWITCH_METAL_ENCODE_END(geometrySpan);
    const Texture *zeta = pass_.depthStencil.texture;
    if (compatible_ != pl) {
        if (__builtin_expect(pass_.count == 1 && !zeta && !rot_.turned() && samples_ == 1 && pl->samples == 1 &&
                                 pl->samplePasses == 1 && pl->singleColorFormat != 0 && pass_.color[0].texture &&
                                 pass_.color[0].texture->format == pl->singleColorFormat && !pl->rec->storageTests &&
                                 dsState_ == &DepthStencilState::metalDefault(),
                             1)) {
            compatibleSampleMasks_[0] = compatibleSampleMasks_[1] = compatibleSampleMasks_[2] =
                compatibleSampleMasks_[3] = kSampleMaskAll;
            compatibleRasterMask_ = kSampleMaskAll;
            compatible_ = pl;
        } else {
            for (uint32_t j = 0; j < 8; j++) {  // the pass's attachments are the formats the state was made for
                const Texture *t = j < pass_.count ? pass_.color[j].texture : nullptr;
                const uint32_t f = t ? t->format : 0;
                if (f != pl->colorFormats[j] && !(t && pl->colorFormats[j] == 0) &&
                    !(targetOrdersChannels(pl->colorFormats[j], f) && !(pl->storageBits >> j & 1))) {
                    *why = "a state whose color formats differ from the pass's: the draw skipped";
                    cb_->skipped = {RefColorFormats, j, f, pl->colorFormats[j]};
                    cb_->skips++;
                    skipDraw_ = true;
                    return false;
                }
            }
            if (!fragmentTestsMatch(pl->rec->storageTests, ds_, zeta ? zeta->format : 0)) {
                *why = "an ordered storage variant whose depth/stencil tests differ from the draw";
                cb_->refusal = {RefTestsInvariant, pl->rec->storageTests,
                                uint8_t(fragmentTests(ds_, zeta ? zeta->format : 0)), 0};
                return false;
            }
            // A pass that declares no attachment tests depth and stencil against its hidden one (PassDesc::hiddenZeta), which the
            // pass is given when its recorded states need it; the pipeline was made for the attachment the pass declares
            const Texture *declared = hiddenZeta_ ? nullptr : zeta;
            // Apple's GPU draws a state of another depth/stencil format than its pass's against the pass's attachment,
            // depth tested and written as the pass's format holds it (an M4 Max, validation off, states of no depth,
            // Depth16Unorm, Depth32Float, Depth32Float_Stencil8 and Stencil8 under passes of none, Depth32Float and
            // Depth32Float_Stencil8): so does the driver, the state's format choosing only its variant
            if (!zeta && testsHiddenZeta(ds_)) {
                *why = "a depth/stencil state testing a hidden attachment the pass was not given";
                cb_->refusal = {RefTestsInvariant, pl->depthFormat, declared ? declared->format : 0, ds_.active()};
                return false;
            }
            if (!samplesDrawn(pl->samples, samples_, pl->samplePasses) ||
                !sampleShadingMasks(samples_, pl->samples == samples_ ? pl->samplePasses : 1, compatibleSampleMasks_)) {
                *why =
                    "a state whose samples a pixel or per-sample shading the pass's attachments do not take: skipped";
                cb_->skipped = {RefSamples, pl->samples, samples_, pl->samplePasses};
                cb_->skips++;
                skipDraw_ = true;
                return false;
            }
            compatibleRasterMask_ = sampleMaskFor(pl->samples, samples_);
            if (rot_.turned() && pl->turnRefused) {
                *why = "a state drawn into a turned plane whose record holds no turned fragment program "
                       "(PipelineTurnRefused)";
                cb_->refusal = {RefTurnRefused, uint32_t(pl->rec->keyHash), uint32_t(pl->rec->keyHash >> 32),
                                rot_.turn};
                return false;
            }
            compatible_ = pl;
        }
    }
    const MixedDraw mixed = __builtin_expect(rasterSamples_ <= samples_, 1) ? MixedDraw::Whole : mixedForm(*pl);
    SWITCH_METAL_DIAGNOSTIC(if (mixed == MixedDraw::Covering) cb_->counts_.mixedCovering++;
                            if (mixed == MixedDraw::Split) cb_->counts_.mixedStageOff++);
    if (__builtin_expect(pl->rec->shaderTests.flags != 0 || shadowStencil(pl->rec->shaderTests) ||
                             shaderTestsActive_ != 0 || shadowStencil_,
                         0)) {
        if (!prepareShaderTests(*pl, why))
            return false;
    }
    if (p_.room() < 1024 + pl->methodCount() + (cb_->extrasLive_ ? cb_->extrasLive_->restore.size() : 0) +
                        (views_.dirtyViewports | views_.dirtyScissors ? 24 * kMaxViewports : 0))
        reserve();
    Device &d = *dev_;
    Push &p = p_;
    // NVK's dynamic state is dirty at a command buffer's first draw: its primitive restart index (0 then; an index buffer bind
    // has set its own before an indexed one) is written there
    if (!cb_->drawn_) {
        cb_->drawn_ = true;
        const uint32_t restart = indexed ? cb_->restart_ : 0;
        if (!indexed && cb_->restart_ != restart) {
            p.m(DA_PRIMITIVE_RESTART_INDEX, restart);
            cb_->restart_ = restart;
        }
    }
    const bool dsChanged = dsDirty_;
    if (dsDirty_) {
        if (__builtin_expect(!zeta && !shaderTestsActive_ && dsState_ == &DepthStencilState::metalDefault() &&
                                 !stencilRef_[0] && !stencilRef_[1] && cb_->dsDefaultOff_,
                             1)) {
            dsDirty_ = false;
        } else {
            SWITCH_METAL_ENCODE_SPAN(Bind);
            const bool depth = zeta && zetaHasDepth(zeta->format) && pass_.depthStencil.depthEnabled,
                       stencil = zeta && zetaHasStencil(zeta->format) && pass_.depthStencil.stencilEnabled;
            const bool fixedStencil = stencil && !shadowStencil_, shaderTests = shaderTestsActive_ && !shadowStencil_;
            SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentCopies += !shaderTests && !measuringInline() &&
                                                                  !bindsBySegment() &&
                                                                  dsState_->segment(depth, fixedStencil));
            if (shaderTests) {
                emitDepthStencil(p, shaderDepthStencilRegs(depth), cb_->ds_);
                cb_->dsDefaultOff_ = false;
            } else {
                if (bindDepthStencil(p, bodies_, bodyStart_,
                                     dsState_->regs(depth, fixedStencil, stencilRef_[0], stencilRef_[1]), cb_->ds_,
                                     bindsBySegment() ? dsState_->segment(depth, fixedStencil) : StateSegment())) {
                    cb_->segmentBinds_++;
                    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.segmentBinds++);
                }
                cb_->dsDefaultOff_ = !depth && !fixedStencil && dsState_ == &DepthStencilState::metalDefault() &&
                                     !stencilRef_[0] && !stencilRef_[1];
            }
            dsDirty_ = false;
        }
    }
    if (zcull_.candidate && !zcull_.invalidated && (dsChanged || pl != zcullProgram_)) {
        zcullProgram_ = pl;
        const bool earlyTests = pl->writesMemory[1] && zcullEarlyFragmentTests(pl->methodWords(), pl->methodCount());
#if SWITCH_METAL_DIAGNOSTICS
        const bool openBounds = pl->fragmentDepth && !(probeZcullKeep_ & kZcullKeepFragmentDepth);
#else
        const bool openBounds = pl->fragmentDepth;
#endif
        uint32_t keep = 0;
        const bool depthOn = zeta && zetaHasDepth(zeta->format) && pass_.depthStencil.depthEnabled,
                   stencilOn = zeta && zetaHasStencil(zeta->format) && pass_.depthStencil.stencilEnabled;
#if SWITCH_METAL_DIAGNOSTICS
        if ((keep = probeZcullKeep_)) {
            ZcullPass without = zcull_, with = zcull_;
            const bool fragmentDepth = pl->fragmentDepth && !openBounds, shaderTests = shaderTestsActive_ != 0;
            d.stats.zcullRulesKept += zcullInvalidates(without, ds_, depthOn, stencilOn, fragmentDepth, shaderTests,
                                                       pl->writesMemory[1], earlyTests) &&
                                      !zcullInvalidates(with, ds_, depthOn, stencilOn, fragmentDepth, shaderTests,
                                                        pl->writesMemory[1], earlyTests, keep);
        }
#endif
        if (zcullInvalidates(zcull_, ds_, depthOn, stencilOn, pl->fragmentDepth && !openBounds, shaderTestsActive_ != 0,
                             pl->writesMemory[1], earlyTests, keep)) {
            p.m(kInvalidateZcull, 0);
            SWITCH_METAL_DIAGNOSTIC(cb_->counts_.zcullInvalidations++);
        } else if (openBounds != zcull_.boundsOpen) {
            p.m(NVB197_SET_ZCULL_BOUNDS, openBounds ? kZcullBoundsUnbounded : 0u);
            zcull_.boundsOpen = openBounds;
            SWITCH_METAL_DIAGNOSTIC(cb_->counts_.nvnBoundsOpened += openBounds);
        }
    }
    if (zcull_.candidate && !zcull_.invalidated && !zcull_.criterionConflict) {
        const bool stencilOn = zeta && zetaHasStencil(zeta->format) && pass_.depthStencil.stencilEnabled;
        zcullNoteStencilCriterion(zcull_, ds_, stencilRef_[0], stencilRef_[1], stencilOn, shaderTestsActive_ != 0,
                                  raster_.cull);
    }
    uint32_t *root = cb_->rootPush_;
    const PackPipeline &r = *pl->rec;
    // set 0 first (it may refuse the draw before anything is written): the layout's entries only
    if (!pl->ubosNamed) {
        *why = "a program reads a set-0 uniform buffer its record does not name";
        cb_->refusal = {RefUnnamedUniform};
        return false;
    }
    if (pl != emitted_ &&
        (r.rootTableWord[0] || r.rootTableWord[1] || r.statusWord[0] || r.statusWord[1] || r.heapArrays) &&
        __atomic_load_n(&pl->heapMissing, __ATOMIC_ACQUIRE) && !dev_->rebindArguments(*pl)) {
        *why = "no memory for the tables a state reads argument buffers through";
        cb_->refusal = {RefHeapMemory};
        return false;
    }
    const SetEntries &entries = pl->entries;
    if ((spillEntryOf(r, 0) && !pl->spill[0]) || (spillEntryOf(r, 1) && !pl->spill[1])) {
        *why = "an argument table whose words its record does not hold";
        cb_->refusal = {RefSpillTable, spillEntryOf(r, 0) && !pl->spill[0] ? 1u : 2u};
        return false;
    }
    const uint32_t setBytes = renderSetBytes(r.setBytes);
    const auto upload = [&](const uint32_t *words) {
        SWITCH_METAL_ENCODE_COUNT(DescriptorUploads);
        uint64_t address = 0;
        uint8_t *at = d.alloc(d.upload_, setBytes, 256, address);
        memcpy(at, words, setBytes);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        SWITCH_METAL_DIAGNOSTIC(cb_->counts_.uploadBytes += setBytes);
#endif
        return address;
    };
    const uint32_t *set = nullptr;
    const SetResiduals *built = nullptr;
    uint64_t setVa = 0;
    const bool sameBoundPipeline = descriptorBinding_.samePipeline(pl);
    uint32_t movedMask = ~0u;
    bool isWide = false;
    SWITCH_METAL_ENCODE_BEGIN(descriptorSpan, Descriptors);
    if (!entries.wide() && setBytes <= kRenderSetBytes) {
        if (wideDescriptors_)
            wideDescriptors_->forget();
        movedMask = movedEntries(entries);
        const auto *prepared = descriptors_.resolveTracked(
            pl, movedMask, pl->memoryEntries,
            [&](PreparedDescriptorWords &prepared, uint32_t moved, bool &memoryChanged) {
                SWITCH_METAL_ENCODE_COUNT(DescriptorBuilds);
                uint32_t *set = prepared.words.data();
                const uint32_t validMask =
                    entries.size() >= 32 ? ~0u : (entries.size() ? ((1u << entries.size()) - 1u) : 0u);
                for (uint32_t m = moved & validMask; m; m &= m - 1) {
                    const uint32_t i = uint32_t(__builtin_ctz(m));
                    const bool inMem = (pl->memoryEntries >> i & 1) != 0;
                    if (!writeSetEntry(pl, entries[i], set, prepared, why, inMem ? &memoryChanged : nullptr))
                        return false;
                }
                if (r.spillWords[0] || r.spillWords[1])
                    fillSpills(*pl, moved, false, prepared, set, &memoryChanged);
                return true;
            },
            [&](const DescriptorWords &words) {
                return upload(words.data());
            },
            setBytes);
        if (prepared)
            set = prepared->words.data(), built = prepared, setVa = prepared->address;
    } else {
        isWide = true;
        descriptors_.leave();
        if (!wideDescriptors_)
            wideDescriptors_ = std::make_unique<WideDescriptors>();
        const auto *prepared = wideDescriptors_->resolve(
            pl, anyEntryMoved(entries), setBytes,
            [&](WideDescriptorWords &prepared) {
                SWITCH_METAL_ENCODE_COUNT(DescriptorBuilds);
                uint32_t *set = prepared.words.data();
                for (uint32_t i = 0; i < entries.size(); i++)
                    if (!writeSetEntry(pl, entries[i], set, prepared, why))
                        return false;
                fillSpills(*pl, 0, true, prepared, set);
                return true;
            },
            [&](const std::vector<uint32_t> &words) {
                return upload(words.data());
            });
        if (prepared)
            set = prepared->words.data(), built = prepared, setVa = prepared->address;
    }
    SWITCH_METAL_ENCODE_END(descriptorSpan);
    if (!set)
        return false;
    const bool holesMoved = pl->guestBases[0].word && guestSlotMoved(*pl);
    moved_ = MovedBindings{{}, {}, {}, false};
    spillDirty_ = false;
    const auto &residuals = built->residuals;
    const uint32_t residualMask = built->residualMask;
    prepared_ = pl;
    preparedSet_ = setVa;
    SWITCH_METAL_ENCODE_BEGIN(bindSpan, Bind);
    const Raster &held = cb_->rasterHeld_;
    const bool plainRaster = !depthBias_.constant && !depthBias_.slope && raster_.cull == held.cull &&
                             raster_.winding == held.winding && raster_.fill == held.fill &&
                             icb::triangles(primitive) == held.bias && !held.biasConstant && !held.biasSlope &&
                             !held.biasClamp;
    Raster customRaster;
    const Raster *rasterPtr = &held;
    if (__builtin_expect(!plainRaster, 0)) {
        customRaster = rasterFor(primitive);
        writeRaster(p, customRaster);
        rasterPtr = &customRaster;
    }
    const Raster &raster = *rasterPtr;
    const bool dynamicBlend = r.halfBlendColorWord;
    const auto rootTableDirty = [&](uint32_t k) {
        return r.rootSlots[k] && r.rootTableWord[k] && r.rootTableWord[k] <= 31 &&
               (!rootTableVa_[k] || rootTableSlots_[k] != r.rootSlots[k] ||
                rootTableWrites_[k] != pl->writesMemory[k] || (rootBufDirty_[k] & r.rootSlots[k]));
    };
    const bool slotRootsDirty = rootTableDirty(0) || rootTableDirty(1);
    const bool patches = tessellates(r);
    const bool drawnWordsDirty = ((r.amplificationIdWord || r.amplificationCountWord || r.amplificationLayerWord ||
                                   r.amplificationViewportWord) &&
                                  amplificationDirty_) ||
                                 r.pulledStride[0][1] || r.arrayLengthWord || r.viewportCountWord;
    const bool rebinds = pl != emitted_;
    if (__builtin_expect(rebinds || residualMask || residualsPushed_ || (dynamicBlend && blendColorDirty_) ||
                             r.shaderTests.flags || shadowStencil(r.shaderTests) || slotRootsDirty ||
                             (patches && tessWordsDirty_) || drawnWordsDirty || holesMoved,
                         0)) {
        if (pl != emitted_) {
            blendColorDirty_ |= pl->constantBlend || dynamicBlend;
            if (cb_->extrasLive_ && cb_->extrasLive_ != pl) {
                p.raw(cb_->extrasLive_->restore.data(), uint32_t(cb_->extrasLive_->restore.size()));
                cb_->extrasLive_ = nullptr;
                cb_->heldSegment_.lose();
            }
            // the iterated blend unit refuses a draw binding more than one colour target (class error 0x59)
            const uint32_t targets = colorTargets();
            const bool narrow = pl->freeForm.rung == FetchIteratedBlend && targets > 1;
            if (narrow != narrowed_) {
                p.m(CT_SELECT, targetSelect(narrow ? 1 : targets));
                narrowed_ = narrow;
            }
            const bool stateEmitted = bindState(p, *pl);
            streamFormatKnown_ = 0;
            clipHeld_ = pl->viewportClip;
            if (stateEmitted)
                cb_->clampRangeHeld_ = cb_->clampRangeHeld_ && !pl->namesViewportClipRange;
            // a vertex program's Layer selects the slice where it writes one (NVK: the last pre-rasterization stage's)
            if (const uint32_t rtLayer = pl->writesLayer ? kRtLayerFromShader : 0; rtLayer != cb_->rtLayer_) {
                p.m(NVB197_SET_RT_LAYER, rtLayer);
                cb_->rtLayer_ = rtLayer;
            }
            SWITCH_METAL_DIAGNOSTIC(cb_->counts_.blendKillBinds += pl->blendKill);
            if (!pl->restore.empty())
                cb_->extrasLive_ = pl;
        }
        // the state's push words into the root table, as m2v's vkCmdPushConstants ranges reach it through NVK: the words its
        // ranges cover (the rest keep what an earlier state wrote), the draw's residuals in theirs, one LOAD_CONSTANT_BUFFER per
        // run of words that change
        const bool anyPush = pl->pushMask || pl->guestBases[0].word || r.rootSlots[0] || r.rootSlots[1];
        if (anyPush) {
            const bool hasDrawnWords = r.amplificationIdWord || r.amplificationCountWord || r.amplificationLayerWord ||
                                       r.amplificationViewportWord || r.pulledStride[0][1] || r.arrayLengthWord ||
                                       r.viewportCountWord;
            const bool dynamicPush = patches || hasDrawnWords || r.halfBlendColorWord || r.shaderTests.flags ||
                                     shadowStencil(r.shaderTests) || r.rootSlots[0] || r.rootSlots[1] ||
                                     pl->guestBases[0].word;
            if (!dynamicPush && !residualMask) {
                const uint32_t pushMask = pl->pushMask;
                for (uint32_t rem = pushMask; rem;) {
                    const int i = __builtin_ctz(rem);
                    if (root[i] == pl->push[i]) {
                        rem &= rem - 1;
                        continue;
                    }
                    int j = i + 1;
                    while (j < 32 && (pushMask >> j & 1) && root[j] != pl->push[j])
                        j++;
                    p.m(LOAD_CB_OFFSET, 0x700 + 4 * i);
                    p.nonInc(LOAD_CB, pl->push + i, j - i);
                    memcpy(root + i, pl->push + i, (j - i) * 4);
                    rem &= j < 32 ? (~0u << j) : 0u;
                }
                amplificationDirty_ = false;
            } else {
                uint32_t want[32];
                for (uint32_t m = pl->pushMask; m; m &= m - 1) {
                    const int i = __builtin_ctz(m);
                    want[i] = pl->push[i];
                }
                if (patches) {
                    controlWords(r, want);
                    tessWordsDirty_ = false;
                }
                if (hasDrawnWords)
                    drawnWords(*pl, want);
                else
                    amplificationDirty_ = false;
                for (uint32_t m = residualMask; m; m &= m - 1)
                    want[__builtin_ctz(m)] = residuals[__builtin_ctz(m)];
                patchBlendPush(r, blendColor_, want);
                patchShaderTestPush(r.shaderTests, ds_, stencilRef_, depthRange_, false, want);
                for (uint32_t k = 0; k < 2; k++)
                    if (const uint8_t word = r.rootTableWord[k]; r.rootSlots[k] && word && word <= 31) {
                        if (rootTableDirty(k)) {
                            rootTableVa_[k] = rootTable(r, k, pl->writesMemory[k]);
                            rootTableSlots_[k] = r.rootSlots[k];
                            rootTableWrites_[k] = pl->writesMemory[k];
                            rootBufDirty_[k] &= ~r.rootSlots[k];
                        }
                        const uint64_t table = rootTableVa_[k];
                        want[word - 1] = uint32_t(table);
                        want[word] = uint32_t(table >> 32);
                    }
                const uint32_t pushMask = pl->pushMask | (pl->guestBases[0].word ? guestBaseWords(*pl, want) : 0u);
                if (pl->guestBases[0].word) {
                    for (const auto &g : pl->guestBases) {
                        if (!g.word)
                            break;
                        const Bound &b = bufs_[g.stage][g.slot];
                        if (b.va && (!b.buffer || b.buffer->gpuVolatile)) {
                            cb_->noteVolatileShaderInput();
                            break;
                        }
                    }
                }
                for (uint32_t rem = pushMask; rem;) {
                    const int i = __builtin_ctz(rem);
                    if (root[i] == want[i]) {
                        rem &= rem - 1;
                        continue;
                    }
                    int j = i + 1;
                    while (j < 32 && (pushMask >> j & 1) && root[j] != want[j])
                        j++;
                    p.m(LOAD_CB_OFFSET, 0x700 + 4 * i);
                    p.nonInc(LOAD_CB, want + i, j - i);
                    memcpy(root + i, want + i, (j - i) * 4);
                    rem &= j < 32 ? (~0u << j) : 0u;
                }
            }
        } else {
            if (patches)
                tessWordsDirty_ = false;
            amplificationDirty_ = false;
        }
        emitted_ = pl;
        residualsPushed_ = residualMask != 0;
    }
    if (__builtin_expect(raster.biasConstant != 0, 0))
        writeBiasUnits(p, raster);
    writeAlphaControl(p, cb_->alphaHeld_, alphaWanted_, rebinds, pl->namesAlphaControl, pl->ownsAlphaControl,
                      pl->blendKill);
    if (rebinds && cb_->sampleMaskHeld_ != kSampleMaskAll)
        cb_->sampleMaskHeld_ = kSampleMaskUnknown;
    const uint32_t wantMask = mixed == MixedDraw::Whole || mixed == MixedDraw::Covering
                                  ? compatibleRasterMask_
                                  : compatibleRasterMask_ & kFirstSampleMask;
    if (wantMask != cb_->sampleMaskHeld_) {
        p.inc(NVB197_SET_SAMPLE_MASK_X0_Y0, {wantMask, wantMask, wantMask, wantMask});
        cb_->sampleMaskHeld_ = wantMask;
    }
    if (rasterSamples_ > samples_ && tirControl(pl->samples) != tirControlHeld_) {
        tirControlHeld_ = tirControl(pl->samples);
        p.m(NVB197_SET_TIR_CONTROL, tirControlHeld_);
    }
    SWITCH_METAL_ENCODE_END(bindSpan);
    if (__builtin_expect(!depthClamp_ && pass_.metalDraws && cb_->clampRangeHeld_ && cb_->clampRange_[0] == 0u &&
                             cb_->clampRange_[1] == 0x3f800000u &&
                             (!pl->namesViewportClip || clipHeld_ == pl->viewportClip),
                         1)) {
        clipDirty_ = false;
    } else if (clipDirty_ || viewportDirty_ || rebinds || !plainRaster || pass_.metalDraws != cb_->clampRangeHeld_) {
        if (!writeClipControl(p, *pl, raster, why))
            return false;
    }
    if (samplePasses_ != pl->samplePasses) {
        p.m(LOAD_CB_OFFSET, kRootSampleInfo + 8);
        p.nonInc(LOAD_CB, compatibleSampleMasks_, 4);
        samplePasses_ = pl->samplePasses;
    }
    const uint32_t topo = nvTopology(primitive), restart = (primitive == 2 || primitive == 4) ? 1 : 0;
    if (topo != topology_) {
        p.m(PRIMITIVE_TOPOLOGY, topo);
        topology_ = topo;
    }
    if (restart != restart_) {
        p.m(DA_PRIMITIVE_RESTART, restart);
        restart_ = restart;
    }
    if (viewportDirty_) {
        if (__builtin_expect(defaultViewport_ && !defaultViewportWordsReady_, 1)) {
            const float wf = float(areaW_), hf = float(areaH_);
            const float halfW = 0.5f * wf, halfNegH = 0.5f * (-hf);
            viewport_[0] = fbits(halfW);
            viewport_[1] = fbits(halfNegH);
            viewport_[2] = 0x3f800000u;
            viewport_[3] = viewport_[0];
            viewport_[4] = fbits(hf + halfNegH);
            viewport_[5] = 0u;
            const uint32_t cw = std::min(areaW_, 65535u), ch = std::min(areaH_, 65535u);
            viewport_[6] = cw << 16;
            viewport_[7] = ch << 16;
            defaultViewportWordsReady_ = true;
        }
        if (__builtin_expect(!rot_.turned(), 1)) {
            p.incArray(VIEWPORT_SCALE_X, viewport_, 6);
            p.inc(VIEWPORT_CLIP_H, {viewport_[6], viewport_[7]});
        } else {
            switch_gm20b_viewport_state v = viewportState(viewport_);
            turnViewport(rot_, v);
            kit(p, switch_gm20b_viewport, 0u, &v);
        }
        viewportDirty_ = false;
    }
    if (scissorDirty_) {
        if (__builtin_expect(!rot_.turned(), 1)) {
            p.inc(SCISSOR_ENABLE, {1u, scissor_[0], scissor_[1]});
        } else {
            const Rect s = planeRect(scissor_[0] & 0xffff, scissor_[1] & 0xffff, scissor_[0] >> 16, scissor_[1] >> 16);
            p.inc(SCISSOR_ENABLE, {1u, uint32_t(uint16_t(s.x0)) | uint32_t(uint16_t(s.x1)) << 16,
                                   uint32_t(uint16_t(s.y0)) | uint32_t(uint16_t(s.y1)) << 16});
        }
        scissorDirty_ = false;
    }
    if (views_.dirtyViewports | views_.dirtyScissors)
        emitViewports(p);
    // NVK's SET_BLEND_CONST_RED..ALPHA, the floats' bits, written where a draw blends with them
    if ((pl->constantBlend || dynamicBlend) && blendColorDirty_) {
        p.incArray(BLEND_CONST_RED, blendColor_, 4);
        blendColorDirty_ = false;
    }
    if (!cb_->volatileShaderInput_) {
        if (r.vertexSlot < 31) {
            const Bound &vb = bufs_[0][r.vertexSlot];
            if (vb.va && (!vb.buffer || vb.buffer->gpuVolatile))
                cb_->noteVolatileShaderInput();
        }
        if (!cb_->volatileShaderInput_) {
            for (uint8_t s : r.vertexStreams) {
                const uint32_t slot = (s & ~kStreamBindStride);
                if (slot && slot - 1 < 31) {
                    const Bound &vb = bufs_[0][slot - 1];
                    if (vb.va && (!vb.buffer || vb.buffer->gpuVolatile)) {
                        cb_->noteVolatileShaderInput();
                        break;
                    }
                }
            }
        }
    }
    if (r.vertexSlot != 0xff) {
        if (__builtin_expect(!r.vertexStreams[0] && !r.vertexStrideDynamic, 1)) {
            const Bound &b = bufs_[0][r.vertexSlot];
            uint64_t location = b.va, bytes = b.size;
            if (__builtin_expect(!location || !bytes, 0)) {
                location = d.zero_.va;
                bytes = 0;
            }
            const uint64_t limit = location + bytes - 1;
            if (location != streamVa_[0] || limit != streamLimit_[0]) {
                if (b.buffer)
                    cb_->use(*b.buffer, false);
                else if (!b.named)
                    cb_->useAddress(b.va, b.size, false);
                p.inc(NVB197_SET_VERTEX_STREAM_A_LOCATION_A(0), {uint32_t(location >> 32), uint32_t(location)});
                p.inc(NVB197_SET_VERTEX_STREAM_LIMIT_A_A(0), {uint32_t(limit >> 32), uint32_t(limit)});
                streamVa_[0] = location;
                streamLimit_[0] = limit;
                streamsBound_ |= 1u;
            }
            if (__builtin_expect(b.buffer && b.buffer->hostVisible && !b.buffer->wc && r.vertexStride, 0)) {
                const uint64_t from =
                    std::min(b.offset + (indexed ? 0 : uint64_t(vFirst) * r.vertexStride), b.buffer->length);
                const uint64_t cleaned =
                    std::min<uint64_t>(indexed ? b.size : uint64_t(count) * r.vertexStride, b.buffer->length - from);
                cb_->clean(b.buffer->cpu + from, cleaned);
            }
        } else {
            bindStreams(p, *pl, indexed, vFirst, count);
        }
    }

    struct PendingUbo {
        uint32_t lo, hi, bytes;
        uint8_t group, slot;
    };

    PendingUbo pendingUbos[4 * (sizeof(PackProgram::cbufType) - 1)];
    uint32_t pendingUboCount = 0;
    int lastBoundUbo = -1;
    const bool setChanged = descriptorBinding_.changed(pl, setVa);
    // NVK_MME_BIND_CBUF_DESC's bindings, read from cached CPU words rather than the WC upload.
    if (pl->uboCount && (!sameBoundPipeline || isWide || movedMask)) {
        for (uint8_t u = 0; u < pl->uboCount; u++) {
            const Pipeline::UboCbuf &c = pl->ubos[u];
            if (sameBoundPipeline && !isWide && c.entry < 32 && !(movedMask >> c.entry & 1))
                continue;
            const uint32_t *desc = set + entries[c.entry].offset / 4;
            if (!descriptorBinding_.uboMoved(u, desc))
                continue;
            if (desc[2])
                lastBoundUbo = int(pendingUboCount);
            pendingUbos[pendingUboCount++] = {desc[0], desc[1], desc[2], c.group, c.slot};
        }
    }
    bool selected = false;
    if (setChanged) {
        const HeapSet *heap = pl->heapSet;
        const uint64_t heapVa = heap ? heap->memory.va : 0;
        if (heap && descriptorBinding_.heapRootChanged(heapVa, r.heapBytes)) {
            const uint32_t h[4] = {uint32_t(heapVa), uint32_t(heapVa >> 32), r.heapBytes, 0};
            p.m(LOAD_CB_OFFSET, 0x48);
            p.nonInc(LOAD_CB, h, 4);
        }
        const bool bindHeap = heap && (pl->heapSlot[0] || pl->heapSlot[1] || pl->heapSlot[2] || pl->heapSlot[3]) &&
                              descriptorBinding_.heapBindChanged(pl, heapVa, r.heapBytes);
        const bool setRead = pl->setSlot[0] || pl->setSlot[1] || pl->setSlot[2] || pl->setSlot[3];
        if (!bindHeap && (setBytes & 255u) == 0 && setBytes <= kCbufMaxBytes) {
            const bool reselect = setRead && lastBoundUbo < 0;
            mme::bindSet0(p, setVa, setBytes, pl->setSlot, reselect);
            if (setRead && !reselect)
                selected = true;
        } else {
            const uint32_t s[4] = {uint32_t(setVa), uint32_t(setVa >> 32), setBytes, 0};
            p.m(LOAD_CB_OFFSET, 0x38);
            p.nonInc(LOAD_CB, s, 4);
            if (bindHeap) {
                p.inc(CB_SELECTOR_A, {cbufBindBytes(r.heapBytes), uint32_t(heapVa >> 32), uint32_t(heapVa)});
                for (uint32_t k = 0; k < 4; k++)
                    if (pl->heapSlot[k])
                        p.m(BIND_GROUP_CB + 0x20 * kSetGroups[k], 1 | uint32_t(pl->heapSlot[k]) << 4);
                selected = true;
            }
            if (setRead) {
                p.inc(CB_SELECTOR_A, {cbufBindBytes(setBytes), uint32_t(setVa >> 32), uint32_t(setVa)});
                for (uint32_t k = 0; k < 4; k++)
                    if (pl->setSlot[k])
                        p.m(BIND_GROUP_CB + 0x20 * kSetGroups[k], 1 | uint32_t(pl->setSlot[k]) << 4);
                selected = true;
            }
        }
    }
    for (uint32_t i = 0; i < pendingUboCount; i++) {
        const PendingUbo &u = pendingUbos[i];
        if (u.bytes) {
            const bool reselect = int(i) == lastBoundUbo;
            mme::bindCbuf(p, u.lo, u.hi, cbufBindBytes(u.bytes), u.group, u.slot, reselect);
            selected = !reselect;
        } else {
            p.m(BIND_GROUP_CB + 0x20 * u.group, uint32_t(u.slot) << 4);
        }
    }
    if (selected)
        p.inc(CB_SELECTOR_A, {kRootBytes, uint32_t(d.root_.va >> 32), uint32_t(d.root_.va)});
    if (pl->splitOf)
        launchSplit(p, *pl, set);
    else if (launchOnly)
        launchSplit(p, *launchOnly, set);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (cb_->splitCapturing_ && twin->splitOf && !indexed)
        captureSplit(*pl, *geometryAnalysis, primitive, vFirst, count);
#endif
#if SWITCH_METAL_DIAGNOSTICS
    countRules(*pl);
#endif
    // framebuffer fetch reads a color attachment through the texture unit: a barrier where a draw since the last one wrote
    // any color, as m2v's barrier (0106) follows any color write, whichever colors this draw fetches.
    // The barrier holds this draw's pixel shading until the earlier pixels have left the ROP; vertex work and rasterization
    // go on (NVK's for a color-output to fragment-read dependency, as NVIDIA's drivers order one)
    // A storage access in the interlock is ordered after the earlier ones by the ticket, not after the ROP's writes; the
    // ROP's accesses are ordered after neither: a barrier where a texture fetch meets a write of either kind, a storage
    // access meets a ROP write, or a ROP access (a write, or the read a blend or a partial write mask makes) meets a
    // storage write.
    // A fetch through the texture unit that meets only ROP writes needs the barrier only where its pixels meet theirs
    // (region.h); nothing bounds a storage access's pixels.
    SWITCH_METAL_ENCODE_BEGIN(barrierSpan, Barriers);
    if (__builtin_expect(
            (pl->fetchBits | pl->storageBits | attachmentWrites_.storage) != 0 || (needCover && !pl->dropsPixels), 0)) {
        const uint8_t textureFetchBits = uint8_t(pl->fetchBits & ~pl->storageBits);
        const AttachmentAccess access{pl->readBits, pl->writeBits, textureFetchBits, pl->storageBits};
        bool fetchedCompressed = false;
        for (uint8_t m = textureFetchBits; m; m &= m - 1) {
            const uint32_t c = __builtin_ctz(m);
            if (c < pass_.count && pass_.color[c].texture && pass_.color[c].texture->comptags) {
                fetchedCompressed = true;
                break;
            }
        }
        if (needCover && !pl->dropsPixels && !(alphaWanted_ & kAlphaToCoverage)) {
            const uint8_t opaque = pl->writeBits & ~(pl->readBits | pl->fetchBits | pl->storageBits);
            if (opaque && geometryAnalysis->covers(primitive == 3, areaW_, areaH_))
                covered_ = opaque;
        }
        const AttachmentBarrier needed = access.after(attachmentWrites_.rop, attachmentWrites_.storage);
        if (needed != AttachmentBarrier::None) {
            if (needed == AttachmentBarrier::Pixel &&
                !(fetchedCompressed ? written_.meetsTiles(*geometryAnalysis) : written_.meets(*geometryAnalysis))) {
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
                SWITCH_METAL_DIAGNOSTIC(cb_->counts_.fetchBarriersElided++);
#endif
#ifdef SWITCH_METAL_HARNESS_MARKS
                // the host frame harness's builds only (test/build.sh): nvdec names this mark ELIDED, and eqcheck takes a
                // barrier NVK has and raw left out only where it is
                p.m(NO_OPERATION, 0x0e11de);
#endif
            } else {
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
                SWITCH_METAL_DIAGNOSTIC(cb_->counts_.fetchBarriers++);
#endif
                if (needed == AttachmentBarrier::Shader) {
                    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.storageBarriers++);
                    tiledCacheDrain(p, d.k_.info());
                    p.m(INVALIDATE_SHADER_CACHES, kFlushData | kInvalidateData);
                    p.m(INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
                } else {
                    fetchBarrier(p);
                }
                attachmentWrites_.synchronized(needed);
                written_.clear();
            }
        }
        const uint32_t drawCount = indexed ? drawIndexCount_ : count;
        written_.setLastNonOverlappingQuad(
            !fetchedCompressed && fetchesOwnColor(pl->fetchBits, pl->writeBits, pl->storageBits) &&
            !indirectGeometry_ && !amplifies() && raster_.fill == 0 && (!pl->viewportIndex || views_.viewports <= 1) &&
            (primitive == 3 || primitive == 4) && drawCount >= (primitive == 3 ? 6u : 4u) &&
            drawCount <= WrittenRegion::kMaxVertices &&
            WrittenRegion::nonOverlappingQuads(*geometryAnalysis, primitive == 3));
    }
    SWITCH_METAL_ENCODE_END(barrierSpan);
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.interlockDraws += pl->storageBits != 0);
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.rasterOrderedDraws += pl->rec && (pl->rec->flags & PipelineRasterOrdered));
#if SWITCH_METAL_DIAGNOSTICS
    if (pl->rec && pl->storageBits && !__atomic_load_n(&pl->interlockKeyNoted, __ATOMIC_RELAXED) &&
        !__atomic_exchange_n(&pl->interlockKeyNoted, true, __ATOMIC_RELAXED))
        dev_->stats.fetch.interlockKeys.note(pl->rec->keyHash);
    if (pl->rec && __atomic_load_n(&pl->genericState, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&pl->genericKeyNoted, __ATOMIC_RELAXED) &&
        !__atomic_exchange_n(&pl->genericKeyNoted, true, __ATOMIC_RELAXED))
        dev_->stats.fetch.genericKeys.note(pl->rec->keyHash);
#endif
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.interlocked += (pl->fetchBits & pl->storageBits) != 0);
    SWITCH_METAL_DIAGNOSTIC(cb_->counts_.interlockedBlends += pl->storageBlendBits != 0);
    attachmentWrites_.rop |= pl->writeBits;
    attachmentWrites_.storage |= pl->storageWriteBits;
    passShaderWrites_ |= pl->writtenSlots != 0 || pl->writesMemory[0] || pl->writesMemory[1];
    passWritesMemory_ |= pl->writesMemory[0] || pl->writesMemory[1];
    if (pl->writeBits && mayFetch_)
        written_.add(*geometryAnalysis);
    // Reuse a bound already established for split/coverage/fetch decisions. Admission never triggers new CPU geometry
    // reads; unknown geometry uses the clipped viewport/scissor extent rather than the whole render target.
    drawBox_ = geometryAnalysis ? geometryAnalysis->cachedBox() : limit;
    drawPixels_ = drawBox_.empty() ? 0 : uint64_t(drawBox_.x1 - drawBox_.x0) * (drawBox_.y1 - drawBox_.y0);
    return pl->freeForm.matrixSlot == kNoUniform || matrixConstants(*pl, why);
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
const char *Device::fetchBarrierName(FetchBarrier b)
{
    switch (b) {
    case FetchBarrier::PixelShader:
        return "ps";
    case FetchBarrier::WaitForIdle:
        return "wfi";
    case FetchBarrier::PixelShaderOnly:
        return "psonly";
    case FetchBarrier::None:
        return "none";
    case FetchBarrier::Tiles:
        return "tiles";
    }
    return "?";
}
#endif

void RenderEncoder::fetchBarrier(Push &p)
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    switch (Device::FetchBarrier(fetchBarrierMode_)) {
    case Device::FetchBarrier::None:
        return;
    case Device::FetchBarrier::WaitForIdle:
        p.m(WAIT_FOR_IDLE, 0);
        p.m(INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);
        return;
    case Device::FetchBarrier::PixelShaderOnly:
        p.m(PIXEL_SHADER_BARRIER, 0);
        return;
    case Device::FetchBarrier::Tiles:
        // the tile barrier orders nothing while the tiled cache is off: the shipped barrier there, as ddaf1338f had it
        if (!tiledCache(dev_->k_.info()))
            break;
        p.m(SWITCH_NVB197_TILED_CACHE_BARRIER, 0);
        p.m(INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED, 0);
        return;
    case Device::FetchBarrier::PixelShader:
        break;
    }
#endif
    p.m(PIXEL_SHADER_BARRIER, passHasVolatileColor_ ? 1u : 0u);
    p.m(INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED, 0);
}

#if SWITCH_METAL_DIAGNOSTICS
void RenderEncoder::countRules(const Pipeline &pl)
{
    if (pl.fetchBits && anyWritten_) {
        cb_->counts_.fetchBarriersAnyColor++;
        anyWritten_ = false;
    }
    anyWritten_ |= pl.writeBits != 0;
    const uint8_t stored = pl.fetchBits & pl.writeBits, ropWrites = pl.writeBits & ~pl.fetchBits;
    if ((pl.fetchBits & ropWritten_) || (ropWrites & storageWritten_)) {
        cb_->counts_.fetchBarriersInterlocked++;
        ropWritten_ = storageWritten_ = 0;
    }
    ropWritten_ |= ropWrites;
    storageWritten_ |= stored;
}
#endif

}  // namespace gm20b
