// SPDX-License-Identifier: MIT
// newTextureViewWithPixelFormat: of a raw texture: the same memory under another format's header, or nil with one line
#import "TegraGM20BMetalDecoded.h"
#import "TegraGM20BMetalXrPlanes.h"
#include "decoded.h"
#include "ycbcr.h"

int viewHeaderType(MTLTextureType type)
{
    switch (type) {
    case MTLTextureType1D:
        return gm20b::fx::kTexOneD;
    case MTLTextureType1DArray:
        return gm20b::fx::kTexOneDArray;
    case MTLTextureType2D:
        return gm20b::fx::kTexTwoD;
    case MTLTextureType2DArray:
        return gm20b::fx::kTexTwoDArray;
    case MTLTextureTypeCube:
        return gm20b::fx::kTexCube;
    case MTLTextureTypeCubeArray:
        return gm20b::fx::kTexCubeArray;
    case MTLTextureType3D:
        return gm20b::fx::kTexThreeD;
    case MTLTextureType2DMultisample:
        return gm20b::fx::kTexTwoD;
    case MTLTextureType2DMultisampleArray:
        return gm20b::fx::kTexTwoDArray;
    default:
        return -1;
    }
}

// Metal's verdict on viewing a texture of `source` as `view` where the driver's views do not already stop it (m2v
// view_plan.rs check_format, measured on an M3 Max and an M4): an extended-range format, of one plane or two, views as
// itself and its sRGB twin alone, and no other format views as one
static const char *viewFormatRefusal(uint32_t source, uint32_t view)
{
    if (const char *why = gm20b::shapes::formatRefusal(view))
        return why;
    const auto extended = [](uint32_t f) {
        return f >= 550 && f <= 555;
    };
    if ((extended(source) || extended(view)) && view != source && view != (source ^ 1))
        return "an extended-range format views as itself and its sRGB twin alone";
    // another ASTC form of a texture GM20B decodes: Metal makes one (an M4 Max), whose decode of the blocks differs,
    // and the texture keeps no copy of its blocks to make it from
    if (!gm20b::decodedViewShared(source, view) && !gm20b::decodedOwnForm(source, view))
        return "a view decoding the blocks of a texture GM20B decodes another way: it keeps no copy of its blocks";
    return nullptr;
}

// A view that was not made: nil with one line (Metal's stop, or no memory or header for it)
static id<MTLTexture> unmadeView(SwitchMetalTexture *of, SwitchMetalTexture *v, const char *why)
{
    SWITCH_REFUSE_DETAIL("gm20b", "tex.view", v->_props.shape.format,
                         "no view of format %lu, type %lu, levels %lu, of a %lux%lu texture of format %lu: %s: nil "
                         "(MTLTexture.h newTextureViewWithPixelFormat:, nullable)",
                         (unsigned long)v->_props.shape.format, (unsigned long)v->_props.shape.type,
                         (unsigned long)v->_props.shape.levels, (unsigned long)of->_props.shape.width,
                         (unsigned long)of->_props.shape.height, (unsigned long)of->_props.shape.format, why);
    return nil;
}

// The raw format a view in `format` of `owner`'s memory takes: the owner's own where the view keeps its descriptor's
// format (a converted texture's image is of another format than its descriptor's); an RGB10A8_2P_XR10 held as
// BGR10_XR's words viewed as its sRGB twin, BGR10_XR_sRGB's (an M4 Max reads them so, alpha 0: m2v-textures4
// probes/reads.mm view)
static uint32_t viewRawFormat(SwitchMetalTexture *owner, MTLPixelFormat format)
{
    if (xrWordsTexture(owner) && gm20b::twoPlaneXr(uint32_t(format)))
        return xrWordsFormat(uint32_t(format));
    if (const gm20b::DecodedFormat *f = gm20b::decodedFormat(uint32_t(format)))
        return f->stored;
    return uint32_t(format) == owner->_props.shape.format ? owner->_raw.format : uint32_t(format);
}

// A view of words held so reads alpha 0 through its stand-in, as the texture does
static id<MTLTexture> madeView(SwitchMetalTexture *owner, SwitchMetalTexture *v)
{
    if (xrWordsTexture(owner) && v->_raw.standIn)
        readAlphaZero(*v->_raw.standIn);
    return (id<MTLTexture>)v;
}

@implementation SwitchMetalTexture (Views)

