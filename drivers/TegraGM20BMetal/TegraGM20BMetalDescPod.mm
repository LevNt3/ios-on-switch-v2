// SPDX-License-Identifier: MIT
// Self-verified POD readers for Apple Metal's internal descriptor classes (resolved from ivar type encodings and
// checked against Apple's official getters once at startup, with ObjC fallback if a class or layout differs).
#import "TegraGM20BMetalDescPod.h"
#import <objc/message.h>
#import <objc/runtime.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>
#include "objc_layout.h"

namespace {

template <typename T> inline T readPod(const uint8_t *base, ptrdiff_t at)
{
    T value;
    memcpy(&value, base + at, sizeof value);
    return value;
}

using gm20b::objc::fieldOffset;
using gm20b::objc::ivarOffset;
using gm20b::objc::privateFields;

struct BitField {
    uint8_t shift = 0;
    uint64_t mask = 0;

    uint64_t get(uint64_t word) const
    {
        return (word >> shift) & mask;
    }
};

// Discover a bitfield's (shift, mask) inside a 64-bit word by observing its bits for two distinct values.
template <typename ReadWord, typename SetVal>
bool probeBitField(ReadWord &&readWord, SetVal &&setVal, uint64_t v0, uint64_t v1, uint64_t widthMask, BitField &out)
{
    setVal(v0);
    const uint64_t w0 = readWord();
    setVal(v1);
    const uint64_t w1 = readWord();
    const uint64_t diff = w0 ^ w1;
    const uint64_t expectedDiff = (v0 ^ v1) & widthMask;
    if (!diff || !expectedDiff)
        return false;
    const int shift = __builtin_ctzll(diff) - __builtin_ctzll(expectedDiff);
    if (shift < 0 || shift >= 64)
        return false;
    if ((diff >> shift) != expectedDiff)
        return false;
    out = {uint8_t(shift), widthMask};
    if (out.get(w0) != v0 || out.get(w1) != v1)
        return false;
    setVal(v0);
    return out.get(readWord()) == v0;
}

NSUInteger objcRotation(__unsafe_unretained MTLTextureDescriptor *d)
{
    static const SEL sel = sel_registerName("rotation");
    static std::atomic<const void *> yesCls{nullptr}, noCls{nullptr};
    const void *cls = (__bridge const void *)object_getClass(d);
    if (cls == yesCls.load(std::memory_order_relaxed))
        return reinterpret_cast<NSUInteger (*)(id, SEL)>(objc_msgSend)(d, sel);
    if (cls == noCls.load(std::memory_order_relaxed))
        return 0;
    const bool has = [d respondsToSelector:sel];
    (has ? yesCls : noCls).store(cls, std::memory_order_relaxed);
    return has ? reinterpret_cast<NSUInteger (*)(id, SEL)>(objc_msgSend)(d, sel) : 0;
}

void readTexDescObjc(__unsafe_unretained MTLTextureDescriptor *d, SwitchMetalTexDesc &out)
{
    out = {};
    if (!d)
        return;
    out.shape.type = uint32_t(d.textureType);
    out.shape.format = uint32_t(d.pixelFormat);
    out.shape.storage = uint32_t(d.storageMode);
    out.shape.usage = d.usage;
    out.shape.width = d.width;
    out.shape.height = d.height;
    out.shape.depth = d.depth;
    out.shape.levels = d.mipmapLevelCount;
    out.shape.samples = d.sampleCount;
    out.shape.array = d.arrayLength;
    out.shape.rotation = objcRotation(d);
    out.resourceOptions = d.resourceOptions;
    out.compressionType = d.compressionType;
    out.swizzle = d.swizzle;
    out.cpuCacheMode = d.cpuCacheMode;
    out.hazardTrackingMode = d.hazardTrackingMode;
    out.allowGPUOptimizedContents = d.allowGPUOptimizedContents;
}

struct TexDescLayout {
    bool ok = false;
    bool hasRotation = false;
    bool hasCompressionType = false;
    Class cls = nil;
    ptrdiff_t textureTypeAt = 0, pixelFormatAt = 0, widthAt = 0, heightAt = 0, depthAt = 0, levelsAt = 0, samplesAt = 0,
              arrayAt = 0, rotationAt = 0, swizzleAt = 0, usageAt = 0, resourceOptionsAt = 0, allowOptAt = 0,
              compressionTypeAt = 0, cpuCacheModeAt = 0, storageModeAt = 0;
    uint8_t swizzleShift[4] = {0, 8, 16, 24};
};

void readTexDescFromPod(const TexDescLayout &l, __unsafe_unretained MTLTextureDescriptor *d, SwitchMetalTexDesc &out)
{
    const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
    out.shape.width = readPod<uint64_t>(base, l.widthAt);
    out.shape.height = readPod<uint64_t>(base, l.heightAt);
    out.shape.depth = readPod<uint64_t>(base, l.depthAt);
    out.shape.levels = readPod<uint64_t>(base, l.levelsAt);
    out.shape.samples = readPod<uint64_t>(base, l.samplesAt);
    out.shape.array = readPod<uint64_t>(base, l.arrayAt);
    out.shape.usage = readPod<uint64_t>(base, l.usageAt);
    out.shape.rotation = l.hasRotation ? readPod<uint64_t>(base, l.rotationAt) : 0;
    out.shape.format = uint32_t(readPod<uint64_t>(base, l.pixelFormatAt));
    out.shape.type = uint32_t(readPod<uint64_t>(base, l.textureTypeAt));
    out.shape.storage = uint32_t(readPod<uint64_t>(base, l.storageModeAt));
    out.shape.ownMemory = false;
    out.resourceOptions = MTLResourceOptions(readPod<uint64_t>(base, l.resourceOptionsAt));
    out.compressionType = l.hasCompressionType ? MTLTextureCompressionType(readPod<int64_t>(base, l.compressionTypeAt))
                                               : MTLTextureCompressionTypeLossless;
    const uint32_t sw = readPod<uint32_t>(base, l.swizzleAt);
    out.swizzle = {
        MTLTextureSwizzle((sw >> l.swizzleShift[0]) & 0xffu), MTLTextureSwizzle((sw >> l.swizzleShift[1]) & 0xffu),
        MTLTextureSwizzle((sw >> l.swizzleShift[2]) & 0xffu), MTLTextureSwizzle((sw >> l.swizzleShift[3]) & 0xffu)};
    out.cpuCacheMode = MTLCPUCacheMode(readPod<uint64_t>(base, l.cpuCacheModeAt));
    out.hazardTrackingMode = MTLHazardTrackingMode((out.resourceOptions & MTLResourceHazardTrackingModeMask) >>
                                                   MTLResourceHazardTrackingModeShift);
    out.allowGPUOptimizedContents = readPod<uint8_t>(base, l.allowOptAt) != 0;
}

TexDescLayout makeTexDescLayout()
{
    TexDescLayout l;
    @autoreleasepool {
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        l.cls = object_getClass(d);
        const size_t bytes = class_getInstanceSize(l.cls);
        std::vector<gm20b::objc::Field> f;
        ptrdiff_t base = 0;
        if (!privateFields(l.cls, bytes, f, base))
            return l;
        const bool required =
            fieldOffset(f, base, "textureType", 'Q', 8, l.textureTypeAt) &&
            fieldOffset(f, base, "pixelFormat", 'Q', 8, l.pixelFormatAt) &&
            fieldOffset(f, base, "width", 'Q', 8, l.widthAt) && fieldOffset(f, base, "height", 'Q', 8, l.heightAt) &&
            fieldOffset(f, base, "depth", 'Q', 8, l.depthAt) &&
            fieldOffset(f, base, "mipmapLevelCount", 'Q', 8, l.levelsAt) &&
            fieldOffset(f, base, "sampleCount", 'Q', 8, l.samplesAt) &&
            fieldOffset(f, base, "arrayLength", 'Q', 8, l.arrayAt) &&
            fieldOffset(f, base, "swizzle", 'I', 4, l.swizzleAt) && fieldOffset(f, base, "usage", 'Q', 8, l.usageAt) &&
            fieldOffset(f, base, "resourceOptions", 'Q', 8, l.resourceOptionsAt) &&
            fieldOffset(f, base, "allowGPUOptimizedContents", 'B', 1, l.allowOptAt) &&
            fieldOffset(f, base, "cpuCacheMode", 'Q', 8, l.cpuCacheModeAt) &&
            fieldOffset(f, base, "storageMode", 'Q', 8, l.storageModeAt);
        if (!required)
            return l;
        l.hasRotation = [d respondsToSelector:sel_registerName("rotation")] &&
                        fieldOffset(f, base, "rotation", 'Q', 8, l.rotationAt);
        if ([d respondsToSelector:sel_registerName("rotation")] && !l.hasRotation)
            return l;
        l.hasCompressionType = fieldOffset(f, base, "compressionType", 'q', 8, l.compressionTypeAt);
        if (!l.hasCompressionType)
            return l;

        // Discover swizzle byte order from a probe value with four distinct channel codes.
        d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleBlue, MTLTextureSwizzleZero,
                                                  MTLTextureSwizzleGreen);
        const uint32_t sw = readPod<uint32_t>(reinterpret_cast<const uint8_t *>((__bridge const void *)d), l.swizzleAt);
        const uint8_t wanted[4] = {uint8_t(MTLTextureSwizzleOne), uint8_t(MTLTextureSwizzleBlue),
                                   uint8_t(MTLTextureSwizzleZero), uint8_t(MTLTextureSwizzleGreen)};
        for (int ch = 0; ch < 4; ++ch) {
            bool found = false;
            for (int byte = 0; byte < 4; ++byte) {
                if (((sw >> (byte * 8)) & 0xffu) == wanted[ch]) {
                    l.swizzleShift[ch] = uint8_t(byte * 8);
                    found = true;
                    break;
                }
            }
            if (!found)
                return l;
        }

        // Verify three distinct states (default, property-mutated, resourceOptions-mutated) against ObjC getters.
        const auto matches = [&](MTLTextureDescriptor *probe) {
            SwitchMetalTexDesc pod{}, objc{};
            readTexDescFromPod(l, probe, pod);
            readTexDescObjc(probe, objc);
            return pod == objc;
        };
        if (!matches([MTLTextureDescriptor new]))
            return l;

        d.textureType = MTLTextureType2DArray;
        d.pixelFormat = MTLPixelFormatRGBA16Float;
        d.width = 321;
        d.height = 123;
        d.depth = 1;
        d.mipmapLevelCount = 5;
        d.sampleCount = 1;
        d.arrayLength = 7;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        d.storageMode = MTLStorageModePrivate;
        d.cpuCacheMode = MTLCPUCacheModeWriteCombined;
        d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
        d.allowGPUOptimizedContents = NO;
        d.compressionType = MTLTextureCompressionTypeLossy;
        if (l.hasRotation)
            reinterpret_cast<void (*)(id, SEL, NSUInteger)>(objc_msgSend)(d, sel_registerName("setRotation:"), 2);
        if (!matches(d))
            return l;

        d.resourceOptions =
            MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache | MTLResourceHazardTrackingModeTracked;
        d.allowGPUOptimizedContents = YES;
        d.swizzle = MTLTextureSwizzleChannelsDefault;
        if (l.hasRotation)
            reinterpret_cast<void (*)(id, SEL, NSUInteger)>(objc_msgSend)(d, sel_registerName("setRotation:"), 0);
        if (!matches(d))
            return l;

        l.ok = true;
    }
    return l;
}

