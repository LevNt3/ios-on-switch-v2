// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalStandIns.h"
#include "bound_texture.h"
#include "draw_check.h"
#include "xr_pools.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

@implementation SwitchMetalRenderEncoder (Bindings)

// Room for `padded` bytes in the command buffer's setBytes chunks (SwitchMetalBytes): ok=false when only heap memory had it
__attribute__((noinline)) static uint8_t *bytesRoomSlow(SwitchMetalBytes &s, uint32_t padded, uint32_t &chunk,
                                                        uint32_t &offset, bool &ok)
{
    while (s.at < s.chunks.size() && s.used + padded > s.chunks.own(s.at).length) {
        s.at++;
        s.used = 0;
    }
    if (s.at == s.chunks.size()) {
        gm20b::Buffer b;
        if (!gm20bTakeBytesChunk(std::max(padded, kRMBytesChunk), b)) {
            b = {};
            b.length = std::max(padded, kRMBytesChunk);
            b.cpu = static_cast<uint8_t *>(malloc(size_t(b.length)));
        }
        s.chunks.push_back(b);
        s.used = 0;
    }
    chunk = uint32_t(s.at);
    offset = s.used;
    s.used += padded;
    gm20b::Buffer &cur = s.chunks.own(s.at);
    if (cur.hostVisible && !cur.gpuVolatile)
        cur.markCpuDirty();
    s.curCpu = cur.cpu;
    s.curLen = uint32_t(std::min<uint64_t>(cur.length, UINT32_MAX));
    s.curOk = cur.va != 0;
    ok = s.curOk;
    return s.curCpu + offset;
}

static inline uint8_t *bytesRoom(SwitchMetalBytes &s, uint32_t padded, uint32_t &chunk, uint32_t &offset, bool &ok)
{
    if (padded <= s.curLen - s.used) {
        chunk = uint32_t(s.at);
        offset = s.used;
        s.used += padded;
        ok = s.curOk;
        return s.curCpu + offset;
    }
    return bytesRoomSlow(s, padded, chunk, offset, ok);
}

__attribute__((noinline)) static void reportBytesOom(__unsafe_unretained SwitchMetalCommandBuffer *cb,
                                                     NSUInteger length)
{
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed))
        os_log_error(gm20bLog(),
                     "SwitchMetal: setBytes of %lu bytes: no GPU memory for its chunk (%{public}s): its command "
                     "buffer fails out of memory; later ones not logged",
                     (unsigned long)length, gRM->raw->kernel().error().c_str());
    failCommandBuffer(cb, @"no GPU memory for setBytes", MTLCommandBufferErrorOutOfMemory);
}

constexpr NSUInteger kShadowedVertexBytes = 4096;  // covers Metal's 4 KiB setVertexBytes limit for CA geometry analysis

void recordBytes(__unsafe_unretained SwitchMetalCommandBuffer *cb, Cmd m, const void *bytes, NSUInteger length,
                 bool shadow)
{
    if (shadow && length <= kShadowedVertexBytes) {
        m.shadow = uint32_t(cb->_shadow.size() + 1);
        cb->_shadow.appendBytes(static_cast<const uint8_t *>(bytes), length);
    }
    const uint32_t padded = std::max<uint32_t>((uint32_t(length) + 255) & ~255u, 256);
    uint32_t chunk, offset;
    bool ok = false;
    // Out of memory as Metal reports it: the command buffer fails (its bytes go to the heap meanwhile, so recording goes
    // on), never another backend
    uint8_t *to = bytesRoom(cb->_bytes, padded, chunk, offset, ok);
    if (!ok)
        reportBytesOom(cb, length);
    if (length)
        memcpy(to, bytes, length);
    const uint32_t aligned = length ? (uint32_t(length) + 15u) & ~15u : 16u;
    if (aligned > length)
        memset(to + length, 0, aligned - length);
    m.a = offset;
    m.b = uint32_t(length);
    m.c = chunk;
    [cb recordBinding:m];
}

