// SPDX-License-Identifier: MIT
// A raw texture: its memory's lifetime, and what Metal answers of it
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalFresh.h"
#import "TegraGM20BMetalDecoded.h"
#include "object_pool.h"
#include "xr_pools.h"

// Before the driver first renders into a surface texture: the kernel takes the surface's imports as only sampled until
// then, so a CPU lock of a surface the GPU never writes invalidates nothing.
void declareGpuWrites(SwitchMetalTexture *t)
{
    // every pass over a surface target asks: only the first may exchange
    if (!t->_surface || t->_gpuWrites.load(std::memory_order_relaxed) ||
        t->_gpuWrites.exchange(true, std::memory_order_acq_rel))
        return;
    const uint32_t sid = t->_surfaceId ? t->_surfaceId : IOSurfaceGetID(t->_surface);
    if (gRM && gRM->raw && gRM->raw->surfaceGpuWrites(sid))
        return;
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed))
        os_log_error(gm20bLog(),
                     "SwitchMetal: the GPU's writes to IOSurface %u were not declared: CPU readers may see stale lines",
                     sid);
}

#if SWITCH_FRAME_TIMELINE
// A YCbCr or planar surface's image, made from the surface's planes by GPU work at the seed it had then: when its texture
// is made and at each conversion, with the seed before (none: never converted). The kernel's IOSurface lines name the
// CPU locks and writing unlocks of the same surface ID around it; a seed that moves with no unlock there is a writer the
// locks never see (a hardware engine, or a CPU write without a lock).
void traceSurfaceImage(SwitchMetalTexture *t, const char *what, uint32_t seed)
{
    if (!t->_surface)
        return;
    const OSType f = IOSurfaceGetPixelFormat(t->_surface);
    os_log(gm20bLog(), "SwitchMetal: IOSurface %u %ux%u '%c%c%c%c' image %s at seed %u (before: %s%u)",
           IOSurfaceGetID(t->_surface), unsigned(IOSurfaceGetWidth(t->_surface)),
           unsigned(IOSurfaceGetHeight(t->_surface)), char(f >> 24), char(f >> 16), char(f >> 8), char(f), what, seed,
           t->_imageCurrent ? "" : "none ", t->_imageCurrent ? t->_imageSeed : 0u);
}
#endif

static void textureDropped(void *object)
{
    SwitchMetalTexture *__unsafe_unretained t = (__bridge SwitchMetalTexture *)object;
    if (__builtin_expect(t->_inBackdropMemo.load(std::memory_order_acquire), 0)) {
        t->_inBackdropMemo.store(false, std::memory_order_relaxed);
        gm20bBackdropMemoInvalidateTexture(t->_identity);
    }
#if SWITCH_METAL_DIAGNOSTICS
    forgetFreshTrace(t);
#endif
    if (t->_ownForm)
        gm20bForgetForm(t);
    if (t->_heap && !t->_raw.arena) {
        t->_heap->_used.fetch_sub(t->_heapBytes, std::memory_order_relaxed);
        const gm20b::Texture::StorageRange storage = t->_raw.storageRange();
        gm20bHeapForget(t->_heap, storage.bytes ? storage.va : t->_raw.va);
    }
    if (t->_gm20bOk && t->_surface &&
        (t->_raw.converted() || t->_raw.standIn || t->_raw.sampled || gm20b::xrPlanesPooled(t->_raw)))
        surfaceConverted(t->_surfaceWrites, false);
    gm20bHeapForgetTexture(t);
    // A client's import decides at its last release whether anyone but it still holds the surface (Device::release), so
    // this texture's hold goes first; the import's own hold keeps the surface's pages through destroyTexture
    if (t->_surface && t->_gm20bOk && t->_raw.import && gRM && gRM->raw->role() == gm20b::Device::Role::Client) {
        if (t->_surfaceId)
            releaseSurfaceWritesId(t->_surfaceId, t->_surfaceWrites);
        else
            releaseSurfaceWrites(t->_surface, t->_surfaceWrites);
        CFRelease(t->_surface);
        t->_surface = nullptr;
    }
    if (t->_gm20bOk && gRM) {
        const bool plainMemoryless = t->_kind == SwitchMetalTextureMemoryless && t->_raw.plainMemoryless();
        if (!plainMemoryless && (!t->_heap || !gm20bRecycleHeapTexture(t)))
            gRM->raw->destroyTexture(t->_raw);
    }
    if (t->_vicDstSurface)
        CFRelease(t->_vicDstSurface);
    if (t->_surface) {
        if (t->_surfaceId)
            releaseSurfaceWritesId(t->_surfaceId, t->_surfaceWrites);
        else
            releaseSurfaceWrites(t->_surface, t->_surfaceWrites);
        CFRelease(t->_surface);
    }
    if (const uint32_t slot = t->_stampSlot.exchange(0, std::memory_order_relaxed))
        gm20bReleaseStampSlot(slot);
}

