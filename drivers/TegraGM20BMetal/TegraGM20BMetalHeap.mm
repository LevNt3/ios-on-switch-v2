// SPDX-License-Identifier: MIT
// MTLHeaps as Metal has them (RenderBox's ResourceHeap: textures from heap newTextureWithDescriptor:, their room handed back
// by makeAliasable, occupancy read off usedSize, the heap made volatile when recycled). Every texture the driver keeps and
// every buffer is placed in the heap's arena (gm20b::Device::createArena), laid out as the device lays its kind out, so what
// the heap holds is its size, a job names it as one BO and a purged heap holds no pages. A texture the arena lays out none
// of (one with a stand-in, or of a shape it places none of) is the device's own, counted against the heap's size. A heap
// resource's purgeable state is its heap's.
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalMultisample.h"
#import "TegraGM20BMetalDecoded.h"
#import "TegraGM20BMetalFresh.h"

#include "cubic.h"
#include "decoded.h"
#include "format_standin.h"
#include "fx/fx_mip_probe.h"
#include "kernel_texture.h"
#include "srgb_pair.h"
#include "xr.h"
#include "ycbcr.h"
#include "zeta.h"

namespace {

bool arenaKind(MTLStorageMode mode, bool &blockLinear)
{
    blockLinear = mode == MTLStorageModePrivate;
    return blockLinear || mode == MTLStorageModeShared;
}

// The arena's pages, back if it was purged, before a command buffer reaches it (a placement brings them back under
// the device's lock: arena.cpp)
bool resident(SwitchMetalHeap *h)
{
    if (!h || !h->_arena)
        return true;
    const bool wasPurged = gRM->raw->arenaPurged(h->_arena - 1);
    if (gRM->raw->restoreArena(h->_arena - 1)) {
        if (wasPurged && h->_members && h->_members->hostVisible())
            h->_members->markCpuDirty();
        return true;
    }
    os_log_error(gm20bLog(), "SwitchMetal: a purged heap's pages were not made again (%llu bytes)",
                 (unsigned long long)h->_descriptor.size);
    return false;
}

bool matchingOptions(SwitchMetalHeap *h, MTLResourceOptions options)
{
    constexpr NSUInteger mask = MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask;
    return (options & mask) == (h->_resourceOptions & mask);
}

static inline bool heapTake(SwitchMetalHeap *h, uint64_t bytes)
{
    if (h->_used.fetch_add(bytes, std::memory_order_relaxed) + bytes +
            (h->_arena ? gRM->raw->arenaUsed(h->_arena - 1) : 0) <=
        h->_size)
        return true;
    h->_used.fetch_sub(bytes, std::memory_order_relaxed);
    return false;
}

static inline void applyDirectSwizzle(SwitchMetalTexture *t, MTLTextureSwizzleChannels s)
{
    t->_props.swizzle = s;
    t->_computeMetaReady.store(false, std::memory_order_relaxed);
    const uint8_t channels[4] = {uint8_t(s.red), uint8_t(s.green), uint8_t(s.blue), uint8_t(s.alpha)};
    if (t->_gm20bOk)
        gRM->raw->swizzle(t->_raw, channels);
}

id<MTLBuffer> makeArenaBuffer(SwitchMetalHeap *h, NSUInteger length, MTLResourceOptions options,
                              std::optional<uint64_t> offset = {})
{
    if (!matchingOptions(h, options))
        return nil;
    gm20b::Buffer raw{};
    if (!gRM->raw->arenaBuffer(h->_arena - 1, length, raw, offset))
        return nil;
    if (!offset &&
        h->_used.load(std::memory_order_relaxed) + gRM->raw->arenaUsed(h->_arena - 1) > h->_descriptor.size) {
        gRM->raw->destroyBuffer(raw);
        return nil;
    }
    raw.hostVisible = h->_descriptor.storageMode != MTLStorageModePrivate;
    if (raw.hostVisible) {
        gm20b::HostAccess access;
        if (!gRM->raw->hostAccess(raw, true, access) || !access.finish()) {
            gRM->raw->destroyBuffer(raw);
            return nil;
        }
        if (h->_members)
            h->_members->markCpuDirty();
    }
    SwitchMetalBuffer *b = [SwitchMetalBuffer new];
    b->_device = h->_device;
    b->_options = options;
    b->_raw = raw;
    b->_heap = h;
    b->_aliasable = offset.has_value();
    return (id<MTLBuffer>)b;
}

// X32_Stencil8: a Depth32Float_Stencil8 texture's memory read through its stencil, as gm20bNewTexture makes one
// The descriptor a heap's texture of `d` is laid out by: X32_Stencil8's combined format; a decoded format's stored one
// (decoded.h), laid out as a render target as gm20b::shapes::heldShape lays it out; else `d`
MTLTextureDescriptor *heldDescriptor(MTLTextureDescriptor *d)
{
    const gm20b::DecodedFormat *decoded = gm20b::decodedFormat(uint32_t(d.pixelFormat));
    if (d.pixelFormat != MTLPixelFormatX32_Stencil8 && !decoded)
        return d;
    MTLTextureDescriptor *held = [d copy];
    held.pixelFormat = decoded ? MTLPixelFormat(decoded->stored) : MTLPixelFormatDepth32Float_Stencil8;
    if (decoded)
        held.usage = d.usage | MTLTextureUsageRenderTarget;
    return held;
}

id<MTLTexture> makeArenaTexture(SwitchMetalHeap *h, MTLTextureDescriptor *d, const gm20b::TextureAsk &ask,
                                std::optional<uint64_t> offset = {})
{
    if (!matchingOptions(h, d.resourceOptions))
        return nil;
    if (MTLTextureDescriptor *held = heldDescriptor(d); held != d) {
        id<MTLTexture> made = makeArenaTexture(h, held, ask, offset);
        if (!gm20b::decodedFormat(uint32_t(d.pixelFormat)))
            return [made newTextureViewWithPixelFormat:d.pixelFormat];
        if (made)
            gm20bInitTextureDesc((SwitchMetalTexture *)made, d);
        return made && gm20bKeepDecodedBlocks((SwitchMetalTexture *)made) ? made : nil;
    }
    gm20b::Texture raw{};
    if (!gRM->raw->arenaTexture({h->_arena - 1, offset}, ask, raw))
        return nil;
    if (!offset &&
        h->_used.load(std::memory_order_relaxed) + gRM->raw->arenaUsed(h->_arena - 1) > h->_descriptor.size) {
        gRM->raw->destroyTexture(raw);
        return nil;
    }
    if (ask.kind == gm20b::TextureAsk::Plain && !keepExtendedRange(d, raw, false)) {
        os_log_error(gm20bLog(),
                     "SwitchMetal: %{public}s: no memory or texture header for a heap's %lux%lu format %lu texture's "
                     "stand-in: nil",
                     getprogname(), (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat);
        gRM->raw->destroyTexture(raw);
        return nil;
    }
    SwitchMetalTexture *t = gm20bNewTextureObject();
    t->_device = h->_device;
    gm20bInitTextureDesc(t, d);
    t->_kind = SwitchMetalTexturePool;
    t->_raw = raw;
    t->_gm20bOk = true;
    t->_heap = h;
    t->_aliasable.store(offset.has_value(), std::memory_order_release);
    if (h->_descriptor.storageMode != MTLStorageModePrivate && h->_members)
        h->_members->markCpuDirty();
    return swizzled((id<MTLTexture>)t, t->_props.swizzle);
}

}  // namespace

// The ask gm20bNewTexture (TegraGM20BMetalDevice.mm) makes `d` with, in its order of kinds; false: a texture the driver keeps
// none of, or one the arena's storage mode does not hold. An extended-range one is a one-level 2D texture's alone: the arena
// lays a stand-in out beside its codes for that one (Device::arenaTexture); an RG8Unorm_sRGB one none. `placed`: false for
// a size asked of one the device makes outside the arena, which every extended-range and RG8Unorm_sRGB shape it keeps is,
// with the stand-in a draw samples
static bool textureAskFromShape(gm20b::shapes::TextureShape s, bool blockLinear, gm20b::TextureAsk &ask, bool placed,
                                uint64_t *bytesOut = nullptr, uint64_t *alignOut = nullptr)
{
    // a decoded format's shape is judged as asked, before it is laid out as its stored format's
    const gm20b::DecodedFormat *const decoded = gm20b::decodedFormat(s.format);
    if (decoded && (gm20b::shapes::metalRefusal(s) || gm20b::shapes::identityRefusal(s, gm20b::answers::kThisKind)))
        return false;
    if (decoded) {
        s.format = decoded->stored;
        s.usage |= MTLTextureUsageRenderTarget;
    } else if (s.format == uint32_t(MTLPixelFormatX32_Stencil8)) {
        s.format = uint32_t(MTLPixelFormatDepth32Float_Stencil8);
    }
    bool tiled;
    const bool standIn = gm20b::xrConversionOf(s.format) || gm20b::srgbPair(s.format);
    if (!arenaKind(MTLStorageMode(s.storage), tiled) || tiled != blockLinear ||
        (placed && gm20b::xrSampled(s.format) && !gm20b::shapes::gm20bShape(s)) ||
        (placed && gm20b::srgbPair(s.format)))
        return false;
    ask = {};
    ask.width = uint32_t(s.width);
    ask.height = uint32_t(s.height);
    ask.format = s.format;
    gm20b::shapes::TextureShape plain = s;
    plain.ownMemory = !placed;
    const SwitchMetalStoredSamples stored = gm20b::shapes::storedSamples(s);
    const uint32_t array = gm20b::shapes::arrayType(s);
    if (gm20b::shapes::chainShape(s)) {
        ask.kind = gm20b::TextureAsk::Mips;
        ask.levels = uint32_t(s.levels);
        ask.storeViews = gm20b::kernelMayStore(s.usage);
    } else if (gm20b::shapes::blockShape(s)) {
        ask.kind = gm20b::TextureAsk::Block;
        ask.levels = uint32_t(std::max<uint64_t>(s.levels, 1));
        ask.layers = gm20b::textureLayers(s.type, uint32_t(std::min<uint64_t>(s.array, 2048)));
        ask.depth = uint32_t(std::max<uint64_t>(s.depth, 1));
        ask.type = gm20b::shapes::headerType(s.type);
    } else if (gm20b::shapes::lineShape(s)) {
        ask.kind = gm20b::TextureAsk::Line;
    } else if (stored != SwitchMetalStoredSamples::None) {
        ask.kind = stored == SwitchMetalStoredSamples::Zeta ? gm20b::TextureAsk::Zeta : gm20b::TextureAsk::Multisample;
        ask.samples = uint32_t(s.samples);
        ask.sampled = (s.usage & MTLTextureUsageShaderRead) != 0;
    } else if (gm20b::shapes::volumeShape(s)) {
        ask.kind = gm20b::TextureAsk::Volume;
        ask.depth = uint32_t(s.depth);
        ask.view2d = gm20b::shapes::volumeView2d(s);
        ask.levels = uint32_t(std::max<uint64_t>(s.levels, 1));
    } else if (array) {
        const bool cube = array == gm20b::fx::kTexCube || array == gm20b::fx::kTexCubeArray;
        ask.kind = gm20b::TextureAsk::Array;
        ask.type = uint8_t(array);
        ask.layers = uint32_t(std::max<uint64_t>(s.array, 1) * (cube ? 6 : 1));
        ask.levels = uint32_t(std::max<uint64_t>(s.levels, 1));
    } else if (gm20b::shapes::zetaShape(s)) {
        ask.kind = gm20b::TextureAsk::Zeta;
        ask.sampled = s.usage == MTLTextureUsageUnknown || (s.usage & MTLTextureUsageShaderRead);
        ask.type = gm20b::shapes::headerType(s.type);
        ask.layers = gm20b::textureLayers(s.type, uint32_t(std::min<uint64_t>(s.array, 2048)));
        ask.levels = uint32_t(std::max<uint64_t>(s.levels, 1));
    } else if (gm20b::shapes::gm20bShape(plain)) {
        ask.tiled = blockLinear || gm20b::blockCompressed(gm20b::formatInfo(ask.format));
    } else {
        return false;
    }
    ask.standIn = standIn && (s.usage == MTLTextureUsageUnknown || (s.usage & MTLTextureUsageShaderRead)) &&
                  (!placed || ask.kind == gm20b::TextureAsk::Plain);
    uint64_t bytes = 0, align = 0;
    if (!gm20b::Device::footprint(ask, bytes, align))
        return false;
    if (bytesOut)
        *bytesOut = bytes;
    if (alignOut)
        *alignOut = align;
    return true;
}

static bool textureAsk(MTLTextureDescriptor *d, bool blockLinear, gm20b::TextureAsk &ask, bool placed,
                       uint64_t *bytesOut = nullptr, uint64_t *alignOut = nullptr)
{
    return textureAskFromShape(textureShape(d), blockLinear, ask, placed, bytesOut, alignOut);
}

bool heapTextureAsk(MTLTextureDescriptor *d, bool blockLinear, gm20b::TextureAsk &ask)
{
    return textureAsk(d, blockLinear, ask, true);
}

// The alignment Metal's heap query answers, with 0 bytes, for a texture it makes none of (m2v texture/heap.rs
// no_texture_alignment, measured on an M4 Max)
static uint64_t noTextureAlignment(const gm20b::shapes::TextureShape &s)
{
    if (gm20b::isYcbcrFormat(s.format))
        return s.type == gm20b::kType2DArray ? 128 : 16;
    if (gm20b::twoPlaneXr(s.format))
        return 16;
    switch (s.type) {
    case gm20b::kType1D:
    case gm20b::kType2D:
    case gm20b::kType2DMultisample:
        return 128;
    case 9:  // MTLTextureTypeTextureBuffer
        return 16;
    default:
        return 16 << 10;
    }
}

static uint32_t privateCompressedKindFromShape(const gm20b::shapes::TextureShape &s)
{
    const gm20b::FormatInfo *f = gm20b::formatInfo(s.format);
    gm20b::PrivateTextureFacts facts;
    facts.privateStorage = s.storage == uint32_t(MTLStorageModePrivate);
    facts.levels = uint32_t(s.levels);
    facts.samples = uint32_t(std::max<uint64_t>(s.samples, 1));
    facts.shape = s.type == uint32_t(MTLTextureType2D)              ? gm20b::PrivateShape2D::Plain
                  : s.type == uint32_t(MTLTextureType2DArray)       ? gm20b::PrivateShape2D::Array
                  : s.type == uint32_t(MTLTextureType2DMultisample) ? gm20b::PrivateShape2D::Multisample
                                                                    : gm20b::PrivateShape2D::Other;
    constexpr uint64_t kCompressibleUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                                            MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    const bool writable = s.usage == MTLTextureUsageUnknown ||
                          (s.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0;
    facts.compressibleUsage = writable && !(s.usage & ~kCompressibleUsage);
    facts.plainColour = f && f->rt && !gm20b::blockCompressed(f) && gm20b::xrForm(s.format) == gm20b::XrForm::None;
    facts.zeta = gm20b::zetaFormatIndex(s.format) < gm20b::kZetaFormats ? s.format : 0;
    const bool cube = s.type == uint32_t(MTLTextureTypeCube) || s.type == uint32_t(MTLTextureTypeCubeArray);
    facts.layers = uint32_t(std::max<uint64_t>(s.array, 1)) * (cube ? 6 : 1);
    facts.bpp = f ? f->bpp : 0;
    facts.compression = (gRM->raw->kernelInfo().flags & TegraGM20BInfoCompression) != 0;
    return gm20b::privateCompressedKind(facts);
}

namespace {

// What a private heap's texture of a shape is made with: each answer is the descriptor's and the probes' alone, so a
// thread keeps those of the shapes it asked last and skips layout, header building, descriptor copies and refusal checks.
struct HeapRecipe {
    gm20b::shapes::TextureShape shape;
    MTLResourceOptions resourceOptions = 0;
    MTLTextureCompressionType compressionType = MTLTextureCompressionTypeLossless;
    bool allowOptimized = true;
    gm20b::TextureAsk ask;
    gm20b::Device::PreparedHeapTexture prepared;
    MTLTextureDescriptor *descriptor = nil;  // immutable identity-swizzle copy, retained on hit
    SwitchMetalComputeTexMeta computeMeta;
    uint64_t bytes = 0;
    uint64_t shapeHash = 0;
    uint32_t kind = 0;  // its compressed kind; 0: not a texture the heap makes compressed
    uint8_t bindSpecial = 0;
    uint8_t admitSimple = 0;
    uint8_t passSimple = 0;
    uint8_t sectorPromotion = 0;
    bool made = false;
    bool probed = false;  // kindProbe() as the recipe found it
};

// comp.h probeMs4Cbr, the one runtime switch privateCompressedKind reads
bool kindProbe()
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    return gm20b::probeMs4Cbr.load(std::memory_order_relaxed);
#else
    return false;
#endif
}

uint8_t sectorPromotionProbe()
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    return gm20b::fx::probeSectorPromotion.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

constexpr size_t kHeapRecipes = 16;

struct HeapRecipes {
    HeapRecipe kept[kHeapRecipes];
    size_t next = 0;
    size_t last = 0;
};

bool sameShape(const gm20b::shapes::TextureShape &a, const gm20b::shapes::TextureShape &b)
{
    return a.width == b.width && a.height == b.height && a.format == b.format && a.type == b.type &&
           a.storage == b.storage && a.usage == b.usage && a.depth == b.depth && a.levels == b.levels &&
           a.samples == b.samples && a.array == b.array && a.rotation == b.rotation;
}

const HeapRecipe &heapRecipe(const gm20b::shapes::TextureShape &shape, MTLTextureDescriptor *d,
                             MTLResourceOptions resourceOptions, bool allowOptimized,
                             MTLTextureCompressionType compressionType)
{
    static thread_local HeapRecipes recipes;
    const bool probed = kindProbe();
    const uint8_t promotion = sectorPromotionProbe();
    const auto matches = [&](const HeapRecipe &r) {
        return r.made && r.probed == probed && r.sectorPromotion == promotion && r.resourceOptions == resourceOptions &&
               r.allowOptimized == allowOptimized && r.compressionType == compressionType && sameShape(r.shape, shape);
    };
    if (__builtin_expect(matches(recipes.kept[recipes.last]), 1))
        return recipes.kept[recipes.last];
    for (size_t i = 0; i < kHeapRecipes; ++i) {
        if (matches(recipes.kept[i])) {
            recipes.last = i;
            return recipes.kept[i];
        }
    }
    const size_t idx = recipes.next++ % kHeapRecipes;
    recipes.last = idx;
    HeapRecipe &r = recipes.kept[idx];
    r = {};
    r.shape = shape;
    r.resourceOptions = resourceOptions;
    r.allowOptimized = allowOptimized;
    r.compressionType = compressionType;
    r.made = true;
    r.probed = probed;
    r.sectorPromotion = promotion;
    uint64_t align = 0;
    if (!textureAskFromShape(shape, true, r.ask, true, &r.bytes, &align) || !r.bytes || r.ask.standIn ||
        gm20b::decodedFormat(shape.format) || shape.format == uint32_t(MTLPixelFormatX32_Stencil8))
        return r;
    gm20b::shapes::TextureShape own = shape;
    own.ownMemory = true;
    if (!gm20b::shapes::metalRefusal(own) && !gm20b::shapes::identityRefusal(own, gm20b::answers::kThisKind) &&
        !gm20b::shapes::hardwareRefusal(own)) {
        r.kind = privateCompressedKindFromShape(shape);
        if (gm20b::Device::prepareHeapTexture(r.ask, r.kind, r.prepared)) {
            MTLTextureDescriptor *copy = [d copy];
            copy.swizzle = MTLTextureSwizzleChannelsDefault;
            r.descriptor = copy;
            r.computeMeta.pixelFormat = shape.format;
            r.computeMeta.plainKernelFormat = shape.format;
            r.computeMeta.textureType = shape.type;
            r.computeMeta.levels = shape.levels;
            r.computeMeta.arrayLength = shape.array;
            r.computeMeta.swizzle[0] = MTLTextureSwizzleRed;
            r.computeMeta.swizzle[1] = MTLTextureSwizzleGreen;
            r.computeMeta.swizzle[2] = MTLTextureSwizzleBlue;
            r.computeMeta.swizzle[3] = MTLTextureSwizzleAlpha;
            r.computeMeta.storable = gm20b::kernelMayStore(shape.usage);
            if (const gm20b::FormatInfo *f = gm20b::formatInfo(r.prepared.format)) {
                r.computeMeta.tic0 = f->tic0;
                r.computeMeta.swizzledTic0 = f->tic0;
                r.computeMeta.bpp = uint8_t(f->bpp);
                r.computeMeta.blockCompressed = gm20b::blockCompressed(f);
                r.computeMeta.srgb = f->srgb;
                r.computeMeta.hasFormatInfo = true;
            }
            r.bindSpecial = gm20b::rawSrgbVariantFormat(r.prepared.format) ? 2 : 1;
            r.admitSimple = 1;
            r.passSimple =
                (r.prepared.renderable && !r.prepared.zeta && r.prepared.format != 263 && r.prepared.samples == 1 &&
                 r.prepared.type != gm20b::fx::kTexOneDBuffer &&
                 gm20b::xrForm(r.prepared.format) == gm20b::XrForm::None && !gm20b::formatStandIn(r.prepared.format))
                    ? 1
                    : 2;
            uint64_t h = 0xcbf29ce484222325ull;
            const auto mix = [&](uint64_t v) {
                h ^= v;
                h *= 0x100000001b3ull;
            };
            mix(shape.width);
            mix(shape.height);
            mix(shape.format);
            mix(shape.type);
            mix(shape.levels);
            mix(shape.samples);
            mix(shape.array);
            mix(shape.usage);
            r.shapeHash = h ? h : 1;
        }
    }
    return r;
}

}  // namespace

static MTLSizeAndAlign heapTextureSizeAndAlignFromShape(gm20b::shapes::TextureShape s)
{
    if (s.storage == uint32_t(MTLStorageModeMemoryless)) {
        SWITCH_REFUSE("gm20b", "heap.memoryless",
                      "a heap's size of a Memoryless %lux%lu texture of format %lu: no heap holds one: 0 bytes",
                      (unsigned long)s.width, (unsigned long)s.height, (unsigned long)s.format);
        return {0, 0};
    }
    s.ownMemory = true;
    if (gm20b::shapes::metalRefusal(s) || gm20b::shapes::identityRefusal(s, gm20b::answers::kThisKind) ||
        gm20b::shapes::hardwareRefusal(s))
        return {0, NSUInteger(noTextureAlignment(s))};
    // a texture buffer: its texels' bytes at 16 (m2v texture/heap.rs; an RGB10A8_2P_XR10 one's alpha bytes past its words,
    // xr.h texelBufferBytes: an M4 Max), the buffer the device makes it in
    if (const gm20b::FormatInfo *f = gm20b::formatInfo(s.format); f && s.type == uint32_t(MTLTextureTypeTextureBuffer))
        return {NSUInteger((gm20b::texelBufferBytes(s.format, s.width, f->bpp) + 15) & ~uint64_t(15)), 16};
    gm20b::shapes::TextureShape asked = s;
    if (asked.storage == gm20b::shapes::kManaged)
        asked.storage = uint32_t(MTLStorageModeShared);
    bool blockLinear;
    gm20b::TextureAsk ask;
    uint64_t bytes = 0, align = 0;
    if (arenaKind(MTLStorageMode(asked.storage), blockLinear) &&
        textureAskFromShape(asked, blockLinear, ask, false, &bytes, &align))
        return {NSUInteger(bytes), NSUInteger(align)};
    // every shape the device makes has a footprint (textureAsk takes route()'s creators in its order): one with none is
    // too large to lay out, which the device makes none of either
    os_log_error(gm20bLog(),
                 "SwitchMetal: %{public}s: a heap's size of a %lux%lux%lu format %lu texture the device lays out none "
                 "of: 0 bytes",
                 getprogname(), (unsigned long)s.width, (unsigned long)s.height, (unsigned long)s.depth,
                 (unsigned long)s.format);
    return {0, NSUInteger(noTextureAlignment(s))};
}

void gm20bHeapHold(SwitchMetalHeap *heap, const gm20b::HeapMember &member)
{
    if (heap && heap->_members)
        heap->_members->add(member);
}

void gm20bHeapForget(SwitchMetalHeap *heap, uint64_t va)
{
    if (heap && heap->_members)
        heap->_members->remove(va);
}

namespace {

gm20b::ReleaseEpoch &heapPoolReleases()
{
    static gm20b::ReleaseEpoch *epoch = new gm20b::ReleaseEpoch;
    return *epoch;
}

gm20b::UnfairMutex &heapPoolRegistryLock()
{
    static gm20b::UnfairMutex *lock = new gm20b::UnfairMutex;
    return *lock;
}

std::vector<std::weak_ptr<gm20b::HeapShellPool>> &heapPoolRegistry()
{
    static auto *pools = new std::vector<std::weak_ptr<gm20b::HeapShellPool>>;
    return *pools;
}

void destroyRecycledShell(gm20b::RecycledHeapShell &shell)
{
    if (shell.stampSlot) {
        gm20bReleaseStampSlot(shell.stampSlot);
        shell.stampSlot = 0;
    }
    if (gRM && gRM->raw)
        gRM->raw->destroyRecycledShell(shell);
}

void drainShellPool(gm20b::HeapShellPool &pool, bool resetCaps, uint32_t keepDivisor)
{
    std::vector<gm20b::RecycledHeapShell> drained;
    pool.drain(drained, resetCaps, keepDivisor);
    for (gm20b::RecycledHeapShell &shell : drained)
        destroyRecycledShell(shell);
}

void registerHeapPool(const std::shared_ptr<gm20b::HeapShellPool> &pool)
{
    std::lock_guard<gm20b::UnfairMutex> l(heapPoolRegistryLock());
    auto &reg = heapPoolRegistry();
    reg.erase(std::remove_if(reg.begin(), reg.end(),
                             [](const std::weak_ptr<gm20b::HeapShellPool> &w) {
                                 return w.expired();
                             }),
              reg.end());
    reg.push_back(pool);
}

}  // namespace

void gm20bReleaseHeapPools(bool light)
{
    heapPoolReleases().releasing();
    std::vector<std::shared_ptr<gm20b::HeapShellPool>> live;
    {
        std::lock_guard<gm20b::UnfairMutex> l(heapPoolRegistryLock());
        auto &reg = heapPoolRegistry();
        for (auto it = reg.begin(); it != reg.end();) {
            if (auto sp = it->lock()) {
                live.push_back(std::move(sp));
                ++it;
            } else {
                it = reg.erase(it);
            }
        }
    }
    for (const auto &pool : live)
        drainShellPool(*pool, !light, light ? 2u : 0u);
}

bool gm20bRecycleHeapTexture(SwitchMetalTexture *t)
{
    SwitchMetalHeap *heap = t->_heap;
    if (!heap || !heap->_shellPool || !heap->_shellPool->canPark(t->_raw.chain != nullptr))
        return false;
    if (t->_raw.view || t->_idNamed.load(std::memory_order_acquire) ||
        t->_viewIdNamed.load(std::memory_order_acquire) || t->_ownForm || t->_surface || t->_buffer)
        return false;
    const gm20b::ReleaseEpoch::Stamp stamp = heapPoolReleases().asked();
    gm20b::RecycledHeapShell shell;
    if (!gRM->raw->recycleHeapTexture(t->_raw, shell))
        return false;
    shell.stampSlot = t->_stampSlot.exchange(0, std::memory_order_relaxed);
    if (heap->_shellPool->tryPark(std::move(shell))) {
        if (heapPoolReleases().outlived(stamp))
            drainShellPool(*heap->_shellPool, true, 0);
        return true;
    }
    destroyRecycledShell(shell);
    return true;
}

@implementation SwitchMetalHeap

- (void)dealloc
{
    if (_shellPool)
        drainShellPool(*_shellPool, true, 0);
    if (_arena && gRM)
        gRM->raw->destroyArena(_arena - 1);
}

- (NSUInteger)size
{
    return _descriptor.size;
}

// MTLAllocation's: the heap's whole size, what a residency set holding it sums
- (NSUInteger)allocatedSize
{
    return _descriptor.size;
}

- (NSUInteger)usedSize
{
    return NSUInteger(_used.load(std::memory_order_relaxed) + (_arena ? gRM->raw->arenaUsed(_arena - 1) : 0));
}

- (NSUInteger)currentAllocatedSize
{
    return _descriptor.size;
}

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
    const uint64_t used = [self usedSize], left = used >= _descriptor.size ? 0 : _descriptor.size - used;
    return NSUInteger(_arena ? std::min<uint64_t>(left, gRM->raw->arenaLargestFree(_arena - 1, alignment)) : left);
}