static inline void copyBytes16(uint8_t *__restrict dst, const void *__restrict src, uint32_t length)
{
    const auto *s = static_cast<const uint8_t *>(src);
    if (__builtin_expect(length <= 256u && (length & 15u) == 0u && length != 0u, 1)) {
#if defined(__aarch64__)
        if (length == 64u) {
            const uint8x16_t v0 = vld1q_u8(s);
            const uint8x16_t v1 = vld1q_u8(s + 16);
            const uint8x16_t v2 = vld1q_u8(s + 32);
            const uint8x16_t v3 = vld1q_u8(s + 48);
            vst1q_u8(dst, v0);
            vst1q_u8(dst + 16, v1);
            vst1q_u8(dst + 32, v2);
            vst1q_u8(dst + 48, v3);
            return;
        }
        if (length == 256u) {
            for (uint32_t off = 0; off < 256u; off += 64u) {
                const uint8x16_t v0 = vld1q_u8(s + off);
                const uint8x16_t v1 = vld1q_u8(s + off + 16);
                const uint8x16_t v2 = vld1q_u8(s + off + 32);
                const uint8x16_t v3 = vld1q_u8(s + off + 48);
                vst1q_u8(dst + off, v0);
                vst1q_u8(dst + off + 16, v1);
                vst1q_u8(dst + off + 32, v2);
                vst1q_u8(dst + off + 48, v3);
            }
            return;
        }
        for (uint32_t off = 0; off < length; off += 16u)
            vst1q_u8(dst + off, vld1q_u8(s + off));
#else
        for (uint32_t off = 0; off < length; off += 16u) {
            uint64_t lo, hi;
            memcpy(&lo, s + off, 8);
            memcpy(&hi, s + off + 8, 8);
            memcpy(dst + off, &lo, 8);
            memcpy(dst + off + 8, &hi, 8);
        }
#endif
        return;
    }
    if (length)
        memcpy(dst, s, length);
    const uint32_t rem = length & 15u;
    if (rem != 0u || !length)
        memset(dst + length, 0, 16u - rem);
}

static inline bool needsVertexShadow(__unsafe_unretained SwitchMetalRenderEncoder *e, NSUInteger index)
{
    const uint8_t mode = e->_shadowMode;
    if (__builtin_expect(mode == 1, 1))
        return false;
    if (mode == 2)
        return index <= 2 || (!e->_drew && index == e->_caVertexSlot);
    if (e->_drew && index > 2)
        return false;
    return gGm20bAnyCaTransform.load(std::memory_order_relaxed);
}

template <int kStage>
__attribute__((always_inline)) static inline void bindBytes(__unsafe_unretained SwitchMetalRenderEncoder *e,
                                                            const void *bytes, NSUInteger length, NSUInteger index)
{
    SWITCH_API(ApiBind);
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    const bool shadow = kStage == 1 ? needsVertexShadow(e, index) : false;
    if (__builtin_expect(!cb->_commandLog && index < 31, 1)) {
        const uint32_t bit = 1u << index;
        const bool wasBuffer = (e->_bufBound[kStage - 1] & bit) != 0;
        if (__builtin_expect(wasBuffer, 0))
            e->_bufBound[kStage - 1] &= ~bit;
        uint32_t shadowOff = 0;
        if constexpr (kStage == 1) {
            if (__builtin_expect(shadow && length <= kShadowedVertexBytes, 0)) {
                shadowOff = uint32_t(cb->_shadow.size() + 1);
                cb->_shadow.appendBytes(static_cast<const uint8_t *>(bytes), length);
            }
        }
        const uint32_t len32 = uint32_t(length);
        const uint32_t padded = len32 ? ((len32 + 255u) & ~255u) : 256u;
        uint32_t chunk, offset;
        bool ok = false;
        uint8_t *to = bytesRoom(cb->_bytes, padded, chunk, offset, ok);
        if (__builtin_expect(!ok, 0))
            reportBytesOom(cb, length);
        copyBytes16(to, bytes, len32);
        cb->_plan.bindBytesFast<uint32_t(kStage - 1)>(uint32_t(index), chunk, offset, len32, shadowOff, wasBuffer);
        return;
    }
    if (__builtin_expect(index < 31, 1))
        e->_bufBound[kStage - 1] &= ~(1u << index);
    recordBytes(cb, cmd(OpBytes, uint8_t(kStage), uint16_t(index)), bytes, length, shadow);
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    bindBytes<1>(self, bytes, length, index);
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    bindBytes<2>(self, bytes, length, index);
}

