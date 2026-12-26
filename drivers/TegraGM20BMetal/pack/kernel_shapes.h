// SPDX-License-Identifier: MIT
// A corpus D line (the frontend journal's compute dispatch: a compute state and the threadgroup shape, memory, textures and
// samplers it was dispatched with) as the pack generator reads it: its function made from its library, its state's descriptor,
// its textures, each (16 + slot) x (8 + slot), and its compute_key.h key. The generator's direct records (directpack.mm) and
// the host check (harness/kernelcheck.mm) read lines alike.
// Libraries: lib=<path> under PROBE_LIB_ROOT (the crawl's root), lib=data:<SHA-256> as <PROBE_DATA_LIBS>/<SHA-256>.metallib.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "../compute_key.h"
#import "../TegraGM20BMetalPipelineKey.h"
#import "../TegraGM20BMetalRenderKey.h"

#ifndef GM20B_SEALED_LIBRARY_DEVICE_PROTOCOL
#define GM20B_SEALED_LIBRARY_DEVICE_PROTOCOL
@protocol GM20BSealedLibraryDevice <NSObject>
- (id<MTLLibrary>)newSealedLibraryWithURL:(NSURL *)url error:(NSError **)error;
@end
#endif

namespace probe {

struct Shape {
    uint32_t threads[3] = {};
    uint32_t edge[3] = {};
    uint8_t regionMode = gm20b::kComputeRegionNone;
    bool factsOnly = false;  // tg=0,0,0: populate PackComputeFacts without emitting a PackKernel
    std::string form;        // "f" or "d"
    uint64_t options = 0;
    uint32_t maxThreads = 0;
    bool multipleOfWidth = false;
    std::string function, library, constants;
    bool specialized = false;
    std::string threadgroupMemory;  // "<index>:<length>,..." (compute_key.h)
    uint32_t imageblock[2] = {};    // ib=<width>,<height>: the encoder's imageblock size
    std::vector<gm20b::BoundTexture> textures;
    std::vector<gm20b::BoundSampler> samplers;
    // its state's stage input: the line's " | in ..." segment (NativeMetal StageInText.h), as the runtime keys it; "" for
    // none
    std::string stageIn;
};

template <typename Each> void eachRegionShape(const Shape &original, Each each)
{
    for (uint8_t mask = 0; mask < 8; ++mask) {
        Shape shape = original;
        bool present = true;
        for (uint8_t axis = 0; axis < 3; ++axis)
            if (mask & (1u << axis)) {
                present &= original.edge[axis] != 0;
                shape.threads[axis] = original.edge[axis];
            }
        if (present)
            each(shape, mask);
    }
}

// smp=<slot>:<min>:<mag>:<mip>:<s>:<t>:<r>:<lodMin bits>:<lodMax bits>:<anisotropy>:<compare>:<border>:<normalized>:<average>,...
inline bool parseSamplers(const std::string &text, std::vector<gm20b::BoundSampler> &out, std::string &why)
{
    std::istringstream in(text);
    std::string one;
    while (std::getline(in, one, ',')) {
        gm20b::BoundSampler b = {};
        unsigned long long f[9];
        unsigned slot, lo, hi;
        int normalized, average;
        if (sscanf(one.c_str(), "%u:%llu:%llu:%llu:%llu:%llu:%llu:%x:%x:%llu:%llu:%llu:%d:%d", &slot, &f[0], &f[1],
                   &f[2], &f[3], &f[4], &f[5], &lo, &hi, &f[6], &f[7], &f[8], &normalized, &average) != 14) {
            why = "an smp= field it cannot read";
            return false;
        }
        b.slot = slot;
        b.minFilter = f[0];
        b.magFilter = f[1];
        b.mipFilter = f[2];
        b.sAddress = f[3];
        b.tAddress = f[4];
        b.rAddress = f[5];
        b.maxAnisotropy = f[6];
        b.compare = f[7];
        b.border = f[8];
        memcpy(&b.lodMin, &lo, 4);
        memcpy(&b.lodMax, &hi, 4);
        b.normalized = normalized;
        b.lodAverage = average;
        out.push_back(b);
    }
    return true;
}

inline MTLSamplerDescriptor *samplerDescriptor(const gm20b::BoundSampler &b)
{
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = MTLSamplerMinMagFilter(b.minFilter);
    d.magFilter = MTLSamplerMinMagFilter(b.magFilter);
    d.mipFilter = MTLSamplerMipFilter(b.mipFilter);
    d.sAddressMode = MTLSamplerAddressMode(b.sAddress);
    d.tAddressMode = MTLSamplerAddressMode(b.tAddress);
    d.rAddressMode = MTLSamplerAddressMode(b.rAddress);
    d.lodMinClamp = b.lodMin;
    d.lodMaxClamp = b.lodMax;
    d.maxAnisotropy = b.maxAnisotropy;
    d.compareFunction = MTLCompareFunction(b.compare);
    d.borderColor = MTLSamplerBorderColor(b.border);
    d.normalizedCoordinates = b.normalized;
    d.lodAverage = b.lodAverage;
    return d;
}

inline id<MTLSamplerState> sampler(id<MTLDevice> dev, const gm20b::BoundSampler &b)
{
    return [dev newSamplerStateWithDescriptor:samplerDescriptor(b)];
}

// The most levels a texture's chain holds (fx::kMaxLevels), each a level view a kernel record names
constexpr uint32_t kChainLevels = 15;

// tex=<slot>:<pixelFormat>:<textureType>:<levels>:<arrayLength>:<swizzle>[:xr2p],... (compute_key.h computeTextures)
inline bool parseTextures(const std::string &text, std::vector<gm20b::BoundTexture> &out, std::string &why)
{
    std::istringstream in(text);
    std::string one;
    while (std::getline(in, one, ',')) {
        gm20b::BoundTexture t = {};
        if (!gm20b::parseComputeTexture(one, t)) {
            why = "a tex= field it cannot read";
            return false;
        }
        const bool ok2D = t.textureType == MTLTextureType2D && t.arrayLength == 1;
        const bool ok2DArray = t.textureType == MTLTextureType2DArray && t.arrayLength >= 1 && t.arrayLength <= 2048;
        if (!ok2D && !ok2DArray) {
            why = "a texture of another type than a 2D or 2D array one";
            return false;
        }
        if (t.levels < 1 || t.levels > kChainLevels) {
            why = "a texture of more levels than a chain holds";
            return false;
        }
        out.push_back(t);
    }
    return true;
}

// The field `name`= of a D line's head, before its first " | "
inline bool field(const std::string &line, const char *name, std::string &out)
{
    const std::string tag = std::string(" ") + name + "=";
    const size_t at = line.find(tag);
    if (at == std::string::npos || at >= line.find(" | "))
        return false;
    const size_t from = at + tag.size();
    out = line.substr(from, line.find_first_of(" |", from) - from);
    return true;
}

// A D line's stage-in segment as its state's stage input descriptor; nil where it does not parse
inline MTLStageInputOutputDescriptor *stageInput(const std::string &segment)
{
    MTLStageInputOutputDescriptor *in = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    std::istringstream items(segment.substr(segment.find(" in ") + 4));
    std::string item;
    bool attributes = false, index = false;
    while (items >> item) {
        unsigned long i = 0, f[6] = {};
        if (sscanf(item.c_str(), "a%lu=%lu:%lu:%lu:%lu:%lu:%lu", &i, f, f + 1, f + 2, f + 3, f + 4, f + 5) == 7 &&
            i < 31 && f[2] < 31) {
            in.attributes[i].format = MTLAttributeFormat(f[0]);
            in.attributes[i].offset = f[1];
            in.attributes[i].bufferIndex = f[2];
            in.layouts[f[2]].stride = f[3] == UINT32_MAX ? MTLBufferLayoutStrideDynamic : f[3];
            in.layouts[f[2]].stepFunction = MTLStepFunction(f[4]);
            in.layouts[f[2]].stepRate = f[5];
            attributes = true;
        } else if (sscanf(item.c_str(), "i=%lu:%lu", f, f + 1) == 2) {
            in.indexType = MTLIndexType(f[0]);
            in.indexBufferIndex = f[1];
            index = true;
        } else {
            return nil;
        }
    }
    return attributes && index ? in : nil;
}

// A D line: "D ok=1 tg=x,y,z edge=a,b,c threads=t | form=... | k <name> lib=<library> [spec] <constants> | ..."; false where
// the driver dispatches no such shape (linked functions or an invalid local size)
inline bool parse(const std::string &line, Shape &s, std::string &why)
{
    uint32_t threadsForm;
    if (sscanf(line.c_str(), "D ok=1 tg=%u,%u,%u edge=%u,%u,%u threads=%u", &s.threads[0], &s.threads[1], &s.threads[2],
               &s.edge[0], &s.edge[1], &s.edge[2], &threadsForm) != 7) {
        why = "not a D line";
        return false;
    }
    if (threadsForm > 1) {
        why = "an invalid dispatch form";
        return false;
    }
    s.factsOnly =
        !s.threads[0] && !s.threads[1] && !s.threads[2] && !s.edge[0] && !s.edge[1] && !s.edge[2] && !threadsForm;
    if (!s.factsOnly) {
        for (uint32_t i = 0; i < 3; ++i) {
            if (!s.threads[i] || s.threads[i] > 1024 || s.edge[i] >= s.threads[i] || (!threadsForm && s.edge[i])) {
                why = "an invalid local size or edge";
                return false;
            }
            if (s.edge[i] != 0)
                s.regionMode = gm20b::kComputeRegionSplit;
        }
    }
    std::string text;
    field(line, "tgmem", s.threadgroupMemory);
    if (field(line, "ib", text)) {
        int used = 0;
        if (sscanf(text.c_str(), "%u,%u%n", &s.imageblock[0], &s.imageblock[1], &used) != 2 ||
            size_t(used) != text.size() || !s.imageblock[0] || !s.imageblock[1] || s.factsOnly) {
            why = "an ib= field it cannot read";
            return false;
        }
    }
    if ((field(line, "tex", text) && !parseTextures(text, s.textures, why)) ||
        (field(line, "smp", text) && !parseSamplers(text, s.samplers, why)))
        return false;
    if (s.factsOnly && (!s.threadgroupMemory.empty() || !s.textures.empty() || !s.samplers.empty())) {
        why = "a facts-only compute line cannot bind dispatch resources";
        return false;
    }
    const size_t state = line.find(" | form=");
    const size_t k = line.find(" | k ", state);
    if (state == std::string::npos || k == std::string::npos) {
        why = "no state";
        return false;
    }
    if (line.find(" | l ", k) != std::string::npos || line.find(" | p ", k) != std::string::npos) {
        why = "linked functions";
        return false;
    }
    std::istringstream head(line.substr(state + 3, k - state - 3));
    std::string item;
    while (head >> item) {
        if (item.rfind("form=", 0) == 0)
            s.form = item.substr(5);
        else if (item.rfind("opt=", 0) == 0)
            s.options = strtoull(item.c_str() + 4, nullptr, 10);
        else if (item.rfind("max=", 0) == 0)
            s.maxThreads = uint32_t(strtoul(item.c_str() + 4, nullptr, 10));
        else if (item.rfind("tgm=", 0) == 0)
            s.multipleOfWidth = item[4] == '1';
    }
    const size_t end = line.find(" | ", k + 5);
    if (const size_t in = line.find(" | in ", k); in != std::string::npos) {
        const size_t inEnd = line.find(" | ", in + 3);
        s.stageIn = line.substr(in, (inEnd == std::string::npos ? line.size() : inEnd) - in);
        if (s.form != "d" || !stageInput(s.stageIn)) {
            why = "a stage input it cannot read";
            return false;
        }
    }
    std::istringstream fn(line.substr(k + 5, (end == std::string::npos ? line.size() : end) - k - 5));
    fn >> s.function;
    while (fn >> item && item != "|") {
        if (item.rfind("lib=", 0) == 0)
            s.library = item.substr(4);
        else if (item == "spec")
            s.specialized = true;
        else
            s.constants += (s.constants.empty() ? "" : " ") + item;
    }
    return !s.function.empty() && !s.library.empty();
}

// "#<index>:<MTLDataType>:<hex bytes>" or "<name>:<MTLDataType>:<hex bytes>" (TegraGM20BMetalLibrary.mm constantsText)
inline MTLFunctionConstantValues *constantValues(const std::string &text)
{
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    std::istringstream in(text);
    std::string c;
    while (in >> c) {
        const size_t a = c.find(':'), b = c.find(':', a + 1);
        if (a == std::string::npos || b == std::string::npos)
            continue;
        const MTLDataType type = MTLDataType(strtoul(c.c_str() + a + 1, nullptr, 10));
        std::vector<uint8_t> bytes;
        for (size_t i = b + 1; i + 1 < c.size(); i += 2)
            bytes.push_back(uint8_t(strtoul(c.substr(i, 2).c_str(), nullptr, 16)));
        if (c[0] == '#')
            [values setConstantValue:bytes.data() type:type atIndex:strtoul(c.c_str() + 1, nullptr, 10)];
        else
            [values setConstantValue:bytes.data() type:type withName:@(c.substr(0, a).c_str())];
    }
    return values;
}

inline id<MTLLibrary> library(id<MTLDevice> dev, const std::string &name)
{
    static NSMutableDictionary<NSString *, id<MTLLibrary>> *loaded = [NSMutableDictionary dictionary];
    NSString *key = [NSString stringWithFormat:@"%p %s", (void *)dev, name.c_str()];
    if (!loaded[key]) {
        std::string path;
        if (name.rfind("data:", 0) == 0) {
            const char *dir = getenv("PROBE_DATA_LIBS");
            path = std::string(dir ? dir : ".") + "/" + name.substr(5) + ".metallib";
        } else {
            const char *root = getenv("PROBE_LIB_ROOT");
            path = std::string(root ? root : "") + name;
        }
        NSError *e = nil;
        NSURL *url = [NSURL fileURLWithPath:@(path.c_str())];
        if (id<MTLLibrary> l = [dev respondsToSelector:@selector(newSealedLibraryWithURL:error:)]
                                   ? [(id<GM20BSealedLibraryDevice>)dev newSealedLibraryWithURL:url error:&e]
                                   : [dev newLibraryWithURL:url error:&e])
            loaded[key] = l;
    }
    return loaded[key];
}

// The shape's function made from its library, and its AIR's hash; nil where the library holds no such function
inline id<MTLFunction> function(id<MTLDevice> dev, const Shape &s, gm20b::AirHash &air)
{
    id<MTLLibrary> lib = library(dev, s.library);
    NSError *e = nil;
    id<MTLFunction> f = !lib                                    ? nil
                        : s.specialized || !s.constants.empty() ? [lib newFunctionWithName:@(s.function.c_str())
                                                                            constantValues:constantValues(s.constants)
                                                                                     error:&e]
                                                                : [lib newFunctionWithName:@(s.function.c_str())];
    const void *bytes = nullptr;
    size_t length = 0;
    std::string entry;
    std::map<std::string, gm20b::AirHash> hashes;
    if (!f || !gm20b::functionLibrary(f, bytes, length, entry) ||
        !gm20b::metallibAirHashes(static_cast<const uint8_t *>(bytes), length, hashes) || !hashes.count(s.function))
        return nil;
    air = hashes[s.function];
    return f;
}

// The state's descriptor as its form makes it: "f" newComputePipelineStateWithFunction:'s defaults
inline MTLComputePipelineDescriptor *descriptor(const Shape &s, id<MTLFunction> f)
{
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    if (s.form == "d") {
        d.maxTotalThreadsPerThreadgroup = s.maxThreads;
        d.threadGroupSizeIsMultipleOfThreadExecutionWidth = s.multipleOfWidth;
        if (!s.stageIn.empty())
            d.stageInputDescriptor = stageInput(s.stageIn);
    }
    return d;
}

inline id<MTLComputePipelineState> state(id<MTLDevice> dev, const Shape &s, id<MTLFunction> f, std::string &why)
{
    NSError *e = nil;
    id<MTLComputePipelineState> made = s.form == "d"
                                           ? [dev newComputePipelineStateWithDescriptor:descriptor(s, f)
                                                                                options:MTLPipelineOption(s.options)
                                                                             reflection:nil
                                                                                  error:&e]
                                           : [dev newComputePipelineStateWithFunction:f
                                                                              options:MTLPipelineOption(s.options)
                                                                           reflection:nil
                                                                                error:&e];
    if (!made)
        why = e.localizedDescription.UTF8String ?: "refused";
    return made;
}

// The shape's textures, each of its tag size, (16 + slot) x (8 + slot), or as much wider as its levels need: read and
// written, but read only where swizzled (Metal makes no swizzled texture shaders write)
inline NSArray<MTLTextureDescriptor *> *textures(const std::vector<gm20b::BoundTexture> &bound)
{
    NSMutableArray<MTLTextureDescriptor *> *out = [NSMutableArray array];
    for (const gm20b::BoundTexture &b : bound) {
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(b.pixelFormat)
                                                               width:std::max(16 + b.slot, 1u << (b.levels - 1))
                                                              height:8 + b.slot
                                                           mipmapped:b.levels > 1];
        d.textureType = MTLTextureType(b.textureType);
        d.mipmapLevelCount = b.levels;
        d.arrayLength = b.arrayLength;
        d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzle(b.swizzle[0]), MTLTextureSwizzle(b.swizzle[1]),
                                                  MTLTextureSwizzle(b.swizzle[2]), MTLTextureSwizzle(b.swizzle[3]));
        const bool swizzled = b.swizzle[0] != MTLTextureSwizzleRed || b.swizzle[1] != MTLTextureSwizzleGreen ||
                              b.swizzle[2] != MTLTextureSwizzleBlue || b.swizzle[3] != MTLTextureSwizzleAlpha;
        d.usage = MTLTextureUsageShaderRead | (swizzled ? 0 : MTLTextureUsageShaderWrite);
        [out addObject:d];
    }
    return out;
}

// A shape's textures whose items state no address map (a frontend journal's line, written before keys stated them) with
// `formatMap`'s map of their format: the map the device sampled them with under every YCbCr matrix but P3, so the
// record is keyed and compiled as the device keys the dispatch (compute_key.h ":am")
inline void stateFormatMaps(Shape &s, uint8_t (*formatMap)(uint64_t))
{
    for (gm20b::BoundTexture &t : s.textures)
        if (!t.addressMap)
            t.addressMap = formatMap(t.pixelFormat);
}

inline std::string key(const Shape &s, const gm20b::AirHash &air)
{
    return gm20b::computeKey(air, gm20b::constantsText(constantValues(s.constants)) + s.stageIn, s.maxThreads,
                             s.multipleOfWidth, s.threads, s.threadgroupMemory,
                             gm20b::computeTextures(s.textures.data(), s.textures.size()),
                             gm20b::computeSamplers(s.samplers.data(), s.samplers.size()), s.regionMode,
                             gm20b::computeImageblock(s.imageblock));
}

}  // namespace probe
