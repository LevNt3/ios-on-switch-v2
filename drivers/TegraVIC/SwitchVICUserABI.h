// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_VIC_USER_ABI_H
#define SWITCH_VIC_USER_ABI_H

#include <stddef.h>
#include <stdint.h>
#include "TegraVICCompose.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_VIC_USER_ABI_MAGIC   0x56494332u
#define SWITCH_VIC_USER_ABI_VERSION 1u

#define SWITCH_VIC_SEL_USER_TRANSFORM 0x56490001u
#define SWITCH_VIC_SEL_USER_COMPOSE   0x56490002u

#define SWITCH_VIC_USER_NEAREST        (1u << 0)
#define SWITCH_VIC_USER_ALPHA_OVERRIDE (1u << 1)
#define SWITCH_VIC_USER_FILL           (1u << 2)
#define SWITCH_VIC_USER_VALID_FLAGS    (SWITCH_VIC_USER_NEAREST | SWITCH_VIC_USER_ALPHA_OVERRIDE | SWITCH_VIC_USER_FILL)

#define SWITCH_VIC_USER_COMPOSE_BG          (1u << 0)
#define SWITCH_VIC_USER_COMPOSE_VALID_FLAGS SWITCH_VIC_USER_COMPOSE_BG

#define SWITCH_VIC_USER_MAX_PLANE_BYTES (64ULL << 20)
#define SWITCH_VIC_USER_MAX_TOTAL_PAGES 32768u

typedef struct {
    uint64_t planeAddr[TEGRA_VIC_MAX_PLANES];
    uint32_t planePitch[TEGRA_VIC_MAX_PLANES];
    uint32_t planeRows[TEGRA_VIC_MAX_PLANES];
    uint32_t fourcc;
    uint32_t width;
    uint32_t height;
    uint32_t colorMatrix;
    uint32_t chromaSite;
    uint32_t reserved;
} SwitchVICUserBuffer;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t transform;
    SwitchVICUserBuffer src;
    SwitchVICUserBuffer dst;
    uint64_t srcX, srcY, srcW, srcH;
    uint32_t dstX, dstY, dstW, dstH;
    uint32_t alphaOverride8;
    uint32_t fillArgb8;
} SwitchVICUserTransformRequest;

typedef struct {
    SwitchVICUserBuffer src;
    uint64_t srcX, srcY, srcW, srcH;
    uint32_t dstX, dstY, dstW, dstH;
    uint32_t blend;
    uint32_t alpha10;
    uint32_t nearest;
    uint32_t reserved;
} SwitchVICUserComposeLayer;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t layerCount;
    uint32_t flags;
    SwitchVICUserBuffer dst;
    TegraVICRect target;
    uint32_t bgArgb8;
    uint32_t reserved;
    SwitchVICUserComposeLayer layers[TEGRA_VIC_COMPOSE_MAX_SLOTS];
} SwitchVICUserComposeRequest;

#ifdef __cplusplus
static_assert(sizeof(SwitchVICUserBuffer) == 0x48, "SwitchVICUserBuffer size");
static_assert(sizeof(SwitchVICUserTransformRequest) == 0xd8, "SwitchVICUserTransformRequest size");
static_assert(sizeof(SwitchVICUserComposeLayer) == 0x88, "SwitchVICUserComposeLayer size");
static_assert(sizeof(SwitchVICUserComposeRequest) == 0x4b0, "SwitchVICUserComposeRequest size");
static_assert(sizeof(SwitchVICUserComposeRequest) <= 4096, "inline IOKit struct limit");
#else
_Static_assert(sizeof(SwitchVICUserBuffer) == 0x48, "SwitchVICUserBuffer size");
_Static_assert(sizeof(SwitchVICUserTransformRequest) == 0xd8, "SwitchVICUserTransformRequest size");
_Static_assert(sizeof(SwitchVICUserComposeLayer) == 0x88, "SwitchVICUserComposeLayer size");
_Static_assert(sizeof(SwitchVICUserComposeRequest) == 0x4b0, "SwitchVICUserComposeRequest size");
_Static_assert(sizeof(SwitchVICUserComposeRequest) <= 4096, "inline IOKit struct limit");
#endif

#ifdef __cplusplus
}
#endif

#endif
