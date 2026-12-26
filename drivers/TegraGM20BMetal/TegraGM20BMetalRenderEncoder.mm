// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalStatesKey.h"

#include "ca_catch_all.h"
#include "sample_shading.h"
#include "shader_test_push.h"

@implementation SwitchMetalRenderEncoder

// A store action the pass left Unknown, decided by the encoder: the pass's descriptor takes it before either driver encodes it
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
    _cb->_directIneligible = true;
    if (index < 8)
        _cb->_passes[_passAt].color[index].store = action;
}

// A depth or stencil store the pass left Unknown, decided now and kept as the pass's. A resolve there names no resolve
// texture (the pass took Unknown only without one), Metal's validation error: with nothing to resolve into, the aspect
// keeps the store the action names besides, as a colour attachment's does (TegraGM20BMetalRangePass.mm). A sample-position
// agnostic store is taken as the plain one: the depth target keeps each sample's value, which a later pass reads at its
// own positions.
static void decideZetaStore(SwitchMetalRenderEncoder *e, uint32_t aspect, MTLStoreAction action)
{
    if (e->_zeta &&
        (action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve)) {
        SWITCH_REFUSE("gm20b", "pass.resolve_store",
                      "a depth or stencil store action %lu resolving with no resolve texture: Metal's validation error "
                      "(MTLRenderPass.h resolveTexture), nothing resolved",
                      (unsigned long)action);
        gm20bSkipped(PredPassDepthStencil);
        action = action == MTLStoreActionMultisampleResolve ? MTLStoreActionDontCare : MTLStoreActionStore;
    }
    if (action == MTLStoreActionCustomSampleDepthStore) {
        action = MTLStoreActionStore;
    } else if (e->_zeta && action != MTLStoreActionDontCare && action != MTLStoreActionStore) {
        SWITCH_REFUSE("gm20b", "pass.zeta_store",
                      "a depth or stencil store action %lu decided by the encoder: Metal's validation error "
                      "(MTLRenderCommandEncoder.h setDepthStoreAction:, a store action other than Unknown), stored",
                      (unsigned long)action);
        gm20bSkipped(PredPassDepthStencil);
        action = MTLStoreActionStore;
    }
    e->_cb->_passes[e->_passAt].zeta[aspect].store = action;
}

- (void)setDepthStoreAction:(MTLStoreAction)action
{
    _cb->_directIneligible = true;
    decideZetaStore(self, 0, action);
}

- (void)setStencilStoreAction:(MTLStoreAction)action
{
    _cb->_directIneligible = true;
    decideZetaStore(self, 1, action);
}

void visibilityError(SwitchMetalCommandBuffer *cb, uint64_t mode, uint64_t offset, const char *why)
{
    if (!predLogged(PredCallVisibility))
        logPred(PredCallVisibility, mode, offset,
                [NSString stringWithFormat:@"%s: Metal's validation error (MTLRenderCommandEncoder.h "
                                           @"setVisibilityResultMode:offset:, MTLVisibilityResultMode)",
                                           why]);
    hit(cb, PredCallVisibility, mode, offset);
}

// Apple's encoder SPI as metal2vulkan answers it (metal2vulkan-runtime apple_only.rs, render/restart.rs, from Metal's measured
// answers): at Metal's default each changes nothing a draw does; any other value is answered zero with its error line
// (forwardInvocation:)
static void forwardCall(SwitchMetalEncoder *e, SEL selector, const void *argument)
{
    NSInvocation *inv = [NSInvocation invocationWithMethodSignature:[e methodSignatureForSelector:selector]];
    inv.selector = selector;
    [inv setArgument:const_cast<void *>(argument) atIndex:2];
    [e forwardInvocation:inv];
}

- (void)setAlphaTestReferenceValue:(float)value
{
    (void)value;
}

- (void)setPrimitiveRestartEnabled:(BOOL)enabled
{
    if (!enabled)
        forwardCall(self, _cmd, &enabled);
}

- (void)setViewportTransformEnabled:(BOOL)enabled
{
    if (!enabled)
        forwardCall(self, _cmd, &enabled);
}

- (void)setProvokingVertexMode:(NSUInteger)mode
{
    if (mode)
        forwardCall(self, _cmd, &mode);
}