const TexDescLayout &texDescLayout()
{
    static const TexDescLayout l = makeTexDescLayout();
    return l;
}

struct InternedTexDesc {
    SwitchMetalTexDesc desc;
    MTLTextureDescriptor *object = nil;
    bool used = false;
};

struct InternedTexDescCache {
    static constexpr size_t kSlots = 16;
    InternedTexDesc slots[kSlots];
    size_t next = 0;
};

MTLTextureDescriptor *makeDescriptorCopy(const SwitchMetalTexDesc &desc,
                                         __unsafe_unretained MTLTextureDescriptor *source, bool sourceMatchesDesc)
{
    if (source && sourceMatchesDesc)
        return [source copy];
    MTLTextureDescriptor *d = source ? [source copy] : [MTLTextureDescriptor new];
    d.textureType = MTLTextureType(desc.shape.type);
    d.pixelFormat = MTLPixelFormat(desc.shape.format);
    d.width = NSUInteger(desc.shape.width);
    d.height = NSUInteger(desc.shape.height);
    d.depth = NSUInteger(desc.shape.depth);
    d.mipmapLevelCount = NSUInteger(desc.shape.levels);
    d.sampleCount = NSUInteger(desc.shape.samples);
    d.arrayLength = NSUInteger(desc.shape.array);
    d.usage = MTLTextureUsage(desc.shape.usage);
    d.resourceOptions = desc.resourceOptions;
    d.storageMode = MTLStorageMode(desc.shape.storage);
    d.cpuCacheMode = desc.cpuCacheMode;
    d.hazardTrackingMode = desc.hazardTrackingMode;
    d.allowGPUOptimizedContents = desc.allowGPUOptimizedContents;
    d.compressionType = desc.compressionType;
    d.swizzle = desc.swizzle;
    static const SEL setRot = sel_registerName("setRotation:");
    if (desc.shape.rotation && [d respondsToSelector:setRot])
        reinterpret_cast<void (*)(id, SEL, NSUInteger)>(objc_msgSend)(d, setRot, NSUInteger(desc.shape.rotation));
    return d;
}

