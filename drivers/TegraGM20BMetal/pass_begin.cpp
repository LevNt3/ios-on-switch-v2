// SPDX-License-Identifier: MIT
// See command_buffer.h (CommandBuffer::render: its attachments, their backings (pass_backings.cpp) and shadows).
#include "lock.h"
#include "fx/fx_image.h"
#include "attachment_lifetime.h"
#include "gpu.h"
#include "clear_box.h"
#include "layers.h"
#include "mixed_samples.h"
#include "rotated_pass.h"
#include "zeta_colour.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <type_traits>

#include "gm20b_gpu_internal.h"

namespace gm20b {

namespace {
thread_local PassMemorylessHints gPassMemorylessHints{};
}

ScopedPassMemorylessHints::ScopedPassMemorylessHints(PassMemorylessHints hints)
    : prev_(std::exchange(gPassMemorylessHints, hints))
{}

ScopedPassMemorylessHints::~ScopedPassMemorylessHints()
{
    gPassMemorylessHints = prev_;
}

bool Device::makeZcullSlot(Bo &bo, uint64_t bytes)
{
    if (!k_.allocControl(bytes, bo, ControlUse::ZcullStorage))
        return false;
    // a slot the jobs would write unnamed is no slot
    if (!set_.add(k_, bo, TegraGM20BSurfaceWrite, true)) {
        k_.free(bo);
        bo = {};
        return false;
    }
    return true;
}

uint64_t CommandBuffer::zcullSlot(uint64_t zetaVa, uint64_t bytes, int &slot)
{
    Device &d = *dev_;
    const uint64_t slotBytes = ZcullSlots::slotBytes(d.zcullInfo_);
    if (bytes > slotBytes)
        return 0;
    slot = scratch_->zcullPlanes.slotOf(zetaVa);
    if (slot < 0) {
        if (const int persisted = d.zcullCarry_.persistentSlotOf(zetaVa, d.channelGeneration()); persisted >= 0)
            d.zcullCarry_.evictSlot(persisted, [&d](int s) {
                d.zcullSlots_.release(s);
            });
    }
    const auto takeSlot = [&]() -> int {
        const ZcullCarry &carry = d.zcullCarry_;
        const uint64_t reserved = carry.live(d.channelGeneration(), d.lastSubmitted()) ? carry.owner
                                  : !carry.persistent.empty()                          ? ZcullCarry::kPersistentOwner
                                                                                       : 0;
        return d.zcullSlots_.take(zcullOwner_, reserved, slotBytes, [&d](Bo &bo, uint64_t n) {
            return d.makeZcullSlot(bo, n);
        });
    };
    if (slot < 0)
        slot = takeSlot();
    if (slot < 0)
        slot = scratch_->zcullPlanes.reclaim();
    if (slot < 0 && d.zcullCarry_.evictOldestPersistent([&d](int s) {
            d.zcullSlots_.release(s);
        }) >= 0)
        slot = takeSlot();
    return slot < 0 ? 0 : d.zcullSlots_.va(slot);
}

void RenderEncoder::clearTouchedBindings()
{
    const uint32_t anyScalar =
        touched_.buffers[0] | touched_.buffers[1] | touched_.samplers[0] | touched_.samplers[1] | touched_.strides;
    const bool anyTex = anySlot(touched_.textures[0]) || anySlot(touched_.textures[1]);
    if (!anyScalar && !anyTex)
        return;
    if (touched_.buffers[0] | touched_.buffers[1]) {
        for (uint32_t stage = 0; stage < 2; stage++)
            for (uint32_t slots = touched_.buffers[stage]; slots; slots &= slots - 1)
                bufs_[stage][__builtin_ctz(slots)] = Bound{};
    }
    if (anyTex) {
        using Words = SlotMaskWords<StageTextureMask>;
        for (uint32_t at = 0; at < 2; at++) {
            for (size_t w = 0; w < Words::kWords; w++)
                for (uint32_t slots = Words::word(touched_.textures[at], w); slots; slots &= slots - 1)
                    textures_[at][32 * w + __builtin_ctz(slots)] = nullptr;
        }
    }
    if (touched_.samplers[0] | touched_.samplers[1]) {
        for (uint32_t at = 0; at < 2; at++)
            for (uint32_t slots = touched_.samplers[at]; slots; slots &= slots - 1)
                samplers_[at][__builtin_ctz(slots)] = nullptr;
    }
    for (uint32_t slots = touched_.strides; slots; slots &= slots - 1)
        vertexStrides_[__builtin_ctz(slots)] = UINT32_MAX;
    touched_ = Touched{};
}

void RenderEncoder::remake()
{
    static_assert(std::is_trivially_destructible_v<RenderEncoderPass>,
                  "RenderEncoderPass must be trivially destructible");
    const bool clearGeometry = !cb_ || cb_->geometryRevision_ == 0;
    const bool wasDrawn = drew_;
    const uint32_t cold = coldDirty_;
    const uint16_t streams = streamsBound_;
    const uint8_t shadows = shadowMask_;
    const uint8_t memless = memorylessMask_;
    pass_.resetActive();
    if (__builtin_expect(cold != 0, 0)) {
        if (cold & kColdTess)
            tess_ = Tessellation{};
        if (cold & kColdAmp) {
            memset(amplificationViewports_, 0, sizeof(amplificationViewports_));
            memset(amplificationLayers_, 0, sizeof(amplificationLayers_));
            heldAmplification_ = {~0u};
        }
        if (cold & kColdReach) {
            memset(reachScissor_, 0, sizeof(reachScissor_));
            memset(reachViewport_, 0, sizeof(reachViewport_));
        }
        if (cold & kColdZcull)
            zcull_ = ZcullPass{};
        if (cold & kColdSeparate)
            separate_ = SeparateZeta{};
        if (cold & kColdDepthBias)
            depthBias_ = DepthBiasFactors{};
        if (cold & kColdCandidate)
            candidate_ = DrawTiming{};
        if (cold & kColdDs) {
            ds_ = DepthStencilDesc{};
            stencilRef_[0] = stencilRef_[1] = 0;
        }
        if (cold & kColdBlend)
            memset(blendColor_, 0, sizeof(blendColor_));
    }
    for (uint16_t s = streams; s; s &= uint16_t(s - 1)) {
        const uint32_t idx = uint32_t(__builtin_ctz(s));
        streamVa_[idx] = 0;
        streamLimit_[idx] = 0;
    }
    for (uint8_t m = shadows; m; m &= uint8_t(m - 1))
        shadowOf_[__builtin_ctz(m)] = nullptr;
    for (uint8_t m = memless; m; m &= uint8_t(m - 1))
        memoryless_[__builtin_ctz(m)] = false;
    auto *const pass = static_cast<RenderEncoderPass *>(this);
    new (pass) RenderEncoderPass();
    clearTouchedBindings();
    if (wasDrawn) {
        descriptors_.resetLight();
        if (__builtin_expect(spillUploads_ != nullptr, 0)) {
            (*spillUploads_)[0].forget();
            (*spillUploads_)[1].forget();
        }
        if (__builtin_expect(wideDescriptors_ != nullptr, 0))
            wideDescriptors_->forget();
        descriptorBinding_.reset();
    }
    if (__builtin_expect(views_.viewports != 1 || views_.scissors != 1 || views_.dirtyViewports ||
                             views_.dirtyScissors || views_.swizzled != 1,
                         0))
        views_.reset();
    if (__builtin_expect(visibility_ != nullptr, 0))
        visibility_->clear();
    written_.clear();
    written_.clearRopLayers();
    planned_.reset();
    if (!bodies_.empty())
        bodies_.clear();
    if (!rects_.empty())
        rects_.clear();
    if (!initialClears_.empty())
        initialClears_.clear();
    if (!tiles_.empty())
        tiles_.clear();
    if (__builtin_expect(clearGeometry, 0))
        geometryCache_.clear();
}

RenderEncoder *CommandBuffer::render(const PassDesc &pass, const char **why)
{
    const auto refused = [why](const char *rule) -> RenderEncoder * {
        if (why)
            *why = rule;
        return nullptr;
    };
    constexpr const char *kNoMemory =
        "no memory for a pass's attachment backing: MTLCommandBufferErrorOutOfMemory (MTLCommandBuffer.h)";
    SWITCH_METAL_ENCODE_SPAN(PassBegin);
    RenderEncoder &e = scratch_->render;
    e.remake();
    e.bindingRevision_ = ++geometryRevision_;
    e.cb_ = this;
    e.dev_ = dev_;
    e.mayFetch_ = pass.mayFetch;
    SWITCH_METAL_PROFD(e.prologueMark_ = dev_->spans_.reserve());
    const Texture *const t0 = pass.count == 1 ? pass.color[0].texture : nullptr;
    if (__builtin_expect(t0 && !pass.depthStencil.texture && !pass.hiddenZeta && !pass.separate.stencil &&
                             pass.layers <= 1 && t0->blockLinear && t0->renderable && !t0->memoryless &&
                             !t0->shadowTarget && !t0->zetaPages && !t0->zeta && !t0->rotation && t0->samples <= 1 &&
                             !pass.positions.count && pass.noWrittenPlanes,
                         1)) {
        e.pass_.color[0] = pass.color[0];
        e.pass_.count = 1;
        e.pass_.depthStencil.texture = nullptr;
        e.pass_.separate.stencil = nullptr;
        e.pass_.biasDepthBits = pass.biasDepthBits;
        e.pass_.width = pass.width;
        e.pass_.height = pass.height;
        e.pass_.storageMask = pass.storageMask;
        e.pass_.arrayedStorageMask = pass.arrayedStorageMask;
        e.pass_.positions.count = 0;
        e.pass_.hiddenZeta = false;
        e.pass_.layers = 1;
        e.pass_.drawn = pass.drawn;
        e.pass_.metalDraws = pass.metalDraws;
        e.pass_.mayFetch = pass.mayFetch;
        SWITCH_METAL_DIAGNOSTIC(if (drawTimes_) e.timePassBegin());
        e.samples_ = 1;
        e.rasterSamples_ = 1;
        e.areaW_ = pass.width ? std::min(t0->width, pass.width) : t0->width;
        e.areaH_ = pass.height ? std::min(t0->height, pass.height) : t0->height;
        encodersOpened_++;
        use(*t0, true);
        const ColorAttachment &a = e.pass_.color[0];
        bool hasStoredDontCare = false, hasStoredClear = false, hasNarrowable = false;
        if (a.load != ColorAttachment::Load) {
            e.attachmentWrites_.rop = 1u;
            e.clearableMask_ = 1u;
            if (__atomic_load_n(&t0->ropBlendSerial, __ATOMIC_RELAXED) != 0)
                __atomic_store_n(&t0->ropBlendSerial, uint64_t(0), __ATOMIC_RELAXED);
            if (a.load == ColorAttachment::Clear) {
                hasStoredClear = a.store;
                hasNarrowable = clearSeenOnlyByDraws(a.store, 1, false, e.pass_.drawn);
            } else {
                hasStoredDontCare = a.store;
            }
        }
        e.passHasVolatileColor_ = t0->storageRange().gpuVolatile;
        return finishRenderBegin(e, hasStoredDontCare, hasStoredClear, hasNarrowable);
    }
    const PassMemorylessHints memorylessHints = std::exchange(gPassMemorylessHints, {});
    e.pass_.copyActiveFrom(pass);
    SWITCH_METAL_DIAGNOSTIC(if (drawTimes_) e.timePassBegin());
    // the render hardware takes one memory layout for all of a pass's color targets (nvk_rendering_linear): block-linear when
    // one of them is, or is a pitch target the hardware cannot take (rendered through a shadow either way), or beside a zeta,
    // its pitch ones then rendered through block-linear shadows as NVK does, or when every one is memoryless; memoryless ones
    // get a backing of the pass's layout
    const Texture *zeta = pass.depthStencil.texture;
    if (zeta && !zeta->zeta && !colourAsDepth(*zeta))
        return refused("a depth/stencil attachment of a colour pixel format, which Metal's validation layer stops");
    // every colour attachment of one sample count (Metal's rule), the depth/stencil of theirs or a mixed pass's
    // (mixed_samples.h)
    constexpr const char *kSampleCounts =
        "attachments of different sample counts, which Metal's validation layer stops "
        "(MTLRenderPipeline.h rasterSampleCount: the samples per fragment of the "
        "render pass)";
    const uint32_t colorCount = std::min(pass.count, 8u);
    uint8_t samples = 0;
    bool anyRotation = false;
    for (uint32_t j = 0; j < colorCount; j++)
        if (const Texture *t = pass.color[j].texture) {
            if (samples && t->samples != samples)
                return refused(kSampleCounts);
            samples = t->samples;
            anyRotation |= t->rotation != 0;
        }
    const uint8_t zetaSamples = zeta ? zeta->samples : 0;
    if (zetaSamples && samples && zetaSamples != samples) {
        if (!mixedSamples(samples, zetaSamples))
            return refused(kSampleCounts);
        if (pass.separate.stencil)
            return refused("a separate depth and stencil pair of more samples than its pass's colour: no form built");
        e.rasterSamples_ = zetaSamples;
    }
    e.samples_ = std::max<uint8_t>(samples ? samples : zetaSamples, 1);
    if (__builtin_expect(anyRotation, 0)) {
        if (const RotatedRefusal turn = passRotation(pass, e.rot_); turn != RotatedRefusal::None)
            return refused(rotatedRefusalText(turn));
    } else {
        e.rot_ = {};
    }
    if (e.rot_.turned() && e.rasterSamples_ > e.samples_)
        return refused("a turned pass beside a depth/stencil of more samples than its colour: no form built");
    if (const char *layered = layeredRefusal(pass, e.samples_, e.rot_.turned()))
        return refused(layered);
    const uint32_t layers = e.pass_.layers = std::max(pass.layers, 1u);
    const auto layered = [layers](Texture shape) {
        shape.layers = layers;
        return shape;
    };
    // a turned pass's attachment that is not turned is transient (passRotation): a backing laid out as the plane stands in
    const auto backed = [&](const Texture &t) {
        return t.memoryless || standsInTurned(t, e.rot_);
    };
    // an attachment of fewer layers than the pass renders through a backing of the pass's, its own layers copied in and back:
    // what the GPU does with a layer past a target's THIRD_DIMENSION is not in the class header, and Apple's drops it
    const auto shortOf = [layers](const Texture &t) {
        return layers > 1 && !t.memoryless && std::max(t.layers, 1u) < layers;
    };
    const bool elideZeta = zeta && canElideMemorylessZeta(zeta->memoryless, memorylessHints.untouchedZeta,
                                                          pass.separate.stencil != nullptr, pass.depthStencil.loaded,
                                                          pass.depthStencil.stored, pass.depthStencil.resolved,
                                                          pass.hiddenZeta, e.rasterSamples_ > e.samples_, pass.drawn);
    const Texture *const activeZeta = elideZeta ? nullptr : zeta;
    if (elideZeta)
        e.pass_.depthStencil = {};
    const bool hidden = !zeta && pass.hiddenZeta;
    bool blockLinear = activeZeta != nullptr || hidden || layers > 1, pitchTarget = false;
    uint8_t baseScratchMask = 0, pitchMask = 0, elidedColorMask = 0;
    bool needsColorCheck = false;
    for (uint32_t j = 0; j < colorCount; j++) {
        const Texture *t = pass.color[j].texture;
        if (!t)
            continue;
        needsColorCheck |= !t->renderable || t->zeta;
        if (canElideMemorylessColor(t->memoryless, (memorylessHints.untouchedColorMask >> j & 1) != 0,
                                    pass.color[j].load == ColorAttachment::Load, pass.color[j].store,
                                    ((pass.storageMask | pass.arrayedStorageMask) >> j & 1) != 0, pass.drawn)) {
            elidedColorMask |= uint8_t(1u << j);
            continue;
        }
        if (backed(*t)) {
            baseScratchMask |= uint8_t(1u << j);
        } else {
            if (t->blockLinear || t->shadowTarget || (pass.arrayedStorageMask >> j & 1))
                blockLinear = true;
            else
                pitchTarget = true;
            if (!t->blockLinear)
                pitchMask |= uint8_t(1u << j);
            if (t->shadowTarget || t->zetaPages || t->zeta || shortOf(*t))
                baseScratchMask |= uint8_t(1u << j);
        }
    }
    e.elidedMemorylessMask_ = elidedColorMask;
    blockLinear |= !pitchTarget;
    // the device's backings: those the last passes asked the same of with no lock, else under the device's lock once a
    // pass however many attachments need one (the compression thread trims them under it)
    std::optional<Device::DeferredFrees> deferred;
    std::unique_lock<gm20b::Mutex> backingLock(dev_->lock_, std::defer_lock);
    const auto backing = [&](const Texture &shape, uint32_t tag, bool linear, bool compression, bool copied = false) {
        if (Texture *b = backingLock.owns_lock() ? nullptr : dev_->lastBacking(shape, tag, linear, compression, copied))
            return b;
        if (!backingLock.owns_lock()) {
            if (!deferred)
                deferred.emplace(*dev_);
            backingLock.lock();
            SWITCH_METAL_ENCODE_COUNT(Locks);
        }
        return dev_->backing(backingLock, *deferred, shape, tag, linear, compression, copied);
    };
    if (activeZeta &&
        (backed(*activeZeta) || (!pass.separate.stencil && (!activeZeta->zeta || shortOf(*activeZeta))))) {
        const Texture zetaShape = !activeZeta->zeta ? colourAsDepthShape(*activeZeta) : *activeZeta;
        if (backed(*activeZeta)) {
            Texture *b = backing(layered(planeShaped(zetaShape, e.rot_)), 0, false, true);
            if (!b)
                return refused(kNoMemory);
            e.pass_.depthStencil.texture = b;
            backings_.push_back(b);
        } else {
            // the copy engine is proven over no compressed zeta: the backing takes no compression
            bool compressed = false;
#if SWITCH_METAL_DIAGNOSTICS
            compressed = e.zetaShadowCompressed_ = dev_->probeZetaShadow.load(std::memory_order_relaxed);
#endif
            Texture *b = backing(layered(zetaShape), 0, false, compressed, true);
            if (!b)
                return refused(kNoMemory);
            e.pass_.depthStencil.texture = b;
            e.zetaShadowOf_ = activeZeta;
            backings_.push_back(b);
        }
    }
    const uint8_t scratchMask = baseScratchMask | (blockLinear ? pitchMask : uint8_t(0));
    if (scratchMask || needsColorCheck) {
        const auto scratchTags =
            scratchMask ? transientColorTags(scratchMask, pass.metalDraws ? kTransientColorTag : kDriverPassColorTag)
                        : std::array<uint32_t, 8>{};
        for (uint32_t j = 0; j < colorCount; j++) {
            const Texture *t = pass.color[j].texture;
            if (!t)
                continue;
            // a depth texture as a colour attachment: a view of its colour twin (zeta_colour.h)
            const uint32_t depthColour = t->zeta && t->samples <= 1 ? depthAsColourFormat(t->format) : 0;
            if (t->zeta && !depthColour)
                return refused("a depth/stencil texture as a colour attachment the driver keeps no bits of: a "
                               "multisampled one, or of a format with no colour twin");
            if (!t->renderable && !t->shadowTarget && !depthColour)
                return refused("a colour attachment the driver does not render to (pass.fmt's at record)");
            if (elidedColorMask >> j & 1)
                continue;
            const bool isBacked = backed(*t);
            const bool mixed = blockLinear && !t->blockLinear && !isBacked;
            const bool needsShadow =
                (!isBacked && (t->shadowTarget || t->zetaPages || depthColour || shortOf(*t))) || mixed;
            if (!needsShadow && !isBacked)
                continue;
            Texture ownCopy;
            const Texture &own = depthColour ? (ownCopy = zetaColourView(*t, depthColour)) : *t;
            if (needsShadow) {  // rendered through a pool image (end(): copied in before, back after)
                SWITCH_METAL_DIAGNOSTIC(dev_->stats.xrPlaneShadows += t->xrPlane != 0);
                if (mixed) {
                    SWITCH_METAL_DIAGNOSTIC(dev_->stats.rtMixed++);
                } else if (t->shadowTarget) {
                    SWITCH_METAL_DIAGNOSTIC(dev_->stats.rtUnaligned++);
                    SWITCH_METAL_DIAGNOSTIC(dev_->stats.rtUnalignedPitch = t->pitch);
                    SWITCH_METAL_DIAGNOSTIC(dev_->stats.rtUnalignedVa = uint32_t(t->va & 255));
                }
                // a zeta's view takes plain memory: gpu.x1.ce_compressed proved the copy engine over compressed BGRA8 and
                // RGBA16Float texels, not over a zeta's depth bits and stencil
                Texture *b =
                    backing(shortOf(*t) ? layered(own) : own, scratchTags[j], blockLinear,
                            !own.zetaPages && (dev_->storageCompressedOk() || !(pass.storageMask >> j & 1)), true);
                if (!b || !b->renderable)
                    return refused(kNoMemory);
                e.pass_.color[j].texture = b;
                e.shadowOf_[j] = t;
                e.shadowMask_ |= uint8_t(1u << j);
                backings_.push_back(b);
                continue;
            }
            // back it for this pass
            const bool plainShape = layers == 1 && !e.rot_.turned() && own.layers == 1;
            Texture *b = backing(plainShape ? own : layered(planeShaped(own, e.rot_)), scratchTags[j], blockLinear,
                                 layers == 1 && (dev_->storageCompressedOk() || !(pass.storageMask >> j & 1)));
            if (!b)
                return refused(kNoMemory);
            e.pass_.color[j].texture = b;
            e.memoryless_[j] = true;
            e.memorylessMask_ |= uint8_t(1u << j);
            backings_.push_back(b);
        }
    }
    if (hidden) {
        Texture *b = backing(e.hiddenZetaShape(pass), 0, false, true);
        if (!b)
            return refused(kNoMemory);
        e.pass_.depthStencil = {b, true, true, 1.0f, 0};
        e.hiddenZeta_ = true;
        backings_.push_back(b);
    }
    if (const Texture *stencil = pass.separate.stencil) {
        constexpr uint32_t kRG8Unorm = 30;
        Texture shape;
        shape.width = stencil->width;
        shape.height = stencil->height;
        shape.samples = stencil->samples;
        shape.layers = layers;
        shape.format = kZetaFormat;
        shape.zeta = shape.memoryless = true;
        // a Depth16Unorm's pair names no depth here: the caller hands the pass a converted scratch (depthConvert)
        Texture *b = pass.separate.depth ? backing(shape, Device::kSeparateZetaTag, false, true, true) : nullptr;
        shape.format = kRG8Unorm;
        shape.zeta = false;
        Texture *temporary =
            b || !pass.separate.depth ? backing(shape, Device::kSeparateTempTag, true, false, true) : nullptr;
        if (!temporary)
            return refused(kNoMemory);
        if (b) {
            e.pass_.depthStencil.texture = b;
            backings_.push_back(b);
        }
        e.separate_ = pass.separate;
        e.coldDirty_ |= RenderEncoder::kColdSeparate;
        e.separateTemp_ = temporary;
        backings_.push_back(temporary);
    }
    if (backingLock.owns_lock())
        backingLock.unlock();
    if (deferred)
        deferred->flush();
    encodersOpened_++;
    // the depth's stored region (zcull_planes.h), taken before this pass's own write leaves it stale
    ZcullStored zcullHeld = activeZeta ? scratch_->zcullPlanes.held(activeZeta->va) : ZcullStored();
    bool zcullFromPersistent = false;
    if (activeZeta && !zcullHeld.zetaVa && !pass.depthStencil.clearDepth) {
        zcullHeld = dev_->zcullCarry_.findPersistent(activeZeta->va, dev_->channelGeneration());
        zcullFromPersistent = zcullHeld.zetaVa != 0;
    }
    // the render area: from the origin, the smallest attachment's extent, each axis within the pass's target size where it
    // names one (m2v render_pass.rs `area`); Metal's default viewport and scissor cover it (render_state.rs `metal_defaults`)
    // (a separate pair's stencil is an attachment of its own extent, as an M4 Max counts it)
    const auto minExtent = [&](const Texture *t) {
        if (t) {
            e.areaW_ = e.areaW_ ? std::min(e.areaW_, t->width) : t->width;
            e.areaH_ = e.areaH_ ? std::min(e.areaH_, t->height) : t->height;
        }
    };
    minExtent(zeta);
    minExtent(pass.separate.stencil);
    // DontCare can become a clear after later draws establish readBits_. Treat its deferred prologue write like Clear.
    bool hasStoredDontCare = false, hasStoredClear = false, hasNarrowable = false, volatileColor = false;
    for (uint32_t j = 0; j < colorCount; ++j) {
        const ColorAttachment &a = e.pass_.color[j];
        const Texture *texture = a.texture;
        const Texture *shadow = e.shadowOf_[j];
        if (texture) {
            minExtent(texture);
            // Elided memoryless slots keep `texture` until end() so draw_prepare.cpp's format check still matches
            // pipelines compiled against the declared descriptor, without backing, use(), or clear tracking.
            if (elidedColorMask >> j & 1)
                continue;
            use(*texture, true);
            if (a.load != ColorAttachment::Load) {
                e.attachmentWrites_.rop |= uint8_t(1u << j);
                e.clearableMask_ |= uint8_t(1u << j);
                // a target the pass does not load starts over: no earlier rung-2 blend is under what it draws (rule fetch.blend)
                if (const Texture *orig = pass.color[j].texture;
                    orig && __atomic_load_n(&orig->ropBlendSerial, __ATOMIC_RELAXED) != 0)
                    __atomic_store_n(&orig->ropBlendSerial, uint64_t(0), __ATOMIC_RELAXED);
                if (shadow && shadow != pass.color[j].texture &&
                    __atomic_load_n(&shadow->ropBlendSerial, __ATOMIC_RELAXED) != 0)
                    __atomic_store_n(&shadow->ropBlendSerial, uint64_t(0), __ATOMIC_RELAXED);
            }
            if (!shadow && texture->storageRange().gpuVolatile)
                volatileColor = true;
            const bool mem = e.memoryless_[j];
            if (a.load == ColorAttachment::Clear) {
                hasStoredClear |= a.store && !mem;
                hasNarrowable |= clearSeenOnlyByDraws(a.store, e.samples_, false, e.pass_.drawn);
            } else if (a.load == ColorAttachment::DontCare) {
                if (mem)
                    hasNarrowable |= clearSeenOnlyByDraws(a.store, e.samples_, false, e.pass_.drawn);
                else
                    hasStoredDontCare |= a.store;
            }
        }
        if (shadow)
            noteArenaKind(shadow->storageRange().arena);
    }
    if (const Texture *texture = e.pass_.depthStencil.texture)
        use(*texture, true);
    if (e.zetaShadowOf_)
        noteArenaKind(e.zetaShadowOf_->storageRange().arena);
    if (e.rot_.turned())
        frameArea(pass, e.rot_, e.areaW_, e.areaH_);
    if (pass.width)
        e.areaW_ = std::min(e.areaW_, pass.width);
    if (pass.height)
        e.areaH_ = std::min(e.areaH_, pass.height);
    // (a separate depth and stencil pair renders a scratch zeta of the pass's, which keeps zcull off)
    // (a mixed pass keeps zcull off: which sample layout its regions take under target-independent rasterisation is not
    // in the class header)
    if (activeZeta) {
        e.coldDirty_ |= RenderEncoder::kColdZcull;
        ZcullAsk zask;
        zask.on = dev_->zcullOn_ && e.rasterSamples_ <= e.samples_;
#if SWITCH_METAL_DIAGNOSTICS
        e.tirProbe_ = e.samples_ == 1 && e.rasterSamples_ == 4 ? dev_->probeTir.load(std::memory_order_relaxed) : 0;
        zask.on |= dev_->zcullOn_ && (e.tirProbe_ & kTirProbeZcull);
#endif
        zask.depth = !pass.separate.stencil && zetaHasDepth(activeZeta->format) && pass.depthStencil.depthEnabled;
        zask.cleared = pass.depthStencil.clearDepth && !std::isnan(pass.depthStencil.depth);
        zask.layers = layers;
        zask.zetaLayers = std::max(activeZeta->layers, 1u);
        zask.atStorageBase = !activeZeta->storage.va || activeZeta->va == activeZeta->storage.va;
        Rect zcullArea = e.planeArea();
#if SWITCH_METAL_DIAGNOSTICS
        if (e.tirProbe_ & kTirProbeSampleGrid)
            zcullArea = {zcullArea.x0 * 2, zcullArea.y0 * 2, zcullArea.x1 * 2, zcullArea.y1 * 2};
#endif
        const bool zcullKeep = e.pass_.depthStencil.texture == activeZeta && pass.depthStencil.stored;
        zcullBegin(e.zcull_, zask, dev_->zcullInfo_, zcullArea.x0, zcullArea.y0, zcullArea.x1 - zcullArea.x0,
                   zcullArea.y1 - zcullArea.y0, layers, zcullHeld, zcullKeep, [&](uint64_t bytes, int &slot) {
                       return zcullSlot(activeZeta->va, bytes, slot);
                   });
        if (e.zcull_.load) {
            [[maybe_unused]] const bool carried =
                zcullFromPersistent ? true : scratch_->zcullPlanes.loaded(activeZeta->va);
            SWITCH_METAL_DIAGNOSTIC(zcullCounts_.carried += carried);
            if (zcullFromPersistent)
                dev_->zcullCarry_.noteWanted(activeZeta->va);
        } else if (!pass.depthStencil.clearDepth && zask.on && zask.depth) {
            dev_->zcullCarry_.noteWanted(activeZeta->va);
        }
    }
    e.passHasVolatileColor_ = volatileColor;
    return finishRenderBegin(e, hasStoredDontCare, hasStoredClear, hasNarrowable);
}

RenderEncoder *CommandBuffer::finishRenderBegin(RenderEncoder &e, bool hasStoredDontCare, bool hasStoredClear,
                                                bool hasNarrowable)
{
    e.trackRects_ = hasStoredDontCare && !hasStoredClear;
    e.whole_ = !e.trackRects_ && !hasNarrowable;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    e.probeFetchRung_ = dev_->probeFetchRung.load(std::memory_order_relaxed);
    e.fetchBarrierMode_ = uint8_t(dev_->fetchBarrier.load(std::memory_order_relaxed));
#endif
#if SWITCH_METAL_DIAGNOSTICS
    e.probeNvn_ = dev_->probeNvn.load(std::memory_order_relaxed);
    e.probeZcullKeep_ = dev_->probeZcullKeep.load(std::memory_order_relaxed);
#endif
    if (e.attachmentWrites_.rop && e.mayFetch_) {
        DrawGeometry cleared;
        cleared.limit = {0, 0, e.areaW_, e.areaH_};
        e.written_.add(cleared);
    }
    // the body goes straight into the push ring on first emit; the pass prologue (targets, clears) is written at end()
    e.depthRange_[0] = 0.0f;
    e.depthRange_[1] = 1.0f;
    e.spillDirty_ = true;
    e.vp_[0] = 0.0;
    e.vp_[1] = 0.0;
    e.vp_[2] = double(e.areaW_);
    e.vp_[3] = double(e.areaH_);
    e.defaultViewport_ = true;
    e.defaultViewportWordsReady_ = false;
    e.viewportDirty_ = true;
    e.views_.viewports = 1;
    e.sc_[0] = 0;
    e.sc_[1] = 0;
    e.sc_[2] = e.areaW_;
    e.sc_[3] = e.areaH_;
    e.scissor_[0] = e.areaW_ << 16;
    e.scissor_[1] = e.areaH_ << 16;
    e.scissorDirty_ = true;
    e.views_.scissors = 1;
    e.extrasAtBegin_ = extrasLive_;
    if (__builtin_expect(extrasLive_ != nullptr, 0)) {
        heldSegment_.lose();
        SWITCH_METAL_DIAGNOSTIC(dev_->stats.segmentExtrasLosses++);
        extrasLive_ = nullptr;
    } else {
        heldSegment_.passBoundary();
    }
    passes++;
    inRender_ = true;
    return &e;
}

}  // namespace gm20b