// Core Animation sets the mode Disabled when its encoder state changes (update_encoder_state); a counting mode is the 3D
// engine's sample counter (visibility.h). What Metal's validation stops here (MTLRenderCommandEncoder.h
// setVisibilityResultMode:offset: and MTLVisibilityResultMode: a mode it lacks, no result buffer, an offset past it, a
// result buffer of another device's) fails the command buffer.
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
    id<MTLBuffer> results = _visibility;
    bool accumulate = false;
    if (mode != MTLVisibilityResultModeDisabled) {
        gm20b::VisibilityAsk ask;
        ask.mode = uint32_t(mode);
        ask.offset = offset;
        ask.gm20bBuffer = gm20bAsBuffer(results) != nil;
        ask.bufferLength = ask.gm20bBuffer ? ((SwitchMetalBuffer *)results)->_raw.length : 0;
        accumulate = _visibilityAccumulate;
        if (const char *why = gm20b::visibilityRefusal(ask)) {
            visibilityError(_cb, mode, offset, why);
            return failCommandBuffer(_cb,
                                     [NSString stringWithFormat:@"setVisibilityResultMode:offset: %s: Metal's "
                                                                @"validation error (MTLRenderCommandEncoder.h)",
                                                                why],
                                     MTLCommandBufferErrorInternal, PredCallVisibility);
        }
    }
    Cmd m = cmd(OpVisibility);
    m.a = uint32_t(mode);
    m.b = accumulate;
    m.c = offset;
    m.obj = (__bridge void *)results;
    [_cb record:m];
}

static inline bool checkDrawFast(__unsafe_unretained SwitchMetalRenderEncoder *e,
                                 __unsafe_unretained SwitchMetalCommandBuffer *cb)
{
    if (__builtin_expect(!cb->_encFailed && !e->_ended && e->_pipe != nil, 1)) {
        const gm20b::Pipeline *pl = e->_pipe->_raw;
        if (__builtin_expect(e->_count == 1 && e->_samples == 1 && !e->_turn && pl->singleColorFormat == e->_formats[0] &&
                                 !e->_hasForms && pl == e->_drawn && !e->_drawnVariant &&
                                 !cb->_passes.own(e->_passAt).xrPlaneBinds,
                             1)) {
            SWITCH_METAL_STAT(
                if (e->_pipe->_caCatchAll) gm20b::gCaCatchAllDraws.fetch_add(1, std::memory_order_relaxed));
            e->_checkedEligibility = e->_eligibility;
            e->_checkedEpoch = cb->_plan.stateEpoch();
            e->_checkedPipeline = pl;
            e->_drawReady = true;
            return true;
        }
    }
    return [e checkDraw];
}

