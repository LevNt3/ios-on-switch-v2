// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalPassCache.h"
#import "TegraGM20BMetalPassAttachments.h"
#import "TegraGM20BMetalRotated.h"
#import "TegraGM20BMetalTargetViews.h"
#include <objc/runtime.h>
#include <algorithm>
#include <cstring>
#include <vector>
#include "attachment_target.h"
#include "format_standin.h"
#include "objc_layout.h"
#include "plain_rows.h"
#include "xr.h"
#include "xr_pools.h"

namespace {

constexpr size_t kAttachments = 10;  // 8 colour, depth, stencil

struct Layout {
    bool fastOk = false;
    bool fullPodOk = false;
    bool hasVisResultType = false;
    bool hasDepthResolveFilter = false;
    bool hasStencilResolveFilter = false;
    bool hasDefaultRasterSampleCount = false;
    Class descriptor = nil, array = nil, attachment[3] = {}, samples = nil, sample = nil;
    size_t descriptorBytes = 0, attachmentBytes[3] = {};
    ptrdiff_t attachmentsAt = 0, sampleBuffersAt = 0;
    ptrdiff_t visibilityAt = 0, rtWidthAt = 0, rtHeightAt = 0, rtArrayLenAt = 0, numSamplePosAt = 0, rateMapAt = 0,
              visResultTypeAt = 0, defaultRasterSampleCountAt = 0;
    ptrdiff_t slotAt[kAttachments] = {};
    ptrdiff_t textureAt[3] = {};
    ptrdiff_t levelAt[3] = {}, sliceAt[3] = {}, depthPlaneAt[3] = {}, loadActionAt[3] = {}, storeActionAt[3] = {},
              resolveTextureAt[3] = {}, resolveLevelAt[3] = {}, resolveSliceAt[3] = {}, resolveDepthPlaneAt[3] = {};
    ptrdiff_t clearColorAt = 0, clearDepthAt = 0, clearStencilAt = 0;
    ptrdiff_t depthResolveFilterAt = 0, stencilResolveFilterAt = 0;
    ptrdiff_t samplesAt = 0, sampleBufferAt = 0;
};

using gm20b::objc::fieldOffset;
using gm20b::objc::privateFields;

bool privateField(Class cls, const char *field, char kind, ptrdiff_t &at, size_t instance)
{
    std::vector<gm20b::objc::Field> fields;
    ptrdiff_t base = 0;
    if (!privateFields(cls, instance, fields, base))
        return false;
    const gm20b::objc::Field *f = gm20b::objc::field(fields, field, kind);
    if (!f)
        return false;
    at = base + ptrdiff_t(f->offset);
    return true;
}

bool ivarAt(Class cls, const char *name, ptrdiff_t &at)
{
    return gm20b::objc::ivarOffset(cls, name, at);
}

Layout makeLayout()
{
    Layout l;
    @autoreleasepool {
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        id kinds[3] = {d.colorAttachments[0], d.depthAttachment, d.stencilAttachment};
        id sample = d.sampleBufferAttachments[0];
        l.descriptor = object_getClass(d);
        l.descriptorBytes = class_getInstanceSize(l.descriptor);
        if (!privateField(l.descriptor, "attachments", '@', l.attachmentsAt, l.descriptorBytes) ||
            !privateField(l.descriptor, "sampleBufferAttachments", '@', l.sampleBuffersAt, l.descriptorBytes))
            return l;
        void *array = nullptr;
        memcpy(&array, reinterpret_cast<const uint8_t *>((__bridge const void *)d) + l.attachmentsAt, sizeof array);
        if (!array)
            return l;
        l.array = object_getClass((__bridge id)array);
        ptrdiff_t colors = 0;
        if (!ivarAt(l.array, "_color_descriptors", colors) || !ivarAt(l.array, "_depth_descriptor", l.slotAt[8]) ||
            !ivarAt(l.array, "_stencil_descriptor", l.slotAt[9]))
            return l;
        for (size_t c = 0; c < 8; c++)
            l.slotAt[c] = colors + ptrdiff_t(c * sizeof(void *));
        for (size_t k = 0; k < 3; k++) {
            void *slot = nullptr;
            memcpy(&slot, static_cast<const uint8_t *>(array) + l.slotAt[k ? 7 + k : 0], sizeof slot);
            if (slot != (__bridge void *)kinds[k])
                return l;
            l.attachment[k] = object_getClass(kinds[k]);
            l.attachmentBytes[k] = class_getInstanceSize(l.attachment[k]);
            if (!privateField(l.attachment[k], "texture", '@', l.textureAt[k], l.attachmentBytes[k]))
                return l;
        }
        void *samples = nullptr, *first = nullptr;
        memcpy(&samples, reinterpret_cast<const uint8_t *>((__bridge const void *)d) + l.sampleBuffersAt,
               sizeof samples);
        if (!samples)
            return l;
        l.samples = object_getClass((__bridge id)samples);
        l.sample = object_getClass(sample);
        if (!ivarAt(l.samples, "_sampleDescriptors", l.samplesAt) ||
            !privateField(l.sample, "sampleBuffer", '@', l.sampleBufferAt, class_getInstanceSize(l.sample)))
            return l;
        memcpy(&first, static_cast<const uint8_t *>(samples) + l.samplesAt, sizeof first);
        if (first != (__bridge void *)sample)
            return l;
        std::vector<gm20b::objc::Field> df;
        ptrdiff_t dBase = 0;
        bool fast = privateFields(l.descriptor, l.descriptorBytes, df, dBase) &&
                    fieldOffset(df, dBase, "visibilityResultBuffer", '@', sizeof(void *), l.visibilityAt) &&
                    fieldOffset(df, dBase, "renderTargetWidth", 'Q', sizeof(uint64_t), l.rtWidthAt) &&
                    fieldOffset(df, dBase, "renderTargetHeight", 'Q', sizeof(uint64_t), l.rtHeightAt) &&
                    fieldOffset(df, dBase, "renderTargetArrayLength", 'Q', sizeof(uint64_t), l.rtArrayLenAt) &&
                    fieldOffset(df, dBase, "numCustomSamplePositions", 'Q', sizeof(uint64_t), l.numSamplePosAt) &&
                    fieldOffset(df, dBase, "rasterizationRateMap", '@', sizeof(void *), l.rateMapAt);
        l.hasVisResultType = fieldOffset(df, dBase, "visibilityResultType", 'q', sizeof(int64_t), l.visResultTypeAt);
        l.hasDefaultRasterSampleCount =
            fieldOffset(df, dBase, "defaultRasterSampleCount", 'Q', sizeof(uint64_t), l.defaultRasterSampleCountAt);
        bool full = fast;
        for (size_t k = 0; k < 3 && fast; k++) {
            std::vector<gm20b::objc::Field> af;
            ptrdiff_t aBase = 0;
            fast = privateFields(l.attachment[k], l.attachmentBytes[k], af, aBase) &&
                   fieldOffset(af, aBase, "level", 'Q', sizeof(uint64_t), l.levelAt[k]) &&
                   fieldOffset(af, aBase, "slice", 'Q', sizeof(uint64_t), l.sliceAt[k]) &&
                   fieldOffset(af, aBase, "depthPlane", 'Q', sizeof(uint64_t), l.depthPlaneAt[k]) &&
                   fieldOffset(af, aBase, "loadAction", 'Q', sizeof(uint64_t), l.loadActionAt[k]) &&
                   fieldOffset(af, aBase, "storeAction", 'Q', sizeof(uint64_t), l.storeActionAt[k]) &&
                   fieldOffset(af, aBase, "resolveTexture", '@', sizeof(void *), l.resolveTextureAt[k]);
            if (fast && k == 0)
                fast = fieldOffset(af, aBase, "clearColor", '{', sizeof(MTLClearColor), l.clearColorAt);
            else if (fast && k == 1)
                fast = fieldOffset(af, aBase, "clearDepth", 'd', sizeof(double), l.clearDepthAt);
            else if (fast && k == 2)
                fast = fieldOffset(af, aBase, "clearStencil", 'I', sizeof(uint32_t), l.clearStencilAt);
            if (fast) {
                full = full && fieldOffset(af, aBase, "resolveLevel", 'Q', sizeof(uint64_t), l.resolveLevelAt[k]) &&
                       fieldOffset(af, aBase, "resolveSlice", 'Q', sizeof(uint64_t), l.resolveSliceAt[k]) &&
                       fieldOffset(af, aBase, "resolveDepthPlane", 'Q', sizeof(uint64_t), l.resolveDepthPlaneAt[k]);
                if (k == 1)
                    l.hasDepthResolveFilter =
                        fieldOffset(af, aBase, "depthResolveFilter", 'Q', sizeof(uint64_t), l.depthResolveFilterAt);
                else if (k == 2)
                    l.hasStencilResolveFilter =
                        fieldOffset(af, aBase, "stencilResolveFilter", 'Q', sizeof(uint64_t), l.stencilResolveFilterAt);
            }
        }
        l.fastOk = fast;
        l.fullPodOk = fast && full;
    }
    return l;
}

const Layout &layout()
{
    static const Layout l = makeLayout();
    return l;
}

template <typename T> T readPod(const uint8_t *base, ptrdiff_t at)
{
    T value;
    memcpy(&value, base + at, sizeof value);
    return value;
}

bool formatHasDepth(uint32_t fmt)
{
    return fmt == MTLPixelFormatDepth16Unorm || fmt == MTLPixelFormatDepth32Float ||
           fmt == MTLPixelFormatDepth32Float_Stencil8;
}

bool formatHasStencil(uint32_t fmt)
{
    return fmt == MTLPixelFormatStencil8 || fmt == MTLPixelFormatDepth32Float_Stencil8;
}

bool descriptorHasCounters(const Layout &l, const uint8_t *base, bool &valid)
{
    valid = true;
    void *samples = readPod<void *>(base, l.sampleBuffersAt);
    if (!samples)
        return false;
    if (object_getClass((__bridge id)samples) != l.samples) {
        valid = false;
        return false;
    }
    const auto *sbase = static_cast<const uint8_t *>(samples) + l.samplesAt;
    const uintptr_t any = readPod<uintptr_t>(sbase, 0) | readPod<uintptr_t>(sbase, sizeof(void *)) |
                          readPod<uintptr_t>(sbase, 2 * sizeof(void *)) | readPod<uintptr_t>(sbase, 3 * sizeof(void *));
    if (__builtin_expect(any == 0, 1))
        return false;
    for (size_t i = 0; i < 4; i++) {
        void *sample = readPod<void *>(sbase, ptrdiff_t(i * sizeof(void *)));
        if (!sample)
            continue;
        if (object_getClass((__bridge id)sample) != l.sample) {
            valid = false;
            return false;
        }
        if (readPod<void *>(static_cast<const uint8_t *>(sample), l.sampleBufferAt) != nullptr)
            return true;
    }
    return false;
}

void readAttachmentObjc(MTLRenderPassAttachmentDescriptor *a, SwitchMetalPassDesc::Attachment &out)
{
    out.texture = a.texture;
    out.level = a.level;
    out.slice = a.slice;
    out.depthPlane = a.depthPlane;
    out.loadAction = a.loadAction;
    out.storeAction = a.storeAction;
    out.resolveTexture = a.resolveTexture;
    out.resolveLevel = a.resolveLevel;
    out.resolveSlice = a.resolveSlice;
    out.resolveDepthPlane = a.resolveDepthPlane;
}

bool readAttachmentPod(const Layout &l, const uint8_t *att, size_t kind, SwitchMetalPassDesc::Attachment &out)
{
    if (!att)
        return true;
    if (object_getClass((__bridge id)(const void *)att) != l.attachment[kind])
        return false;
    out.texture = (__bridge id<MTLTexture>)readPod<void *>(att, l.textureAt[kind]);
    out.level = NSUInteger(readPod<uint64_t>(att, l.levelAt[kind]));
    out.slice = NSUInteger(readPod<uint64_t>(att, l.sliceAt[kind]));
    out.depthPlane = NSUInteger(readPod<uint64_t>(att, l.depthPlaneAt[kind]));
    out.loadAction = MTLLoadAction(readPod<uint64_t>(att, l.loadActionAt[kind]));
    out.storeAction = MTLStoreAction(readPod<uint64_t>(att, l.storeActionAt[kind]));
    out.resolveTexture = (__bridge id<MTLTexture>)readPod<void *>(att, l.resolveTextureAt[kind]);
    out.resolveLevel = NSUInteger(readPod<uint64_t>(att, l.resolveLevelAt[kind]));
    out.resolveSlice = NSUInteger(readPod<uint64_t>(att, l.resolveSliceAt[kind]));
    out.resolveDepthPlane = NSUInteger(readPod<uint64_t>(att, l.resolveDepthPlaneAt[kind]));
    if (kind == 0) {
        out.clearColor = readPod<MTLClearColor>(att, l.clearColorAt);
    } else if (kind == 1) {
        out.clearDepth = readPod<double>(att, l.clearDepthAt);
        out.depthResolveFilter =
            l.hasDepthResolveFilter
                ? MTLMultisampleDepthResolveFilter(readPod<uint64_t>(att, l.depthResolveFilterAt))
                : [(__bridge MTLRenderPassDepthAttachmentDescriptor *)(const void *)att depthResolveFilter];
    } else {
        out.clearStencil = readPod<uint32_t>(att, l.clearStencilAt);
        out.stencilResolveFilter =
            l.hasStencilResolveFilter
                ? MTLMultisampleStencilResolveFilter(readPod<uint64_t>(att, l.stencilResolveFilterAt))
                : [(__bridge MTLRenderPassStencilAttachmentDescriptor *)(const void *)att stencilResolveFilter];
    }
    return true;
}

bool passTextureSimple(__unsafe_unretained SwitchMetalTexture *x)
{
    uint8_t state = x->_passSimple.load(std::memory_order_relaxed);
    if (__builtin_expect(state != 0, 1))
        return state == 1;
    const gm20b::Texture &raw = x->_raw;
    const bool simple = x->_gm20bOk && raw.renderable && !raw.zeta && !raw.planar && !raw.ycbcr && raw.blockW <= 1 &&
                        raw.blockH <= 1 && raw.format != 263 && !raw.rotation && !raw.memoryless && raw.samples == 1 &&
                        !raw.sampled && !raw.standIn && !raw.xrPlanes && !raw.texelRows && !raw.planarStandIn &&
                        raw.nativePlane == ~0u && raw.type != gm20b::fx::kTexOneDBuffer &&
                        gm20b::xrForm(raw.format) == gm20b::XrForm::None && !x->_movableBytes &&
                        !gm20bFormatTarget(x) && !gm20b::plainRowsPooled(raw) && !gm20b::xrPlanesOverlap(raw);
    state = simple ? 1 : 2;
    x->_passSimple.store(state, std::memory_order_relaxed);
    return simple;
}

}  // namespace