static inline void bindBuffer(__unsafe_unretained SwitchMetalRenderEncoder *e, int stage,
                              __unsafe_unretained id<MTLBuffer> b, NSUInteger offset, NSUInteger index)
{
    SWITCH_API(ApiBind);
    __unsafe_unretained SwitchMetalBuffer *x = gm20bAsBuffer(b);
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    if (__builtin_expect(b && !x, 0))
        return gm20bCallInvalid(cb, PredCallBufForeign, uint64_t(stage) << 8 | index, b.length,
                                "a buffer not made by this device");
    if (__builtin_expect((stage == 1 || stage == 2) && index < 31, 1)) {
        if (b)
            e->_bufBound[stage - 1] |= 1u << index;
        else
            e->_bufBound[stage - 1] &= ~(1u << index);
        if (__builtin_expect(!cb->_commandLog, 1)) {
            if (x)
                gm20bRetainObject(cb, x);
            cb->_plan.bindBuffer(uint32_t(stage - 1), uint32_t(index), (__bridge void *)b, offset);
            return;
        }
    }
    setBinding(cb, OpBuffer, stage, index, b, offset);
}

- (void)setVertexBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    bindBuffer(self, 1, b, offset, index);
}

- (void)setFragmentBuffer:(__unsafe_unretained id<MTLBuffer>)b offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    bindBuffer(self, 2, b, offset, index);
}

static inline void bindBufferOffset(__unsafe_unretained SwitchMetalRenderEncoder *e, int stage, NSUInteger offset,
                                    NSUInteger index)
{
    SWITCH_API(ApiBind);
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    if (__builtin_expect(!cb->_commandLog && (stage == 1 || stage == 2) && index < 31, 1)) {
        cb->_plan.bindBufferOffset(uint32_t(stage - 1), uint32_t(index), offset);
        return;
    }
    setBinding(cb, OpBufferOffset, stage, index, nil, offset);
}

- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    bindBufferOffset(self, 1, offset, index);
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    bindBufferOffset(self, 2, offset, index);
}

- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained[])b offsets:(const NSUInteger[])o withRange:(NSRange)r
{
    for (NSUInteger k = 0; k < r.length; k++)
        bindBuffer(self, 1, b[k], o[k], r.location + k);
}

- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained[])b
                   offsets:(const NSUInteger[])o
                 withRange:(NSRange)r
{
    for (NSUInteger k = 0; k < r.length; k++)
        bindBuffer(self, 2, b[k], o[k], r.location + k);
}

static gm20b::CheckedTexture checkedTexture(__unsafe_unretained SwitchMetalTexture *t)
{
    return t ? gm20b::CheckedTexture{t->_raw.addressMap != 0, t->_raw.xrPlanes} : gm20b::CheckedTexture{};
}

static inline uint8_t textureBindSpecial(__unsafe_unretained SwitchMetalTexture *x)
{
    uint8_t state = x->_bindSpecial.load(std::memory_order_relaxed);
    if (__builtin_expect(state != 0, 1))
        return state;
    const gm20b::Texture &raw = x->_raw;
    const bool special = raw.rotation != 0 || raw.xrPlanes || gm20b::rawSrgbVariantFormat(raw.format) ||
                         raw.addressMap != 0 || raw.sampled != nullptr || raw.texelRows != nullptr ||
                         raw.standIn != nullptr || raw.nativePlane != ~0u || raw.converted();
    state = special ? 2 : 1;
    x->_bindSpecial.store(state, std::memory_order_relaxed);
    return state;
}