static void recordDrawIndexed(__unsafe_unretained SwitchMetalRenderEncoder *e, MTLPrimitiveType type, NSUInteger count,
                              MTLIndexType indexType, __unsafe_unretained id<MTLBuffer> buffer, NSUInteger offset,
                              NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance)
{
    SWITCH_API(ApiDraw);
    __unsafe_unretained SwitchMetalBuffer *indexBuffer = gm20bAsBuffer(buffer);
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    if (!indexBuffer)
        return gm20bCallInvalid(cb, PredCallBufForeign, 0xffff, 0,
                                buffer ? "an index buffer not made by this device" : "a nil index buffer");
    if (indexType != MTLIndexTypeUInt16 && indexType != MTLIndexTypeUInt32)
        return skip(cb, PredEncIndexedRange, offset, indexType, "an index type Metal has none of: the draw skipped");
    e->_drew = true;
    if (__builtin_expect(!e->_drawReady || cb->_encFailed || e->_ended, 0)) {
        if (!checkDrawFast(e, cb))
            return;
    } else {
        SWITCH_METAL_STAT(if (e->_pipe->_caCatchAll) gm20b::gCaCatchAllDraws.fetch_add(1, std::memory_order_relaxed));
    }
    gm20bRetainObject(cb, indexBuffer);
    if (!cb->_commandLog) {
        const SwitchMetalRenderSlots &slots = cb->_renderSlots;
        const uint32_t bufMask = e->_bufBound[0] | e->_bufBound[1];
        const bool hasResources = (bufMask | slots.touchedAny) != 0;
        gm20bRecordDrawIndexed(cb, uint8_t(type), uint32_t(count), uint8_t(indexType), (__bridge void *)buffer,
                               uint64_t(offset), uint32_t(instances), int32_t(baseVertex), uint32_t(baseInstance),
                               e->_drawn, hasResources, bufMask != 0,
                               indexBuffer->_stampSlot.load(std::memory_order_relaxed));
        return;
    }
    Cmd m = cmd(OpDrawIndexed, uint8_t(type));
    m.a = uint32_t(count);
    m.b = uint32_t(indexType);
    m.c = offset;
    m.obj = (__bridge void *)buffer;
    m.x = cb->_extra.size();
    cb->_extra.push_back(instances);
    cb->_extra.push_back(uint64_t(baseVertex));
    cb->_extra.push_back(baseInstance);
    [cb record:m];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance
{
    recordDrawIndexed(self, type, count, indexType, buffer, offset, instances, baseVertex, baseInstance);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
{
    recordDrawIndexed(self, type, count, indexType, buffer, offset, instances, 0, 0);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(__unsafe_unretained id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
{
    recordDrawIndexed(self, type, count, indexType, buffer, offset, 1, 0, 0);
}

- (void)setRenderPipelineState:(__unsafe_unretained id<MTLRenderPipelineState>)state
{
    SWITCH_API(ApiState);
    __unsafe_unretained SwitchMetalPipeline *p = gm20bAsPipeline(state);
    if (!p)
        return gm20bCallInvalid(_cb, PredStateForeign, 0, 0,
                                state ? "a render state not made by this device" : "a nil render state");
    __unsafe_unretained SwitchMetalCommandBuffer *cb = _cb;
    const bool changed = _pipe != p;
    if (changed)
        _formSamplers[0] = _formSamplers[1] = 0;
    _pipe = p;
    gm20b::Pipeline *drawn = p->_raw;
    _drawn = drawn;
    _drawnVariant = nullptr;
    _shadowMode = p->_caTransform ? 2 : 1;
    _caVertexSlot = (p->_caTransform && drawn && drawn->rec && drawn->rec->vertexSlot < 31)
                        ? uint8_t(drawn->rec->vertexSlot)
                        : uint8_t(255);
    _eligibility++;
    _drawReady = false;
    if (!cb->_directIneligible &&
        (!drawn || p->_caTransform || drawn->fetchBits || drawn->storageBits || drawn->writtenSlots ||
         drawn->writesMemory[0] || drawn->writesMemory[1] || drawn->rec->rootSlots[0] || drawn->rec->rootSlots[1] ||
         drawn->rec->shaderTests.flags || __atomic_load_n(&drawn->splitSource, __ATOMIC_ACQUIRE) != nullptr ||
         _hasForms))
        cb->_directIneligible = true;
    if (!cb->_commandLog) {
        gm20bRetainObject(cb, p);
        cb->_plan.bindPipeline((__bridge void *)state, drawn);
    } else {
        setBinding(cb, OpPipeline, 0, 0, state, uintptr_t(drawn));
    }
    if (changed && (_hasForms || (_cubicMask[0] | _cubicMask[1]) || gm20b::anySlot(_rawSrgbTextures[0]) ||
                    gm20b::anySlot(_rawSrgbTextures[1]) ||
                    (drawn && (drawn->writtenSlots || (drawn->fetchBits && drawn->depthFormat && !drawn->storageBits) ||
                               drawn->rec->shaderTests.flags)) ||
                    cb->_passes.own(_passAt).xrPlaneBinds))
        [self prepareDrawnRecord];
}

// What gm20b::RenderEncoder::prepare would refuse of a draw with the encoder's bindings, decided here (the same tests)
- (BOOL)checkDraw
{
    _drew = true;
    // no state set, or the encoder failed its command buffer already (a failed pass's formats are not recorded, and every
    // draw would hit enc.colorfmt for nothing, r7p5's "a=0 b=0"), or a parallel encoder's sub-encoder whose parent
    // ended, whose draws are refused
    if (!_pipe || _cb->_encFailed)
        return !gm20bDrawAfterParallelEnd(_cb);
    SWITCH_METAL_STAT(if (_pipe->_caCatchAll) gm20b::gCaCatchAllDraws.fetch_add(1, std::memory_order_relaxed));
    if (_checkedEligibility == _eligibility && _checkedEpoch == _cb->_plan.stateEpoch() &&
        _checkedPipeline == _pipe->_raw)
        return YES;
    const gm20b::Pipeline &pl = *_pipe->_raw;
    for (uint32_t j = 0; j < 8; j++) {
        const uint32_t f = j < _count ? _formats[j] : 0;
        if (f != pl.colorFormats[j] && !(f && pl.colorFormats[j] == 0) &&
            !(gm20b::targetOrdersChannels(pl.colorFormats[j], f) && !(pl.storageBits >> j & 1))) {
            skip(_cb, PredEncColorFormats, j, f, "a state's colour format another than its pass's: the draw skipped");
            return NO;
        }
    }
    if (_turn && pl.turnRefused) {
        gm20bTurnRefused(_cb, pl.rec->keyHash, _turn, gm20bStateKey(_pipe).c_str());
        return NO;
    }
    uint32_t sampleMasks[4];
    if (!gm20b::samplesDrawn(pl.samples, _samples, pl.samplePasses) ||
        !gm20b::sampleShadingMasks(_samples, pl.samples == _samples ? pl.samplePasses : 1, sampleMasks)) {
        skip(_cb, PredEncSamples, pl.samples, _samples | uint64_t(pl.samplePasses) << 32,
             "a state's samples its pass draws nothing defined for: the draw skipped");
        return NO;
    }
    if (_hasForms || _pipe->_raw != _drawn || _drawnVariant || _cb->_passes.own(_passAt).xrPlaneBinds)
        [self drawnRecord];
    _checkedEligibility = _eligibility;
    _checkedEpoch = _cb->_plan.stateEpoch();
    _checkedPipeline = _pipe->_raw;
    _drawReady = true;
    return YES;
}

- (void)setScissorRect:(MTLScissorRect)r
{
    SWITCH_API(ApiState);
    if (!_cb->_commandLog) {
        _cb->_plan.bindScissor(uint32_t(r.x), uint32_t(r.y), uint32_t(r.width), uint32_t(r.height));
        return;
    }
    Cmd m = cmd(OpScissor);
    m.a = uint32_t(r.x);
    m.b = uint32_t(r.y);
    m.c = uint64_t(r.width) << 32 | uint32_t(r.height);
    [_cb recordBinding:m];
}

- (void)setViewport:(MTLViewport)v
{
    SWITCH_API(ApiState);
    if (!_cb->_commandLog) {
        _cb->_plan.bindViewport(v.originX, v.originY, v.width, v.height, v.znear, v.zfar);
        return;
    }
    Cmd m = cmd(OpViewport);
    m.x = _cb->_extra.size();
    const double d[6] = {v.originX, v.originY, v.width, v.height, v.znear, v.zfar};
    for (double x : d) {
        uint64_t u;
        memcpy(&u, &x, 8);
        _cb->_extra.push_back(u);
    }
    [_cb record:m];
}

- (void)setCullMode:(MTLCullMode)mode
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindCull(uint32_t(mode));
        return;
    }
    Cmd m = cmd(OpCull);
    m.a = uint32_t(mode);
    [_cb record:m];
}

- (void)setFrontFacingWinding:(MTLWinding)w
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindWinding(uint32_t(w));
        return;
    }
    Cmd m = cmd(OpWinding);
    m.a = uint32_t(w);
    [_cb record:m];
}

