// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#include "TegraGM20BMetalComplete.h"
#include "TegraGM20BMetalDirect.h"
#include "compute.h"
#include "compute_key.h"
#include "compute_lookup.h"
#include "decoded.h"
#include "kernel_texture.h"
#import "TegraGM20BMetalComputeState.h"
#import "TegraGM20BMetalResolveAsk.h"
#include "predication.h"
#import "TegraGM20BMetalCounters.h"
#include "TegraGM20BClockABI.h"
#import "TegraGM20BMetalIndirectCompute.h"
#include "view.h"
#include "surface_view.h"

using SwitchMetalKernelJob = gm20b::ComputeKernelJob<gm20b::ComputeState>;

// An RGB10A8_2P_XR10 texture held in Metal's two planes (xr_pass.h), whose kernels read and write each plane
static bool heldInPlanes(SwitchMetalTexture *t)
{
    return t->_gm20bOk && t->_raw.xrPlanes && !t->_raw.memoryless;
}

@interface SwitchMetalComputeEncoder () {
@public
    SwitchMetalComputeState *_state;
    gm20b::ComputeSpecialization _specialization;
    std::shared_ptr<SwitchMetalKernelSet> _kernel;
    SwitchMetalKernelSet *_kernelRaw;
    SwitchMetalKernelSet *_lastCbKernel;
    struct RecentKernel {
        __unsafe_unretained SwitchMetalComputeState *state = nil;
        uint64_t hash = 0;
        const gm20b::ComputeSpecialization *key = nullptr;
        SwitchMetalKernelSet *raw = nullptr;
        std::shared_ptr<SwitchMetalKernelSet> set;
    };
    std::array<RecentKernel, 8> _recentKernels;
    uint8_t _recentKernelCount;
    uint8_t _recentKernelNext;
    gm20b::ComputeDispatch _shape;
    uint64_t _specBaseHash;
    bool _specBaseHashValid;
    bool _kernelCurrent;
    bool _kernelReady;
    // what the dispatches' kernels may read (unretained: the command buffer retains them): the textures, and the buffers'
    // addresses (0: setBytes:, which the driver uploads aligned)
    SwitchMetalTexture *_textures[31];
    SwitchMetalSampler *_samplers[16];
    uint32_t _texBoundMask;
    uint16_t _sampBoundMask;
    uint32_t _xrStandIns;         // slots of extended-range textures with a stand-in (xrStandIn)
    uint16_t _unfetchedSamplers;  // slots of samplers whose filters the codes' fetches do not take (xrCodesSampler)
}

@end

static const SwitchMetalComputeTexMeta &computeTexMeta(__unsafe_unretained SwitchMetalTexture *t)
{
    if (__builtin_expect(t->_computeMetaReady.load(std::memory_order_acquire), 1))
        return t->_computeMeta;
    os_unfair_lock_lock(&t->_auxLock);
    if (!t->_computeMetaReady.load(std::memory_order_relaxed)) {
        MTLTextureDescriptor *d = t->_descriptor;
        SwitchMetalComputeTexMeta m;
        m.pixelFormat = d.pixelFormat;
        m.textureType = d.textureType;
        m.levels = d.mipmapLevelCount;
        m.arrayLength = d.arrayLength;
        m.planes = heldInPlanes(t);
        m.addressMap = t->_gm20bOk ? t->_raw.addressMap : uint8_t(0);
        const MTLTextureSwizzleChannels w = d.swizzle;
        m.swizzle[0] = w.red;
        m.swizzle[1] = w.green;
        m.swizzle[2] = w.blue;
        m.swizzle[3] = w.alpha;
        gm20b::kernelTextureSwizzle(t->_raw, uint32_t(m.pixelFormat), m.swizzle);
        const gm20b::XrForm form = gm20b::xrForm(uint32_t(m.pixelFormat));
        m.xrStandIn = !m.planes && t->_raw.standIn && form != gm20b::XrForm::None && form != gm20b::XrForm::Planes;
        m.storable = gm20b::kernelMayStore(d.usage);
        m.xrSrgbImage = (form == gm20b::XrForm::Bgra10Srgb || form == gm20b::XrForm::Bgr10Srgb) &&
                        t->_raw.type != gm20b::fx::kTexOneDBuffer;
        if (const gm20b::DecodedFormat *f = gm20b::decodedFormat(uint32_t(m.pixelFormat)))
            m.plainKernelFormat = f->stored;
        else if (m.planes)
            m.plainKernelFormat = m.pixelFormat;
        else
            m.plainKernelFormat = gm20b::kernelTextureFormat(t->_raw, uint32_t(m.pixelFormat), m.storable);
        if (const gm20b::FormatInfo *fi = gm20b::formatInfo(t->_raw.format)) {
            m.tic0 = fi->tic0;
            m.swizzledTic0 = gm20b::swizzledWord0(fi->tic0, t->_raw.swizzle);
            m.bpp = uint8_t(fi->bpp);
            m.blockCompressed = gm20b::blockCompressed(fi);
            m.srgb = fi->srgb;
            m.hasFormatInfo = true;
        }
        t->_computeMeta = m;
        t->_computeMetaReady.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&t->_auxLock);
    return t->_computeMeta;
}