bool gm20bBindTexture(__unsafe_unretained SwitchMetalRenderEncoder *e, int stage, __unsafe_unretained id<MTLTexture> t,
                      NSUInteger index)
{
    SWITCH_API(ApiBind);
    __unsafe_unretained SwitchMetalTexture *x = gm20bAsTexture(t);
    if (__builtin_expect(t && !x, 0)) {
        if (!predLogged(PredTexForeign))
            logPred(PredTexForeign, t.pixelFormat, 0,
                    [NSString stringWithFormat:@"class %s", class_getName(object_getClass(t))]);
        hit(e->_cb, PredTexForeign, t.pixelFormat);
        failCommandBuffer(e->_cb, @"A texture not made by this device was bound: Metal's validation error",
                          MTLCommandBufferErrorInternal, PredTexForeign);
        return false;
    }
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    if (__builtin_expect((stage == 1 || stage == 2) && index < gm20b::kStageTextures && !cb->_commandLog &&
                             !e->_hasTextureMasks && (!x || textureBindSpecial(x) == 1),
                         1)) {
        const gm20b::Pipeline *pl = e->_pipe ? e->_pipe->_raw : nullptr;
        SwitchMetalRenderSlots &slots = cb->_renderSlots;
        __unsafe_unretained SwitchMetalTexture *old = slots.tex[stage - 1][index];
        if (__builtin_expect((!old || textureBindSpecial(old) == 1) && !(stage == 2 && pl && pl->writtenSlots), 1)) {
            if (old == x && gm20b::hasSlot(slots.texTouched[stage - 1], uint32_t(index)))
                return false;
            slots.tex[stage - 1][index] = x;
            gm20b::addSlot(slots.texTouched[stage - 1], uint32_t(index));
            slots.touchedAny = 1;
            if (x)
                gm20bRetainTexture(cb, x);
            cb->_plan.bindTexture(uint32_t(stage - 1), uint32_t(index), (__bridge void *)t);
            return false;
        }
    }
    if (x && x->_gm20bOk && x->_raw.rotation)
        SWITCH_REFUSE("gm20b", "tex.turned_bound",
                      "a %ux%u plane of rotation %u bound as a texture argument, read as it lies (MTLTexture.h "
                      "framebufferOnly: no texture argument)",
                      x->_raw.width, x->_raw.height, unsigned(x->_raw.rotation));
    bool formsChanged = false;
    if ((stage == 1 || stage == 2) && index < gm20b::kStageTextures) {
        const gm20b::Pipeline *pl = e->_pipe ? e->_pipe->_raw : nullptr;
        SwitchMetalRenderSlots &slots = cb->_renderSlots;
        __unsafe_unretained SwitchMetalTexture *old = slots.tex[stage - 1][index];
        const bool oldPlanes = old && old->_raw.xrPlanes && !old->_raw.memoryless;
        const bool nextPlanes = x && x->_raw.xrPlanes && !x->_raw.memoryless;
        const bool oldRawSrgb = old && gm20b::rawSrgbVariantFormat(old->_raw.format);
        const bool nextRawSrgb = x && gm20b::rawSrgbVariantFormat(x->_raw.format);
        formsChanged = oldPlanes != nextPlanes || oldRawSrgb != nextRawSrgb ||
                       (oldRawSrgb && nextRawSrgb && old->_raw.format != x->_raw.format);
        if (nextRawSrgb) {
            gm20b::addSlot(e->_rawSrgbTextures[stage - 1], uint32_t(index));
            e->_hasTextureMasks = true;
        } else if (oldRawSrgb) {
            gm20b::clearSlot(e->_rawSrgbTextures[stage - 1], uint32_t(index));
        }
        if (old != x && (gm20b::hasSlot(e->_cubicTextures[stage - 1], uint32_t(index)) ||
                         (stage == 2 && pl && gm20b::writtenSlot(pl->writtenSlots, uint32_t(index)))))
            formsChanged |= (old ? old->_descriptor.pixelFormat : 0) != (x ? x->_descriptor.pixelFormat : 0);
        if (formsChanged || gm20b::textureBindChecks(checkedTexture(old), checkedTexture(x), false, false)) {
            e->_eligibility++;
            e->_drawReady = false;
        }
        slots.tex[stage - 1][index] = x;
        gm20b::addSlot(slots.texTouched[stage - 1], uint32_t(index));
        slots.touchedAny = 1;
    }
    if (x && (x->_raw.sampled || gm20b::xrPlanesPooled(x->_raw) || x->_raw.texelRows)) {
        if (!__atomic_load_n(&x->_shadowCurrent, __ATOMIC_ACQUIRE))
            gm20bPipelineStop(cb, VetoShadows);
        cb->_sampledShadows.raise();
        cb->_directIneligible = true;
    }
    // Two-plane RGB10A8_2P_XR10 textures sample their plane headers directly; TegraGM20BMetalCubic.mm records
    // VetoShadows and _xrStandIns only when a draw falls back to the stand-in.
    if (x && x->_raw.standIn && !x->_raw.xrPlanes) {
        __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder(x);
        if (!__atomic_load_n(&holder->_standInCurrent, __ATOMIC_ACQUIRE))
            gm20bPipelineStop(cb, VetoShadows);
        cb->_standIns.raise();
        cb->_directIneligible = true;
    }
    if (x && (x->_raw.nativePlane != ~0u || x->_raw.xrPlanes || x->_raw.converted() || x->_raw.rotation ||
              gm20b::rawSrgbVariantFormat(x->_raw.format)))
        cb->_directIneligible = true;
    if (x && x->_raw.xrPlanes)
        cb->_passes.own(e->_passAt).xrPlaneBinds = true;
    if (!cb->_commandLog && (stage == 1 || stage == 2)) {
        if (x)
            gm20bRetainTexture(cb, x);
        cb->_plan.bindTexture(uint32_t(stage - 1), uint32_t(index), (__bridge void *)t);
        return formsChanged;
    }
    setBinding(cb, OpTexture, stage, index, t, 0);
    return formsChanged;
}