- (MTLStorageMode)storageMode
{
    return _descriptor.storageMode;
}

- (MTLCPUCacheMode)cpuCacheMode
{
    return _descriptor.cpuCacheMode;
}

- (MTLHazardTrackingMode)hazardTrackingMode
{
    return _descriptor.hazardTrackingMode;
}

- (MTLResourceOptions)resourceOptions
{
    return _descriptor.resourceOptions;
}

- (MTLHeapType)type
{
    return _descriptor.type;
}

// Volatile: its pages go back once the device is idle (TegraGM20BMetal.mm's release); Empty: now, if nothing is in flight. A later
// NonVolatile answers Empty when they went, its resources' contents then undefined, as Metal's are.
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    if (!_arena) {
        const int asked = _purgeable.load(std::memory_order_relaxed);
        const MTLPurgeableState old = asked ? MTLPurgeableState(asked) : MTLPurgeableStateNonVolatile;
        if (state != MTLPurgeableStateKeepCurrent)
            _purgeable.store(state == MTLPurgeableStateNonVolatile ? MTLPurgeableStateNonVolatile
                                                                   : MTLPurgeableStateVolatile,
                             std::memory_order_relaxed);
        return old;
    }
    if (state != MTLPurgeableStateKeepCurrent && state != MTLPurgeableStateNonVolatile && _shellPool)
        drainShellPool(*_shellPool, true, 0);
    bool restored = false;
    gm20b::Device::PurgeState current = gm20b::Device::PurgeState::NonVolatile;
    const auto prev =
        gRM->raw->setArenaPurgeable(_arena - 1, gm20b::Device::PurgeState(state), gRM->committed, &restored, &current);
    if (restored && _members && _members->hostVisible())
        _members->markCpuDirty();
    if (state == MTLPurgeableStateNonVolatile && current != gm20b::Device::PurgeState::NonVolatile)
        os_log_error(gm20bLog(), "SwitchMetal: a purged heap's pages were not made again (%llu bytes)",
                     (unsigned long long)_descriptor.size);
    if (state != MTLPurgeableStateKeepCurrent)
        _purgeable.store(int(current), std::memory_order_relaxed);
    return MTLPurgeableState(prev);
}