static const gm20b::BoundSampler &computeSamplerMeta(__unsafe_unretained SwitchMetalSampler *s, bool &xrCodesFetched)
{
    if (__builtin_expect(s->_computeMetaReady.load(std::memory_order_acquire), 1)) {
        xrCodesFetched = s->_computeXrCodesFetched;
        return s->_computeMeta;
    }
    os_unfair_lock_lock(&s->_clampedLock);
    if (!s->_computeMetaReady.load(std::memory_order_relaxed)) {
        MTLSamplerDescriptor *d = s->_descriptor;
        s->_computeXrCodesFetched = gm20b::xrCodesSampler(d.minFilter, d.magFilter, d.mipFilter, d.maxAnisotropy);
        s->_computeMeta = {0,
                           d.minFilter,
                           d.magFilter,
                           d.mipFilter,
                           d.sAddressMode,
                           d.tAddressMode,
                           d.rAddressMode,
                           d.maxAnisotropy,
                           d.compareFunction,
                           d.borderColor,
                           d.lodMinClamp,
                           d.lodMaxClamp,
                           bool(d.normalizedCoordinates),
                           bool(d.lodAverage)};
        s->_computeMetaReady.store(true, std::memory_order_release);
    }
    xrCodesFetched = s->_computeXrCodesFetched;
    os_unfair_lock_unlock(&s->_clampedLock);
    return s->_computeMeta;
}

static inline uint64_t kernelFormatMeta(__unsafe_unretained SwitchMetalTexture *t, const SwitchMetalComputeTexMeta &m,
                                        __unsafe_unretained SwitchMetalComputeState *state, uint32_t slot, bool fetched)
{
    if (__builtin_expect(!m.xrStandIn, 1))
        return m.plainKernelFormat;
    const bool codes = !state ? !m.xrSrgbImage
                              : gm20b::kernelReadsCodes(slot, m.storable, gm20bComputeTexturesWritten(state),
                                                        m.xrSrgbImage ? 0u : gm20bComputeTexturesFloat(state), fetched);
    return gm20b::kernelTextureFormat(t->_raw, uint32_t(m.pixelFormat), codes);
}

static inline void keyTextureFast(__unsafe_unretained SwitchMetalComputeEncoder *e, uint32_t index)
{
    __unsafe_unretained SwitchMetalTexture *t = e->_textures[index];
    gm20b::BoundTexture bound = {};
    if (t) {
        const SwitchMetalComputeTexMeta &m = computeTexMeta(t);
        bound = {index,         kernelFormatMeta(t, m, e->_state, index, !e->_unfetchedSamplers),
                 m.textureType, m.levels,
                 m.arrayLength, {m.swizzle[0], m.swizzle[1], m.swizzle[2], m.swizzle[3]},
                 m.planes,      m.addressMap};
    }
    if (e->_specialization.bindTexture(index, t ? &bound : nullptr)) {
        e->_specBaseHashValid = false;
        e->_kernelCurrent = false;
        e->_kernelReady = false;
    }
}

static inline void keyStandInsFast(__unsafe_unretained SwitchMetalComputeEncoder *e)
{
    for (uint32_t m = e->_xrStandIns; m; m &= m - 1)
        keyTextureFast(e, uint32_t(__builtin_ctz(m)));
}

static inline void trackComputeJob(__unsafe_unretained SwitchMetalCommandBuffer *cb,
                                   const std::shared_ptr<SwitchMetalKernelSet> &kernels)
{
    SwitchMetalKernelSet *raw = kernels.get();
    for (const auto &held : cb->_computeJobs)
        if (held.get() == raw)
            return;
    cb->_computeJobs.push_back(kernels);
}

void gm20bResetComputeEncoder(__unsafe_unretained SwitchMetalComputeEncoder *e)
{
    e->_ended = false;
    e->_state = nil;
    e->_specialization.clear();
    e->_kernel.reset();
    e->_kernelRaw = nullptr;
    e->_lastCbKernel = nullptr;
    e->_shape.count = 0;
    e->_shape.multi = false;
    e->_shape.masked = false;
    e->_specBaseHashValid = false;
    e->_kernelCurrent = false;
    e->_kernelReady = false;
    for (uint32_t m = e->_texBoundMask; m; m &= m - 1)
        e->_textures[__builtin_ctz(m)] = nil;
    e->_texBoundMask = 0;
    for (uint16_t m = e->_sampBoundMask; m; m &= uint16_t(m - 1))
        e->_samplers[__builtin_ctz(m)] = nil;
    e->_sampBoundMask = 0;
    e->_xrStandIns = 0;
    e->_unfetchedSamplers = 0;
    e->_predicateWithoutBuffer = false;
    e->_stageIn = {};
    e->_stageInBuffer = nil;
    e->_stageInOffset = 0;
}

@implementation SwitchMetalComputeEncoder