- (void)setFragmentTexture:(__unsafe_unretained id<MTLTexture>)t
            atTextureIndex:(NSUInteger)ti
              samplerState:(__unsafe_unretained id<MTLSamplerState>)s
            atSamplerIndex:(NSUInteger)si
{
    const bool textureChanged = gm20bBindTexture(self, 2, t, ti);
    bool samplerChanged = false;
    __unsafe_unretained SwitchMetalCommandBuffer *cb = _cb;
    const uint16_t bit = uint16_t(si < 16 ? 1u << si : 0);
    if (__builtin_expect(!_ended && bit != 0 && s != nil, 1)) {
        SwitchMetalRenderSlots &slots = cb->_renderSlots;
        if (__builtin_expect((__bridge void *)s == (__bridge void *)slots.samp[1][si] && (_sampRecorded[1] & bit) != 0,
                             1)) {
            SWITCH_API(ApiBind);
        } else if (__builtin_expect(!cb->_commandLog && !(_cubicMask[0] | _cubicMask[1]) && !_hasForms, 1)) {
            __unsafe_unretained SwitchMetalSampler *r = gm20bAsSampler(s);
            if (__builtin_expect(r != nil && r->_plainSampler, 1)) {
                SWITCH_API(ApiBind);
                const uint64_t epoch = cb->_plan.stateEpoch();
                if (_sampEpoch != epoch) {
                    _sampEpoch = epoch;
                    _sampRecorded[0] = _sampRecorded[1] = 0;
                }
                slots.samp[1][si] = r;
                slots.sampTouched[1] |= bit;
                slots.touchedAny = 1;
                _sampRecorded[1] |= bit;
                gm20bRetainObject(cb, r);
                cb->_plan.bindSampler(1u, uint32_t(si), (__bridge void *)s);
            } else {
                samplerChanged = gm20bBindSampler(self, 2, s, si);
            }
        } else {
            samplerChanged = gm20bBindSampler(self, 2, s, si);
        }
    } else {
        samplerChanged = gm20bBindSampler(self, 2, s, si);
    }
    if (__builtin_expect(textureChanged || samplerChanged, 0))
        [self prepareDrawnRecord];
}

