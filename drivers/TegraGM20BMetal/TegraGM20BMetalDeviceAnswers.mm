// SPDX-License-Identifier: MIT
// The device's answers to Metal's capability and identity queries, which its class inherited from m2v's device class
// before: the per-kind table (device_answers.h) and the identity below, each equal to m2v's answer today
// (harness/selcover holds them so on the host), and the identity's GPU architecture, which m2v's device answers with no
// Apple GPU subtype.
#import "TegraGM20BMetalInternal.h"
#include <mach/vm_page_size.h>
#include <os/proc.h>
#include <algorithm>
#include "archive.h"
#include "device_answers.h"
#include "metal_formats.h"
#include "stage_textures.h"

namespace {

constexpr const gm20b::answers::Kind &kKind = gm20b::answers::kThisKind;

static_assert(gm20b::kStageTextures == gm20b::answers::thisKindCount("maxVertexTextures") &&
                  gm20b::kStageTextures == gm20b::answers::thisKindCount("maxFragmentTextures"),
              "the raw encoder keeps every texture slot the device answers a render stage binds (stage_textures.h)");

struct Answers {
    std::unordered_map<SEL, uint64_t> counts;
    std::unordered_map<SEL, std::vector<gm20b::answers::ArgRange>> args;
};

Answers &answers()
{
    static Answers *a = [] {
        auto *made = new Answers;
        // Extended-range 10-bit framebuffers are withheld from the render server (the frontend's installAnswers says why: the
        // display chain scans out 8-bit BGRX only, and backboardd would pick a 64-bit framebuffer it cannot show)
        const bool renderServer = strcmp(getprogname(), "backboardd") == 0;
        for (size_t i = 0; i < kKind.countCount; i++) {
            const gm20b::answers::Count &c = kKind.counts[i];
            made->counts[sel_registerName(c.selector)] =
                renderServer && !strcmp(c.selector, "supportsExtendedXR10Formats") ? 0 : c.value;
        }
        for (size_t i = 0; i < kKind.argCount; i++)
            made->args[sel_registerName(kKind.args[i].selector)].push_back(kKind.args[i]);
        return made;
    }();
    return *a;
}

NSUInteger countAnswer(id, SEL cmd)
{
    return NSUInteger(answers().counts.at(cmd));
}

BOOL flagAnswer(id, SEL cmd)
{
    return answers().counts.at(cmd) != 0;
}

NSUInteger countArgAnswer(id, SEL cmd, NSUInteger argument)
{
    return NSUInteger(deviceAnswer(cmd, argument));
}

BOOL flagArgAnswer(id, SEL cmd, NSUInteger argument)
{
    return deviceAnswer(cmd, argument) != 0;
}

}  // namespace

uint64_t deviceAnswer(SEL selector, uint64_t argument)
{
    const auto it = answers().args.find(selector);
    if (it == answers().args.end())
        return 0;
    for (const gm20b::answers::ArgRange &r : it->second)
        if (argument >= r.first && argument <= r.last)
            return r.value;
    return 0;
}

void installDeviceAnswers(Class cls)
{
    std::set<SEL> own;
    unsigned count = 0;
    Method *methods = class_copyMethodList(cls, &count);
    for (unsigned i = 0; i < count; i++)
        own.insert(method_getName(methods[i]));
    free(methods);
    for (size_t i = 0; i < kKind.countCount; i++) {
        const gm20b::answers::Count &c = kKind.counts[i];
        SEL sel = sel_registerName(c.selector);
        if (!own.count(sel))
            class_addMethod(cls, sel, c.flag ? (IMP)flagAnswer : (IMP)countAnswer, c.flag ? "B16@0:8" : "Q16@0:8");
    }
    for (size_t i = 0; i < kKind.argCount; i++) {
        const gm20b::answers::ArgRange &r = kKind.args[i];
        SEL sel = sel_registerName(r.selector);
        if (!own.count(sel))
            class_addMethod(cls, sel, r.flag ? (IMP)flagArgAnswer : (IMP)countArgAnswer,
                            r.flag ? "B24@0:8Q16" : "Q24@0:8Q16");
    }
}