- (BOOL)isPurgeable
{
    return [self setPurgeableState:MTLPurgeableStateKeepCurrent] != MTLPurgeableStateNonVolatile;
}

- (bool)gm20bTake:(uint64_t)bytes
{
    return heapTake(self, bytes);
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    if (_type == MTLHeapTypePlacement)
        return nil;
    if (_arena)
        return makeArenaBuffer(self, length, options);
    const MTLSizeAndAlign need = [(id<MTLDevice>)_device heapBufferSizeAndAlignWithLength:length options:options];
    if (!heapTake(self, need.size))
        return nil;
    id b = [(id<MTLDevice>)_device newBufferWithLength:length options:options];
    if (!gm20bAsBuffer(b)) {
        _used.fetch_sub(need.size, std::memory_order_relaxed);
        return (id<MTLBuffer>)b;
    }
    SwitchMetalBuffer *made = (SwitchMetalBuffer *)b;
    made->_heap = self;
    made->_heapBytes = need.size;
    gm20bHeapHold(self, {made->_raw.va, made->_raw.length, made->_raw.hostVisible, made->_raw.gpuVolatile});
    return (id<MTLBuffer>)b;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
    if (_type != MTLHeapTypePlacement || !_arena)
        return nil;
    return makeArenaBuffer(self, length, options, offset);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
    if (_type == MTLHeapTypePlacement)
        return nil;
    if (gm20bCAPassCapture())
        gm20bCAPassTexture(d);
    SwitchMetalTexDesc desc;
    gm20bReadTexDesc(d, desc);
    const gm20b::shapes::TextureShape &shape = desc.shape;
    const bool privateArena = _arena && _storageMode == MTLStorageModePrivate;
    if (privateArena) {
        const MTLResourceOptions opts = desc.resourceOptions;
        if (matchingOptions(self, opts)) {
            const bool allowOpt = desc.allowGPUOptimizedContents;
            const MTLTextureCompressionType compType = desc.compressionType;
            const HeapRecipe &r = heapRecipe(shape, d, opts, allowOpt, compType);
            if (r.prepared.ok) {
                const MTLTextureSwizzleChannels swiz = desc.swizzle;
                const bool idSwiz = identitySwizzle(swiz);
                gm20b::RecycledHeapShell shell;
                if (_shellPool) {
                    _shellPool->observe(r.shapeHash, r.prepared.hasChain);
                    if (r.prepared.hasChain)
                        _shellPool->tryTakeChain(r.prepared.hasStoreViews ? r.prepared.chainLayout.levels : 0u, shell);
                    else
                        _shellPool->tryTakePlain(shell);
                }
                SwitchMetalTexture *t = nil;
                if (r.kind) {
                    const uint64_t usedAfter = _used.fetch_add(r.bytes, std::memory_order_relaxed) + r.bytes;
                    if (usedAfter > _size) {
                        _used.fetch_sub(r.bytes, std::memory_order_relaxed);
                        destroyRecycledShell(shell);
                        return nil;
                    }
                    t = gm20bNewTextureObject();
                    t->_device = _device;
                    t->_props = desc;
                    t->_descriptor = idSwiz ? r.descriptor : gm20bInternTexDescriptor(desc, d, true);
                    t->_kind = SwitchMetalTexturePool;
                    bool roomExceeded = false;
                    if (gRM->raw->createPreparedHeapCompressed(r.prepared, t->_raw, _arena - 1, usedAfter, _size,
                                                               &roomExceeded, &shell, true)) {
                        t->_gm20bOk = true;
                        t->_heap = self;
                        t->_heapBytes = r.bytes;
                        t->_bindSpecial.store(r.bindSpecial, std::memory_order_relaxed);
                        t->_admitSimple.store(r.admitSimple, std::memory_order_relaxed);
                        t->_passSimple.store(r.passSimple, std::memory_order_relaxed);
                        if (idSwiz) {
                            t->_computeMeta = r.computeMeta;
                            t->_computeMetaReady.store(true, std::memory_order_relaxed);
                        }
                        if (shell.stampSlot) {
                            t->_stampSlot.store(shell.stampSlot, std::memory_order_release);
                            shell.stampSlot = 0;
                        }
                        if (!shell.empty())
                            destroyRecycledShell(shell);
                        gm20bHeapHold(self, {t->_raw.va, r.bytes ? r.bytes : 1, false, false});
                        if (!idSwiz)
                            applyDirectSwizzle(t, swiz);
                        return (id<MTLTexture>)t;
                    }
                    _used.fetch_sub(r.bytes, std::memory_order_relaxed);
                    if (roomExceeded) {
                        destroyRecycledShell(shell);
                        return nil;
                    }
                }
                const bool freshObj = (t == nil);
                if (freshObj) {
                    t = gm20bNewTextureObject();
                    t->_device = _device;
                    t->_props = desc;
                    t->_descriptor = idSwiz ? r.descriptor : gm20bInternTexDescriptor(desc, d, true);
                    t->_kind = SwitchMetalTexturePool;
                }
                if (!gRM->raw->createPreparedHeapArena(_arena - 1, r.prepared, t->_raw,
                                                       _used.load(std::memory_order_relaxed), _size, &shell,
                                                       freshObj)) {
                    destroyRecycledShell(shell);
                    return nil;
                }
                t->_gm20bOk = true;
                t->_heap = self;
                t->_bindSpecial.store(r.bindSpecial, std::memory_order_relaxed);
                t->_admitSimple.store(r.admitSimple, std::memory_order_relaxed);
                t->_passSimple.store(r.passSimple, std::memory_order_relaxed);
                if (idSwiz) {
                    t->_computeMeta = r.computeMeta;
                    t->_computeMetaReady.store(true, std::memory_order_relaxed);
                }
                if (shell.stampSlot) {
                    t->_stampSlot.store(shell.stampSlot, std::memory_order_release);
                    shell.stampSlot = 0;
                }
                if (!shell.empty())
                    destroyRecycledShell(shell);
                if (!idSwiz)
                    applyDirectSwizzle(t, swiz);
                return (id<MTLTexture>)t;
            }
        }
    }
    bool blockLinear = false;
    gm20b::TextureAsk ask;
    if (_arena && arenaKind(_storageMode, blockLinear) && textureAskFromShape(shape, blockLinear, ask, true))
        return makeArenaTexture(self, d, ask);
    const MTLSizeAndAlign need = heapTextureSizeAndAlignFromShape(shape);
    if (!heapTake(self, need.size))
        return nil;
    id t = [(id<MTLDevice>)_device newTextureWithDescriptor:d];
    if (!gm20bAsTexture(t)) {
        _used.fetch_sub(need.size, std::memory_order_relaxed);
        return (id<MTLTexture>)t;
    }
    SwitchMetalTexture *made = (SwitchMetalTexture *)t;
    made->_heap = self;
    made->_heapBytes = need.size;
    // the device queued it for a new texture's first contents, which a heap's texture is not owed
    discardFresh(made);
    const gm20b::Texture::StorageRange storage = made->_raw.storageRange();
    gm20bHeapHold(self, {storage.bytes ? storage.va : made->_raw.va, storage.bytes ? storage.bytes : 1,
                         storage.hostVisible, storage.gpuVolatile});
    return (id<MTLTexture>)t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
{
    bool blockLinear;
    gm20b::TextureAsk ask;
    if (_type != MTLHeapTypePlacement || !_arena || !arenaKind(_storageMode, blockLinear) ||
        !heapTextureAsk(d, blockLinear, ask))
        return nil;
    return makeArenaTexture(self, d, ask, offset);
}

@end

@implementation SwitchMetalDevice (Heaps)

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)d
{
    if (d.type != MTLHeapTypeAutomatic && d.type != MTLHeapTypePlacement)
        return nil;
    SwitchMetalHeap *h = [SwitchMetalHeap new];
    h->_device = self;
    h->_descriptor = [d copy];
    h->_size = h->_descriptor.size;
    h->_resourceOptions = h->_descriptor.resourceOptions;
    h->_type = h->_descriptor.type;
    h->_storageMode = h->_descriptor.storageMode;
    bool blockLinear;
    uint32_t arena;
    if ((d.type == MTLHeapTypeAutomatic || d.type == MTLHeapTypePlacement) && arenaKind(d.storageMode, blockLinear) &&
        gRM->raw->createArena(d.size, blockLinear, arena, d.type == MTLHeapTypePlacement))
        h->_arena = arena + 1;
    if (d.type == MTLHeapTypePlacement && !h->_arena)
        return nil;
    h->_members = std::make_shared<gm20b::HeapMembers>(h->_arena ? h->_arena - 1 : gm20b::HeapMembers::kNoArena,
                                                       d.storageMode != MTLStorageModePrivate);
    if (d.type == MTLHeapTypeAutomatic && d.storageMode == MTLStorageModePrivate && h->_arena) {
        h->_shellPool = std::make_shared<gm20b::HeapShellPool>();
        registerHeapPool(h->_shellPool);
        if (d.size >= gm20b::kCompGranule)
            gRM->raw->compPrearmHeap();
    }
    return (id<MTLHeap>)h;
}

