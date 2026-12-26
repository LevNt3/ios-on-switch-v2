// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_VIC_USER_PLAN_H
#define SWITCH_VIC_USER_PLAN_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "SwitchVICUserABI.h"
#include "TegraVICRequest.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t userAddr;
    uint64_t userBytes;
    uint64_t alignedAddr;
    uint64_t alignedBytes;
    uint32_t pageOffset;
    uint32_t pageCount;
    uint32_t pitch;
    uint32_t rowBytes;
    uint32_t rows;
    uint8_t writable;
} SwitchVICUserPlaneWindow;

static inline bool switch_vic_user_ranges_overlap(uint64_t aStart, uint64_t aLen, uint64_t bStart, uint64_t bLen)
{
    if (!aLen || !bLen)
        return false;
    return aStart < bStart + bLen && bStart < aStart + aLen;
}

static inline const char *switch_vic_user_buffer_windows(const SwitchVICUserBuffer *buf, bool source,
                                                         const TegraVICTraits *traits,
                                                         SwitchVICUserPlaneWindow windows[TEGRA_VIC_MAX_PLANES],
                                                         uint32_t *planeCount, uint32_t *totalPages)
{
    if (!buf || !traits || !windows || !planeCount || !totalPages)
        return "null user buffer argument";
    if (buf->reserved)
        return "nonzero reserved buffer field";
    const TegraVICFormat *fmt = tegra_vic_format(buf->fourcc);
    if (!fmt)
        return "pixel format the scaler does not take";
    if (buf->width < TEGRA_VIC_MIN_DIM || buf->height < TEGRA_VIC_MIN_DIM || buf->width > TEGRA_VIC_MAX_DIM ||
        buf->height > TEGRA_VIC_MAX_DIM)
        return "surface size outside 2..8192";
    if (fmt->kind != TEGRA_VIC_KIND_RGB && buf->colorMatrix >= SWITCH_VIC_MATRIX_UNSUPPORTED)
        return "unsupported YCbCr matrix";
    if (buf->chromaSite > 6)
        return "unsupported chroma siting";

    const uint32_t align = tegra_vic_pitch_align(traits, source);
    const uint32_t paddedW = tegra_vic_padded_width(fmt, buf->width);
    const uint32_t paddedH = tegra_vic_padded_height(fmt, buf->height);

    for (uint32_t p = fmt->planes; p < TEGRA_VIC_MAX_PLANES; ++p) {
        if (buf->planeAddr[p] || buf->planePitch[p] || buf->planeRows[p])
            return "unused plane fields must be zero";
    }

    uint32_t pages = *totalPages;
    for (uint32_t p = 0; p < fmt->planes; ++p) {
        const uint64_t addr = buf->planeAddr[p];
        const uint32_t pitch = buf->planePitch[p];
        const uint32_t rows = buf->planeRows[p];
        if (!addr || (addr & 0xffULL))
            return "plane address not 256-byte aligned";
        if (!pitch || (pitch % align) || (pitch % fmt->bpe[p]))
            return "row pitch the engine cannot address";
        const uint32_t minRow = tegra_vic_plane_width(fmt, paddedW, p) * fmt->bpe[p];
        if (pitch < minRow)
            return "row pitch shorter than a row";
        if (pitch / fmt->bpe[p] > 16384u)
            return "row pitch over 16384 elements";
        const uint32_t minRows = tegra_vic_plane_rows(fmt, paddedH, p);
        if (rows < (p ? minRows : buf->height) || rows < minRows)
            return "plane shorter than the surface";
        const uint64_t bytes = (uint64_t)pitch * (minRows - 1u) + minRow;
        if (!bytes || bytes > SWITCH_VIC_USER_MAX_PLANE_BYTES)
            return "plane size exceeds user limit";
        if (addr > UINT64_MAX - bytes)
            return "plane address overflow";

        const uint64_t alignedAddr = addr & ~0xfffULL;
        const uint32_t pageOffset = (uint32_t)(addr & 0xfffULL);
        const uint64_t alignedBytes = ((uint64_t)pageOffset + bytes + 0xfffULL) & ~0xfffULL;
        if (alignedAddr > UINT64_MAX - alignedBytes)
            return "aligned plane address overflow";
        const uint32_t planePages = (uint32_t)(alignedBytes >> 12);
        if (planePages > SWITCH_VIC_USER_MAX_TOTAL_PAGES - pages)
            return "request exceeds total page limit";
        pages += planePages;

        windows[p].userAddr = addr;
        windows[p].userBytes = bytes;
        windows[p].alignedAddr = alignedAddr;
        windows[p].alignedBytes = alignedBytes;
        windows[p].pageOffset = pageOffset;
        windows[p].pageCount = planePages;
        windows[p].pitch = pitch;
        windows[p].rowBytes = minRow;
        windows[p].rows = minRows;
        windows[p].writable = source ? 0u : 1u;
    }

    if (!source) {
        for (uint32_t i = 0; i < fmt->planes; ++i) {
            for (uint32_t j = i + 1; j < fmt->planes; ++j) {
                if (switch_vic_user_ranges_overlap(windows[i].userAddr, windows[i].userBytes, windows[j].userAddr,
                                                   windows[j].userBytes))
                    return "destination planes overlap";
            }
        }
    }

    *planeCount = fmt->planes;
    *totalPages = pages;
    return NULL;  // NOLINT(modernize-use-nullptr): C too
}

