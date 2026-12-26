// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalCounters.h"
#import "TegraGM20BMetalMultisample.h"
#import "TegraGM20BMetalPassAttachments.h"
#import "TegraGM20BMetalPassCache.h"
#import "TegraGM20BMetalPassErrors.h"
#import "TegraGM20BMetalPassFusion.h"
#import "TegraGM20BMetalRotated.h"
#import "TegraGM20BMetalTargetViews.h"
#include "format_standin.h"
#include "object_pool.h"
#include "plain_rows.h"
#include "planar_target.h"
#include "xr.h"
#include "xr_pools.h"
#include "zeta_colour.h"

static inline void beginEncoder(__unsafe_unretained SwitchMetalCommandBuffer *cb,
                                __unsafe_unretained SwitchMetalEncoder *e)
{
    if (cb->_active)
        [(SwitchMetalEncoder *)cb->_active endEncoding];  // Metal: one encoder at a time
    if (!cb->_recordStartTicks)
        cb->_recordStartTicks = mach_absolute_time();
    if (cb->_commandLog)
        cb->_directIneligible = true;
    cb->_renderSlots.reset();
    e->_device = cb->_device;
    e->_cb = cb;
    cb->_active = e;
    cb->_encOpen = false;
    cb->_encAt = cb->_plan.size();  // its first command is the next one recorded
    cb->_encOpen = true;
    cb->_encFailed = false;
}

@implementation SwitchMetalCommandBuffer (Encoders)

- (void)begin:(__unsafe_unretained SwitchMetalEncoder *)e
{
    beginEncoder(self, e);
}

static NSUInteger (*gRetainCountIMP)(id, SEL) = nullptr;
static SEL gRetainCountSel = nullptr;