- (MTLDispatchType)dispatchType
{
    return _type;
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state
{
    __unsafe_unretained SwitchMetalComputeState *next =
        state && object_getClass(state) == gSwitchMetalComputeStateClass ? (SwitchMetalComputeState *)state : nil;
    if (__builtin_expect(state && !next, 0))
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, 0,
                                 "a compute pipeline state of another device");
    if (_state != next) {
        _state = next;
        _kernelCurrent = false;
        _kernelReady = false;
        if (__builtin_expect(_xrStandIns != 0, 0))
            keyStandInsFast(self);
    }
    if (next)
        gm20bRetainObject(_cb, next);
    if (__builtin_expect(!_cb->_commandLog, 1))
        _cb->_plan.bindKernelState((__bridge void *)next);
    else
        setBinding(_cb, OpKernelState, 3, 0, state, 0);
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    recordBytes(_cb, cmd(OpKernelBytes, 3, uint16_t(index)), bytes, length);
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    __unsafe_unretained SwitchMetalBuffer *b = gm20bAsBuffer(buffer);
    if (__builtin_expect(buffer && !b, 0))
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, index,
                                 "a kernel's buffer of another device");
    if (b)
        gm20bRetainObject(_cb, b);
    if (__builtin_expect(!_cb->_commandLog, 1))
        _cb->_plan.bindKernelBuffer(uint32_t(index), (__bridge void *)b, offset);
    else
        setBinding(_cb, OpKernelBuffer, 3, index, buffer, offset);
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    Cmd m = cmd(OpKernelBufferOffset, 3, uint16_t(index));
    m.c = offset;
    [_cb recordBinding:m];
}

- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers
           offsets:(const NSUInteger[])offsets
         withRange:(NSRange)range
{
    for (NSUInteger k = 0; k < range.length; k++)
        [self setBuffer:buffers[k] offset:offsets[k] atIndex:range.location + k];
}

static MTLTextureDescriptor *kernelDescriptor(SwitchMetalTexture *t, SwitchMetalComputeState *state, uint32_t slot,
                                              bool fetched)
{
    MTLTextureDescriptor *d = t->_descriptor;
    const SwitchMetalComputeTexMeta &m = computeTexMeta(t);
    const MTLPixelFormat format = MTLPixelFormat(kernelFormatMeta(t, m, state, slot, fetched));
    if (format == d.pixelFormat)
        return d;
    d = [d copy];
    d.pixelFormat = format;
    d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzle(m.swizzle[0]), MTLTextureSwizzle(m.swizzle[1]),
                                              MTLTextureSwizzle(m.swizzle[2]), MTLTextureSwizzle(m.swizzle[3]));
    return d;
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    __unsafe_unretained SwitchMetalTexture *t = gm20bAsTexture(texture);
    if (__builtin_expect(texture && !t, 0))
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, index,
                                 "a kernel's texture of another device");
    if (__builtin_expect(index < 31, 1) && _textures[index] != t) {
        _textures[index] = t;
        const uint32_t bit = 1u << index;
        if (t) {
            _texBoundMask |= bit;
            const SwitchMetalComputeTexMeta &m = computeTexMeta(t);
            _xrStandIns = (_xrStandIns & ~bit) | (m.xrStandIn ? bit : 0u);
            const gm20b::BoundTexture bound = {
                uint32_t(index), kernelFormatMeta(t, m, _state, uint32_t(index), !_unfetchedSamplers),
                m.textureType,   m.levels,
                m.arrayLength,   {m.swizzle[0], m.swizzle[1], m.swizzle[2], m.swizzle[3]},
                m.planes,        m.addressMap};
            if (_specialization.bindTexture(uint32_t(index), &bound)) {
                _specBaseHashValid = false;
                _kernelCurrent = false;
                _kernelReady = false;
            }
        } else {
            _texBoundMask &= ~bit;
            _xrStandIns &= ~bit;
            if (_specialization.bindTexture(uint32_t(index), nullptr)) {
                _specBaseHashValid = false;
                _kernelCurrent = false;
                _kernelReady = false;
            }
        }
    }
    if (t) {
        if (__builtin_expect(!t->_readAsData.load(std::memory_order_relaxed), 0)) {
            for (__unsafe_unretained SwitchMetalTexture *x = t; x && !x->_readAsData.load(std::memory_order_relaxed);
                 x = x->_parent)
                x->_readAsData.store(true, std::memory_order_relaxed);
        }
        gm20bRetainTexture(_cb, t);
    }
    if (__builtin_expect(!_cb->_commandLog, 1)) {
        _cb->_plan.bindKernelTexture(uint32_t(index), (__bridge void *)texture);
    } else {
        Cmd m = cmd(OpKernelTexture, 3, uint16_t(index));
        m.obj = (__bridge void *)texture;
        [_cb recordBinding:m];
    }
}