- (void)setDepthStencilState:(__unsafe_unretained id<MTLDepthStencilState>)s
{
    __unsafe_unretained SwitchMetalDepthStencil *ds = gm20bAsDepthStencil(s);
    if (s && !ds)
        return gm20bCallInvalid(_cb, PredStateForeign, 0, 0, "a depth/stencil state not made by this device");
    _ds = ds ? ds->_raw.desc() : gm20b::DepthStencilDesc();
    _dsSet = true;
    _eligibility++;
    _drawReady = false;
    SwitchMetalPass &pass = _cb->_passes.own(_passAt);
    if (gm20b::testsHiddenZeta(_ds)) {
        pass.testsHiddenZeta = true;
        _cb->_directIneligible = true;
    }
    if (!gm20b::stencilNoop(_ds.front) || !gm20b::stencilNoop(_ds.back)) {
        pass.testsStencil = true;
        _cb->_directIneligible = true;
    }
    setBinding(_cb, OpDepthStencil, 0, 0, s, 0);
    const uint32_t zeta = _zeta ? _zeta : pass.testsHiddenZeta ? gm20b::kZetaFormat : 0;
    if (const gm20b::Pipeline *pl = _pipe ? _pipe->_raw : nullptr;
        pl &&
        _cb->_renderSlots.forms.fragmentTests != gm20b::drawnTests(pl->fetchBits && pl->depthFormat && !pl->storageBits,
                                                                   pl->rec->shaderTests, _ds, gm20b::testedZeta(zeta)))
        [self prepareDrawnRecord];
}