- (void)setFragmentTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)index
{
    if (gm20bBindTexture(self, 2, t, index))
        [self prepareDrawnRecord];
}

- (void)setVertexTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)index
{
    if (gm20bBindTexture(self, 1, t, index))
        [self prepareDrawnRecord];
}

- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained[])t withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindTexture(self, 2, t[k], r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained[])t withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindTexture(self, 1, t[k], r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

static bool sameCubicSampler(__unsafe_unretained SwitchMetalSampler *a, __unsafe_unretained SwitchMetalSampler *b)
{
    if (a == b)
        return true;
    const bool ac = a && a->_raw.desc.cubic, bc = b && b->_raw.desc.cubic;
    if (!ac || !bc)
        return ac == bc;
    const gm20b::SamplerDesc &x = a->_raw.desc, &y = b->_raw.desc;
    return x.sAddress == y.sAddress && x.tAddress == y.tAddress && x.rAddress == y.rAddress && x.pixel == y.pixel &&
           (a->_descriptor.borderColor & 3) == (b->_descriptor.borderColor & 3);
}

bool gm20bBindSampler(__unsafe_unretained SwitchMetalRenderEncoder *e, int stage,
                      __unsafe_unretained id<MTLSamplerState> s, NSUInteger index)
{
    SWITCH_API(ApiBind);
    __unsafe_unretained SwitchMetalSampler *r = gm20bAsSampler(s);
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    SwitchMetalRenderSlots &slots = cb->_renderSlots;
    const uint16_t bit = uint16_t(index < 16 ? 1u << index : 0);
    const bool tracked = (stage == 1 || stage == 2) && bit;
    if (tracked) {
        // Core Animation binds the same sampler with each texture: the plan holds it bound already, and the
        // command buffer retained it
        if (const uint64_t epoch = cb->_plan.stateEpoch(); e->_sampEpoch != epoch) {
            e->_sampEpoch = epoch;
            e->_sampRecorded[0] = e->_sampRecorded[1] = 0;
        }
        if (r && slots.samp[stage - 1][index] == r && (e->_sampRecorded[stage - 1] & bit))
            return false;
    }
    if (s && !r) {
        hit(cb, PredCallSamplerForeign, index, 0, "a sampler state of another device: Metal's validation error");
        failCommandBuffer(cb, @"A sampler state not made by this device was bound: Metal's validation error",
                          MTLCommandBufferErrorInternal, PredCallSamplerForeign);
        return false;
    }
    if (r && r->_raw.desc.border) {
        cb->_borderSamplers.raise();
        cb->_directIneligible = true;
    }
    if (r && r->_raw.desc.cubic)
        cb->_directIneligible = true;
    bool formsChanged = false;
    if (tracked) {
        formsChanged = !sameCubicSampler(slots.samp[stage - 1][index], r) &&
                       ((e->_formSamplers[stage - 1] & bit) ||
                        !(e->_cubicMask[0] | e->_cubicMask[1] | e->_formSamplers[0] | e->_formSamplers[1]));
        if (formsChanged) {
            e->_eligibility++;
            e->_drawReady = false;
        }
        slots.samp[stage - 1][index] = r;
        slots.sampTouched[stage - 1] |= bit;
        slots.touchedAny = 1;
        auto &mask = e->_cubicMask[stage - 1];
        mask = uint16_t(r && r->_raw.desc.cubic ? mask | bit : mask & ~bit);
        auto &recorded = e->_sampRecorded[stage - 1];
        recorded = uint16_t(r ? recorded | bit : recorded & ~bit);
    }
    if (!cb->_commandLog && (stage == 1 || stage == 2)) {
        if (r)
            gm20bRetainObject(cb, r);
        cb->_plan.bindSampler(uint32_t(stage - 1), uint32_t(index), (__bridge void *)s);
        return formsChanged;
    }
    setBinding(cb, OpSampler, stage, index, s, 0);
    return formsChanged;
}

- (void)setFragmentSamplerState:(__unsafe_unretained id<MTLSamplerState>)s atIndex:(NSUInteger)index
{
    if (gm20bBindSampler(self, 2, s, index))
        [self prepareDrawnRecord];
}

- (void)setVertexSamplerState:(__unsafe_unretained id<MTLSamplerState>)s atIndex:(NSUInteger)index
{
    if (gm20bBindSampler(self, 1, s, index))
        [self prepareDrawnRecord];
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindSampler(self, 2, s[k], r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindSampler(self, 1, s[k], r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

// A bind's LOD clamps replace the state's (Metal's rule): the state of its descriptor with those clamps, made once per state and
// clamps, bound as any state is (the frontend's the same)
id<MTLSamplerState> clampedSampler(id<MTLSamplerState> s, float lodMin, float lodMax)
{
    SwitchMetalSampler *base = gm20bAsSampler(s);
    if (!base)
        return s;
    uint32_t minBits = 0, maxBits = 0;
    memcpy(&minBits, &lodMin, sizeof minBits);
    memcpy(&maxBits, &lodMax, sizeof maxBits);
    auto findLocked = [&]() -> id<MTLSamplerState> {
        for (uint8_t i = 0; i < base->_clampedInlineCount; ++i)
            if (base->_clampedInline[i].lodMinBits == minBits && base->_clampedInline[i].lodMaxBits == maxBits)
                return base->_clampedInline[i].sampler;
        for (const SwitchMetalClampedSampler &entry : base->_clampedOverflow)
            if (entry.lodMinBits == minBits && entry.lodMaxBits == maxBits)
                return entry.sampler;
        return nil;
    };
    os_unfair_lock_lock(&base->_clampedLock);
    if (id<MTLSamplerState> made = findLocked()) {
        os_unfair_lock_unlock(&base->_clampedLock);
        return made;
    }
    os_unfair_lock_unlock(&base->_clampedLock);
    MTLSamplerDescriptor *d = [base->_descriptor copy];
    d.lodMinClamp = lodMin;
    d.lodMaxClamp = lodMax;
    id<MTLSamplerState> made = [(id<MTLDevice>)base->_device newSamplerStateWithDescriptor:d];
    if (!made)
        return nil;
    os_unfair_lock_lock(&base->_clampedLock);
    if (id<MTLSamplerState> existing = findLocked()) {
        os_unfair_lock_unlock(&base->_clampedLock);
        return existing;
    }
    if (base->_clampedInlineCount < base->_clampedInline.size())
        base->_clampedInline[base->_clampedInlineCount++] = {minBits, maxBits, made};
    else
        base->_clampedOverflow.push_back({minBits, maxBits, made});
    os_unfair_lock_unlock(&base->_clampedLock);
    return made;
}

- (void)setVertexSamplerState:(__unsafe_unretained id<MTLSamplerState>)s
                  lodMinClamp:(float)lodMin
                  lodMaxClamp:(float)lodMax
                      atIndex:(NSUInteger)index
{
    if (gm20bBindSampler(self, 1, clampedSampler(s, lodMin, lodMax), index))
        [self prepareDrawnRecord];
}

- (void)setFragmentSamplerState:(__unsafe_unretained id<MTLSamplerState>)s
                    lodMinClamp:(float)lodMin
                    lodMaxClamp:(float)lodMax
                        atIndex:(NSUInteger)index
{
    if (gm20bBindSampler(self, 2, clampedSampler(s, lodMin, lodMax), index))
        [self prepareDrawnRecord];
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s
                    lodMinClamps:(const float[])lodMin
                    lodMaxClamps:(const float[])lodMax
                       withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindSampler(self, 2, clampedSampler(s[k], lodMin[k], lodMax[k]), r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s
                  lodMinClamps:(const float[])lodMin
                  lodMaxClamps:(const float[])lodMax
                     withRange:(NSRange)r
{
    bool changed = false;
    for (NSUInteger k = 0; k < r.length; k++)
        changed |= gm20bBindSampler(self, 1, clampedSampler(s[k], lodMin[k], lodMax[k]), r.location + k);
    if (changed)
        [self prepareDrawnRecord];
}

@end