- (void)setTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
    for (NSUInteger k = 0; k < range.length; k++)
        [self setTexture:textures[k] atIndex:range.location + k];
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    __unsafe_unretained SwitchMetalSampler *s = gm20bAsSampler(sampler);
    if (__builtin_expect(sampler && !s, 0))
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, index,
                                 "a kernel's sampler of another device");
    if (s && s->_raw.desc.border)
        _cb->_borderSamplers.raise();
    if (__builtin_expect(index < 16, 1) && _samplers[index] != s) {
        _samplers[index] = s;
        const bool fetched = !_unfetchedSamplers;
        gm20b::BoundSampler bound = {};
        const uint16_t bit = uint16_t(1u << index);
        _unfetchedSamplers &= uint16_t(~bit);
        if (s) {
            _sampBoundMask |= bit;
            bool xrCodesFetched = false;
            bound = computeSamplerMeta(s, xrCodesFetched);
            bound.slot = uint32_t(index);
            if (!xrCodesFetched)
                _unfetchedSamplers |= bit;
        } else {
            _sampBoundMask &= uint16_t(~bit);
        }
        if (_specialization.bindSampler(uint32_t(index), s ? &bound : nullptr)) {
            _specBaseHashValid = false;
            _kernelCurrent = false;
            _kernelReady = false;
        }
        if (fetched != !_unfetchedSamplers && _xrStandIns)
            keyStandInsFast(self);
    }
    if (s)
        gm20bRetainObject(_cb, s);
    if (__builtin_expect(!_cb->_commandLog, 1))
        _cb->_plan.bindKernelSampler(uint32_t(index), (__bridge void *)s);
    else
        setBinding(_cb, OpKernelSampler, 3, index, sampler, 0);
}

- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers withRange:(NSRange)range
{
    for (NSUInteger k = 0; k < range.length; k++)
        [self setSamplerState:samplers[k] atIndex:range.location + k];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (_specialization.bindMemory(uint32_t(index), uint32_t((length + 15) & ~NSUInteger(15)))) {
        _specBaseHashValid = false;
        _kernelCurrent = false;
        _kernelReady = false;
    }
    Cmd m = cmd(OpKernelMemory, 3, uint16_t(index));
    m.a = uint32_t(length);
    [_cb recordBinding:m];
}

// The size a kernel's explicit imageblock is compiled for: the translator places it in the threadgroup's shared memory
// (m2v lower/access/imageblock.rs), so the dispatch's kernel is the one made at this size (compute_key.h)
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
    if (_specialization.bindImageblock(uint32_t(width), uint32_t(height))) {
        _specBaseHashValid = false;
        _kernelCurrent = false;
        _kernelReady = false;
    }
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    if (resource && ![(id)resource isKindOfClass:[SwitchMetalObject class]])
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, usage,
                                 "a resource used (useResource:) not made by this device");
    setBinding(_cb, OpKernelUse, 3, 0, resource, usage);
}

- (void)useResources:(const id<MTLResource> __unsafe_unretained[])resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
{
    for (NSUInteger k = 0; k < count; k++)
        [self useResource:resources[k] usage:usage];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
{
    (void)scope;
    [_cb record:cmd(OpKernelBarrier, 3)];
}

- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained[])resources count:(NSUInteger)count
{
    (void)resources;
    (void)count;
    [_cb record:cmd(OpKernelBarrier, 3)];
}