static inline void switch_vic_user_image_init(const SwitchVICUserBuffer *buf,
                                              const uint64_t planeIova[TEGRA_VIC_MAX_PLANES],
                                              const SwitchVICUserPlaneWindow windows[TEGRA_VIC_MAX_PLANES],
                                              TegraVICImage *im)
{
    memset(im, 0, sizeof(*im));
    im->format = tegra_vic_format(buf->fourcc);
    im->width = buf->width;
    im->height = buf->height;
    im->lastRowExact = 1;
    for (uint32_t p = 0; p < im->format->planes; ++p) {
        im->pitch[p] = buf->planePitch[p];
        im->rows[p] = buf->planeRows[p];
        im->base[p] = planeIova[p] + windows[p].pageOffset;
        im->span[p] = windows[p].alignedBytes - windows[p].pageOffset;
    }
    im->standard = buf->colorMatrix ? buf->colorMatrix - 1u : TEGRA_VIC_YCC_601;
    im->chromaSite = buf->chromaSite;
}

static inline const char *switch_vic_user_transform_validate(const SwitchVICUserTransformRequest *req,
                                                             const TegraVICTraits *traits,
                                                             SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES],
                                                             uint32_t *srcPlanes,
                                                             SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES],
                                                             uint32_t *dstPlanes, uint32_t *totalPages)
{
    if (!req || !traits || !srcWin || !srcPlanes || !dstWin || !dstPlanes || !totalPages)
        return "null transform request";
    if (req->magic != SWITCH_VIC_USER_ABI_MAGIC || req->version != SWITCH_VIC_USER_ABI_VERSION)
        return "bad user ABI magic or version";
    if (req->flags & ~SWITCH_VIC_USER_VALID_FLAGS)
        return "unknown user transform flags";
    if (req->transform > 7u)
        return "transform outside the 8 flips and rotations";

    *srcPlanes = 0;
    *dstPlanes = 0;
    *totalPages = 0;

    const char *why = switch_vic_user_buffer_windows(&req->dst, false, traits, dstWin, dstPlanes, totalPages);
    if (why)
        return why;

    const bool fill = (req->flags & SWITCH_VIC_USER_FILL) != 0;
    if (!fill) {
        why = switch_vic_user_buffer_windows(&req->src, true, traits, srcWin, srcPlanes, totalPages);
        if (why)
            return why;
        for (uint32_t s = 0; s < *srcPlanes; ++s) {
            for (uint32_t d = 0; d < *dstPlanes; ++d) {
                if (switch_vic_user_ranges_overlap(srcWin[s].alignedAddr, srcWin[s].alignedBytes, dstWin[d].alignedAddr,
                                                   dstWin[d].alignedBytes))
                    return "source and destination pages overlap";
            }
        }
    }
    return NULL;  // NOLINT(modernize-use-nullptr): C too
}