bool gm20bPassReadFast(__unsafe_unretained SwitchMetalCommandBuffer *cb, __unsafe_unretained MTLRenderPassDescriptor *d,
                       __unsafe_unretained SwitchMetalRenderEncoder *e, SwitchMetalPass &facts, bool *directOkOut)
{
    const Layout &l = layout();
    if (!l.fastOk || !d || object_getClass(d) != l.descriptor)
        return false;
    const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
    if (readPod<void *>(base, l.rateMapAt) != nullptr || readPod<uint64_t>(base, l.numSamplePosAt) != 0 ||
        readPod<uint64_t>(base, l.rtArrayLenAt) > 1)
        return false;
    bool samplesValid = true;
    if (descriptorHasCounters(l, base, samplesValid) || !samplesValid)
        return false;
    const auto *array = static_cast<const uint8_t *>(readPod<void *>(base, l.attachmentsAt));
    if (!array || object_getClass((__bridge id)(const void *)array) != l.array)
        return false;
    void *visPtr = readPod<void *>(base, l.visibilityAt);
    if (visPtr && !gm20bAsBuffer((__bridge id)visPtr))
        return false;

    // Fast path for the common single plain color attachment pass (no other color slots, depth/stencil, or visibility).
    const auto *att0 = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[0]));
    if (__builtin_expect(att0 != nullptr && visPtr == nullptr, 1)) {
        const uintptr_t others = reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[1])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[2])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[3])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[4])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[5])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[6])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[7])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[8])) |
                                 reinterpret_cast<uintptr_t>(readPod<void *>(array, l.slotAt[9]));
        if (__builtin_expect(others == 0 && object_getClass((__bridge id)(const void *)att0) == l.attachment[0], 1)) {
            void *texPtr = readPod<void *>(att0, l.textureAt[0]);
            __unsafe_unretained SwitchMetalTexture *x = texPtr ? gm20bAsTexture((__bridge id)texPtr) : nil;
            if (__builtin_expect(x != nil && readPod<void *>(att0, l.resolveTextureAt[0]) == nullptr &&
                                     (readPod<uint64_t>(att0, l.levelAt[0]) | readPod<uint64_t>(att0, l.sliceAt[0]) |
                                      readPod<uint64_t>(att0, l.depthPlaneAt[0])) == 0 &&
                                     passTextureSimple(x),
                                 1)) {
                const MTLLoadAction load = MTLLoadAction(readPod<uint64_t>(att0, l.loadActionAt[0]));
                const MTLStoreAction store = MTLStoreAction(readPod<uint64_t>(att0, l.storeActionAt[0]));
                facts.color[0] = {
                    (id<MTLTexture>)x, 0, 0, load, store, readPod<MTLClearColor>(att0, l.clearColorAt), nil, 0, 0};
                for (unsigned c = 1; c < 8; c++) {
                    facts.color[c].texture = nil;
                    facts.color[c].resolve = nil;
                }
                facts.depth = nil;
                facts.depthSlice = 0;
                facts.depthLoad = MTLLoadActionClear;
                facts.stencilLoad = MTLLoadActionClear;
                facts.zetaAspects = 0;
                facts.zeta[0].texture = nil;
                facts.zeta[1].texture = nil;
                facts.depthResolve = nil;
                facts.depthFilter = 0;
                facts.stencilResolve = nil;
                facts.stencilPick = {};
                facts.depthResolveLevel = 0;
                facts.depthResolveSlice = 0;
                facts.stencilResolveLevel = 0;
                facts.stencilResolveSlice = 0;
                facts.clearDepth = 1.0;
                facts.clearStencil = 0;
                facts.width = NSUInteger(readPod<uint64_t>(base, l.rtWidthAt));
                facts.height = NSUInteger(readPod<uint64_t>(base, l.rtHeightAt));
                facts.layers = 1;
                facts.positions.count = 0;
                facts.compressed = 0;
                facts.colorMask = 1;
                facts.testsHiddenZeta = false;
                facts.shaderTestsDepth = false;
                facts.testsStencil = false;
                facts.xrPlaneBinds = false;
                facts.continues = false;
                gm20bRetainTexture(cb, x);
                if (x->_surface && !x->_gpuWrites.load(std::memory_order_relaxed))
                    declareGpuWrites(x);
                e->_visibility = nil;
                e->_visibilityAccumulate = false;
                e->_formats[0] = x->_raw.format;
                e->_count = 1;
                e->_zeta = 0;
                e->_samples = 1;
                e->_turn = 0;
                if (directOkOut)
                    *directOkOut = (store == MTLStoreActionStore || store == MTLStoreActionDontCare);
                return true;
            }
        }
    }

    facts.colorMask = 0;
    facts.compressed = 0;
    facts.depth = nil;
    facts.depthSlice = 0;
    facts.zeta[0].texture = nil;
    facts.zeta[1].texture = nil;
    facts.depthResolve = nil;
    facts.depthFilter = 0;
    facts.stencilResolve = nil;
    facts.stencilPick = {};
    facts.depthResolveLevel = 0;
    facts.depthResolveSlice = 0;
    facts.stencilResolveLevel = 0;
    facts.stencilResolveSlice = 0;
    facts.positions.count = 0;
    facts.testsHiddenZeta = false;
    facts.shaderTestsDepth = false;
    facts.testsStencil = false;
    facts.xrPlaneBinds = false;
    facts.continues = false;

    uint32_t formats[8] = {};
    uint32_t count = 0, zetaFmt = 0, colorSamples = 0;
    bool anyTurn = false;
    bool directOk = visPtr == nullptr;

    for (unsigned c = 0; c < 8; c++) {
        const auto *att = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[c]));
        if (!att) {
            facts.color[c].texture = nil;
            facts.color[c].resolve = nil;
            continue;
        }
        if (object_getClass((__bridge id)(const void *)att) != l.attachment[0])
            return false;
        void *texPtr = readPod<void *>(att, l.textureAt[0]);
        if (!texPtr) {
            facts.color[c].texture = nil;
            facts.color[c].resolve = nil;
            continue;
        }
        __unsafe_unretained SwitchMetalTexture *x = gm20bAsTexture((__bridge id)texPtr);
        if (!x)
            return false;
        if (readPod<void *>(att, l.resolveTextureAt[0]) != nullptr)
            return false;
        const uint64_t level = readPod<uint64_t>(att, l.levelAt[0]);
        if (readPod<uint64_t>(att, l.sliceAt[0]) || readPod<uint64_t>(att, l.depthPlaneAt[0]))
            return false;
        const gm20b::Texture &raw = x->_raw;
        if (!x->_gm20bOk || raw.zeta || raw.planar || raw.ycbcr || raw.blockW > 1 || raw.blockH > 1 ||
            raw.format == 263)
            return false;
        if (raw.rotation && (level || raw.samples > 1))
            return false;
        const bool standsIn = gm20bFormatTarget(x);
        bool wholeView = false;
        if (level) {
            gm20b::Texture part;
            if (raw.type != gm20b::fx::kTexTwoD || raw.samples > 1 || x->_viewPart || !raw.chain ||
                level >= raw.chain->layout.levels || level >= x->_descriptor.mipmapLevelCount ||
                !gm20bAttachmentPart(x, uint32_t(level), 0, part))
                return false;
        } else if (!(raw.renderable || raw.shadowTarget || standsIn)) {
            wholeView = gm20bWholeViewTarget(x);
            if (!wholeView)
                return false;
        }
        anyTurn |= raw.rotation != 0;
        if (colorSamples && raw.samples != colorSamples)
            return false;
        colorSamples = raw.samples;
        MTLLoadAction load = MTLLoadAction(readPod<uint64_t>(att, l.loadActionAt[0]));
        MTLStoreAction store = MTLStoreAction(readPod<uint64_t>(att, l.storeActionAt[0]));
        MTLClearColor clear = readPod<MTLClearColor>(att, l.clearColorAt);
        if (raw.memoryless) {
            if (load == MTLLoadActionLoad) {
                load = MTLLoadActionClear;
                clear = MTLClearColorMake(0, 0, 0, 0);
            }
            if (store == MTLStoreActionStore)
                store = MTLStoreActionDontCare;
            else if (store == MTLStoreActionStoreAndMultisampleResolve)
                store = MTLStoreActionMultisampleResolve;
        }
        if (directOkOut && directOk &&
            (level != 0 || raw.rotation != 0 || (store != MTLStoreActionStore && store != MTLStoreActionDontCare) ||
             raw.nativePlane != ~0u || raw.sampled || raw.standIn || raw.xrPlanes || raw.texelRows ||
             raw.planarStandIn || standsIn || wholeView || gm20b::plainRowsPooled(raw) || gm20b::xrPlanesOverlap(raw) ||
             raw.type == gm20b::fx::kTexOneDBuffer))
            directOk = false;
        facts.colorMask |= uint8_t(1u << c);
        facts.color[c] = {(id<MTLTexture>)x, NSUInteger(level), 0, load, store, clear, nil, 0, 0};
        if (gm20b::xrForm(raw.format) != gm20b::XrForm::None && raw.comptags)
            facts.compressed |= uint8_t(1u << c);
        formats[c] = raw.planarStandIn ? raw.planarStandIn->format
                     : standsIn        ? gm20b::formatStandIn(raw.format)
                                       : raw.format;
        count = c + 1;
    }

    const auto *dAtt = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[8]));
    const auto *sAtt = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[9]));
    if ((dAtt && object_getClass((__bridge id)(const void *)dAtt) != l.attachment[1]) ||
        (sAtt && object_getClass((__bridge id)(const void *)sAtt) != l.attachment[2]))
        return false;
    void *dTexPtr = dAtt ? readPod<void *>(dAtt, l.textureAt[1]) : nullptr;
    void *sTexPtr = sAtt ? readPod<void *>(sAtt, l.textureAt[2]) : nullptr;
    __unsafe_unretained SwitchMetalTexture *dx = dTexPtr ? gm20bAsTexture((__bridge id)dTexPtr) : nil;
    __unsafe_unretained SwitchMetalTexture *sx = sTexPtr ? gm20bAsTexture((__bridge id)sTexPtr) : nil;
    if ((dTexPtr && !dx) || (sTexPtr && !sx))
        return false;
    facts.zetaAspects = (dx ? 1u : 0u) | (sx ? 2u : 0u);
    MTLLoadAction dLoad = dAtt ? MTLLoadAction(readPod<uint64_t>(dAtt, l.loadActionAt[1])) : MTLLoadActionClear;
    MTLStoreAction dStore = dAtt ? MTLStoreAction(readPod<uint64_t>(dAtt, l.storeActionAt[1])) : MTLStoreActionDontCare;
    double clearDepth = dAtt ? readPod<double>(dAtt, l.clearDepthAt) : 1.0;
    MTLLoadAction sLoad = sAtt ? MTLLoadAction(readPod<uint64_t>(sAtt, l.loadActionAt[2])) : MTLLoadActionClear;
    MTLStoreAction sStore = sAtt ? MTLStoreAction(readPod<uint64_t>(sAtt, l.storeActionAt[2])) : MTLStoreActionDontCare;
    uint32_t clearStencil = sAtt ? readPod<uint32_t>(sAtt, l.clearStencilAt) : 0;

    if (dx || sx) {
        if ((dAtt && (readPod<void *>(dAtt, l.resolveTextureAt[1]) || readPod<uint64_t>(dAtt, l.levelAt[1]) ||
                      readPod<uint64_t>(dAtt, l.sliceAt[1]) || readPod<uint64_t>(dAtt, l.depthPlaneAt[1]))) ||
            (sAtt && (readPod<void *>(sAtt, l.resolveTextureAt[2]) || readPod<uint64_t>(sAtt, l.levelAt[2]) ||
                      readPod<uint64_t>(sAtt, l.sliceAt[2]) || readPod<uint64_t>(sAtt, l.depthPlaneAt[2]))))
            return false;
        if (dx && dStore == MTLStoreActionCustomSampleDepthStore)
            dStore = MTLStoreActionStore;
        if (dx && (!dx->_gm20bOk || !dx->_raw.zeta || dx->_raw.rotation || !formatHasDepth(dx->_raw.format)))
            return false;
        if (sx && (!sx->_gm20bOk || !sx->_raw.zeta || sx->_raw.rotation || !formatHasStencil(sx->_raw.format)))
            return false;
        if (dx && !sx && dx->_raw.format == MTLPixelFormatDepth32Float_Stencil8) {
            sx = dx;
            sLoad = MTLLoadActionLoad;
            sStore = MTLStoreActionStore;
        } else if (sx && !dx && sx->_raw.format == MTLPixelFormatDepth32Float_Stencil8) {
            dx = sx;
            dLoad = MTLLoadActionLoad;
            dStore = MTLStoreActionStore;
        }
        if (dx && sx && dx != sx)
            return false;
        __unsafe_unretained SwitchMetalTexture *zx = dx ? dx : sx;
        if (colorSamples && zx->_raw.samples != colorSamples)
            return false;
        if (zx->_raw.memoryless) {
            if (dx) {
                if (dLoad == MTLLoadActionLoad) {
                    dLoad = MTLLoadActionClear;
                    clearDepth = 0;
                }
                if (dStore == MTLStoreActionStore)
                    dStore = MTLStoreActionDontCare;
            }
            if (sx) {
                if (sLoad == MTLLoadActionLoad) {
                    sLoad = MTLLoadActionClear;
                    clearStencil = 0;
                }
                if (sStore == MTLStoreActionStore)
                    sStore = MTLStoreActionDontCare;
            }
        }
        if (directOkOut && directOk &&
            (zx->_raw.format == MTLPixelFormatDepth16Unorm ||
             (dx && dStore != MTLStoreActionStore && dStore != MTLStoreActionDontCare) ||
             (sx && sStore != MTLStoreActionStore && sStore != MTLStoreActionDontCare)))
            directOk = false;
        facts.depth = (id<MTLTexture>)zx;
        facts.zeta[0] = {(id<MTLTexture>)dx, 0, 0, dLoad, dStore, false, 0};
        facts.zeta[1] = {(id<MTLTexture>)sx, 0, 0, sLoad, sStore, false, 0};
        zetaFmt = zx->_raw.format;
        if (!colorSamples)
            colorSamples = zx->_raw.samples;
    } else if (!colorSamples && l.hasDefaultRasterSampleCount) {
        colorSamples = uint32_t(readPod<uint64_t>(base, l.defaultRasterSampleCountAt));
    }
    facts.depthLoad = dLoad;
    facts.stencilLoad = sLoad;
    facts.clearDepth = clearDepth;
    facts.clearStencil = clearStencil;
    facts.width = NSUInteger(readPod<uint64_t>(base, l.rtWidthAt));
    facts.height = NSUInteger(readPod<uint64_t>(base, l.rtHeightAt));
    facts.layers = 1;
    uint8_t turn = 0;
    if (anyTurn) {
        if (rotatedPassRefusal(facts) != gm20b::RotatedRefusal::None)
            return false;
        turn = passTurn(facts);
    }

    for (uint8_t mask = facts.colorMask; mask; mask &= uint8_t(mask - 1)) {
        __unsafe_unretained SwitchMetalTexture *x = (SwitchMetalTexture *)facts.color[__builtin_ctz(mask)].texture;
        gm20bRetainTexture(cb, x);
        if (x->_surface && !x->_gpuWrites.load(std::memory_order_relaxed))
            declareGpuWrites(x);
    }
    if (dx)
        gm20bRetainTexture(cb, dx);
    if (sx && sx != dx)
        gm20bRetainTexture(cb, sx);
    e->_visibility = (__bridge id<MTLBuffer>)visPtr;
    if (visPtr)
        gm20bRetain(cb, e->_visibility);
    e->_visibilityAccumulate = l.hasVisResultType && readPod<int64_t>(base, l.visResultTypeAt) != 0;
    for (uint32_t i = 0; i < count; ++i)
        e->_formats[i] = formats[i];
    e->_count = count;
    e->_zeta = zetaFmt;
    e->_samples = std::max(colorSamples, 1u);
    e->_turn = turn;
    if (directOkOut)
        *directOkOut = directOk && turn == 0;
    return true;
}