// ---- Render pipeline descriptor POD layout ----

struct PipelineDescLayout {
    bool ok = false;
    bool hasTextureWriteRounding = false;
    bool hasLinkedFunctionsPod = false;
    Class descriptor = nil;
    Class colorArray = nil;
    Class colorAttachment = nil;
    Class vertexDescriptor = nil;
    Class attrArray = nil;
    Class attr = nil;
    Class layoutArray = nil;
    Class layout = nil;
    Class linkedFunctions = nil;

    ptrdiff_t attachmentsAt = 0, depthFormatAt = 0, stencilFormatAt = 0;
    ptrdiff_t tessPartitionAt = 0, maxTessFactorAt = 0, tessScaleAt = 0, tessFormatAt = 0, tessIndexTypeAt = 0,
              tessStepAt = 0, tessWindingAt = 0;
    ptrdiff_t twrAt = 0, rasterSamplesAt = 0, miscHashAt = 0;
    ptrdiff_t labelAt = 0, vertexFuncAt = 0, fragmentFuncAt = 0, vertexDescAt = 0;
    ptrdiff_t maxAmpAt = 0, vertexLinkedAt = 0, fragmentLinkedAt = 0;

    ptrdiff_t colorSlotsAt = 0, colorPrivateAt = 0;
    ptrdiff_t vertexBufferArrayAt = 0, vertexAttrArrayAt = 0;
    ptrdiff_t attrSlotsAt = 0, attrFormatAt = 0, attrOffsetAt = 0, attrBufferAt = 0;
    ptrdiff_t layoutSlotsAt = 0, layoutStrideAt = 0, layoutStepAt = 0, layoutRateAt = 0;
    ptrdiff_t linkedFuncsAt = 0, linkedPrivFuncsAt = 0;