@interface MTLArchitecture (Private)
- (instancetype)initWithCPUType:(int)type cpuSubtype:(int)subtype;
@end

struct SwitchTargetDeviceArchVersion {
    uint16_t major;
    uint8_t minor;
    uint8_t update;
};

@interface SwitchMetalDevice (Identity)
@end
@implementation SwitchMetalDevice (Identity)

- (MTLArchitecture *)architecture
{
    static MTLArchitecture *const architecture = [[MTLArchitecture alloc] initWithCPUType:int(gm20b::kAppleGpuCpuType)
                                                                               cpuSubtype:int(kKind.gpuSubtype)];
    return architecture;
}

- (id)targetDeviceArchitecture
{
    static id target = []() -> id {
        Class cls = NSClassFromString(@"MTLTargetDeviceArchitecture");
        if (!cls)
            return nil;
        id obj = [[cls alloc] init];
        if (!obj)
            return nil;
        ((void (*)(id, SEL, unsigned int))objc_msgSend)(obj, sel_registerName("setCpuType:"),
                                                        unsigned(gm20b::kAppleGpuCpuType));
        ((void (*)(id, SEL, unsigned int))objc_msgSend)(obj, sel_registerName("setSubType:"),
                                                        unsigned(kKind.gpuSubtype));
        const SwitchTargetDeviceArchVersion version = {0, 0, 0};
        ((void (*)(id, SEL, SwitchTargetDeviceArchVersion))objc_msgSend)(obj, sel_registerName("setVersion:"), version);
        ((void (*)(id, SEL, unsigned long long))objc_msgSend)(obj, sel_registerName("setDriverVersion:"), 0ull);
        return obj;
    }();
    return target;
}

// The identity's GPU name, its vendor, family and product names joined as -[_MTLDevice name] joins them. Frameworks key
// Apple's per-GPU data on it: CMImaging opens its per-GPU archives only for a name containing Apple, MPSCore's
// GetMPSDevice takes its tuning by the exact name within the families supportsFamily: answers.
- (NSString *)name
{
    static NSString *const name =
        [NSString stringWithFormat:@"%.*s %.*s %.*s", int(kKind.gpuVendor.size()), kKind.gpuVendor.data(),
                                   int(kKind.gpuFamily.size()), kKind.gpuFamily.data(), int(kKind.gpuProduct.size()),
                                   kKind.gpuProduct.data()];
    return name;
}

- (NSString *)vendorName
{
    return [[NSString alloc] initWithBytes:kKind.gpuVendor.data()
                                    length:kKind.gpuVendor.size()
                                  encoding:NSUTF8StringEncoding];
}

- (NSString *)familyName
{
    return [[NSString alloc] initWithBytes:kKind.gpuFamily.data()
                                    length:kKind.gpuFamily.size()
                                  encoding:NSUTF8StringEncoding];
}

- (NSString *)productName
{
    return [[NSString alloc] initWithBytes:kKind.gpuProduct.data()
                                    length:kKind.gpuProduct.size()
                                  encoding:NSUTF8StringEncoding];
}

// The kernel's largest buffer object: MPS and MPSGraph size their tiles and scratch from it
- (NSUInteger)maxBufferLength
{
    return NSUInteger(gRM->raw->kernelInfo().max_bo_bytes);
}

- (BOOL)hasUnifiedMemory
{
    return YES;
}

- (BOOL)isLowPower
{
    return NO;
}

- (BOOL)isRemovable
{
    return NO;
}

- (BOOL)isHeadless
{
    return NO;
}