// SPI: lines one pixel wide are what the driver draws (its default); any other width is answered zero with its error line
- (void)setLineWidth:(float)width
{
    if (width == 1.0f)
        return;
    NSInvocation *inv = [NSInvocation invocationWithMethodSignature:[self methodSignatureForSelector:_cmd]];
    inv.selector = _cmd;
    [inv setArgument:&width atIndex:2];
    [self forwardInvocation:inv];
}

// No tile shaders: tile shading is Apple4's, a family the device does not claim; their calls are answered zero
- (NSUInteger)tileWidth
{
    return 0;
}

- (NSUInteger)tileHeight
{
    return 0;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)mode
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindFillMode(uint32_t(mode));
        return;
    }
    Cmd m = cmd(OpFillMode);
    m.a = uint32_t(mode);
    [_cb record:m];
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindBlendColor(r, g, b, a);
        return;
    }
    Cmd m = cmd(OpBlendColor);
    m.x = _cb->_extra.size();
    const float f[4] = {r, g, b, a};
    for (float v : f) {
        uint32_t u;
        memcpy(&u, &v, 4);
        _cb->_extra.push_back(u);
    }
    [_cb record:m];
}

- (void)setStencilReferenceValue:(uint32_t)value
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindStencilRef(value, value);
        return;
    }
    Cmd m = cmd(OpStencilRef);
    m.a = value;
    m.b = value;
    [_cb record:m];
}

- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindStencilRef(front, back);
        return;
    }
    Cmd m = cmd(OpStencilRef);
    m.a = front;
    m.b = back;
    [_cb record:m];
}

- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindDepthBias(bias, slope, clamp);
        return;
    }
    Cmd m = cmd(OpDepthBias);
    m.x = _cb->_extra.size();
    const float f[3] = {bias, slope, clamp};
    for (float v : f) {
        uint32_t u;
        memcpy(&u, &v, 4);
        _cb->_extra.push_back(u);
    }
    [_cb record:m];
}

static void recordDraw(__unsafe_unretained SwitchMetalRenderEncoder *e, MTLPrimitiveType type, NSUInteger start,
                       NSUInteger count, NSUInteger instances, NSUInteger base)
{
    SWITCH_API(ApiDraw);
    e->_drew = true;
    __unsafe_unretained SwitchMetalCommandBuffer *cb = e->_cb;
    if (__builtin_expect(!e->_drawReady || cb->_encFailed || e->_ended, 0)) {
        if (!checkDrawFast(e, cb))
            return;
    } else {
        SWITCH_METAL_STAT(if (e->_pipe->_caCatchAll) gm20b::gCaCatchAllDraws.fetch_add(1, std::memory_order_relaxed));
    }
    if (!cb->_commandLog) {
        const SwitchMetalRenderSlots &slots = cb->_renderSlots;
        const uint32_t bufMask = e->_bufBound[0] | e->_bufBound[1];
        const bool hasResources = (bufMask | slots.touchedAny) != 0;
        gm20bRecordDraw(cb, uint8_t(type), uint32_t(start), uint32_t(count), uint32_t(instances), uint32_t(base),
                        e->_drawn, hasResources, bufMask != 0);
        return;
    }
    Cmd m = cmd(OpDraw, uint8_t(type));
    m.a = uint32_t(start);
    m.b = uint32_t(count);
    m.c = uint64_t(instances) << 32 | uint32_t(base);
    [cb record:m];
}