    uint64_t defaultLayoutStride = 0, defaultLayoutStep = 1, defaultLayoutRate = 1;

    BitField bfAlphaToCov, bfAlphaToOne, bfRasterEnabled, bfTopology;
    BitField bfColorFormat, bfColorWriteMask, bfColorBlending;
    BitField bfColorSrcRgb, bfColorDstRgb, bfColorOpRgb;
    BitField bfColorSrcAlpha, bfColorDstAlpha, bfColorOpAlpha;
};

bool readColorAttachmentPod(const PipelineDescLayout &l, const void *ptr, gm20b::ColorFields &out)
{
    if (!ptr) {
        out = {};
        return true;
    }
    if (object_getClass((__bridge id)ptr) != l.colorAttachment)
        return false;
    const uint64_t bits = readPod<uint64_t>(static_cast<const uint8_t *>(ptr), l.colorPrivateAt);
    const uint64_t fmt = l.bfColorFormat.get(bits);
    if (!fmt) {
        out = {};
        return true;
    }
    out = {fmt,
           l.bfColorWriteMask.get(bits),
           l.bfColorBlending.get(bits) ? 1u : 0u,
           l.bfColorSrcRgb.get(bits),
           l.bfColorDstRgb.get(bits),
           l.bfColorOpRgb.get(bits),
           l.bfColorSrcAlpha.get(bits),
           l.bfColorDstAlpha.get(bits),
           l.bfColorOpAlpha.get(bits)};
    return true;
}

bool readPipelineFromPod(const PipelineDescLayout &l, __unsafe_unretained MTLRenderPipelineDescriptor *d,
                         uint64_t patchType, SwitchMetalRenderPipelinePod &out)
{
    const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
    void *colorsPtr = readPod<void *>(base, l.attachmentsAt);
    if (!colorsPtr || object_getClass((__bridge id)colorsPtr) != l.colorArray)
        return false;
    out = {};
    out.label = (__bridge NSString *)readPod<void *>(base, l.labelAt);
    out.vertexFunction = (__bridge id<MTLFunction>)readPod<void *>(base, l.vertexFuncAt);
    out.fragmentFunction = (__bridge id<MTLFunction>)readPod<void *>(base, l.fragmentFuncAt);
    out.vertexLinkedFunctions = (__bridge MTLLinkedFunctions *)readPod<void *>(base, l.vertexLinkedAt);
    out.fragmentLinkedFunctions = (__bridge MTLLinkedFunctions *)readPod<void *>(base, l.fragmentLinkedAt);
    out.maxTessellationFactor = readPod<uint64_t>(base, l.maxTessFactorAt);

    const uint64_t misc = readPod<uint64_t>(base, l.miscHashAt);
    out.alphaToOne = l.bfAlphaToOne.get(misc) != 0;

    gm20b::PipelineFields &f = out.fields;
    f.samples = readPod<uint64_t>(base, l.rasterSamplesAt);
    f.topology = l.bfTopology.get(misc);
    f.depthFormat = readPod<uint64_t>(base, l.depthFormatAt);
    f.stencilFormat = readPod<uint64_t>(base, l.stencilFormatAt);
    f.rasterization = l.bfRasterEnabled.get(misc) ? 1u : 0u;
    f.amplification = readPod<uint32_t>(base, l.maxAmpAt);
    f.textureWriteRounding = l.hasTextureWriteRounding ? uint64_t(readPod<int64_t>(base, l.twrAt)) : 0;
    f.patchType = patchType;
    f.alphaToCoverage = l.bfAlphaToCov.get(misc) ? 1u : 0u;
    if (patchType) {
        f.tessellation = {readPod<uint64_t>(base, l.tessPartitionAt),     readPod<uint64_t>(base, l.tessFormatAt),
                          readPod<uint64_t>(base, l.tessStepAt),          readPod<uint64_t>(base, l.tessWindingAt),
                          readPod<uint64_t>(base, l.tessIndexTypeAt),     out.maxTessellationFactor,
                          readPod<uint8_t>(base, l.tessScaleAt) ? 1u : 0u};
    }

    const auto *slots = static_cast<const uint8_t *>(colorsPtr) + l.colorSlotsAt;
    for (unsigned c = 0; c < 8; ++c) {
        void *att = readPod<void *>(slots, ptrdiff_t(c * sizeof(void *)));
        if (!att)
            continue;
        if (!readColorAttachmentPod(l, att, f.color[c]))
            return false;
    }

    if (void *vdescPtr = readPod<void *>(base, l.vertexDescAt)) {
        if (object_getClass((__bridge id)vdescPtr) != l.vertexDescriptor)
            return false;
        const auto *vd = static_cast<const uint8_t *>(vdescPtr);
        void *attrArrPtr = readPod<void *>(vd, l.vertexAttrArrayAt);
        void *layoutArrPtr = readPod<void *>(vd, l.vertexBufferArrayAt);
        if (attrArrPtr) {
            if (object_getClass((__bridge id)attrArrPtr) != l.attrArray)
                return false;
            if (layoutArrPtr && object_getClass((__bridge id)layoutArrPtr) != l.layoutArray)
                return false;
            const auto *attrSlots = static_cast<const uint8_t *>(attrArrPtr) + l.attrSlotsAt;
            const auto *layoutSlots =
                layoutArrPtr ? static_cast<const uint8_t *>(layoutArrPtr) + l.layoutSlotsAt : nullptr;
            for (unsigned i = 0; i < 31; ++i) {
                void *aPtr = readPod<void *>(attrSlots, ptrdiff_t(i * sizeof(void *)));
                if (!aPtr)
                    continue;
                if (object_getClass((__bridge id)aPtr) != l.attr)
                    return false;
                const auto *ab = static_cast<const uint8_t *>(aPtr);
                const uint64_t fmt = readPod<uint64_t>(ab, l.attrFormatAt);
                if (fmt == MTLVertexFormatInvalid)
                    continue;
                const uint64_t offset = readPod<uint64_t>(ab, l.attrOffsetAt);
                const uint64_t bufIdx = readPod<uint64_t>(ab, l.attrBufferAt);
                const uint64_t layoutIdx = bufIdx < 31 ? bufIdx : 0;
                uint64_t stride = l.defaultLayoutStride;
                uint64_t step = l.defaultLayoutStep;
                uint64_t rate = l.defaultLayoutRate;
                if (layoutSlots) {
                    if (void *lPtr = readPod<void *>(layoutSlots, ptrdiff_t(layoutIdx * sizeof(void *)))) {
                        if (object_getClass((__bridge id)lPtr) != l.layout)
                            return false;
                        const auto *lb = static_cast<const uint8_t *>(lPtr);
                        stride = readPod<uint64_t>(lb, l.layoutStrideAt);
                        step = readPod<uint64_t>(lb, l.layoutStepAt);
                        rate = readPod<uint64_t>(lb, l.layoutRateAt);
                    }
                }
                f.attributes[i] = {fmt, offset, bufIdx, stride, step, rate};
            }
        }
    }
    out.valid = true;
    return true;
}