static inline const char *switch_vic_user_transform_build(const SwitchVICUserTransformRequest *req,
                                                          const TegraVICTraits *traits,
                                                          const uint64_t srcIova[TEGRA_VIC_MAX_PLANES],
                                                          const SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES],
                                                          const uint64_t dstIova[TEGRA_VIC_MAX_PLANES],
                                                          const SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES],
                                                          uint64_t configAddr, uint64_t filterAddr, TegraVICJob *job)
{
    TegraVICImage srcIm = {};
    TegraVICImage dstIm = {};
    switch_vic_user_image_init(&req->dst, dstIova, dstWin, &dstIm);

    TegraVICOp op = {};
    op.dstX = req->dstX;
    op.dstY = req->dstY;
    op.dstW = req->dstW;
    op.dstH = req->dstH;
    if (!op.dstW || !op.dstH) {
        op.dstX = 0;
        op.dstY = 0;
        op.dstW = req->dst.width;
        op.dstH = req->dst.height;
    }

    const bool fill = (req->flags & SWITCH_VIC_USER_FILL) != 0;
    if (fill) {
        const uint32_t c = req->fillArgb8;
        tegra_vic_rgb_fill(&op, (c >> 16) & 0xffu, (c >> 8) & 0xffu, c & 0xffu, (c >> 24) & 0xffu);
    } else {
        switch_vic_user_image_init(&req->src, srcIova, srcWin, &srcIm);
        op.srcX = req->srcX;
        op.srcY = req->srcY;
        op.srcW = req->srcW;
        op.srcH = req->srcH;
        if (!op.srcW || !op.srcH) {
            op.srcX = 0;
            op.srcY = 0;
            op.srcW = (uint64_t)req->src.width << 16;
            op.srcH = (uint64_t)req->src.height << 16;
        }
        op.transform = req->transform;
        op.nearest = (req->flags & SWITCH_VIC_USER_NEAREST) ? 1u : 0u;
        op.alphaOverride = (req->flags & SWITCH_VIC_USER_ALPHA_OVERRIDE) ? 1u : 0u;
        op.alphaOverride8 = req->alphaOverride8;
    }

    return tegra_vic_build(fill ? NULL : &srcIm, &dstIm, &op, traits, configAddr, filterAddr,
                           job);  // NOLINT(modernize-use-nullptr): C too
}

static inline const char *
switch_vic_user_compose_validate(const SwitchVICUserComposeRequest *req, const TegraVICTraits *traits,
                                 SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES],
                                 uint32_t srcPlanes[TEGRA_VIC_COMPOSE_MAX_SLOTS],
                                 SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES], uint32_t *dstPlanes,
                                 uint32_t *totalPages)
{
    if (!req || !traits || !srcWin || !srcPlanes || !dstWin || !dstPlanes || !totalPages)
        return "null compose request";
    if (req->magic != SWITCH_VIC_USER_ABI_MAGIC || req->version != SWITCH_VIC_USER_ABI_VERSION)
        return "bad user ABI magic or version";
    if (req->flags & ~SWITCH_VIC_USER_COMPOSE_VALID_FLAGS)
        return "unknown user compose flags";
    if (req->reserved)
        return "nonzero reserved compose field";
    if (!req->layerCount || req->layerCount > TEGRA_VIC_COMPOSE_MAX_SLOTS)
        return "slot count outside 1..8";

    *dstPlanes = 0;
    *totalPages = 0;

    const char *why = switch_vic_user_buffer_windows(&req->dst, false, traits, dstWin, dstPlanes, totalPages);
    if (why)
        return why;

    for (uint32_t i = 0; i < req->layerCount; ++i) {
        if (req->layers[i].reserved)
            return "nonzero reserved layer field";
        why = switch_vic_user_buffer_windows(&req->layers[i].src, true, traits, srcWin[i], &srcPlanes[i], totalPages);
        if (why)
            return why;
        for (uint32_t s = 0; s < srcPlanes[i]; ++s) {
            for (uint32_t d = 0; d < *dstPlanes; ++d) {
                if (switch_vic_user_ranges_overlap(srcWin[i][s].alignedAddr, srcWin[i][s].alignedBytes,
                                                   dstWin[d].alignedAddr, dstWin[d].alignedBytes))
                    return "source and destination pages overlap";
            }
        }
    }
    return NULL;  // NOLINT(modernize-use-nullptr): C too
}