// `arguments`: dispatchThreadgroupsWithIndirectBuffer:'s, whose words the GPU reads as the grid; `grid` is then one
// threadgroup, the shape the kernel is looked up at
static void dispatchKernel(__unsafe_unretained SwitchMetalComputeEncoder *e, MTLSize grid, MTLSize threads,
                           bool perThread, __unsafe_unretained SwitchMetalBuffer *arguments, NSUInteger offset)
{
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    __unsafe_unretained SwitchMetalComputeState *state = e->_state;
    if (__builtin_expect(!state, 0))
        return gm20bComputeFails(cb, gm20b::ComputeFailure::Invalid, PredCompute, 0,
                                 "a dispatch with no compute pipeline state set");
    const std::array<uint32_t, 3> t = {uint32_t(threads.width), uint32_t(threads.height), uint32_t(threads.depth)};
    const bool maskEdge = perThread && (state->_facts.flags & gm20b::kComputeFactsMaskGrid) != 0;
    const auto dispatch =
        gm20b::computeDispatch({grid.width, grid.height, grid.depth}, t, perThread, state->_threadLimit, maskEdge);
    const auto &groups = dispatch.groups;
    // threads per threadgroup past the state's maxTotalThreadsPerThreadgroup (or 1024), or none on an axis: a dispatch
    // Metal's API validation stops, which the command buffer fails with
    const bool invalid = dispatch.reason == gm20b::ComputeDispatch::Edge || threads.width > 1024 ||
                         threads.height > 1024 || threads.depth > 1024;
    if (__builtin_expect(invalid, 0))
        failCommandBuffer(cb,
                          [NSString stringWithFormat:@"threadsPerThreadgroup %lux%lux%lu is not within the compute "
                                                     @"pipeline state's maxTotalThreadsPerThreadgroup %u",
                                                     (unsigned long)threads.width, (unsigned long)threads.height,
                                                     (unsigned long)threads.depth, state->_threadLimit],
                          MTLCommandBufferErrorInvalidResource);
    // threads past 2^32 - 1 on an axis have no thread_position_in_grid (a uint3); a grid past the QMD's fields is
    // launched in slices (dispatch_bands.h kQmdGroups), past kMaxQmdSlices of them not at all
    const bool unaddressable = !invalid && (dispatch.reason != gm20b::ComputeDispatch::Ready ||
                                            gm20b::qmdSliceCount(groups) > gm20b::kMaxQmdSlices);
    if (__builtin_expect(unaddressable, 0)) {
        NSString *reason =
            [NSString stringWithFormat:@"A dispatch of %lux%lux%lu %@ of %lux%lux%lu threads is past what a thread's "
                                       @"position in the grid or raw's launches hold",
                                       (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
                                       perThread ? @"threads" : @"threadgroups", (unsigned long)threads.width,
                                       (unsigned long)threads.height, (unsigned long)threads.depth];
        failCommandBuffer(cb, reason, MTLCommandBufferErrorInvalidResource);
    }
    const bool refused = invalid || unaddressable;
    if (__builtin_expect(gm20bCAPassCapture() && e->_textures[1], 0))
        gm20bCAPassDispatch(state->_libraryName, e->_textures[0] ? e->_textures[0]->_descriptor : nil,
                            e->_textures[1]->_descriptor);
    if (e->_kernelCurrent) {
        bool sameShape =
            e->_shape.count == dispatch.count && e->_shape.multi == dispatch.multi && e->_shape.masked == dispatch.masked;
        for (uint8_t i = 0; sameShape && i < dispatch.count; ++i)
            sameShape = e->_shape.regions[i].local == dispatch.regions[i].local;
        if (!sameShape) {
            e->_kernelCurrent = false;
            e->_kernelReady = false;
        }
    }
    SwitchMetalKernelSet *kernelPtr = nullptr;
    bool pending = false;
    bool ready = false;
    if (__builtin_expect(!refused, 1)) {
        if (__builtin_expect(e->_kernelCurrent && e->_kernelReady, 1)) {
            kernelPtr = e->_kernelRaw;
            ready = true;
        } else {
            if (!e->_kernelCurrent || (e->_kernelRaw && e->_kernelRaw->retryable())) {
                const uint8_t regionMode = dispatch.masked  ? gm20b::kComputeRegionMasked
                                           : dispatch.multi ? gm20b::kComputeRegionSplit
                                                            : gm20b::kComputeRegionNone;
                const auto launchKernel = [&](const gm20b::ComputeSpecialization &specialization, auto pendingJob) {
                    gm20b::Completion *completion = gRM->completion.get();
                    if (!completion) {
                        pendingJob->publish({nullptr, true});
                        return;
                    }
                    const std::map<uint32_t, uint32_t> memory(specialization.memory.begin(),
                                                              specialization.memory.end());
                    auto ask = std::make_shared<gm20b::KernelDispatch>(specialization.threads.data(), memory,
                                                                       specialization.regionMode);
                    ask->imageblock(specialization.imageblock[0], specialization.imageblock[1]);
                    for (uint32_t mask = e->_texBoundMask; mask; mask &= mask - 1) {
                        const uint32_t slot = uint32_t(__builtin_ctz(mask));
                        ask->texture(slot, kernelDescriptor(e->_textures[slot], state, slot, !e->_unfetchedSamplers),
                                     heldInPlanes(e->_textures[slot]));
                    }
                    for (uint16_t mask = e->_sampBoundMask; mask; mask &= uint16_t(mask - 1)) {
                        const uint32_t slot = uint32_t(__builtin_ctz(mask));
                        ask->sampler(slot, e->_samplers[slot]->_descriptor);
                    }
                    SwitchMetalComputeState *strongState = state;
                    completion->backgroundKernel([pendingJob, ask, specialization, strongState, completion] {
                        SwitchMetalKernelJob::Run run{pendingJob};
                        const auto text = specialization.text();
                        const auto key =
                            gm20b::computeKey(strongState->_air, strongState->_constants, strongState->_maxThreads,
                                              strongState->_multipleOfWidth, specialization.threads.data(), text.memory,
                                              text.textures, text.samplers, specialization.regionMode, text.imageblock);
                        run.result.state = gm20b::computeState(*gRM->raw, gm20b::computeKeyHash(key));
                        if (run.result.state) {
                            run.result.retry = false;
                            return;
                        }
                        run.result.state =
                            completion->kernel(strongState->_direct, ask->dispatch(), key, &run.result.retry,
                                               strongState->_function, &run.result.gone);
                    });
                };
                if (__builtin_expect(dispatch.count == 1, 1)) {
                    if (!e->_specBaseHashValid) {
                        e->_specBaseHash = e->_specialization.baseHash();
                        e->_specBaseHashValid = true;
                    }
                    const uint64_t h = gm20b::ComputeSpecialization::combineHash(e->_specBaseHash,
                                                                                 dispatch.regions[0].local, regionMode);
                    SwitchMetalKernelSet *cached = nullptr;
                    for (uint8_t i = 0; i < e->_recentKernelCount; ++i) {
                        const auto &rc = e->_recentKernels[i];
                        if (rc.state == state && rc.hash == h &&
                            rc.key->equalsWith(e->_specialization, dispatch.regions[0].local, regionMode)) {
                            cached = rc.raw;
                            break;
                        }
                    }
                    if (__builtin_expect(cached != nullptr, 1)) {
                        e->_kernelRaw = cached;
                        e->_lastCbKernel = cached;
                        gm20b::copyComputeDispatch(e->_shape, dispatch);
                        e->_kernelCurrent = true;
                        e->_kernelReady = true;
                        kernelPtr = cached;
                        ready = true;
                    } else {
                        const gm20b::ComputeSpecialization *keyPtr = nullptr;
                        e->_kernel = state->_kernels.requestSingle(e->_specialization, dispatch.regions[0].local,
                                                                   regionMode, launchKernel, &keyPtr, h, true);
                        e->_kernelRaw = e->_kernel.get();
                        gm20b::copyComputeDispatch(e->_shape, dispatch);
                        e->_kernelCurrent = true;
                        if (keyPtr && e->_kernelRaw &&
                            e->_kernelRaw->state() == SwitchMetalKernelSet::State::Ready) {
                            trackComputeJob(cb, e->_kernel);
                            e->_lastCbKernel = e->_kernelRaw;
                            const uint8_t slot = e->_recentKernelCount < e->_recentKernels.size()
                                                     ? e->_recentKernelCount++
                                                     : (e->_recentKernelNext++ & 7u);
                            e->_recentKernels[slot] = {state, h, keyPtr, e->_kernelRaw, e->_kernel};
                        }
                    }
                } else {
                    e->_kernel = std::make_shared<SwitchMetalKernelSet>();
                    e->_kernel->count = dispatch.count;
                    for (uint8_t region = 0; region < dispatch.count; ++region) {
                        auto specialization = e->_specialization;
                        specialization.threads = dispatch.regions[region].local;
                        specialization.regionMode = regionMode;
                        e->_kernel->jobs[region] = state->_kernels.request(specialization, [&](auto pendingJob) {
                            launchKernel(specialization, pendingJob);
                        });
                    }
                    e->_kernelRaw = e->_kernel.get();
                    gm20b::copyComputeDispatch(e->_shape, dispatch);
                    e->_kernelCurrent = true;
                }
            }
            if (!ready) {
                kernelPtr = e->_kernelRaw;
                const auto kernelState = kernelPtr ? kernelPtr->state() : SwitchMetalKernelSet::State::Refused;
                // a kernel no compiler made fails its command buffer at submission (computeReadiness), as one still being
                // made waits; one the compiler refused fails it as Metal's does a pipeline it could not compile
                pending = kernelState == SwitchMetalKernelSet::State::Pending ||
                          kernelState == SwitchMetalKernelSet::State::Failed;
                ready = kernelState == SwitchMetalKernelSet::State::Ready;
                e->_kernelReady = ready;
                if (!ready && !pending) {
                    hit(cb, PredComputeKernel, groups[0]);
                    failCommandBuffer(cb, @"a compute kernel the shader compiler refused",
                                      MTLCommandBufferErrorInternal, PredComputeKernel);
                }
            }
        }
    }
    if (kernelPtr && __builtin_expect(kernelPtr != e->_lastCbKernel, 0)) {
        trackComputeJob(cb, e->_kernel);
        e->_lastCbKernel = kernelPtr;
    }
    if (__builtin_expect(!cb->_commandLog, 1)) {
        const std::array<uint64_t, 3> g = {uint64_t(grid.width), uint64_t(grid.height), uint64_t(grid.depth)};
        const std::array<uint32_t, 6> stageIn = {uint32_t(e->_stageIn.origin.x),    uint32_t(e->_stageIn.origin.y),
                                                 uint32_t(e->_stageIn.origin.z),    uint32_t(e->_stageIn.size.width),
                                                 uint32_t(e->_stageIn.size.height), uint32_t(e->_stageIn.size.depth)};
        cb->_directIneligible = true;
        cb->_plan.recordDispatch(g, groups, t, stageIn, (__bridge void *)arguments, offset,
                                 (__bridge void *)e->_stageInBuffer, e->_stageInOffset, perThread, maskEdge, dispatch,
                                 pending ? kernelPtr : nullptr, ready ? kernelPtr : nullptr);
        if (__builtin_expect(ready, 1))
            admitComputeDispatch(cb, cb->_plan.size() - 1, kernelPtr, nullptr, true);
        return;
    }
    Cmd m = cmd(OpDispatch, 3, uint16_t((perThread ? 1u : 0u) | (maskEdge ? 2u : 0u)));
    m.c = uint64_t(t[0]) | uint64_t(t[1]) << 16 | uint64_t(t[2]) << 32;
    m.x = cb->_extra.size();
    const uint64_t words[16] = {
        uint64_t(grid.width),
        uint64_t(grid.height),
        uint64_t(grid.depth),
        groups[0],
        groups[1],
        groups[2],
        uint64_t(e->_stageIn.origin.x),
        uint64_t(e->_stageIn.origin.y),
        uint64_t(e->_stageIn.origin.z),
        uint64_t(e->_stageIn.size.width),
        uint64_t(e->_stageIn.size.height),
        uint64_t(e->_stageIn.size.depth),
        uint64_t(uintptr_t((__bridge void *)arguments)),
        uint64_t(offset),
        uint64_t(uintptr_t((__bridge void *)e->_stageInBuffer)),
        uint64_t(e->_stageInOffset),
    };
    cb->_extra.appendBytes(words, 16);
    if (kernelPtr) {
        if (pending)
            m.obj = kernelPtr;
        if (ready)
            m.obj2 = kernelPtr;
    }
    [cb record:m];
}

- (BOOL)predicate:(gm20b::PredicateRecords::Kind)kind
           buffer:(id<MTLBuffer>)buffer
           offset:(NSUInteger)offset
       comparison:(uint64_t)comparison
        reference:(uint32_t)reference
{
    _cb->_predicates.record(kind);
    const bool gm20bBuffer = gm20bAsBuffer(buffer) != nil;
    const bool readsWord = kind == gm20b::PredicateRecords::StartIf || kind == gm20b::PredicateRecords::StartWhile ||
                           kind == gm20b::PredicateRecords::EndDoWhile;
    // a Start or an EndDoWhile naming no buffer withholds its compute unit's dispatches at the encode
    // (TegraGM20BMetalRangeStep.mm unitWithheld)
    const bool noBuffer = !buffer && readsWord;
    if (noBuffer)
        _predicateWithoutBuffer = true;
    const bool wordOutside =
        readsWord && !noBuffer && (!gm20bBuffer || (offset & ~3ull) + 4 > ((SwitchMetalBuffer *)buffer)->_raw.length);
    if (_cb->_predicates.misused())
        hit(_cb, PredComputePredicate, kind);
    else if (wordOutside)
        gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredComputePredicate, offset,
                          "a predicate word outside its buffer, or a buffer of another device");
    Cmd m = cmd(OpPredicate, uint8_t(kind));
    m.obj = wordOutside ? nullptr : (__bridge void *)buffer;
    m.c = offset & ~3ull;
    m.a = uint32_t(gm20b::predicateCompare(comparison));
    m.b = reference;
    [_cb record:m];
    return !_predicateWithoutBuffer;
}