PipelineDescLayout makePipelineDescLayout()
{
    PipelineDescLayout l;
    @autoreleasepool {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        l.descriptor = object_getClass(d);
        const size_t dBytes = class_getInstanceSize(l.descriptor);
        std::vector<gm20b::objc::Field> df;
        ptrdiff_t dBase = 0;
        if (!privateFields(l.descriptor, dBytes, df, dBase, true))
            return l;

        const bool reqDesc = fieldOffset(df, dBase, "attachments", '@', 8, l.attachmentsAt) &&
                             fieldOffset(df, dBase, "depthAttachmentPixelFormat", 'Q', 8, l.depthFormatAt) &&
                             fieldOffset(df, dBase, "stencilAttachmentPixelFormat", 'Q', 8, l.stencilFormatAt) &&
                             fieldOffset(df, dBase, "tessellationPartitionMode", 'Q', 8, l.tessPartitionAt) &&
                             fieldOffset(df, dBase, "maxTessellationFactor", 'Q', 8, l.maxTessFactorAt) &&
                             fieldOffset(df, dBase, "tessellationFactorScaleEnabled", 'B', 1, l.tessScaleAt) &&
                             fieldOffset(df, dBase, "tessellationFactorFormat", 'Q', 8, l.tessFormatAt) &&
                             fieldOffset(df, dBase, "tessellationControlPointIndexType", 'Q', 8, l.tessIndexTypeAt) &&
                             fieldOffset(df, dBase, "tessellationFactorStepFunction", 'Q', 8, l.tessStepAt) &&
                             fieldOffset(df, dBase, "tessellationOutputWindingOrder", 'Q', 8, l.tessWindingAt) &&
                             fieldOffset(df, dBase, "rasterSampleCount", 'Q', 8, l.rasterSamplesAt) &&
                             fieldOffset(df, dBase, "miscHash", '[', 8, l.miscHashAt) &&
                             fieldOffset(df, dBase, "label", '@', 8, l.labelAt) &&
                             fieldOffset(df, dBase, "vertexFunction", '@', 8, l.vertexFuncAt) &&
                             fieldOffset(df, dBase, "fragmentFunction", '@', 8, l.fragmentFuncAt) &&
                             fieldOffset(df, dBase, "vertexDescriptor", '@', 8, l.vertexDescAt) &&
                             fieldOffset(df, dBase, "maxVertexAmplificationCount", 'I', 4, l.maxAmpAt) &&
                             fieldOffset(df, dBase, "vertexLinkedFunctions", '@', 8, l.vertexLinkedAt) &&
                             fieldOffset(df, dBase, "fragmentLinkedFunctions", '@', 8, l.fragmentLinkedAt);
        if (!reqDesc)
            return l;
        const bool hasTwrSel = [d respondsToSelector:sel_registerName("textureWriteRoundingMode")];
        l.hasTextureWriteRounding = hasTwrSel && fieldOffset(df, dBase, "textureWriteRoundingMode", 'q', 8, l.twrAt);
        if (hasTwrSel && !l.hasTextureWriteRounding)
            return l;

        // Probe miscHash bitfields via Apple's official setters.
        const auto *dPtr = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
        const auto readMisc = [&] {
            return readPod<uint64_t>(dPtr, l.miscHashAt);
        };
        if (!probeBitField(
                readMisc,
                [&](uint64_t v) {
                    d.alphaToCoverageEnabled = v != 0;
                },
                0, 1, 1, l.bfAlphaToCov) ||
            !probeBitField(
                readMisc,
                [&](uint64_t v) {
                    d.alphaToOneEnabled = v != 0;
                },
                0, 1, 1, l.bfAlphaToOne) ||
            !probeBitField(
                readMisc,
                [&](uint64_t v) {
                    d.rasterizationEnabled = v != 0;
                },
                0, 1, 1, l.bfRasterEnabled) ||
            !probeBitField(
                readMisc,
                [&](uint64_t v) {
                    d.inputPrimitiveTopology = MTLPrimitiveTopologyClass(v);
                },
                0, 3, 3, l.bfTopology))
            return l;
        d.rasterizationEnabled = YES;

        // Color attachments array & attachment bitfields.
        MTLRenderPipelineColorAttachmentDescriptorArray *colors = d.colorAttachments;
        if (!colors)
            return l;
        l.colorArray = object_getClass(colors);
        if (!ivarOffset(l.colorArray, "_descriptors", l.colorSlotsAt))
            return l;
        MTLRenderPipelineColorAttachmentDescriptor *att0 = colors[0];
        if (!att0)
            return l;
        void *slot0 = readPod<void *>(reinterpret_cast<const uint8_t *>((__bridge const void *)colors), l.colorSlotsAt);
        if (slot0 != (__bridge void *)att0)
            return l;
        l.colorAttachment = object_getClass(att0);
        Ivar attPriv = class_getInstanceVariable(l.colorAttachment, "_private");
        if (!attPriv)
            return l;
        l.colorPrivateAt = ivar_getOffset(attPriv);
        if (size_t(l.colorPrivateAt) + sizeof(uint64_t) > class_getInstanceSize(l.colorAttachment))
            return l;

        const auto *aPtr = reinterpret_cast<const uint8_t *>((__bridge const void *)att0);
        const auto readColor = [&] {
            return readPod<uint64_t>(aPtr, l.colorPrivateAt);
        };
        if (!probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.pixelFormat = MTLPixelFormat(v);
                },
                0, 555, (1ull << 22) - 1, l.bfColorFormat) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.writeMask = MTLColorWriteMask(v);
                },
                0, 0xf, 0xf, l.bfColorWriteMask) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.blendingEnabled = v != 0;
                },
                0, 1, 1, l.bfColorBlending) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.sourceRGBBlendFactor = MTLBlendFactor(v);
                },
                0, 17, 0x1f, l.bfColorSrcRgb) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.destinationRGBBlendFactor = MTLBlendFactor(v);
                },
                0, 17, 0x1f, l.bfColorDstRgb) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.rgbBlendOperation = MTLBlendOperation(v);
                },
                0, 4, 0x7, l.bfColorOpRgb) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.sourceAlphaBlendFactor = MTLBlendFactor(v);
                },
                0, 17, 0x1f, l.bfColorSrcAlpha) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.destinationAlphaBlendFactor = MTLBlendFactor(v);
                },
                0, 17, 0x1f, l.bfColorDstAlpha) ||
            !probeBitField(
                readColor,
                [&](uint64_t v) {
                    att0.alphaBlendOperation = MTLBlendOperation(v);
                },
                0, 4, 0x7, l.bfColorOpAlpha))
            return l;

        // Vertex descriptor, attributes and layouts.
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        l.vertexDescriptor = object_getClass(vd);
        if (!ivarOffset(l.vertexDescriptor, "_vertexBufferArray", l.vertexBufferArrayAt) ||
            !ivarOffset(l.vertexDescriptor, "_attributeArray", l.vertexAttrArrayAt))
            return l;
        MTLVertexAttributeDescriptorArray *attrs = vd.attributes;
        MTLVertexBufferLayoutDescriptorArray *layouts = vd.layouts;
        if (!attrs || !layouts)
            return l;
        l.attrArray = object_getClass(attrs);
        l.layoutArray = object_getClass(layouts);
        if (!ivarOffset(l.attrArray, "_descriptors", l.attrSlotsAt) ||
            !ivarOffset(l.layoutArray, "_descriptors", l.layoutSlotsAt))
            return l;
        MTLVertexAttributeDescriptor *a3 = attrs[3];
        MTLVertexBufferLayoutDescriptor *l5 = layouts[5];
        if (!a3 || !l5)
            return l;
        l.attr = object_getClass(a3);
        l.layout = object_getClass(l5);
        if (!ivarOffset(l.attr, "_vertexFormat", l.attrFormatAt) || !ivarOffset(l.attr, "_offset", l.attrOffsetAt) ||
            !ivarOffset(l.attr, "_bufferIndex", l.attrBufferAt) || !ivarOffset(l.layout, "_stride", l.layoutStrideAt) ||
            !ivarOffset(l.layout, "_stepFunction", l.layoutStepAt) ||
            !ivarOffset(l.layout, "_instanceStepRate", l.layoutRateAt))
            return l;
        l.defaultLayoutStride = l5.stride;
        l.defaultLayoutStep = l5.stepFunction;
        l.defaultLayoutRate = l5.stepRate;

        // Linked functions POD layout (optional; when absent, non-nil linkedFunctions fall back to ObjC).
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        if (lf) {
            Class lfCls = object_getClass(lf);
            std::vector<gm20b::objc::Field> lff;
            ptrdiff_t lfBase = 0;
            if (privateFields(lfCls, class_getInstanceSize(lfCls), lff, lfBase) &&
                fieldOffset(lff, lfBase, "functions", '@', 8, l.linkedFuncsAt) &&
                fieldOffset(lff, lfBase, "privateFunctions", '@', 8, l.linkedPrivFuncsAt)) {
                l.linkedFunctions = lfCls;
                l.hasLinkedFunctionsPod = true;
            }
        }

        // End-to-end round-trip verification against ObjC getters on a populated descriptor.
        MTLRenderPipelineDescriptor *probe = [MTLRenderPipelineDescriptor new];
        probe.label = @"probe";
        probe.rasterSampleCount = 4;
        probe.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        probe.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        probe.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        probe.rasterizationEnabled = NO;
        probe.maxVertexAmplificationCount = 2;
        probe.alphaToCoverageEnabled = YES;
        probe.alphaToOneEnabled = YES;
        probe.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
        probe.maxTessellationFactor = 32;
        probe.tessellationFactorScaleEnabled = YES;
        probe.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
        probe.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
        probe.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        probe.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
        MTLRenderPipelineColorAttachmentDescriptor *c2 = probe.colorAttachments[2];
        c2.pixelFormat = MTLPixelFormatBGRA8Unorm;
        c2.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
        c2.blendingEnabled = YES;
        c2.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        c2.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        c2.rgbBlendOperation = MTLBlendOperationReverseSubtract;
        c2.sourceAlphaBlendFactor = MTLBlendFactorOne;
        c2.destinationAlphaBlendFactor = MTLBlendFactorZero;
        c2.alphaBlendOperation = MTLBlendOperationMax;
        MTLVertexDescriptor *pvd = [MTLVertexDescriptor vertexDescriptor];
        pvd.attributes[4].format = MTLVertexFormatFloat3;
        pvd.attributes[4].offset = 12;
        pvd.attributes[4].bufferIndex = 2;
        pvd.layouts[2].stride = 32;
        pvd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        pvd.layouts[2].stepRate = 3;
        probe.vertexDescriptor = pvd;

        SwitchMetalRenderPipelinePod got;
        if (!readPipelineFromPod(l, probe, 1, got))
            return l;
        const gm20b::PipelineFields &gf = got.fields;
        const auto &gc = gf.color[2];
        const auto &ga = gf.attributes[4];
        if (![got.label isEqualToString:@"probe"] || !got.alphaToOne || got.maxTessellationFactor != 32 ||
            gf.samples != 4 || gf.topology != MTLPrimitiveTopologyClassTriangle ||
            gf.depthFormat != MTLPixelFormatDepth32Float || gf.stencilFormat != MTLPixelFormatStencil8 ||
            gf.rasterization != 0 || gf.amplification != 2 || gf.alphaToCoverage != 1 ||
            gf.tessellation.partition != MTLTessellationPartitionModeFractionalEven ||
            gf.tessellation.maxFactor != 32 || gf.tessellation.factorScale != 1 ||
            gf.tessellation.factorFormat != MTLTessellationFactorFormatHalf ||
            gf.tessellation.controlPointIndex != MTLTessellationControlPointIndexTypeUInt16 ||
            gf.tessellation.factorStep != MTLTessellationFactorStepFunctionPerPatch ||
            gf.tessellation.winding != MTLWindingCounterClockwise || gc.format != MTLPixelFormatBGRA8Unorm ||
            gc.writeMask != (MTLColorWriteMaskRed | MTLColorWriteMaskAlpha) || gc.blending != 1 ||
            gc.sourceRGB != MTLBlendFactorSourceAlpha || gc.destinationRGB != MTLBlendFactorOneMinusSourceAlpha ||
            gc.operationRGB != MTLBlendOperationReverseSubtract || gc.sourceAlpha != MTLBlendFactorOne ||
            gc.destinationAlpha != MTLBlendFactorZero || gc.operationAlpha != MTLBlendOperationMax ||
            gf.color[0].format != 0 || ga.format != MTLVertexFormatFloat3 || ga.offset != 12 || ga.buffer != 2 ||
            ga.stride != 32 || ga.step != MTLVertexStepFunctionPerInstance || ga.rate != 3 ||
            gf.attributes[0].format != 0)
            return l;

        l.ok = true;
    }
    return l;
}

