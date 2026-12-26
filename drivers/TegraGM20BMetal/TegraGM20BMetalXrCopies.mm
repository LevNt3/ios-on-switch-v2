// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalXrCopies.h"
#import "TegraGM20BMetalBlitImages.h"
#include "blit_overlap.h"
#include "blit_planes.h"
#include "xr.h"
#include "xr_copy.h"
#include "xr_pools.h"

#include <array>
#include <vector>

namespace {

bool descriptorXr(SwitchMetalTexture *t)
{
    return t->_gm20bOk && !t->_surface && !t->_raw.xrPlanes && t->_raw.bpp == 8 &&
           gm20b::twoPlaneXr(uint32_t(t->_descriptor.pixelFormat));
}

bool surfaceXr(SwitchMetalTexture *t)
{
    return t->_gm20bOk && t->_raw.xrPlanes && t->_raw.luma && !t->_raw.luma->blockLinear &&
           gm20b::twoPlaneXr(uint32_t(t->_descriptor.pixelFormat));
}

// One side of a copy: a descriptor's level-0 image from the copy's slice on (an M4 Max moves level 0 whatever level a
// copy names: probes/c1copies/RESULT.txt MIPS), or a surface's word plane and alpha plane at plane 0's rows; each plane
// as xr_copy.h addresses it
struct XrSide {
    bool surface = false;
    uint32_t slice = 0, slices = 1;
    gm20b::Texture image, words, alpha;
    std::array<gm20b::XrCopySide, 2> plane;
};

bool xrSide(SwitchMetalTexture *t, uint32_t slice, bool source, XrSide &out)
{
    out.surface = surfaceXr(t);
    if (!out.surface) {
        if (!blitImage(t, 0, out.image))
            return false;
        const uint32_t slices = std::max(out.image.layers, 1u);
        out.slice = slice;
        out.slices = slices;
        for (const bool words : {true, false})
            out.plane[words ? 0 : 1] = gm20b::xrDescriptorSide(out.image.width, out.image.height,
                                                               slice < slices ? slices - slice : 0, words, source);
        return true;
    }
    if (!gm20b::planeBytes(t->_raw, 4, out.words, !source) || out.words.blockLinear)
        return false;
    out.plane[0] = gm20b::xrSurfaceSide(gm20b::planeReadable(out.words), out.words.pitch, true);
    const bool alpha = gm20b::planeOneRows(t->_raw, out.words.pitch, out.alpha);
    out.plane[1] = gm20b::xrSurfaceSide(alpha ? out.alpha.storage.bytes : 0, out.words.pitch, false);
    return true;
}

gm20b::Texture::StorageRange padStorage(const gm20b::XrPadView &pad)
{
    return {pad.buf.va, pad.buf.length, pad.buf.hostVisible, pad.buf.span.storage, pad.buf.gpuVolatile};
}

gm20b::Texture pitchTexture(uint64_t va, uint32_t pitch, uint32_t width, uint32_t height, uint32_t unit,
                            const gm20b::Texture::StorageRange &storage)
{
    gm20b::Texture t;
    t.va = va;
    t.pitch = pitch;
    t.width = t.texelWidth = width;
    t.height = t.texelHeight = height;
    t.bpp = uint8_t(unit);
    t.format = unit == 4 ? 53u : 13u;
    t.storage = storage;
    return t;
}

bool padAddress(const XrSide &side, const gm20b::XrPadView &pad, bool words, const gm20b::XrPlace &place,
                uint32_t bytes, uint32_t rows, bool source, uint64_t &va)
{
    if (side.surface || !pad.buf.va)
        return false;
    const gm20b::XrCopySide &pl = side.plane[words ? 0 : 1];
    if (source && pl.rowZeroOnly && place.at >= pl.stored)
        return false;
    const uint64_t limit = words ? pad.wordBytes : pad.alphaBytes;
    const uint64_t base = uint64_t(side.slice) * pl.sliceBytes;
    const uint64_t span = rows > 1 ? uint64_t(rows - 1) * pl.pitch + bytes : bytes;
    if (place.at > limit || base > limit - place.at || span > limit - base - place.at)
        return false;
    va = pad.buf.va + (words ? 0 : pad.alphaOffset) + base + place.at;
    return true;
}

bool padRangeFits(const XrSide &side, uint64_t wordBytes, uint64_t alphaBytes, bool words, const gm20b::XrPlace &place,
                  uint32_t bytes, uint32_t rows)
{
    if (side.surface)
        return false;
    const gm20b::XrCopySide &pl = side.plane[words ? 0 : 1];
    const uint64_t limit = words ? wordBytes : alphaBytes;
    const uint64_t base = uint64_t(side.slice) * pl.sliceBytes;
    const uint64_t span = rows > 1 ? uint64_t(rows - 1) * pl.pitch + bytes : bytes;
    return place.at <= limit && base <= limit - place.at && span <= limit - base - place.at;
}

struct XrMoveBlock {
    bool words;
    gm20b::XrBlock block;
    uint32_t n;
    bool fromPad = false, toPad = false;
    uint64_t fromPadVa = 0, toPadVa = 0;
};

bool move(gm20b::BlitEncoder *be, const XrSide &from, const XrSide &to, const gm20b::XrPadView &fromPad,
          const gm20b::XrPadView &toPad, const XrMoveBlock &mb)
{
    constexpr uint8_t kZero[16] = {};
    const gm20b::XrBlock &b = mb.block;
    const gm20b::XrPiece &p = b.piece;
    const uint32_t unit = mb.words ? 4 : 1, n = mb.n;
    const uint8_t aspect = mb.words ? gm20b::kAspectWhole : gm20b::kAspectStencil;
    const gm20b::Texture &fromPlane = mb.words ? from.words : from.alpha, &toPlane = mb.words ? to.words : to.alpha;
    const gm20b::XrCopySide &fromSide = from.plane[mb.words ? 0 : 1], &toSide = to.plane[mb.words ? 0 : 1];

    if (p.to.mapped) {
        if (!p.from.mapped) {
            if (mb.fromPad) {
                if (!to.surface) {
                    be->copyBufferTexels(mb.fromPadVa, fromSide.pitch, to.image, p.to.x, p.to.y, to.slice + p.to.z, n,
                                         b.rows, true, aspect);
                    return true;
                }
                const gm20b::Texture src =
                    pitchTexture(mb.fromPadVa, fromSide.pitch, n, b.rows, unit, padStorage(fromPad));
                const gm20b::Texture dst =
                    pitchTexture(toPlane.va + p.to.at, toPlane.pitch, n, b.rows, unit, toPlane.storage);
                return be->copyTexels(src, 0, 0, 0, dst, 0, 0, 0, n, b.rows);
            }
            if (!to.surface) {
                be->fillRect(to.image, p.to.x, p.to.y, to.slice + p.to.z, n, b.rows, kZero, 8, mb.words ? 1 : 2);
                return true;
            }
            gm20b::Texture rows = toPlane;
            rows.va += p.to.at;
            rows.width = rows.texelWidth = n;
            rows.height = rows.texelHeight = b.rows;
            be->fillRect(rows, 0, 0, 0, n, b.rows, kZero, unit, 0);
            return true;
        }
        if (!from.surface && !to.surface) {
            return be->copyTexels(from.image, p.from.x, p.from.y, from.slice + p.from.z, to.image, p.to.x, p.to.y,
                                  to.slice + p.to.z, n, b.rows, mb.words ? gm20b::kAspectDepth : gm20b::kAspectStencil);
        }
        const bool into = !to.surface;
        const XrSide &image = into ? to : from;
        const gm20b::XrPlace &texel = into ? p.to : p.from, &bytes = into ? p.from : p.to;
        const gm20b::Texture &plane = into ? fromPlane : toPlane;
        be->copyBufferTexels(plane.va + bytes.at, plane.pitch, image.image, texel.x, texel.y, image.slice + texel.z, n,
                             b.rows, into, aspect);
        return true;
    }

    if (!mb.toPad)
        return true;
    const gm20b::Texture dst = pitchTexture(mb.toPadVa, toSide.pitch, n, b.rows, unit, padStorage(toPad));
    if (p.from.mapped) {
        if (!from.surface) {
            be->copyBufferTexels(mb.toPadVa, toSide.pitch, from.image, p.from.x, p.from.y, from.slice + p.from.z, n,
                                 b.rows, false, aspect);
            return true;
        }
        const gm20b::Texture src =
            pitchTexture(fromPlane.va + p.from.at, fromPlane.pitch, n, b.rows, unit, fromPlane.storage);
        return be->copyTexels(src, 0, 0, 0, dst, 0, 0, 0, n, b.rows);
    }
    if (mb.fromPad) {
        const gm20b::Texture src = pitchTexture(mb.fromPadVa, fromSide.pitch, n, b.rows, unit, padStorage(fromPad));
        return be->copyTexels(src, 0, 0, 0, dst, 0, 0, 0, n, b.rows);
    }
    be->fillRect(dst, 0, 0, 0, n, b.rows, kZero, unit, 0);
    return true;
}

bool xrDescriptorsOverlap(const gm20b::Texture &a, const gm20b::Texture &b)
{
    const gm20b::Texture::StorageRange ar = a.storageRange(), br = b.storageRange();
    return gm20b::copyRangesOverlap(ar.va, ar.bytes, br.va, br.bytes) ||
           gm20b::arenaCrossKindOverlap(ar.arena, br.arena);
}

bool failNoXrStage(const char **why)
{
    *why = "no staging memory for an overlapping texture copy";
    return false;
}

}  // namespace