void gm20bPassReadDesc(__unsafe_unretained MTLRenderPassDescriptor *d, SwitchMetalPassDesc &out)
{
    out = {};
    if (!d)
        return;
    const Layout &l = layout();
    if (l.fullPodOk && object_getClass(d) == l.descriptor) {
        const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
        const auto *array = static_cast<const uint8_t *>(readPod<void *>(base, l.attachmentsAt));
        if (array && object_getClass((__bridge id)(const void *)array) == l.array) {
            bool ok = true;
            for (unsigned c = 0; c < 8 && ok; c++) {
                const auto *att = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[c]));
                ok = readAttachmentPod(l, att, 0, out.color[c]);
            }
            if (ok) {
                const auto *dAtt = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[8]));
                const auto *sAtt = static_cast<const uint8_t *>(readPod<void *>(array, l.slotAt[9]));
                if (!dAtt) {
                    out.depth.loadAction = MTLLoadActionClear;
                    out.depth.storeAction = MTLStoreActionDontCare;
                    out.depth.clearDepth = 1.0;
                } else {
                    ok = readAttachmentPod(l, dAtt, 1, out.depth);
                }
                if (ok) {
                    if (!sAtt) {
                        out.stencil.loadAction = MTLLoadActionClear;
                        out.stencil.storeAction = MTLStoreActionDontCare;
                        out.stencil.clearStencil = 0;
                    } else {
                        ok = readAttachmentPod(l, sAtt, 2, out.stencil);
                    }
                }
            }
            if (ok) {
                bool samplesValid = true;
                out.hasCounters = descriptorHasCounters(l, base, samplesValid) || !samplesValid;
                out.visibilityResultBuffer = (__bridge id<MTLBuffer>)readPod<void *>(base, l.visibilityAt);
                out.rasterizationRateMap = (__bridge id<MTLRasterizationRateMap>)readPod<void *>(base, l.rateMapAt);
                out.renderTargetWidth = NSUInteger(readPod<uint64_t>(base, l.rtWidthAt));
                out.renderTargetHeight = NSUInteger(readPod<uint64_t>(base, l.rtHeightAt));
                out.renderTargetArrayLength = NSUInteger(readPod<uint64_t>(base, l.rtArrayLenAt));
                out.numCustomSamplePositions = NSUInteger(readPod<uint64_t>(base, l.numSamplePosAt));
                out.defaultRasterSampleCount = l.hasDefaultRasterSampleCount
                                                   ? NSUInteger(readPod<uint64_t>(base, l.defaultRasterSampleCountAt))
                                                   : d.defaultRasterSampleCount;
                out.visibilityAccumulate = l.hasVisResultType
                                               ? (readPod<int64_t>(base, l.visResultTypeAt) != 0)
                                               : ([d respondsToSelector:@selector(visibilityResultType)] &&
                                                  [[(id)d valueForKey:@"visibilityResultType"] integerValue] != 0);
                out.fromPod = true;
                return;
            }
            out = {};
        }
    }

    for (unsigned c = 0; c < 8; c++) {
        MTLRenderPassColorAttachmentDescriptor *a = d.colorAttachments[c];
        readAttachmentObjc(a, out.color[c]);
        out.color[c].clearColor = a.clearColor;
    }
    MTLRenderPassDepthAttachmentDescriptor *depth = d.depthAttachment;
    readAttachmentObjc(depth, out.depth);
    out.depth.clearDepth = depth.clearDepth;
    out.depth.depthResolveFilter = depth.depthResolveFilter;
    MTLRenderPassStencilAttachmentDescriptor *stencil = d.stencilAttachment;
    readAttachmentObjc(stencil, out.stencil);
    out.stencil.clearStencil = stencil.clearStencil;
    out.stencil.stencilResolveFilter = stencil.stencilResolveFilter;
    out.visibilityResultBuffer = d.visibilityResultBuffer;
    out.rasterizationRateMap = d.rasterizationRateMap;
    out.renderTargetWidth = d.renderTargetWidth;
    out.renderTargetHeight = d.renderTargetHeight;
    out.renderTargetArrayLength = d.renderTargetArrayLength;
    out.defaultRasterSampleCount = d.defaultRasterSampleCount;
    out.numCustomSamplePositions = [d getSamplePositions:nullptr count:0];
    out.visibilityAccumulate = [d respondsToSelector:@selector(visibilityResultType)] &&
                               [[(id)d valueForKey:@"visibilityResultType"] integerValue] != 0;
    out.hasCounters = true;
    out.fromPod = false;
}