const PipelineDescLayout &pipelineDescLayout()
{
    static const PipelineDescLayout l = makePipelineDescLayout();
    return l;
}

}  // namespace

void gm20bReadTexDesc(__unsafe_unretained MTLTextureDescriptor *d, SwitchMetalTexDesc &out)
{
    const TexDescLayout &l = texDescLayout();
    if (__builtin_expect(l.ok && d && object_getClass(d) == l.cls, 1)) {
        readTexDescFromPod(l, d, out);
        return;
    }
    readTexDescObjc(d, out);
}

MTLTextureDescriptor *gm20bInternTexDescriptor(const SwitchMetalTexDesc &desc,
                                               __unsafe_unretained MTLTextureDescriptor *source, bool sourceMatchesDesc)
{
    static thread_local InternedTexDescCache cache;
    for (const InternedTexDesc &entry : cache.slots)
        if (entry.used && entry.desc == desc)
            return entry.object;
    MTLTextureDescriptor *copy = makeDescriptorCopy(desc, source, sourceMatchesDesc);
    InternedTexDesc &slot = cache.slots[cache.next++ % InternedTexDescCache::kSlots];
    slot.desc = desc;
    slot.object = copy;
    slot.used = true;
    return copy;
}

bool gm20bReadRenderPipelinePod(__unsafe_unretained MTLRenderPipelineDescriptor *d, uint64_t patchType,
                                SwitchMetalRenderPipelinePod &out)
{
    const PipelineDescLayout &l = pipelineDescLayout();
    if (__builtin_expect(!l.ok || !d || object_getClass(d) != l.descriptor, 0))
        return false;
    return readPipelineFromPod(l, d, patchType, out);
}