- (void)encodeStartIf:(id<MTLBuffer>)buffer
               offset:(NSUInteger)offset
           comparison:(NSUInteger)comparison
       referenceValue:(uint32_t)reference
{
    [self predicate:gm20b::PredicateRecords::StartIf
             buffer:buffer
             offset:offset
         comparison:comparison
          reference:reference];
}

- (void)encodeStartElse
{
    [self predicate:gm20b::PredicateRecords::StartElse buffer:nil offset:0 comparison:0 reference:0];
}

- (BOOL)encodeEndIf
{
    return [self predicate:gm20b::PredicateRecords::EndIf buffer:nil offset:0 comparison:0 reference:0];
}

- (void)encodeStartWhile:(id<MTLBuffer>)buffer
                  offset:(NSUInteger)offset
              comparison:(NSUInteger)comparison
          referenceValue:(uint32_t)reference
{
    [self predicate:gm20b::PredicateRecords::StartWhile
             buffer:buffer
             offset:offset
         comparison:comparison
          reference:reference];
}

- (BOOL)encodeEndWhile
{
    return [self predicate:gm20b::PredicateRecords::EndWhile buffer:nil offset:0 comparison:0 reference:0];
}

- (void)encodeStartDoWhile
{
    [self predicate:gm20b::PredicateRecords::StartDoWhile buffer:nil offset:0 comparison:0 reference:0];
}