bool xrDescriptorCopy(SwitchMetalTexture *a, SwitchMetalTexture *b)
{
    return (descriptorXr(a) && (descriptorXr(b) || surfaceXr(b))) || (surfaceXr(a) && descriptorXr(b));
}

bool xrCopyTemps(SwitchMetalTexture *a, SwitchMetalTexture *b)
{
    for (SwitchMetalTexture *image : {a, b}) {
        if (!descriptorXr(image))
            continue;
        SwitchMetalTexture *owner = image->_levelsOwner ?: image;
        if (__atomic_load_n(&owner->_raw.stencilTemp, __ATOMIC_ACQUIRE))
            continue;
        os_unfair_lock_lock(&owner->_auxLock);
        const bool made = gRM->raw->stencilTemp(owner->_raw);
        os_unfair_lock_unlock(&owner->_auxLock);
        if (!made)
            return false;
    }
    return true;
}

bool copyXrPlanes(gm20b::CommandBuffer *rc, gm20b::BlitEncoder *be, const void *srcKey, const void *dstKey,
                  const void *stageKey, SwitchMetalTexture *s, uint32_t ss, uint32_t sx, uint32_t sy,
                  SwitchMetalTexture *t, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                  const char **why)
{
    XrSide from, to;
    if (!xrSide(s, ss, true, from) || !xrSide(t, ds, false, to))
        return true;

    gm20b::XrPadView fromPad, toPad;
    const bool hasFromPad = !from.surface && gm20b::findXrPad(*gRM->raw, from.image.va, fromPad);
    bool hasToPad = !to.surface && gm20b::findXrPad(*gRM->raw, to.image.va, toPad);
    uint64_t toWordBytes = 0, toAlphaBytes = 0;
    if (!to.surface)
        gm20b::xrPadLayout(to.image.width, to.image.height, to.slices, toWordBytes, toAlphaBytes);

    std::vector<XrMoveBlock> blocks;
    bool needToPad = false;
    for (const bool words : {true, false}) {
        const uint32_t unit = words ? 4 : 1;
        gm20b::xrCopyBlocks(
            from.plane[words ? 0 : 1], sx, sy, to.plane[words ? 0 : 1], dx, dy, w, h, [&](const gm20b::XrBlock &b) {
                const uint32_t n = b.piece.bytes / unit;
                if (!n)
                    return;
                XrMoveBlock mb{words, b, n};
                if (!b.piece.from.mapped && hasFromPad)
                    mb.fromPad =
                        padAddress(from, fromPad, words, b.piece.from, b.piece.bytes, b.rows, true, mb.fromPadVa);
                const bool fitsToPad =
                    !b.piece.to.mapped && !to.surface &&
                    padRangeFits(to, toWordBytes, toAlphaBytes, words, b.piece.to, b.piece.bytes, b.rows);
                if (fitsToPad && (b.piece.from.mapped || mb.fromPad))
                    needToPad = true;
                if (b.piece.to.mapped || fitsToPad)
                    blocks.push_back(mb);
            });
    }
    if (needToPad && !hasToPad) {
        if (!gm20b::acquireXrPad(*gRM->raw, to.image.va, toWordBytes, toAlphaBytes, toPad))
            return failNoXrStage(why);
        hasToPad = true;
    }
    for (XrMoveBlock &mb : blocks) {
        if (!mb.block.piece.to.mapped && hasToPad)
            mb.toPad = padAddress(to, toPad, mb.words, mb.block.piece.to, mb.block.piece.bytes, mb.block.rows, false,
                                  mb.toPadVa);
    }
    if (hasFromPad)
        rc->use(fromPad.buf, false);
    if (hasToPad)
        rc->use(toPad.buf, true);

    if (!from.surface && !to.surface && xrDescriptorsOverlap(from.image, to.image)) {
        struct StagedXrBlock {
            XrMoveBlock move;
            uint64_t offset;
            uint32_t pitch;
            bool staged;
        };

        std::vector<StagedXrBlock> stagedBlocks;
        uint64_t totalBytes = 0;
        for (const XrMoveBlock &mb : blocks) {
            if (!mb.block.piece.to.mapped && !mb.toPad)
                continue;
            const bool staged = mb.block.piece.from.mapped || mb.fromPad;
            StagedXrBlock sb{mb, 0, 0, staged};
            if (staged) {
                const uint32_t unit = mb.words ? 4 : 1;
                uint32_t pitch = 0;
                uint64_t planeBytes = 0, blockBytes = 0;
                if (!gm20b::overlapStageLayout(mb.n, mb.block.rows, unit, 1, pitch, planeBytes, blockBytes) ||
                    blockBytes > UINT64_MAX - totalBytes)
                    return failNoXrStage(why);
                sb.offset = totalBytes;
                sb.pitch = pitch;
                totalBytes += blockBytes;
            }
            stagedBlocks.push_back(sb);
        }
        gm20b::Texture *scratch = totalBytes ? rc->copyScratch(totalBytes) : nullptr;
        if (totalBytes && !scratch)
            return failNoXrStage(why);
        if (totalBytes) {
            rc->use(*scratch, true);
            be->access(srcKey, stageKey);
            for (const StagedXrBlock &sb : stagedBlocks) {
                if (!sb.staged)
                    continue;
                const XrMoveBlock &mb = sb.move;
                const uint32_t unit = mb.words ? 4 : 1;
                const uint8_t aspect = mb.words ? gm20b::kAspectWhole : gm20b::kAspectStencil;
                const gm20b::Texture stage =
                    gm20b::makeOverlapStage(*scratch, sb.offset, mb.n, mb.block.rows, unit, sb.pitch);
                const gm20b::XrPiece &p = mb.block.piece;
                if (p.from.mapped) {
                    be->copyBufferTexels(stage.va, stage.pitch, from.image, p.from.x, p.from.y, from.slice + p.from.z,
                                         mb.n, mb.block.rows, false, aspect);
                } else {
                    const gm20b::Texture src = pitchTexture(mb.fromPadVa, from.plane[mb.words ? 0 : 1].pitch, mb.n,
                                                            mb.block.rows, unit, padStorage(fromPad));
                    if (!be->copyTexels(src, 0, 0, 0, stage, 0, 0, 0, mb.n, mb.block.rows))
                        return failNoXrStage(why);
                }
            }
            be->access(stageKey, dstKey);
        } else {
            be->access(srcKey, dstKey);
        }
        if (hasToPad && toPad.needsZero) {
            be->fillBytes(toPad.buf.va, toPad.buf.length, 0);
            be->barrier();
        }
        constexpr uint8_t kZero[16] = {};
        for (const StagedXrBlock &sb : stagedBlocks) {
            const XrMoveBlock &mb = sb.move;
            const gm20b::XrPiece &p = mb.block.piece;
            const uint32_t unit = mb.words ? 4 : 1;
            const uint8_t aspect = mb.words ? gm20b::kAspectWhole : gm20b::kAspectStencil;
            if (!sb.staged) {
                if (p.to.mapped) {
                    be->fillRect(to.image, p.to.x, p.to.y, to.slice + p.to.z, mb.n, mb.block.rows, kZero, 8,
                                 mb.words ? 1 : 2);
                } else {
                    const gm20b::Texture dst = pitchTexture(mb.toPadVa, to.plane[mb.words ? 0 : 1].pitch, mb.n,
                                                            mb.block.rows, unit, padStorage(toPad));
                    be->fillRect(dst, 0, 0, 0, mb.n, mb.block.rows, kZero, unit, 0);
                }
                continue;
            }
            const gm20b::Texture stage =
                gm20b::makeOverlapStage(*scratch, sb.offset, mb.n, mb.block.rows, unit, sb.pitch);
            if (p.to.mapped) {
                be->copyBufferTexels(stage.va, stage.pitch, to.image, p.to.x, p.to.y, to.slice + p.to.z, mb.n,
                                     mb.block.rows, true, aspect);
            } else {
                const gm20b::Texture dst = pitchTexture(mb.toPadVa, to.plane[mb.words ? 0 : 1].pitch, mb.n,
                                                        mb.block.rows, unit, padStorage(toPad));
                if (!be->copyTexels(stage, 0, 0, 0, dst, 0, 0, 0, mb.n, mb.block.rows))
                    return failNoXrStage(why);
            }
        }
        return true;
    }

    be->access(srcKey, dstKey);
    if (hasToPad && toPad.needsZero) {
        be->fillBytes(toPad.buf.va, toPad.buf.length, 0);
        be->barrier();
    }
    for (const XrMoveBlock &mb : blocks)
        if (!move(be, from, to, fromPad, toPad, mb))
            return failNoXrStage(why);
    return true;
}