// A view: the same memory under another format's header, with the stand-in and pool image its draws sample
// (gm20b::Device::createView, createPartView), always over the memory's owner (the view's levels owner), so a view of a
// view names its part of that memory
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices
{
    const gm20b::shapes::TextureShape &s = _props.shape;
    const NSUInteger allSlices = gm20b::textureLayers(s.type, uint32_t(std::min<uint64_t>(s.array, 2048)));
    if (uint32_t(type) == s.type && !levels.location && levels.length == s.levels && !slices.location &&
        slices.length == allSlices)
        return [self newTextureViewWithPixelFormat:format];
    SwitchMetalTexDesc viewDesc = _props;
    viewDesc.shape.format = uint32_t(format);
    viewDesc.shape.type = uint32_t(type);
    viewDesc.shape.levels = levels.length;
    const NSUInteger shift = std::min<NSUInteger>(levels.location, 63);
    viewDesc.shape.width = std::max<uint64_t>(s.width >> shift, 1);
    viewDesc.shape.height = std::max<uint64_t>(s.height >> shift, 1);
    if (type == MTLTextureType3D)
        viewDesc.shape.depth = std::max<uint64_t>(s.depth >> shift, 1);
    const bool viewCube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    viewDesc.shape.array = std::max<uint64_t>(viewCube ? slices.length / 6 : slices.length, 1);

    SwitchMetalTexture *v = gm20bNewTextureObject();
    v->_device = _device;
    v->_props = viewDesc;
    v->_descriptor = gm20bInternTexDescriptor(viewDesc, _descriptor, false);
    v->_kind = SwitchMetalTextureView;
    v->_parent = self;
    v->_viewPart = true;
    v->_viewLevels = levels;
    v->_viewSlices = slices;
    v->_levelsOwner = _levelsOwner ?: self;
    v->_levelsBase = _levelsBase + uint32_t(levels.location);
    v->_slicesBase = _slicesBase + uint32_t(slices.location);
    const int header = viewHeaderType(type);
    const bool multisampled = type == MTLTextureType2DMultisample || type == MTLTextureType2DMultisampleArray;
    const bool inParent = levels.location < s.levels && levels.length && levels.length <= s.levels - levels.location &&
                          slices.location < allSlices && slices.length && slices.length <= allSlices - slices.location;
    const char *why = viewFormatRefusal(s.format, uint32_t(format));
    if (!why && (!inParent || header < 0 || multisampled != (_raw.samples > 1)))
        why = "levels, slices or a type its texture does not have";
    if (!why && _gm20bOk && gm20b::decodedOwnForm(v->_levelsOwner->_props.shape.format, uint32_t(format)))
        return gm20bFormView(self, format, type, levels, slices);
    if (!why && _gm20bOk)
        v->_gm20bOk = gRM->raw->createPartView(v->_levelsOwner->_raw, viewRawFormat(v->_levelsOwner, format),
                                               uint32_t(header), v->_levelsBase, uint32_t(levels.length),
                                               v->_slicesBase, uint32_t(slices.length), v->_raw);
    if (v->_gm20bOk)
        return madeView(v->_levelsOwner, v);
    return unmadeView(self, v,
                      why
                          ?: _raw.xrPlanes ? "a two-plane extended-range texture viewed as another type than its own"
                                           : "another texel size, a part of a pitch or multisampled image, or no "
                                             "memory or header for it");
}

// A swizzled view: the view, its header reading its channels so
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices
                                        swizzle:(MTLTextureSwizzleChannels)swizzle
{
    return swizzled([self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices], swizzle);
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
{
    const gm20b::shapes::TextureShape &s = _props.shape;
    SwitchMetalTexDesc viewDesc = _props;
    viewDesc.shape.format = uint32_t(format);

    SwitchMetalTexture *v = gm20bNewTextureObject();
    v->_device = _device;
    v->_props = viewDesc;
    v->_descriptor = gm20bInternTexDescriptor(viewDesc, _descriptor, false);
    v->_kind = SwitchMetalTextureView;
    v->_parent = self;
    v->_levelsOwner = _levelsOwner ?: self;
    v->_levelsBase = _levelsBase;
    v->_slicesBase = _slicesBase;
    SwitchMetalTexture *owner = v->_levelsOwner;
    const gm20b::shapes::TextureShape &os = owner->_props.shape;
    const bool whole =
        !_levelsBase && !_slicesBase && s.type == os.type && s.levels == os.levels && s.array == os.array;
    const char *why = viewFormatRefusal(s.format, uint32_t(format));
    if (!why && _raw.memoryless)
        why = "a memoryless texture takes no view";
    if (!why && _gm20bOk && gm20b::decodedOwnForm(os.format, uint32_t(format)))
        return gm20bFormView(self, format, MTLTextureType(s.type), NSMakeRange(0, NSUInteger(s.levels)),
                             NSMakeRange(0, gm20b::textureLayers(s.type, uint32_t(std::min<uint64_t>(s.array, 2048)))));
    if (!why && _gm20bOk) {
        // a depth texture's X32_Stencil8 view reads its own header's stencil (createZetaView)
        if (_raw.zeta || whole)
            v->_gm20bOk = gRM->raw->createView((_raw.zeta ? self : owner)->_raw, viewRawFormat(owner, format), v->_raw);
        else
            v->_gm20bOk = gRM->raw->createPartView(
                owner->_raw, viewRawFormat(owner, format), uint32_t(viewHeaderType(MTLTextureType(s.type))),
                _levelsBase, uint32_t(s.levels), _slicesBase,
                gm20b::textureLayers(s.type, uint32_t(std::min<uint64_t>(s.array, 2048))), v->_raw);
    }
    if (v->_gm20bOk)
        return madeView(owner, v);
    // a converted YCbCr texture as its _sRGB twin: the same planes converted the twin's way into an image of its own
    // (m2v view_plan.rs ycbcr_twins: Metal reads the planes again, its other conversion)
    if (!why && _gm20bOk && owner->_raw.ycbcr && owner->_surface && gm20b::isYcbcrFormat(uint32_t(format))) {
        MTLTextureDescriptor *d = [owner->_descriptor copy];
        d.pixelFormat = format;
        SwitchMetalTexture *converted =
            (SwitchMetalTexture *)[(id<MTLDevice>)_device newTextureWithDescriptor:d
                                                                         iosurface:owner->_surface
                                                                             plane:owner->_plane];
        if (converted && converted->_gm20bOk) {
            converted->_parent = self;
            return (id<MTLTexture>)converted;
        }
    }
    return unmadeView(self, v, why ?: "another texel size or format class, or no memory or header for it");
}

@end