- (BOOL)encodeEndDoWhile:(id<MTLBuffer>)buffer
                  offset:(NSUInteger)offset
              comparison:(NSUInteger)comparison
          referenceValue:(uint32_t)reference
{
    return [self predicate:gm20b::PredicateRecords::EndDoWhile
                    buffer:buffer
                    offset:offset
                comparison:comparison
                 reference:reference];
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)threads
{
    dispatchKernel(self, groups, threads, false, nil, 0);
}

- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)threads
{
    dispatchKernel(self, grid, threads, true, nil, 0);
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer
                          indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)threads
{
    __unsafe_unretained SwitchMetalBuffer *arguments = gm20bAsBuffer(buffer);
    if (!arguments)
        return gm20bComputeFails(_cb, gm20b::ComputeFailure::Invalid, PredCompute, offset,
                                 "indirect dispatch arguments of another device");
    // as Apple's GPU reads them (an M4 Max, API validation off: c38-audit/m2v-compute/probe): at the offset rounded
    // down to 4 bytes, a word past the buffer zero, so a grid whose last word lies past it launches nothing
    const NSUInteger aligned = offset & ~NSUInteger(3);
    if (aligned > arguments->_raw.length || arguments->_raw.length - aligned < 12)
        return skip(_cb, PredCompute, offset, arguments->_raw.length,
                    "indirect dispatch arguments past their buffer, whose grid reads a zero word: nothing launched");
    [_cb retain:buffer];
    dispatchKernel(self, MTLSizeMake(1, 1, 1), threads, false, arguments, aligned);
}

@end

@implementation SwitchMetalComputeEncoder (State)

- (SwitchMetalComputeState *)gm20bState
{
    return _state;
}

@end

void gm20bComputeFails(SwitchMetalCommandBuffer *cb, gm20b::ComputeFailure failure, SwitchMetalPred pred, uint64_t a,
                       const char *why)
{
    hit(cb, pred, a, 0, why);
    switch (failure) {
    case gm20b::ComputeFailure::Invalid:
        return failCommandBuffer(cb, [NSString stringWithFormat:@"%s: Metal's validation error", why],
                                 MTLCommandBufferErrorInvalidResource, pred);
    case gm20b::ComputeFailure::OutOfMemory:
        return failCommandBuffer(cb, @(why), MTLCommandBufferErrorOutOfMemory, pred);
    case gm20b::ComputeFailure::Internal:
        return failCommandBuffer(cb, @(why), MTLCommandBufferErrorInternal, pred);
    }
}