void gm20bPoolTextures()
{
    if (!gm20bPoolInstances([SwitchMetalTexture class], textureDropped, true))
        os_log_error(gm20bLog(), "SwitchMetal: textures are not pooled");
}

SwitchMetalTexture *gm20bNewTextureObject()
{
    SwitchMetalTexture *t = (__bridge_transfer SwitchMetalTexture *)gm20bPoolNew(gSwitchMetalTextureClass);
    t->_identity = gm20bNewIdentity();
    return t;
}

@implementation SwitchMetalTexture

- (instancetype)init
{
    if ((self = [super init]))
        _identity = gm20bNewIdentity();
    return self;
}

// SPI: the descriptor's (0 for every texture the driver keeps, gm20bShape)
- (NSUInteger)rotation
{
    return NSUInteger(_props.shape.rotation);
}

// Answered here: as Metal answers them
- (MTLTextureCompressionType)compressionType
{
    return _props.compressionType;
}

- (BOOL)isCompressed
{
    return NO;
}

- (BOOL)isDrawable
{
    return NO;
}

- (MTLTextureSwizzleChannels)swizzle
{
    return _props.swizzle;
}

- (NSUInteger)heapOffset
{
    return _raw.arena && _raw.span.valid() ? NSUInteger(_raw.span.offset) : 0;
}

// The memory this texture owns (a residency set's allocatedSize sums its allocations'). A view and a texture over a buffer own
// none.
- (NSUInteger)allocatedSize
{
    if (_kind == SwitchMetalTextureView || _kind == SwitchMetalTextureBuffer || _raw.memoryless)
        return 0;
    if (_surface)
        return IOSurfaceGetAllocSize(_surface);
    if (_movableBytes)
        return NSUInteger(_movableBytes);
    if (_raw.span.valid())
        return NSUInteger(_raw.span.bytes);
    return NSUInteger(_raw.storage.bytes);
}

- (MTLTextureType)textureType
{
    return MTLTextureType(_props.shape.type);
}

- (MTLPixelFormat)pixelFormat
{
    return MTLPixelFormat(_props.shape.format);
}

- (NSUInteger)width
{
    return NSUInteger(_props.shape.width);
}

- (NSUInteger)height
{
    return NSUInteger(_props.shape.height);
}

- (NSUInteger)depth
{
    return NSUInteger(_props.shape.depth);
}

- (NSUInteger)mipmapLevelCount
{
    return NSUInteger(_props.shape.levels);
}

- (NSUInteger)arrayLength
{
    return NSUInteger(_props.shape.array);
}

- (NSUInteger)sampleCount
{
    return NSUInteger(_props.shape.samples);
}

- (MTLTextureUsage)usage
{
    return MTLTextureUsage(_props.shape.usage);
}

- (MTLStorageMode)storageMode
{
    return MTLStorageMode(_props.shape.storage);
}

- (MTLCPUCacheMode)cpuCacheMode
{
    return _props.cpuCacheMode;
}

- (MTLHazardTrackingMode)hazardTrackingMode
{
    return _props.hazardTrackingMode;
}

- (MTLResourceOptions)resourceOptions
{
    return _props.resourceOptions;
}

- (BOOL)isFramebufferOnly
{
    return NO;
}

- (BOOL)allowGPUOptimizedContents
{
    return _props.allowGPUOptimizedContents;
}

