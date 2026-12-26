// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TEGRA_NVJPG_ENCODE_H
#define TEGRA_NVJPG_ENCODE_H

#include <stddef.h>
#include <stdint.h>
#include "TegraNVJPGRequest.h"
#include "nvidia/nvjpg_drv.h"

#ifdef __cplusplus
extern "C" {
#endif

// Below 16384 pixels (128x128), CPU software encoding avoids setup and DMA cache overhead.
#define TEGRA_NVJPG_ENCODE_MIN_PIXELS 16384u
// SOI(2) + APP0(18) + DQT0(69) + DQT1(69) + SOF0(19) + DHTx4(432) + SOS(14).
#define TEGRA_NVJPG_ENCODE_HEADER_BYTES 623u
// Encoder firmware (nvjpg.bin) sets error_status = 1 on BDMA bitstream buffer overflow.
#define TEGRA_NVJPG_ENC_ERR_OVERFLOW 1u

// nvjpg_enc_drv_pic_setup_s::inputType values.
enum {
    TEGRA_NVJPG_ENC_INPUT_YUV = 0,
    TEGRA_NVJPG_ENC_INPUT_RGBA = 3,
    TEGRA_NVJPG_ENC_INPUT_BGRA = 4,
    TEGRA_NVJPG_ENC_INPUT_ARGB = 6
};

// nvjpg_enc_drv_pic_setup_s::chromaFormat values (inverted order from the decoder enum).
enum {
    TEGRA_NVJPG_ENC_CHROMA_444 = 0,
    TEGRA_NVJPG_ENC_CHROMA_422H = 1,
    TEGRA_NVJPG_ENC_CHROMA_422V = 2,
    TEGRA_NVJPG_ENC_CHROMA_420 = 3
};

typedef struct {
    const TegraNVJPGEncodeRequest *request;
    const TegraNVJPGSurface *src;
    const TegraNVJPGSurface *dst;
    const uint8_t *customLuma;    // optional 64-byte zig-zag DQT table (+0x5c)
    const uint8_t *customChroma;  // optional 64-byte zig-zag DQT table (+0x9c)
    uint64_t sink;                // read-padding sink bytes permitted past src->length
} TegraNVJPGEncodeArgs;

typedef struct {
    uint32_t planes;
    uint32_t chromaFormat;
    uint32_t inputType;
    uint32_t yuvMemoryMode;
    uint32_t width, height;
    uint32_t jpegWidth, jpegHeight;
    uint32_t widthMcu, heightMcu;
    uint32_t headerBytes;
    uint64_t dstCapacity;
    uint64_t planeStart[2];
    uint32_t stride[2];
    uint64_t srcReadEnd;
    uint8_t quantLuma[64];    // zig-zag order for DQT
    uint8_t quantChroma[64];  // zig-zag order for DQT
} TegraNVJPGEncodePlan;

uint16_t tegra_nvjpg_encode_quant_factor(uint8_t q);
void tegra_nvjpg_encode_quality_tables(uint32_t quality, uint8_t lumaZigzag[64], uint8_t chromaZigzag[64]);
void tegra_nvjpg_encode_fill_huffman(nvjpg_enc_drv_pic_setup_s *setup);
const char *tegra_nvjpg_encode_plan(const TegraNVJPGEncodeArgs *args, TegraNVJPGEncodePlan *plan,
                                    nvjpg_enc_drv_pic_setup_s *setup, uint32_t *kind);
size_t tegra_nvjpg_encode_write_header(const TegraNVJPGEncodePlan *plan, uint8_t *out, size_t capacity);

#ifdef __cplusplus
static_assert(sizeof(nvjpg_enc_drv_pic_setup_s) == 0xa00, "NVJPG encoder setup size");
static_assert(sizeof(nvjpg_enc_status) == 0x20, "NVJPG encoder status size");
static_assert(offsetof(nvjpg_enc_drv_pic_setup_s, hfDcLuma) == 0x34 &&
                  offsetof(nvjpg_enc_drv_pic_setup_s, hfAcLuma) == 0x64 &&
                  offsetof(nvjpg_enc_drv_pic_setup_s, hfDcChroma) == 0x464 &&
                  offsetof(nvjpg_enc_drv_pic_setup_s, hfAcChroma) == 0x494 &&
                  offsetof(nvjpg_enc_drv_pic_setup_s, quantLumaFactor) == 0x894 &&
                  offsetof(nvjpg_enc_drv_pic_setup_s, quantChromaFactor) == 0x914,
              "NVJPG encoder setup layout");
}
#else
_Static_assert(sizeof(nvjpg_enc_drv_pic_setup_s) == 0xa00, "NVJPG encoder setup size");
_Static_assert(sizeof(nvjpg_enc_status) == 0x20, "NVJPG encoder status size");
_Static_assert(offsetof(nvjpg_enc_drv_pic_setup_s, hfDcLuma) == 0x34 &&
                   offsetof(nvjpg_enc_drv_pic_setup_s, hfAcLuma) == 0x64 &&
                   offsetof(nvjpg_enc_drv_pic_setup_s, hfDcChroma) == 0x464 &&
                   offsetof(nvjpg_enc_drv_pic_setup_s, hfAcChroma) == 0x494 &&
                   offsetof(nvjpg_enc_drv_pic_setup_s, quantLumaFactor) == 0x894 &&
                   offsetof(nvjpg_enc_drv_pic_setup_s, quantChromaFactor) == 0x914,
               "NVJPG encoder setup layout");
#endif

#endif