static inline const char *
switch_vic_user_compose_build(const SwitchVICUserComposeRequest *req, const TegraVICTraits *traits,
                              const uint64_t srcIova[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES],
                              const SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES],
                              const uint64_t dstIova[TEGRA_VIC_MAX_PLANES],
                              const SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES], uint64_t configAddr,
                              uint64_t filterAddr, TegraVICJob *job)
{
    TegraVICImage dstIm = {};
    switch_vic_user_image_init(&req->dst, dstIova, dstWin, &dstIm);

    TegraVICRect target = req->target;
    if (!target.width || !target.height) {
        target.x = 0;
        target.y = 0;
        target.width = req->dst.width;
        target.height = req->dst.height;
    }

    TegraVICImage srcIm[TEGRA_VIC_COMPOSE_MAX_SLOTS] = {};
    TegraVICComposeSlot slots[TEGRA_VIC_COMPOSE_MAX_SLOTS] = {};
    for (uint32_t i = 0; i < req->layerCount; ++i) {
        const SwitchVICUserComposeLayer *layer = &req->layers[i];
        switch_vic_user_image_init(&layer->src, srcIova[i], srcWin[i], &srcIm[i]);
        slots[i].source = &srcIm[i];
        slots[i].srcX = layer->srcX;
        slots[i].srcY = layer->srcY;
        slots[i].srcW = layer->srcW;
        slots[i].srcH = layer->srcH;
        if (!slots[i].srcW || !slots[i].srcH) {
            slots[i].srcX = 0;
            slots[i].srcY = 0;
            slots[i].srcW = (uint64_t)layer->src.width << 16;
            slots[i].srcH = (uint64_t)layer->src.height << 16;
        }
        slots[i].dstX = layer->dstX;
        slots[i].dstY = layer->dstY;
        slots[i].dstW = layer->dstW;
        slots[i].dstH = layer->dstH;
        slots[i].blend = layer->blend;
        slots[i].alpha10 = layer->alpha10;
        slots[i].nearest = layer->nearest;
    }

    TegraVICComposeBackground bg = {};
    const TegraVICComposeBackground *bgPtr = NULL;  // NOLINT(modernize-use-nullptr): C too
    if (req->flags & SWITCH_VIC_USER_COMPOSE_BG) {
        const uint32_t c = req->bgArgb8;
        const uint32_t r = (c >> 16) & 0xffu;
        const uint32_t g = (c >> 8) & 0xffu;
        const uint32_t b = c & 0xffu;
        const uint32_t a = (c >> 24) & 0xffu;
        bg.r10 = (r << 2) | (r >> 6);
        bg.g10 = (g << 2) | (g >> 6);
        bg.b10 = (b << 2) | (b >> 6);
        bg.a10 = (a << 2) | (a >> 6);
        bgPtr = &bg;
    }

    return tegra_vic_compose_build_ex(slots, req->layerCount, &dstIm, &target, bgPtr, traits, configAddr, filterAddr,
                                      job);
}

#ifdef __cplusplus
}
#endif

#endif