- (IOSurfaceRef)iosurface
{
    return _surface;
}

- (NSUInteger)iosurfacePlane
{
    return _plane;
}

- (id<MTLTexture>)parentTexture
{
    return (id<MTLTexture>)_parent;
}

- (id<MTLBuffer>)buffer
{
    return (id<MTLBuffer>)_buffer;
}

- (NSUInteger)bufferOffset
{
    return _offset;
}

- (NSUInteger)bufferBytesPerRow
{
    return _rowBytes;
}

- (NSUInteger)parentRelativeLevel
{
    return _viewPart ? _viewLevels.location : 0;
}

- (NSUInteger)parentRelativeSlice
{
    return _viewPart ? _viewSlices.location : 0;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    if (_heap)
        return [(id<MTLHeap>)_heap setPurgeableState:MTLPurgeableStateKeepCurrent];
    if (_buffer)
        return [(id<MTLBuffer>)_buffer setPurgeableState:state];
    SwitchMetalTexture *root = (_levelsOwner && !_ownForm) ? _levelsOwner : self;
    if (root->_surface && CFGetTypeID(root->_surface) == IOSurfaceGetTypeID()) {
        MTLPurgeableState oldState = MTLPurgeableStateNonVolatile;
        if (gm20bSetIOSurfacePurgeable(root->_surface, root->_raw.import, state, oldState)) {
            if (state != MTLPurgeableStateKeepCurrent)
                root->_purgeable = _purgeable = state;
            return oldState;
        }
    }
    if (root != self)
        return [(id<MTLTexture>)root setPurgeableState:state];
    if (gRM && _gm20bOk && !_raw.arena && !_raw.import && !_raw.view && !_raw.memoryless && !_buffer &&
        (_raw.span.valid() || _raw.zeta)) {
        const auto prev = gRM->raw->setTexturePurgeable(_raw, gm20b::Device::PurgeState(state), false);
        gm20bSyncPurgeableFromRaw(_purgeable, state, _raw.purged, _raw.volatileState);
        return MTLPurgeableState(prev);
    }
    return gm20bSetPurgeableFallback(_purgeable, state);
}

- (BOOL)isPurgeable
{
    return [self setPurgeableState:MTLPurgeableStateKeepCurrent] != MTLPurgeableStateNonVolatile;
}

- (void)makeAliasable
{
    if (!_heap || _aliasable.load(std::memory_order_acquire))
        return;
    _aliasable.store(true, std::memory_order_release);
    if (__builtin_expect(_inBackdropMemo.load(std::memory_order_acquire), 0)) {
        _inBackdropMemo.store(false, std::memory_order_relaxed);
        gm20bBackdropMemoInvalidateTexture(_identity);
        gm20bBackdropMemoInvalidateVa(_raw.va);
    }
    if (gRM && _gm20bOk && (_raw.arena || _raw.comptags))
        gRM->raw->makeArenaAliasable(_raw);
    _heap->_used.fetch_sub(_heapBytes, std::memory_order_relaxed);
    _heapBytes = 0;
}

- (BOOL)isAliasable
{
    return _aliasable.load(std::memory_order_acquire);
}

- (id<MTLHeap>)heap
{
    return (id<MTLHeap>)_heap;
}

bool identitySwizzle(MTLTextureSwizzleChannels s)
{
    return s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen && s.blue == MTLTextureSwizzleBlue &&
           s.alpha == MTLTextureSwizzleAlpha;
}

id<MTLTexture> swizzled(id<MTLTexture> t, MTLTextureSwizzleChannels s)
{
    SwitchMetalTexture *x = gm20bAsTexture(t);
    if (!x || identitySwizzle(s))
        return t;
    x->_props.swizzle = s;
    x->_descriptor = gm20bInternTexDescriptor(x->_props, x->_descriptor, false);
    x->_computeMetaReady.store(false, std::memory_order_relaxed);
    const uint8_t channels[4] = {uint8_t(s.red), uint8_t(s.green), uint8_t(s.blue), uint8_t(s.alpha)};
    if (x->_gm20bOk)
        gRM->raw->swizzle(x->_raw, channels);
    return t;
}

@end
