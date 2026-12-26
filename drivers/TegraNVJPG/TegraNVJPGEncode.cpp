// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef KERNEL
#include <IOKit/IOLib.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "TegraNVJPGEncode.h"

namespace {

constexpr uint8_t kZigzagToNatural[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// ITU-T T.81 Table K.1 (luminance) and Table K.2 (chrominance) in natural 8x8 row-major order.
constexpr uint8_t kStdLumaNatural[64] = {
    16, 11,  10,  16, 24, 40, 51, 61, 12,  12,  14,  19,  26, 58, 60, 55,  14,  13,  16,  24, 40, 57,
    69, 56,  14,  17, 22, 29, 51, 87, 80,  62,  18,  22,  37, 56, 68, 109, 103, 77,  24,  35, 55, 64,
    81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98,  112, 100, 103, 99,
};

constexpr uint8_t kStdChromaNatural[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

constexpr uint8_t kStdDcVals[DCVALUEITEM] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

struct InputFormatSpec {
    uint32_t inputType;
    uint32_t yuvMemoryMode;
    uint32_t chromaFormat;
    uint32_t planes;
    uint32_t mcuW;
    uint32_t mcuH;
};

uint8_t scaleQuantEntry(uint8_t base, uint32_t scale)
{
    const uint32_t scaled = (static_cast<uint32_t>(base) * scale + 50u) / 100u;
    if (scaled < 1u)
        return 1u;
    if (scaled > 255u)
        return 255u;
    return static_cast<uint8_t>(scaled);
}

void buildHuffmanSymbols(const uint8_t bits[16], const uint8_t *vals, uint32_t symbolCount, huffman_symbol_s *out,
                         uint32_t outCount)
{
    memset(out, 0, static_cast<size_t>(outCount) * sizeof(huffman_symbol_s));
    uint32_t code = 0;
    uint32_t idx = 0;
    for (uint32_t len = 1; len <= 16; ++len) {
        const uint32_t count = bits[len - 1];
        for (uint32_t i = 0; i < count; ++i) {
            if (idx < symbolCount) {
                const uint8_t sym = vals[idx];
                if (sym < outCount) {
                    out[sym].length = static_cast<uint16_t>(len);
                    out[sym].value = static_cast<uint16_t>(code);
                }
            }
            ++idx;
            ++code;
        }
        code <<= 1;
    }
}

const char *resolveRgbChroma(uint32_t subsampling, InputFormatSpec *spec)
{
    switch (subsampling) {
    case TEGRA_NVJPG_SUB_420:
        spec->chromaFormat = TEGRA_NVJPG_ENC_CHROMA_420;
        spec->mcuW = 16;
        spec->mcuH = 16;
        return nullptr;
    case TEGRA_NVJPG_SUB_422:
        spec->chromaFormat = TEGRA_NVJPG_ENC_CHROMA_422H;
        spec->mcuW = 16;
        spec->mcuH = 8;
        return nullptr;
    case TEGRA_NVJPG_SUB_444:
        spec->chromaFormat = TEGRA_NVJPG_ENC_CHROMA_444;
        spec->mcuW = 8;
        spec->mcuH = 8;
        return nullptr;
    default:
        return "unsupported encode subsampling";
    }
}

const char *resolveInputFormat(uint32_t fourcc, uint32_t subsampling, InputFormatSpec *spec)
{
    *spec = {};
    switch (fourcc) {
    case TEGRA_NVJPG_FOURCC('4', '2', '0', 'f'):
    case TEGRA_NVJPG_FOURCC('4', '2', '0', 'v'):
        if (subsampling != TEGRA_NVJPG_SUB_420)
            return "NV12 encode requires 4:2:0 subsampling";
        spec->inputType = TEGRA_NVJPG_ENC_INPUT_YUV;
        spec->yuvMemoryMode = TEGRA_NVJPG_MEMORY_NV12;
        spec->chromaFormat = TEGRA_NVJPG_ENC_CHROMA_420;
        spec->planes = 2;
        spec->mcuW = 16;
        spec->mcuH = 16;
        return nullptr;
    case TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'):
        spec->inputType = TEGRA_NVJPG_ENC_INPUT_BGRA;
        spec->planes = 1;
        return resolveRgbChroma(subsampling, spec);
    case TEGRA_NVJPG_FOURCC('R', 'G', 'B', 'A'):
        spec->inputType = TEGRA_NVJPG_ENC_INPUT_RGBA;
        spec->planes = 1;
        return resolveRgbChroma(subsampling, spec);
    case 0x20:  // kCVPixelFormatType_32ARGB
        spec->inputType = TEGRA_NVJPG_ENC_INPUT_ARGB;
        spec->planes = 1;
        return resolveRgbChroma(subsampling, spec);
    case TEGRA_NVJPG_FOURCC('y', 'u', 'v', 'f'):
    case TEGRA_NVJPG_FOURCC('y', 'u', 'v', 's'):
        if (subsampling != TEGRA_NVJPG_SUB_422)
            return "YUY2 encode requires 4:2:2 subsampling";
        spec->inputType = TEGRA_NVJPG_ENC_INPUT_YUV;
        spec->yuvMemoryMode = TEGRA_NVJPG_MEMORY_YUY2;
        spec->chromaFormat = TEGRA_NVJPG_ENC_CHROMA_422H;
        spec->planes = 1;
        spec->mcuW = 16;
        spec->mcuH = 8;
        return nullptr;
    case TEGRA_NVJPG_FOURCC('2', 'v', 'u', 'y'):
        return "2vuy (UYVY) byte order unsupported by NVJPG YUY2";
    default:
        return "unsupported encode source pixel format";
    }
}

struct PlaneBounds {
    uint64_t minRow;
    uint64_t rows;
    uint64_t padRow;
    uint64_t padRows;
};

PlaneBounds sourcePlaneBounds(const InputFormatSpec &spec, const TegraNVJPGEncodePlan &plan, uint32_t plane)
{
    if (spec.inputType != TEGRA_NVJPG_ENC_INPUT_YUV) {
        return {4ULL * plan.width, plan.height, tegra_nvjpg_align(4ULL * plan.jpegWidth, 64), plan.jpegHeight};
    }
    if (spec.yuvMemoryMode == TEGRA_NVJPG_MEMORY_YUY2) {
        return {4ULL * ((static_cast<uint64_t>(plan.width) + 1ULL) / 2ULL), plan.height,
                tegra_nvjpg_align(2ULL * plan.jpegWidth, 64), plan.jpegHeight};
    }
    if (plane == 0)
        return {plan.width, plan.height, tegra_nvjpg_align(plan.jpegWidth, 64), plan.jpegHeight};
    return {2ULL * ((static_cast<uint64_t>(plan.width) + 1ULL) / 2ULL),
            (static_cast<uint64_t>(plan.height) + 1ULL) / 2ULL, tegra_nvjpg_align(plan.jpegWidth, 64),
            plan.jpegHeight / 2u};
}

const char *validateSourceGeometry(const TegraNVJPGSurface *src, const InputFormatSpec &spec, uint64_t sink,
                                   TegraNVJPGEncodePlan *plan, uint32_t *kind)
{
    const uint32_t surfacePlanes = src->planes ? src->planes : 1u;
    if (surfacePlanes != spec.planes) {
        *kind = TEGRA_NVJPG_PLAN_BAD;
        return "source plane count";
    }
    uint64_t visibleEnd[2] = {};
    uint64_t readEnd = 0;
    for (uint32_t p = 0; p < spec.planes; ++p) {
        const PlaneBounds b = sourcePlaneBounds(spec, *plan, p);
        const uint64_t stride = src->planeBytesPerRow[p];
        if (stride < b.minRow || stride > 0xffffffffULL) {
            *kind = TEGRA_NVJPG_PLAN_BAD;
            return "source stride below row";
        }
        if ((stride & 63ULL) != 0) {
            *kind = TEGRA_NVJPG_PLAN_UNSUPPORTED;
            return "source stride not 64-byte aligned";
        }
        if (stride < b.padRow) {
            *kind = TEGRA_NVJPG_PLAN_UNSUPPORTED;
            return "source stride narrower than aligned MCU row";
        }
        const uint64_t start = src->planeOffset[p];
        if ((start & 0xffULL) != 0) {
            *kind = TEGRA_NVJPG_PLAN_UNSUPPORTED;
            return "source plane not 256-byte aligned";
        }
        const uint64_t span = (b.rows - 1ULL) * stride + b.minRow;
        if (start > src->length || span > src->length - start) {
            *kind = TEGRA_NVJPG_PLAN_BAD;
            return "source plane runs past surface";
        }
        visibleEnd[p] = start + span;
        const uint64_t paddedSpan = (b.padRows - 1ULL) * stride + b.padRow;
        if (start + paddedSpan > readEnd)
            readEnd = start + paddedSpan;
        plan->planeStart[p] = start;
        plan->stride[p] = static_cast<uint32_t>(stride);
    }
    if (spec.planes == 2 && plan->planeStart[0] < visibleEnd[1] && visibleEnd[0] > plan->planeStart[1]) {
        *kind = TEGRA_NVJPG_PLAN_BAD;
        return "source planes overlap";
    }
    if (readEnd > src->length && readEnd - src->length > sink) {
        *kind = TEGRA_NVJPG_PLAN_UNSUPPORTED;
        return "source MCU read padding exceeds sink";
    }
    plan->srcReadEnd = readEnd > src->length ? readEnd : src->length;
    return nullptr;
}

bool anyNonZero(const uint8_t table[64])
{
    for (uint32_t i = 0; i < 64; ++i) {
        if (table[i] != 0)
            return true;
    }
    return false;
}

bool allNonZero(const uint8_t table[64])
{
    for (uint32_t i = 0; i < 64; ++i) {
        if (table[i] == 0)
            return false;
    }
    return true;
}

const char *resolveQuantTables(uint32_t quality, const uint8_t *customLuma, const uint8_t *customChroma,
                               TegraNVJPGEncodePlan *plan, nvjpg_enc_drv_pic_setup_s *setup, uint32_t *kind)
{
    const bool hasCustom =
        (customLuma != nullptr && anyNonZero(customLuma)) || (customChroma != nullptr && anyNonZero(customChroma));
    if (hasCustom) {
        if (!customLuma || !customChroma || !allNonZero(customLuma) || !allNonZero(customChroma)) {
            *kind = TEGRA_NVJPG_PLAN_BAD;
            return "custom quantisation table has zero entry";
        }
        memcpy(plan->quantLuma, customLuma, sizeof(plan->quantLuma));
        memcpy(plan->quantChroma, customChroma, sizeof(plan->quantChroma));
    } else {
        tegra_nvjpg_encode_quality_tables(quality, plan->quantLuma, plan->quantChroma);
    }
    for (uint32_t z = 0; z < 64; ++z) {
        const uint32_t nat = kZigzagToNatural[z];
        setup->quantLumaFactor[nat] = tegra_nvjpg_encode_quant_factor(plan->quantLuma[z]);
        setup->quantChromaFactor[nat] = tegra_nvjpg_encode_quant_factor(plan->quantChroma[z]);
    }
    return nullptr;
}

void writeBe16(uint8_t *p, uint16_t value)
{
    p[0] = static_cast<uint8_t>(value >> 8);
    p[1] = static_cast<uint8_t>(value & 0xffu);
}

size_t emitDqt(uint8_t *out, uint8_t tableId, const uint8_t quant[64])
{
    out[0] = 0xff;
    out[1] = 0xdb;
    writeBe16(out + 2, 67u);
    out[4] = tableId;
    memcpy(out + 5, quant, 64);
    return 69u;
}

size_t emitDht(uint8_t *out, uint8_t tcTh, const uint8_t bits[16], const uint8_t *vals, uint32_t count)
{
    out[0] = 0xff;
    out[1] = 0xc4;
    writeBe16(out + 2, static_cast<uint16_t>(19u + count));
    out[4] = tcTh;
    memcpy(out + 5, bits, 16);
    memcpy(out + 21, vals, count);
    return 21u + count;
}

}  // namespace

extern "C" uint16_t tegra_nvjpg_encode_quant_factor(uint8_t q)
{
    const uint32_t denom = q ? static_cast<uint32_t>(q) : 1u;
    const uint32_t factor = (1u << 15) / denom;
    return static_cast<uint16_t>(factor > 0x7fffu ? 0x7fffu : factor);
}

extern "C" void tegra_nvjpg_encode_quality_tables(uint32_t quality, uint8_t lumaZigzag[64], uint8_t chromaZigzag[64])
{
    uint32_t q = quality;
    if (q < 1u) {
        q = 1u;
    } else if (q > 100u) {
        q = 100u;
    }
    const uint32_t scale = q < 50u ? (5000u / q) : (200u - 2u * q);
    for (uint32_t z = 0; z < 64; ++z) {
        const uint32_t nat = kZigzagToNatural[z];
        lumaZigzag[z] = scaleQuantEntry(kStdLumaNatural[nat], scale);
        chromaZigzag[z] = scaleQuantEntry(kStdChromaNatural[nat], scale);
    }
}

extern "C" void tegra_nvjpg_encode_fill_huffman(nvjpg_enc_drv_pic_setup_s *setup)
{
    buildHuffmanSymbols(kTegraNVJPGStdBits[0][0], kStdDcVals, DCVALUEITEM, setup->hfDcLuma, DCVALUEITEM);
    buildHuffmanSymbols(kTegraNVJPGStdBits[1][0], kTegraNVJPGStdAcVals[0], 162u, setup->hfAcLuma, ACVALUEITEM);
    buildHuffmanSymbols(kTegraNVJPGStdBits[0][1], kStdDcVals, DCVALUEITEM, setup->hfDcChroma, DCVALUEITEM);
    buildHuffmanSymbols(kTegraNVJPGStdBits[1][1], kTegraNVJPGStdAcVals[1], 162u, setup->hfAcChroma, ACVALUEITEM);
}

extern "C" const char *tegra_nvjpg_encode_plan(const TegraNVJPGEncodeArgs *args, TegraNVJPGEncodePlan *plan,
                                               nvjpg_enc_drv_pic_setup_s *setup, uint32_t *kind)
{
    memset(plan, 0, sizeof(*plan));
    memset(setup, 0, sizeof(*setup));
    *kind = TEGRA_NVJPG_PLAN_BAD;
    if (!args || !args->request || !args->src || !args->dst)
        return "missing encode argument";
    const TegraNVJPGEncodeRequest *r = args->request;
    const TegraNVJPGSurface *src = args->src;
    const TegraNVJPGSurface *dst = args->dst;
    if (r->dst_size < 7u || r->width < 4u || r->height < 2u || r->src_id == r->dst_id)
        return "sizes or surface IDs outside Apple's bounds";
    if (dst->protection)
        return "protected destination";
    if (r->width > src->width || r->height > src->height)
        return "request size exceeds source surface";
    *kind = TEGRA_NVJPG_PLAN_UNSUPPORTED;
    if (r->width > TEGRA_NVJPG_MAX_SIDE || r->height > TEGRA_NVJPG_MAX_SIDE)
        return "size above 16384";
    if (r->x_offset || r->y_offset)
        return "cropped encode";
    if ((r->out_width && r->out_width != r->width) || (r->out_height && r->out_height != r->height))
        return "scaled encode";
    if (static_cast<uint64_t>(r->width) * r->height < TEGRA_NVJPG_ENCODE_MIN_PIXELS)
        return "image below hardware encode pixel threshold";
    InputFormatSpec spec = {};
    if (const char *why = resolveInputFormat(src->fourcc, r->subsampling, &spec))
        return why;
    plan->planes = spec.planes;
    plan->chromaFormat = spec.chromaFormat;
    plan->inputType = spec.inputType;
    plan->yuvMemoryMode = spec.yuvMemoryMode;
    plan->width = r->width;
    plan->height = r->height;
    plan->widthMcu = (r->width + spec.mcuW - 1u) / spec.mcuW;
    plan->heightMcu = (r->height + spec.mcuH - 1u) / spec.mcuH;
    plan->jpegWidth = plan->widthMcu * spec.mcuW;
    plan->jpegHeight = plan->heightMcu * spec.mcuH;
    if (const char *why = validateSourceGeometry(src, spec, args->sink, plan, kind))
        return why;
    const uint64_t dstCapacity = r->dst_size < dst->length ? r->dst_size : dst->length;
    if (dstCapacity < 7u) {
        *kind = TEGRA_NVJPG_PLAN_BAD;
        return "destination surface too small";
    }
    if (dstCapacity <= TEGRA_NVJPG_ENCODE_HEADER_BYTES + 2u) {
        *kind = TEGRA_NVJPG_PLAN_OVERRUN;
        return "destination buffer too small for JPEG header";
    }
    plan->headerBytes = TEGRA_NVJPG_ENCODE_HEADER_BYTES;
    plan->dstCapacity = dstCapacity;
    if (const char *why = resolveQuantTables(r->quality, args->customLuma, args->customChroma, plan, setup, kind))
        return why;
    setup->bitstream_start_off = plan->headerBytes;
    // Reserve 2 bytes so CPU can always append EOI (0xFF 0xD9) if hardware omits it.
    setup->bitstream_buf_size = static_cast<uint32_t>(dstCapacity - plan->headerBytes - 2u);
    setup->luma_stride = plan->stride[0];
    setup->chroma_stride = plan->planes > 1u ? plan->stride[1] : 0u;
    setup->inputType = plan->inputType;
    setup->chromaFormat = plan->chromaFormat;
    setup->tilingMode = TEGRA_NVJPG_TILE_PITCH;
    setup->gobHeight = 0u;
    setup->yuvMemoryMode = plan->yuvMemoryMode;
    setup->imageWidth = static_cast<uint16_t>(plan->width);
    setup->imageHeight = static_cast<uint16_t>(plan->height);
    setup->jpegWidth = static_cast<uint16_t>(plan->jpegWidth);
    setup->jpegHeight = static_cast<uint16_t>(plan->jpegHeight);
    setup->widthMcu = plan->widthMcu;
    setup->heightMcu = plan->heightMcu;
    setup->totalMcu = plan->widthMcu * plan->heightMcu;
    setup->restartInterval = 0u;
    tegra_nvjpg_encode_fill_huffman(setup);
    *kind = TEGRA_NVJPG_PLAN_OK;
    return nullptr;
}

extern "C" size_t tegra_nvjpg_encode_write_header(const TegraNVJPGEncodePlan *plan, uint8_t *out, size_t capacity)
{
    if (!plan || !out || capacity < TEGRA_NVJPG_ENCODE_HEADER_BYTES)
        return 0;
    uint8_t ySamp = 0x22;
    if (plan->chromaFormat == TEGRA_NVJPG_ENC_CHROMA_422H) {
        ySamp = 0x21;
    } else if (plan->chromaFormat == TEGRA_NVJPG_ENC_CHROMA_444) {
        ySamp = 0x11;
    }
    size_t at = 0;
    out[at++] = 0xff;
    out[at++] = 0xd8;
    static constexpr uint8_t kApp0[18] = {
        0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
    };
    memcpy(out + at, kApp0, sizeof(kApp0));
    at += sizeof(kApp0);
    at += emitDqt(out + at, 0x00, plan->quantLuma);
    at += emitDqt(out + at, 0x01, plan->quantChroma);
    out[at++] = 0xff;
    out[at++] = 0xc0;
    writeBe16(out + at, 17u);
    at += 2;
    out[at++] = 8u;
    writeBe16(out + at, static_cast<uint16_t>(plan->height));
    at += 2;
    writeBe16(out + at, static_cast<uint16_t>(plan->width));
    at += 2;
    out[at++] = 3u;
    out[at++] = 1u;
    out[at++] = ySamp;
    out[at++] = 0u;
    out[at++] = 2u;
    out[at++] = 0x11u;
    out[at++] = 1u;
    out[at++] = 3u;
    out[at++] = 0x11u;
    out[at++] = 1u;
    at += emitDht(out + at, 0x00, kTegraNVJPGStdBits[0][0], kStdDcVals, DCVALUEITEM);
    at += emitDht(out + at, 0x10, kTegraNVJPGStdBits[1][0], kTegraNVJPGStdAcVals[0], 162u);
    at += emitDht(out + at, 0x01, kTegraNVJPGStdBits[0][1], kStdDcVals, DCVALUEITEM);
    at += emitDht(out + at, 0x11, kTegraNVJPGStdBits[1][1], kTegraNVJPGStdAcVals[1], 162u);
    static constexpr uint8_t kSos[14] = {
        0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00,
    };
    memcpy(out + at, kSos, sizeof(kSos));
    at += sizeof(kSos);
    return at;
}