static void resetRenderEncoder(__unsafe_unretained SwitchMetalRenderEncoder *e)
{
    e->_ended = false;
    e->_pipe = nil;
    e->_bufBound[0] = e->_bufBound[1] = 0;
    e->_cubicMask[0] = e->_cubicMask[1] = 0;
    e->_sampRecorded[0] = e->_sampRecorded[1] = 0;
    e->_sampEpoch = 0;
    e->_formVariant = e->_sampledVariant = nullptr;
    e->_formSamplers[0] = e->_formSamplers[1] = 0;
    if (e->_hasTextureMasks) {
        e->_cubicTextures[0] = {};
        e->_cubicTextures[1] = {};
        e->_rawSrgbTextures[0] = {};
        e->_rawSrgbTextures[1] = {};
        e->_sampledSlots = {};
        e->_hasTextureMasks = false;
    }
    e->_eligibility = e->_checkedEligibility = 0;
    e->_checkedEpoch = 0;
    e->_checkedPipeline = nullptr;
    e->_drawn = nullptr;
    e->_drawnVariant = nullptr;
    for (uint32_t i = 0; i < e->_count; ++i)
        e->_formats[i] = 0;
    e->_count = 0;
    e->_zeta = 0;
    e->_samples = 0;
    e->_turn = 0;
    e->_passAt = 0;
    if (__builtin_expect(e->_dsSet, 0)) {
        e->_ds = gm20b::DepthStencilDesc{};
        e->_dsSet = false;
    }
    e->_hasForms = false;
    e->_shadowMode = 0;
    e->_caVertexSlot = 255;
    e->_drawReady = false;
    e->_renderAt = 0;
    if (__builtin_expect(e->_visibility != nil || e->_visibilityAccumulate, 0)) {
        e->_visibility = nil;
        e->_visibilityAccumulate = false;
    }
    e->_drew = false;
    if (__builtin_expect(e->_tessFactors != nil || e->_tessScaleSet, 0)) {
        e->_tessFactors = nil;
        e->_tessFactorOffset = e->_tessFactorStride = 0;
        e->_tessScale = 0;
        e->_tessScaleSet = NO;
    }
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(__unsafe_unretained MTLRenderPassDescriptor *)d
{
    SWITCH_API(ApiEncoder);
    __unsafe_unretained SwitchMetalRenderEncoder *recycled = !_commandLog ? _recycledRenderEncoder : nil;
    SwitchMetalRenderEncoder *e = nil;
    if (recycled && recycled->_ended && !recycled->_label && !recycled->_traceId && recycled->_counterPending.empty()) {
        if (!gRetainCountIMP) {
            gRetainCountSel = sel_registerName("retainCount");
            gRetainCountIMP = (NSUInteger (*)(id, SEL))class_getMethodImplementation([NSObject class], gRetainCountSel);
        }
        if (gRetainCountIMP(recycled, gRetainCountSel) == 1) {
            resetRenderEncoder(recycled);
            e = recycled;
        }
    }
    if (!e) {
        e = (__bridge_transfer SwitchMetalRenderEncoder *)gm20bPoolNew(gSwitchMetalRenderEncoderClass);
        if (!_commandLog)
            _recycledRenderEncoder = e;
    }
    beginEncoder(self, e);
    if (!_commandLog) {
        const uint32_t passAt = uint32_t(_passes.size());
        SwitchMetalPass *fastFacts = _passes.prepareBack();
        bool directOk = false;
        if (gm20bPassReadFast(self, d, e, *fastFacts, _directIneligible ? nullptr : &directOk)) {
            _passes.commitBack();
            if (!_directIneligible && !directOk)
                _directIneligible = true;
            e->_passAt = passAt;
            e->_renderAt = _plan.size();
            gm20bBeginKeptRender(self, e->_passAt);
            SWITCH_METAL_STAT(gm20b::countPass(gm20b::PassOpen::Hit));
            return (id<MTLRenderCommandEncoder>)e;
        }
    }
    _directIneligible = true;
    SwitchMetalPassDesc pass;
    gm20bPassReadDesc(d, pass);
    const uint8_t zetaAspects = (pass.depth.texture ? 1u : 0u) | (pass.stencil.texture ? 2u : 0u);
    gm20bPassAsApple(self, pass);
    e->_passAt = uint32_t(_passes.size());
    SwitchMetalPass &facts = _passes.emplace_back();
    facts.zetaAspects = zetaAspects;
    e->_samples = pass.defaultRasterSampleCount ? uint32_t(pass.defaultRasterSampleCount) : 1u;
    if (const char *rule = gm20bPassShapeInvalid(pass))
        gm20bPassInvalid(self, PredPassAttLevel, pass.renderTargetArrayLength, 0, rule);
    for (unsigned c = 0; c < 8; c++) {
        const SwitchMetalPassDesc::Attachment &a = pass.color[c];
        id<MTLTexture> t = a.texture;
        if (!t)
            continue;
        facts.colorMask |= uint8_t(1u << c);
        id<MTLTexture> resolve = a.resolveTexture;
        const bool volume = t.textureType == MTLTextureType3D;
        const NSUInteger slice = volume ? a.depthPlane : a.slice;
        facts.color[c] = {t, a.level, slice, a.loadAction, a.storeAction, a.clearColor, resolve, 0, 0};
        // an extended-range texture's alone: no texture of another form may be moving on the submit worker, whose
        // memory and comptags this thread may not read (private_comp.h)
        __unsafe_unretained SwitchMetalTexture *x = gm20bAsTexture(t);
        if (x && x->_gm20bOk && gm20b::xrForm(x->_raw.format) != gm20b::XrForm::None && x->_raw.comptags)
            facts.compressed |= uint8_t(1u << c);
        gm20bRetain(self, t);
        gm20bRetain(self, resolve);
        if (x)
            declareGpuWrites(x);
        if (SwitchMetalTexture *r = gm20bAsTexture(resolve))
            declareGpuWrites(r);
        const bool standsIn = x && gm20bFormatTarget(x);
        const bool resolving = resolve && (gm20bResolvesStore(a.storeAction) || a.storeAction == MTLStoreActionUnknown);
        // a whole one-sample Depth32Float or Depth16Unorm draws as its colour twin (zeta_colour.h)
        const uint32_t depthColour = x && x->_gm20bOk && x->_raw.zeta && x->_raw.samples <= 1 && !a.level && !slice
                                         ? gm20b::depthAsColourFormat(x->_raw.format)
                                         : 0;
        if (const char *rule = gm20bColorTargetInvalid(a)) {
            gm20bPassInvalid(self, PredPassAttFormat, t.pixelFormat, c, rule);
        } else if (const char *part = gm20bColorPartInvalid(a)) {
            gm20bPassInvalid(self, PredPassAttLevel, a.level | slice << 8, resolve != nil, part);
        } else if (!x->_gm20bOk) {
            // no creator hands out a texture the driver holds no texels of (each answers nil)
            gm20bPassFailed(self, PredPassAttFormat, t.pixelFormat, c,
                            @"a colour attachment of a texture the driver holds no texels of");
        } else if (x->_raw.zeta && !depthColour) {
            gm20bPassFailed(self, PredPassAttFormat, t.pixelFormat, c,
                            @"a level or slice of a depth texture as a colour attachment: no form built");
        } else if (const char *missing = depthColour ? nullptr : gm20bColorTargetMissing(x, a.level, slice)) {
            gm20bPassFailed(self, PredPassAttFormat, t.pixelFormat, c, @(missing));
        } else if (const char *why = gm20bPlanarTargetRefusal(x, a)) {
            gm20bPassFailed(self, PredEncPlanarRT, t.pixelFormat, c | uint64_t(a.loadAction) << 8, @(why));
        } else if (resolving && !gm20bRawResolve(self, a, x, facts.color[c])) {
            gm20bPassFailed(self, PredPassAttLevel, a.level | slice << 8, 1,
                            @"a resolve with no form built: no resolve state for its format and samples, a one-sample "
                            @"one of a turned or stand-in target, or one into a turned texture");
        } else if (const char *unbound = gm20bColorPartMissing(x, a.level, slice, resolving)) {
            gm20bPassFailed(self, PredPassAttLevel, a.level | slice << 8, resolve != nil, @(unbound));
        } else {
            e->_formats[c] = depthColour             ? depthColour
                             : x->_raw.planarStandIn ? x->_raw.planarStandIn->format
                             : x->_raw.planar        ? gm20b::kPlanarStandInFormat
                             : standsIn              ? gm20b::formatStandIn(x->_raw.format)
                                                     : x->_raw.format;
            e->_count = c + 1;
            e->_samples = x->_raw.samples;
        }
    }
    const SwitchMetalPassDesc::Attachment &depth = pass.depth;
    const SwitchMetalPassDesc::Attachment &stencil = pass.stencil;
    facts.depth = gm20bZetaAttachment(pass);
    facts.depthSlice = depth.texture ? depth.slice : stencil.slice;
    facts.depthLoad = depth.loadAction;
    facts.stencilLoad = stencil.loadAction;
    facts.zeta[0] = {depth.texture,    depth.level,       depth.slice,
                     depth.loadAction, depth.storeAction, depth.resolveTexture != nil};
    facts.zeta[1] = {stencil.texture,    stencil.level,       stencil.slice,
                     stencil.loadAction, stencil.storeAction, stencil.resolveTexture != nil};
    e->_turn = passTurn(facts);
    const char *zetaInvalid = gm20bZetaAttachmentInvalid(pass);
    // every attachment of a format Metal renders, or depth/stencil of one Metal takes, moves through a turn copy state
    // (turn_copy.h, stencil_bits.h turnMovesZeta): a refusal is a state the driver's pack lacks
    if (const gm20b::RotatedRefusal turned = zetaInvalid ? gm20b::RotatedRefusal::None : rotatedPassRefusal(facts);
        turned != gm20b::RotatedRefusal::None)
        gm20bPassFailed(self, PredPassRotated, uint64_t(turned), 0, @(gm20b::rotatedRefusalText(turned)));
    if (depth.texture && gm20bResolvesStore(depth.storeAction) && depth.resolveTexture) {
        facts.depthResolve = depth.resolveTexture;
        facts.depthFilter = uint32_t(depth.depthResolveFilter);
        facts.depthResolveLevel = depth.resolveLevel;
        facts.depthResolveSlice = depth.resolveSlice;
        facts.zeta[0].store = gm20bKeptStore(depth.storeAction);
        [self retain:facts.depthResolve];
        if (SwitchMetalTexture *r = gm20bAsTexture(facts.depthResolve))
            declareGpuWrites(r);
    }
    if (stencil.texture && gm20bResolvesStore(stencil.storeAction) && stencil.resolveTexture) {
        facts.stencilResolve = stencil.resolveTexture;
        facts.stencilPick = gm20bStencilPick(pass);
        facts.stencilResolveLevel = stencil.resolveLevel;
        facts.stencilResolveSlice = stencil.resolveSlice;
        facts.zeta[1].store = gm20bKeptStore(stencil.storeAction);
        [self retain:facts.stencilResolve];
        if (SwitchMetalTexture *r = gm20bAsTexture(facts.stencilResolve))
            declareGpuWrites(r);
    }
    facts.clearDepth = depth.clearDepth;
    facts.clearStencil = stencil.clearStencil;
    facts.width = pass.renderTargetWidth;
    facts.height = pass.renderTargetHeight;
    if (depth.texture || stencil.texture) {
        [self retain:depth.texture];
        [self retain:stencil.texture];
        // a resolved aspect is multisampled, so its pass is never a turned plane's (one sample, gm20bPassShapeInvalid): no
        // turned stand-in of a separate pair is in place when a resolve reads it
        const bool separate = gm20bSeparateZeta(pass);
        const char *unbuilt = nullptr;
        const SwitchMetalZetaForm form =
            zetaInvalid || _encFailed ? SwitchMetalZetaForm::Raw : gm20bRawDepthStencil(pass, separate, &unbuilt);
        if (zetaInvalid) {
            gm20bPassInvalid(self, PredPassDepthStencil, depth.texture.pixelFormat, stencil.texture.pixelFormat,
                             zetaInvalid);
        } else if (_encFailed) {
            // failed already: nothing of the pass is encoded
        } else if (gm20bZetaResolvesIntoMemoryless(pass)) {
            gm20bPassFailed(self, PredPassDepthStencil, depth.texture.pixelFormat, stencil.texture.pixelFormat,
                            @"a depth or stencil resolve into a memoryless texture, which Apple's GPU fails",
                            MTLCommandBufferErrorInvalidResource);
        } else if (form == SwitchMetalZetaForm::Unbuilt) {
            gm20bPassFailed(self, PredPassDepthStencil, depth.texture.pixelFormat, stencil.texture.pixelFormat,
                            @(unbuilt));
        } else if (form == SwitchMetalZetaForm::Raw) {
            e->_zeta = separate ? gm20b::kZetaFormat
                       : gm20b::colourAsDepth(((SwitchMetalTexture *)facts.depth)->_raw)
                           ? gm20b::kColourAsDepthFormat
                           : ((SwitchMetalTexture *)facts.depth)->_raw.format;
            if (!e->_count)
                e->_samples = ((SwitchMetalTexture *)facts.depth)->_raw.samples;
            if (separate &&
                (e->_turn || ((SwitchMetalTexture *)depth.texture)->_raw.format == MTLPixelFormatDepth16Unorm)) {
                for (unsigned i = 0; i < (e->_turn ? 2u : 1u); ++i) {
                    SwitchMetalPass::Zeta &aspect = facts.zeta[i];
                    if (aspect.load != MTLLoadActionLoad)
                        continue;
                    __unsafe_unretained SwitchMetalTexture *t = (SwitchMetalTexture *)aspect.texture;
                    bool prepared;
                    if (!aspect.level && !aspect.slice) {
                        prepared = gRM->raw->sampleable(t->_raw);
                    } else {
                        gm20b::Texture selected;
                        if (aspect.level) {
                            __unsafe_unretained SwitchMetalTexture *owner = t->_levelsOwner ?: t;
                            gm20b::chainLevelImage(owner->_raw, t->_levelsBase + uint32_t(aspect.level), selected);
                            selected = gm20b::layersFrom(selected, t->_slicesBase + uint32_t(aspect.slice));
                        } else {
                            selected = gm20b::layersFrom(t->_raw, uint32_t(aspect.slice));
                        }
                        aspect.sourceTic =
                            gRM->raw->attachmentTic(t->_raw, selected, uint32_t(aspect.level), uint32_t(aspect.slice));
                        prepared = aspect.sourceTic != 0;
                    }
                    if (!prepared) {
                        _encFailed = true;
                        failCommandBuffer(self, @"no texture header for a depth/stencil load",
                                          MTLCommandBufferErrorOutOfMemory);
                        break;
                    }
                }
            }
        } else {
            // no creator hands out a texture of a depth/stencil format without its raw zeta
            gm20bPassFailed(self, PredPassDepthStencil, depth.texture.pixelFormat, stencil.texture.pixelFormat,
                            @"a depth/stencil attachment of a texture the driver holds no zeta of");
        }
    }
    e->_visibility = pass.visibilityResultBuffer;
    e->_visibilityAccumulate = pass.visibilityAccumulate;
    [self retain:e->_visibility];
    facts.layers = uint32_t(std::clamp<NSUInteger>(pass.renderTargetArrayLength, 1, 2048));
    // A device without rate maps draws such a pass at full rate, the map ignored, its command buffer completed (Metal's
    // iOS simulator GPU, which answers supportsRasterizationRateMapWithLayerCount: NO, given a pass carrying one)
    if (pass.rasterizationRateMap)
        SWITCH_REFUSE("gm20b", "pass.ratemap",
                      "a pass with a rasterization rate map: drawn at full rate, as Metal draws it on "
                      "a device without rate maps");
    if (pass.numCustomSamplePositions &&
        !passSamplePositions(d, pass.numCustomSamplePositions, e->_samples, facts.positions)) {
        skip(self, PredPassPositions, pass.numCustomSamplePositions, e->_samples,
             "sample positions past the pass's samples: drawn at the standard ones");
    }
    e->_renderAt = _plan.size();
    if (!_commandLog) {
        gm20bBeginKeptRender(self, e->_passAt);
    } else {
        Cmd m = cmd(OpRender);
        m.x = e->_passAt;
        [self record:m];
    }
    if (pass.hasCounters) {
        gm20bCounterMarks(self, e, d);
        gm20bPlaceCounterMarks(self, e, _encAt, true);
    }
    SWITCH_METAL_STAT(gm20b::countPass(pass.hasCounters ? gm20b::PassOpen::Counters
                                       : pass.fromPod   ? gm20b::PassOpen::Kept
                                                        : gm20b::PassOpen::Unkeyed));
    return (id<MTLRenderCommandEncoder>)e;
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
    _directIneligible = true;
    SwitchMetalBlitEncoder *e =
        (__bridge_transfer SwitchMetalBlitEncoder *)gm20bPoolNew([SwitchMetalBlitEncoder class]);
    beginEncoder(self, e);
    [self record:cmd(OpBlit)];
    return (id<MTLBlitCommandEncoder>)e;
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d
{
    SwitchMetalBlitEncoder *e = (SwitchMetalBlitEncoder *)[self blitCommandEncoder];
    gm20bCounterMarks(self, e, d);
    gm20bPlaceCounterMarks(self, e, _encAt, true);
    return (id<MTLBlitCommandEncoder>)e;
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
    _directIneligible = true;
    __unsafe_unretained SwitchMetalComputeEncoder *recycled = !_commandLog ? _recycledComputeEncoder : nil;
    SwitchMetalComputeEncoder *e = nil;
    if (recycled && recycled->_ended && !recycled->_label && !recycled->_traceId && recycled->_counterPending.empty()) {
        if (!gRetainCountIMP) {
            gRetainCountSel = sel_registerName("retainCount");
            gRetainCountIMP = (NSUInteger (*)(id, SEL))class_getMethodImplementation([NSObject class], gRetainCountSel);
        }
        if (gRetainCountIMP(recycled, gRetainCountSel) == 1) {
            gm20bResetComputeEncoder(recycled);
            e = recycled;
        }
    }
    if (!e) {
        e = (__bridge_transfer SwitchMetalComputeEncoder *)gm20bPoolNew(gSwitchMetalComputeEncoderClass);
        if (!_commandLog)
            _recycledComputeEncoder = e;
    }
    e->_type = type;
    beginEncoder(self, e);
    if (__builtin_expect(!_commandLog, 1)) {
        _predicates.computeEncoder(uint32_t(type));
        _plan.recordComputeBegin(uint32_t(type));
    } else {
        Cmd m = cmd(OpCompute);
        m.a = uint32_t(type);
        [self record:m];
    }
    return (id<MTLComputeCommandEncoder>)e;
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
    return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d
{
    SwitchMetalComputeEncoder *e =
        (SwitchMetalComputeEncoder *)[self computeCommandEncoderWithDispatchType:d.dispatchType];
    gm20bCounterMarks(self, e, d);
    gm20bPlaceCounterMarks(self, e, _encAt, true);
    return (id<MTLComputeCommandEncoder>)e;
}

@end