// Unified memory: all of it shared, none dedicated (Core Image sizes its caches from these; clamped on iOS to the
// process working-set budget so jetsam-constrained daemons like iconservicesagent do not size caches to total RAM)
- (uint64_t)sharedMemorySize
{
#if TARGET_OS_IPHONE
    return [(id<MTLDevice>)self recommendedMaxWorkingSetSize];
#else
    return NSProcessInfo.processInfo.physicalMemory;
#endif
}

- (uint64_t)dedicatedMemorySize
{
    return 0;
}

// What the process holds and may still take, as m2v's device answers, within the memory there is: a process without a jetsam
// limit reads os_proc_available_memory() as about INT32_MAX MB
- (uint64_t)recommendedMaxWorkingSetSize
{
    const uint64_t physical = NSProcessInfo.processInfo.physicalMemory;
#if TARGET_OS_IPHONE
    return std::min<uint64_t>(uint64_t([(id<MTLDevice>)self currentAllocatedSize]) + os_proc_available_memory(),
                              physical);
#else
    return physical;
#endif
}

- (NSUInteger)minBufferNoCopyAlignmentBytes
{
    return NSUInteger(vm_page_size);
}

// MPS reads this private total unguarded: the public length
- (NSUInteger)maxComputeThreadgroupMemory
{
    return [(id<MTLDevice>)self maxThreadgroupMemoryLength];
}

- (MTLSize)maxThreadsPerThreadgroup
{
    return MTLSizeMake(1024, 1024, 64);
}

// The legacy feature sets of the families supportsFamily: answers (iOS GPU families 1 to 3, every version this OS defines):
// MPS's and Core Image's device checks still ask
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set
{
    const NSUInteger s = NSUInteger(set);
    return s <= 14 && s != 11;
}

// (SPI) A linear texture's row of `width` texels rounded up to the format's linear alignment: 0 for a format of blocks, which
// has no texel size. A format the driver lays out takes its own texel (RGB10A8_2P_XR10's is 8 bytes where Metal describes
// a plane of 2), any other Metal's.
- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)d
{
    const uint32_t format = uint32_t(d.pixelFormat);
    const gm20b::FormatInfo *f = gm20b::formatInfo(format);
    const uint32_t bytes = f ? (gm20b::blockCompressed(f) ? 0 : f->bpp) : gm20b::metal_formats::texelBytes(format);
    const uint64_t align = [(id<MTLDevice>)self minimumLinearTextureAlignmentForPixelFormat:d.pixelFormat];
    return NSUInteger(gm20b::metal_formats::linearRow(d.width, bytes, align));
}

// A texture buffer's start is a linear texture's: the pitch texture header's 32 bytes (IconRendering's textures over
// buffers)
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format
{
    return [(id<MTLDevice>)self minimumLinearTextureAlignmentForPixelFormat:format];
}

- (BOOL)supportsDynamicLibraries
{
    return NO;
}

// No rate maps (supportsRasterizationRateMapWithLayerCount: NO): nil, as Metal answers on a device without them
- (id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)d
{
    SWITCH_REFUSE("gm20b", "ratemap", "a rasterization rate map of %lu layers: none on this GPU, nil as Metal answers",
                  (unsigned long)d.layerCount);
    return nil;
}

// A pipeline library (RenderBox's default.pipelinelib, PencilKit's...) holds Apple GPUs' compiled pipelines, none for this one:
// refused as Metal refuses one without the device's file, and its caller makes its states from its metallib at once
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
    SWITCH_REFUSE("gm20b", "pipelinelibrary",
                  "pipeline library %s: none for this GPU (file not found, as Metal answers)",
                  path.lastPathComponent.UTF8String ?: "-");
    if (error)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                     code:MTLLibraryErrorFileNotFound
                                 userInfo:@{
                                     NSLocalizedDescriptionKey :
                                         @"a pipeline library holds Apple GPUs' pipelines, none for this device"
                                 }];
    return nil;
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)handler
{
    id<MTLDevice> device = (id<MTLDevice>)self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
        if (handler)
            handler(library, error);
    });
}

@end