- (void)drawPrimitives:(MTLPrimitiveType)type
           vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)base
{
    recordDraw(self, type, start, count, instances, base);
}

- (void)drawPrimitives:(MTLPrimitiveType)type
           vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
{
    recordDraw(self, type, start, count, instances, 0);
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
    recordDraw(self, type, start, count, 1, 0);
}

- (void)drawPrimitives:(MTLPrimitiveType)type
          indirectBuffer:(id<MTLBuffer>)arguments
    indirectBufferOffset:(NSUInteger)offset
{
    [self drawIndirect:type
               indexed:NO
             indexType:MTLIndexTypeUInt16
           indexBuffer:nil
           indexOffset:0
             arguments:arguments
                offset:offset];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indices
            indexBufferOffset:(NSUInteger)indexOffset
               indirectBuffer:(id<MTLBuffer>)arguments
         indirectBufferOffset:(NSUInteger)offset
{
    [self drawIndirect:type
               indexed:YES
             indexType:indexType
           indexBuffer:indices
           indexOffset:indexOffset
             arguments:arguments
                offset:offset];
}

- (void)drawIndirect:(MTLPrimitiveType)type
             indexed:(BOOL)indexed
           indexType:(MTLIndexType)indexType
         indexBuffer:(id<MTLBuffer>)indices
         indexOffset:(NSUInteger)indexOffset
           arguments:(id<MTLBuffer>)arguments
              offset:(NSUInteger)offset
{
    SWITCH_API(ApiDraw);
    const uint64_t bytes = indexed ? 20 : 16;
    SwitchMetalBuffer *buffer = gm20bAsBuffer(arguments);
    SwitchMetalBuffer *index = gm20bAsBuffer(indices);
    if (!buffer)
        return gm20bCallInvalid(_cb, PredCallBufForeign, offset, bytes,
                                arguments ? "indirect arguments of a buffer not made by this device"
                                          : "indirect arguments of a nil buffer");
    if (indexed && !index)
        return gm20bCallInvalid(_cb, PredCallBufForeign, 0xffff, indexOffset,
                                indices ? "an index buffer not made by this device" : "a nil index buffer");
    if ((offset & 3) || (indexed && ((indexType != MTLIndexTypeUInt16 && indexType != MTLIndexTypeUInt32) ||
                                     indexOffset % (indexType == MTLIndexTypeUInt16 ? 2 : 4))))
        return skip(_cb, PredEncIndexedRange, offset, bytes,
                    "indirect arguments or indices Metal reads nothing of: the draw skipped");
    if (offset > buffer->_raw.length || bytes > buffer->_raw.length - offset)
        skip(_cb, PredEncIndexedRange, offset, bytes, "indirect arguments past their buffer read as zeros");
    if (![self checkDraw])
        return;
    [_cb retain:arguments];
    [_cb retain:indices];
    Cmd operation = cmd(indexed ? OpDrawIndexedIndirect : OpDrawIndirect, uint8_t(type));
    operation.obj = (__bridge void *)indices;
    operation.obj2 = (__bridge void *)arguments;
    operation.a = uint32_t(indexType);
    operation.c = indexOffset;
    operation.x = offset;
    [_cb record:operation];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
                   afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before
{
    Cmd m = cmd(OpBarrier);
    m.a = uint32_t(scope);
    m.b = uint32_t(after);
    m.c = uint64_t(before);
    [_cb record:m];
}

- (void)useResource:(__unsafe_unretained id<MTLResource>)resource
              usage:(MTLResourceUsage)usage
             stages:(MTLRenderStages)stages
{
    if (!resource)
        return;
    if (![(id)resource isKindOfClass:[SwitchMetalObject class]])
        return gm20bCallInvalid(
            _cb, [(id)resource conformsToProtocol:@protocol(MTLTexture)] ? PredTexForeign : PredCallBufForeign, usage,
            stages, "a resource used (useResource:) not made by this device");
    gm20bRetain(_cb, resource);
    Cmd m = cmd(OpUse);
    m.obj = (__bridge void *)resource;
    m.a = uint32_t(usage);
    m.b = uint32_t(stages);
    [_cb record:m];
}

- (void)useResource:(__unsafe_unretained id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    [self useResource:resource usage:usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
}

// The heap as one use for reading (an argument buffer may reach any of its resources): its jobs name what it holds when
// they are submitted (heap_members.h), whatever it holds
- (void)useHeap:(id<MTLHeap>)heap
{
    [self useHeap:heap stages:MTLRenderStageVertex | MTLRenderStageFragment];
}

- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages
{
    if (gm20bAsHeap(heap))
        [self useResource:(id<MTLResource>)heap usage:MTLResourceUsageRead stages:stages];
    else if (heap)
        gm20bCallInvalid(_cb, PredCallBufForeign, 0, stages, "a heap used (useHeap:) not made by this device");
}

- (void)useResources:(const id<MTLResource> __unsafe_unretained[])resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages
{
    for (NSUInteger k = 0; k < count; k++)
        [self useResource:resources[k] usage:usage stages:stages];
}

- (void)useResources:(const id<MTLResource> __unsafe_unretained[])resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
{
    [self useResources:resources count:count usage:usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
}

- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count
{
    for (NSUInteger k = 0; k < count; k++)
        [self useHeap:heaps[k]];
}

- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages
{
    for (NSUInteger k = 0; k < count; k++)
        [self useHeap:heaps[k] stages:stages];
}

// A barrier on some resources is the scope barrier over all of them (iOS's texture scope covers render attachments)
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained[])resources
                             count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after
                      beforeStages:(MTLRenderStages)before
{
    (void)resources;
    (void)count;
    // iOS has no MTLBarrierScopeRenderTargets; its texture scope covers render attachments
    [self memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                     afterStages:after
                    beforeStages:before];
}

// Every viewport and scissor the encoder sets, as both identities' drivers keep them (the A10X's setViewports:count:
// 0x21c9614cc stores its count unclamped and converts each one, though its device answers maxViewportCount 1), up to the
// 16 GM20B holds (SET_VIEWPORT_*(j))
static NSUInteger viewportCount(NSUInteger count)
{
    return std::min<NSUInteger>(count, gm20b::kMaxViewports);
}

- (void)setViewports:(const MTLViewport[])viewports count:(NSUInteger)count
{
    SWITCH_API(ApiState);
    count = viewportCount(count);
    if (count <= 1) {
        if (count)
            [self setViewport:viewports[0]];
        return;
    }
    Cmd m = cmd(OpViewport, 0, uint16_t(count));
    m.x = _cb->_extra.size();
    for (NSUInteger j = 0; j < count; j++) {
        const MTLViewport &v = viewports[j];
        for (double x : {v.originX, v.originY, v.width, v.height, v.znear, v.zfar}) {
            uint64_t u;
            memcpy(&u, &x, 8);
            _cb->_extra.push_back(u);
        }
    }
    [_cb record:m];
}

- (void)setScissorRects:(const MTLScissorRect[])rects count:(NSUInteger)count
{
    SWITCH_API(ApiState);
    count = viewportCount(count);
    if (count <= 1) {
        if (count)
            [self setScissorRect:rects[0]];
        return;
    }
    Cmd m = cmd(OpScissor, 0, uint16_t(count));
    m.x = _cb->_extra.size();
    for (NSUInteger j = 0; j < count; j++)
        for (NSUInteger word : {rects[j].x, rects[j].y, rects[j].width, rects[j].height})
            _cb->_extra.push_back(uint32_t(word));
    [_cb record:m];
}

- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
    if (!_cb->_commandLog) {
        _cb->_plan.bindDepthClip(uint32_t(mode));
        return;
    }
    Cmd m = cmd(OpDepthClip);
    m.a = uint32_t(mode);
    [_cb record:m];
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages
{
    (void)stages;
    [self updateFence:fence];
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages
{
    (void)stages;
    [self waitForFence:fence];
}

@end