// A heap's size of a texture: the footprint of the one the device makes (Managed storage is Shared on Apple silicon); 0
// bytes at Metal's alignment for it where Metal makes none (m2v texture/heap.rs no_texture_alignment, measured); 0 for a
// Memoryless one, which no heap holds (Metal's validation stops the query)
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
    return heapTextureSizeAndAlignFromShape(textureShape(d));
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    (void)options;
    return {(std::max<NSUInteger>(length, 16) + 255) & ~NSUInteger(255), 256};
}

@end

void restoreArenas(SwitchMetalCommandBuffer *cb)
{
    auto restoreObject = [](id o) {
        SwitchMetalHeap *h = nil;
        if ([o isKindOfClass:[SwitchMetalTexture class]]) {
            __unsafe_unretained SwitchMetalTexture *owner =
                ((SwitchMetalTexture *)o)->_levelsOwner ?: (SwitchMetalTexture *)o;
            h = owner->_heap ?: (owner->_buffer ? owner->_buffer->_heap : nil);
        } else if ([o isKindOfClass:[SwitchMetalBuffer class]])
            h = ((SwitchMetalBuffer *)o)->_heap;
        else if ([o isKindOfClass:[SwitchMetalHeap class]])
            h = (SwitchMetalHeap *)o;
        resident(h);
    };
    for (id o : cb->_owners)
        restoreObject(o);
    for (const auto &snapshot : cb->_residencySnapshots)
        for (id o in snapshot->committed)
            restoreObject(o);
}