bool gm20bReadRenderPipelineColorFormats(__unsafe_unretained MTLRenderPipelineDescriptor *d, uint32_t formats[8])
{
    const PipelineDescLayout &l = pipelineDescLayout();
    if (__builtin_expect(!l.ok || !d || object_getClass(d) != l.descriptor, 0))
        return false;
    const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
    void *colorsPtr = readPod<void *>(base, l.attachmentsAt);
    if (!colorsPtr || object_getClass((__bridge id)colorsPtr) != l.colorArray)
        return false;
    const auto *slots = static_cast<const uint8_t *>(colorsPtr) + l.colorSlotsAt;
    for (unsigned c = 0; c < 8; ++c) {
        void *att = readPod<void *>(slots, ptrdiff_t(c * sizeof(void *)));
        if (!att) {
            formats[c] = 0;
            continue;
        }
        if (object_getClass((__bridge id)att) != l.colorAttachment)
            return false;
        const uint64_t bits = readPod<uint64_t>(static_cast<const uint8_t *>(att), l.colorPrivateAt);
        formats[c] = uint32_t(l.bfColorFormat.get(bits));
    }
    return true;
}

bool gm20bReadLinkedFunctionsPod(__unsafe_unretained MTLRenderPipelineDescriptor *d,
                                 __unsafe_unretained NSArray *lists[4])
{
    const PipelineDescLayout &l = pipelineDescLayout();
    if (__builtin_expect(!l.ok || !d || object_getClass(d) != l.descriptor, 0))
        return false;
    const auto *base = reinterpret_cast<const uint8_t *>((__bridge const void *)d);
    void *vPtr = readPod<void *>(base, l.vertexLinkedAt);
    void *fPtr = readPod<void *>(base, l.fragmentLinkedAt);
    if (__builtin_expect(!vPtr && !fPtr, 1)) {
        lists[0] = lists[1] = lists[2] = lists[3] = nil;
        return true;
    }
    if (!l.hasLinkedFunctionsPod)
        return false;
    const auto readOne = [&](void *ptr, __unsafe_unretained NSArray *&a, __unsafe_unretained NSArray *&b) {
        if (!ptr) {
            a = b = nil;
            return true;
        }
        if (object_getClass((__bridge id)ptr) != l.linkedFunctions)
            return false;
        const auto *lb = static_cast<const uint8_t *>(ptr);
        a = (__bridge NSArray *)readPod<void *>(lb, l.linkedFuncsAt);
        b = (__bridge NSArray *)readPod<void *>(lb, l.linkedPrivFuncsAt);
        return true;
    };
    return readOne(vPtr, lists[0], lists[1]) && readOne(fPtr, lists[2], lists[3]);
}