bool isKernelCommand(Op op)
{
    return (op >= OpKernelState && op <= OpDispatch) || op == OpPredicate || op == OpExecuteKernels;
}

// A binding command's attributeStride (TegraGM20BMetalStrides.mm: its x the stride + 1, 0 none)
static uint32_t commandStride(const Cmd &c)
{
    return c.x && c.x <= UINT32_MAX ? uint32_t(c.x - 1) : UINT32_MAX;
}

static bool encodePredicate(gm20b::ComputeEncoder &e, const Cmd &c, size_t at, const char **why)
{
    const uint64_t wordVa = c.obj ? ((__bridge SwitchMetalBuffer *)c.obj)->_raw.va + c.c : 0;
    const auto compare = gm20b::PredicateCompare(c.a);
    gm20b::Predication::Answer answer = gm20b::Predication::Answer::Misused;
    switch (c.stage) {
    case gm20b::PredicateRecords::StartIf:
        answer = e.startIf(wordVa, compare, c.b);
        break;
    case gm20b::PredicateRecords::StartElse:
        answer = e.startElse();
        break;
    case gm20b::PredicateRecords::EndIf:
        answer = e.endIf();
        break;
    case gm20b::PredicateRecords::StartWhile:
        answer = e.startWhile(wordVa, compare, c.b);
        break;
    case gm20b::PredicateRecords::EndWhile:
        answer = e.endWhile(uint32_t(at));
        break;
    case gm20b::PredicateRecords::StartDoWhile:
        answer = e.startDoWhile();
        break;
    case gm20b::PredicateRecords::EndDoWhile:
        answer = e.endDoWhile(wordVa, compare, c.b, uint32_t(at));
        break;
    default:
        break;
    }
    if (answer != gm20b::Predication::Answer::Done)
        *why = c.stage >= gm20b::PredicateRecords::StartWhile
                   ? "a predicated loop the driver cannot lay down (deeper than eight, a body of more than 32 push "
                     "segments, one its unit ended inside, or more GP entries than one nest takes)"
                   : "a predication record the driver cannot run";
    return answer == gm20b::Predication::Answer::Done;
}

bool encodeKernel(gm20b::ComputeEncoder &e, gm20b::CommandBuffer &rc, SwitchMetalCommandBuffer *cb, const Cmd &c,
                  size_t at, const char **why)
{
    id object = (__bridge id)c.obj;
    if (c.op == OpKernelBytes || c.op == OpKernelBuffer || c.op == OpKernelBufferOffset)
        e.setBufferStride(c.index, commandStride(c));
    switch (c.op) {
    case OpKernelBytes: {
        const gm20b::Buffer &k = cb->_bytes.chunks[c.c];
        if (!k.wc)
            rc.clean(k.cpu + c.a, std::max<uint32_t>((c.b + 255) & ~255u, 256));
        e.setBytesAt(c.index, k.va + c.a, c.b, &k);
        break;
    }
    case OpKernelBuffer: {
        SwitchMetalBuffer *b = (SwitchMetalBuffer *)object;
        e.setBuffer(c.index, b ? &b->_raw : nullptr, c.c);
        break;
    }
    case OpKernelBufferOffset:
        e.setBufferOffset(c.index, c.c);
        break;
    case OpKernelClockAnchors:
        e.setKernelBytes(c.index, c.c, c.b);
        break;
    case OpKernelTexture: {
        SwitchMetalTexture *t = (SwitchMetalTexture *)object;
        e.setTexture(c.index, t ? &t->_raw : nullptr);
        break;
    }
    case OpKernelSampler:
        e.setSampler(c.index, object ? &((SwitchMetalSampler *)object)->_raw : nullptr);
        break;
    case OpKernelBarrier:
        e.barrier();
        break;
    case OpPredicate:
        return encodePredicate(e, c, at, why);
    case OpDispatch: {
        const uint32_t groups[3] = {uint32_t(extra(cb, c.x + 3)), uint32_t(extra(cb, c.x + 4)),
                                    uint32_t(extra(cb, c.x + 5))},
                       threads[3] = {uint32_t(c.c & 0xffff), uint32_t(c.c >> 16) & 0xffff, uint32_t(c.c >> 32)};
        e.setState(static_cast<const gm20b::ComputeState *>(c.obj2));
        e.setStageInRegion({uint32_t(extra(cb, c.x + 6)), uint32_t(extra(cb, c.x + 7)), uint32_t(extra(cb, c.x + 8)),
                            uint32_t(extra(cb, c.x + 9)), uint32_t(extra(cb, c.x + 10)),
                            uint32_t(extra(cb, c.x + 11))});
        return e.dispatch(groups, threads, why);
    }
    case OpExecuteKernels:
        return encodeKernelCommands(e, rc, (SwitchMetalKernelExecute *)object, why);
    default:  // the state and threadgroup memory are the dispatch's kernel's; residency is every buffer's already
        break;
    }
    return true;
}
