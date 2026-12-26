// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>
#include <jpeglib.h>
#include "../TegraNVJPGEncode.h"
#include "../TegraNVJPGJpeg.h"

namespace {

constexpr uint64_t kSink = 1ULL << 20;

constexpr uint8_t kZigzagToNatural[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

uint64_t alignUp(uint64_t v, uint64_t a)
{
    return (v + a - 1ULL) / a * a;
}

TegraNVJPGSurface makeSourceSurface(uint32_t fourcc, uint32_t w, uint32_t h)
{
    TegraNVJPGSurface s = {};
    s.fourcc = fourcc;
    s.width = w;
    s.height = h;
    if (fourcc == TEGRA_NVJPG_FOURCC('4', '2', '0', 'f') || fourcc == TEGRA_NVJPG_FOURCC('4', '2', '0', 'v')) {
        s.planes = 2;
        s.planeOffset[0] = 0;
        s.planeBytesPerRow[0] = alignUp(w, 64);
        s.planeHeight[0] = h;
        s.planeOffset[1] = alignUp(s.planeBytesPerRow[0] * h, 16384);
        s.planeBytesPerRow[1] = alignUp(2ULL * ((w + 1u) / 2u), 64);
        s.planeHeight[1] = (h + 1u) / 2u;
        s.length = alignUp(s.planeOffset[1] + s.planeBytesPerRow[1] * s.planeHeight[1], 16384);
    } else {
        const uint64_t rowBytes =
            (fourcc == TEGRA_NVJPG_FOURCC('y', 'u', 'v', 'f') || fourcc == TEGRA_NVJPG_FOURCC('y', 'u', 'v', 's') ||
             fourcc == TEGRA_NVJPG_FOURCC('2', 'v', 'u', 'y'))
                ? 4ULL * ((w + 1u) / 2u)
                : 4ULL * w;
        s.planes = 1;
        s.planeOffset[0] = 0;
        s.planeBytesPerRow[0] = alignUp(rowBytes, 64);
        s.planeHeight[0] = h;
        s.length = alignUp(s.planeBytesPerRow[0] * h, 16384);
    }
    return s;
}

TegraNVJPGSurface makeDestSurface(uint64_t bytes)
{
    TegraNVJPGSurface d = {};
    d.fourcc = TEGRA_NVJPG_FOURCC('J', 'P', 'E', 'G');
    d.length = bytes;
    return d;
}

TegraNVJPGEncodeRequest makeRequest(uint32_t w, uint32_t h, uint32_t sub, uint32_t quality, uint32_t dstBytes)
{
    TegraNVJPGEncodeRequest r = {};
    r.src_id = 1;
    r.src_size = 1u << 24;
    r.dst_id = 2;
    r.dst_size = dstBytes;
    r.width = w;
    r.height = h;
    r.quality = quality;
    r.subsampling = sub;
    return r;
}

[[noreturn]] void jpegTestExit(j_common_ptr cinfo)
{
    char msg[JMSG_LENGTH_MAX] = {};
    cinfo->err->format_message(cinfo, msg);
    throw std::runtime_error(msg);
}

void verifyHeaderWithLibjpeg(const std::vector<uint8_t> &jpeg, const TegraNVJPGEncodePlan &plan)
{
    jpeg_decompress_struct cinfo = {};
    jpeg_error_mgr jerr = {};
    cinfo.err = jpeg_std_error(&jerr);
    jerr.error_exit = jpegTestExit;
    jpeg_create_decompress(&cinfo);
    try {
        jpeg_mem_src(&cinfo, jpeg.data(), jpeg.size());
        ASSERT_EQ(jpeg_read_header(&cinfo, TRUE), JPEG_HEADER_OK);
        EXPECT_EQ(cinfo.image_width, plan.width);
        EXPECT_EQ(cinfo.image_height, plan.height);
        EXPECT_EQ(cinfo.num_components, 3);
        EXPECT_TRUE(cinfo.saw_JFIF_marker);
        ASSERT_NE(cinfo.quant_tbl_ptrs[0], nullptr);
        ASSERT_NE(cinfo.quant_tbl_ptrs[1], nullptr);
        for (uint32_t z = 0; z < 64; ++z) {
            const uint32_t nat = kZigzagToNatural[z];
            EXPECT_EQ(cinfo.quant_tbl_ptrs[0]->quantval[nat], plan.quantLuma[z]) << "luma z=" << z;
            EXPECT_EQ(cinfo.quant_tbl_ptrs[1]->quantval[nat], plan.quantChroma[z]) << "chroma z=" << z;
        }
    } catch (const std::exception &e) {
        jpeg_destroy_decompress(&cinfo);
        FAIL() << "libjpeg-turbo rejected generated JPEG header: " << e.what();
    }
    jpeg_destroy_decompress(&cinfo);
}

void verifyHuffmanTable(const huffman_symbol_s *tbl, uint32_t size, const uint8_t bits[16], const uint8_t *vals,
                        uint32_t expectedSymbols)
{
    uint32_t seenCount = 0;
    uint32_t lengthHistogram[17] = {};
    std::set<std::pair<uint16_t, uint16_t>> seenCodes;
    for (uint32_t sym = 0; sym < size; ++sym) {
        const uint16_t len = tbl[sym].length;
        if (len == 0) {
            EXPECT_EQ(tbl[sym].value, 0u) << "unused symbol " << sym << " must have zero value";
            continue;
        }
        ++seenCount;
        if (len > 16u) {
            ADD_FAILURE() << "code length above 16 for symbol " << sym;
            return;
        }
        const uint32_t limit = 1u << len;
        EXPECT_LT(tbl[sym].value, limit - 1u) << "Annex K code must never be all-ones, sym=" << sym;
        ++lengthHistogram[len];
        EXPECT_TRUE(seenCodes.insert({len, tbl[sym].value}).second) << "duplicate codeword";
    }
    EXPECT_EQ(seenCount, expectedSymbols);
    for (uint32_t len = 1; len <= 16; ++len)
        EXPECT_EQ(lengthHistogram[len], bits[len - 1]) << "length " << len;

    uint32_t code = 0;
    uint32_t idx = 0;
    for (uint32_t len = 1; len <= 16; ++len) {
        for (uint32_t i = 0; i < bits[len - 1]; ++i) {
            const uint8_t sym = vals[idx++];
            ASSERT_LT(sym, size);
            EXPECT_EQ(tbl[sym].length, len) << "sym " << static_cast<unsigned>(sym);
            EXPECT_EQ(tbl[sym].value, code) << "sym " << static_cast<unsigned>(sym);
            ++code;
        }
        code <<= 1;
    }
}

}  // namespace

TEST(TegraNVJPGEncode, AcceptsSupportedFormatsAndComputesMcuGeometry)
{
    struct Case {
        uint32_t fourcc, sub, width, height;
        uint32_t wantInput, wantChroma, wantMemMode, wantPlanes, wantJpegW, wantJpegH;
    };

    const Case cases[] = {
        {TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), TEGRA_NVJPG_SUB_420, 128, 128, TEGRA_NVJPG_ENC_INPUT_BGRA,
         TEGRA_NVJPG_ENC_CHROMA_420, 0, 1, 128, 128},
        {TEGRA_NVJPG_FOURCC('R', 'G', 'B', 'A'), TEGRA_NVJPG_SUB_422, 129, 129, TEGRA_NVJPG_ENC_INPUT_RGBA,
         TEGRA_NVJPG_ENC_CHROMA_422H, 0, 1, 144, 136},
        {0x20, TEGRA_NVJPG_SUB_444, 191, 191, TEGRA_NVJPG_ENC_INPUT_ARGB, TEGRA_NVJPG_ENC_CHROMA_444, 0, 1, 192, 192},
        {TEGRA_NVJPG_FOURCC('4', '2', '0', 'f'), TEGRA_NVJPG_SUB_420, 1920, 1080, TEGRA_NVJPG_ENC_INPUT_YUV,
         TEGRA_NVJPG_ENC_CHROMA_420, TEGRA_NVJPG_MEMORY_NV12, 2, 1920, 1088},
        {TEGRA_NVJPG_FOURCC('4', '2', '0', 'v'), TEGRA_NVJPG_SUB_420, 205, 101, TEGRA_NVJPG_ENC_INPUT_YUV,
         TEGRA_NVJPG_ENC_CHROMA_420, TEGRA_NVJPG_MEMORY_NV12, 2, 208, 112},
        {TEGRA_NVJPG_FOURCC('y', 'u', 'v', 'f'), TEGRA_NVJPG_SUB_422, 320, 240, TEGRA_NVJPG_ENC_INPUT_YUV,
         TEGRA_NVJPG_ENC_CHROMA_422H, TEGRA_NVJPG_MEMORY_YUY2, 1, 320, 240},
        {TEGRA_NVJPG_FOURCC('y', 'u', 'v', 's'), TEGRA_NVJPG_SUB_422, 205, 101, TEGRA_NVJPG_ENC_INPUT_YUV,
         TEGRA_NVJPG_ENC_CHROMA_422H, TEGRA_NVJPG_MEMORY_YUY2, 1, 208, 104},
    };
    for (const Case &c : cases) {
        const TegraNVJPGSurface src = makeSourceSurface(c.fourcc, c.width, c.height);
        const TegraNVJPGSurface dst = makeDestSurface(1u << 20);
        const TegraNVJPGEncodeRequest req = makeRequest(c.width, c.height, c.sub, 85, 1u << 20);
        const TegraNVJPGEncodeArgs args = {&req, &src, &dst, nullptr, nullptr, kSink};
        TegraNVJPGEncodePlan plan = {};
        nvjpg_enc_drv_pic_setup_s setup = {};
        uint32_t kind = 99;
        EXPECT_EQ(tegra_nvjpg_encode_plan(&args, &plan, &setup, &kind), nullptr);
        EXPECT_EQ(kind, uint32_t(TEGRA_NVJPG_PLAN_OK));
        EXPECT_EQ(plan.planes, c.wantPlanes);
        EXPECT_EQ(setup.inputType, c.wantInput);
        EXPECT_EQ(setup.chromaFormat, c.wantChroma);
        EXPECT_EQ(setup.yuvMemoryMode, c.wantMemMode);
        EXPECT_EQ(setup.tilingMode, uint32_t(TEGRA_NVJPG_TILE_PITCH));
        EXPECT_EQ(setup.imageWidth, c.width);
        EXPECT_EQ(setup.imageHeight, c.height);
        EXPECT_EQ(setup.jpegWidth, c.wantJpegW);
        EXPECT_EQ(setup.jpegHeight, c.wantJpegH);
        EXPECT_LE(setup.jpegWidth - setup.imageWidth, 15u);
        EXPECT_LE(setup.jpegHeight - setup.imageHeight, 15u);
        EXPECT_EQ(setup.totalMcu, setup.widthMcu * setup.heightMcu);
        EXPECT_EQ(setup.bitstream_start_off, TEGRA_NVJPG_ENCODE_HEADER_BYTES);
        EXPECT_EQ(setup.bitstream_buf_size, (1u << 20) - TEGRA_NVJPG_ENCODE_HEADER_BYTES - 2u);
    }
}

TEST(TegraNVJPGEncode, RefusesUnsupportedFormatsMisalignedStridesTinyImagesAndInvalidBounds)
{
    const auto planOne = [](const TegraNVJPGEncodeRequest &req, const TegraNVJPGSurface &src,
                            const TegraNVJPGSurface &dst, const uint8_t *luma = nullptr,
                            const uint8_t *chroma = nullptr) {
        const TegraNVJPGEncodeArgs args = {&req, &src, &dst, luma, chroma, kSink};
        TegraNVJPGEncodePlan plan = {};
        nvjpg_enc_drv_pic_setup_s setup = {};
        uint32_t kind = 99;
        const char *why = tegra_nvjpg_encode_plan(&args, &plan, &setup, &kind);
        return std::pair<uint32_t, const char *>{kind, why};
    };

    const TegraNVJPGSurface dst = makeDestSurface(1u << 20);

    // Unsupported formats (including 2vuy UYVY whose byte order differs from YUY2).
    for (const uint32_t badFourcc : {TEGRA_NVJPG_FOURCC('2', 'v', 'u', 'y'), TEGRA_NVJPG_FOURCC('4', '2', '2', 'f'),
                                     TEGRA_NVJPG_FOURCC('4', '4', '4', 'f'), TEGRA_NVJPG_FOURCC('L', '0', '0', '8')}) {
        const TegraNVJPGSurface src = makeSourceSurface(badFourcc, 256, 256);
        const auto [kind, why] = planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20), src, dst);
        EXPECT_EQ(kind, uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED)) << (why ? why : "ok");
        EXPECT_NE(why, nullptr);
    }

    // Mismatched subsampling for NV12 / YUY2 and unsupported 4:1:1 / grey for BGRA.
    {
        const TegraNVJPGSurface nv12 = makeSourceSurface(TEGRA_NVJPG_FOURCC('4', '2', '0', 'f'), 256, 256);
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_422, 80, 1u << 20), nv12, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));
        const TegraNVJPGSurface yuy2 = makeSourceSurface(TEGRA_NVJPG_FOURCC('y', 'u', 'v', 'f'), 256, 256);
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20), yuy2, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));
        const TegraNVJPGSurface bgra = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 256, 256);
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_411, 80, 1u << 20), bgra, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_GREY, 80, 1u << 20), bgra, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));
    }

    // Tiny images below 16384 pixels stay on CPU.
    {
        const TegraNVJPGSurface tiny = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 128, 127);
        EXPECT_EQ(planOne(makeRequest(128, 127, TEGRA_NVJPG_SUB_420, 80, 1u << 20), tiny, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));
    }

    // Misaligned stride, non-256B plane offset, stride below row, cropped/scaled encode.
    {
        TegraNVJPGSurface src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 256, 256);
        src.planeBytesPerRow[0] = 1040;
        src.length = alignUp(1040ULL * 256, 16384);
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20), src, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));

        src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 256, 256);
        src.planeBytesPerRow[0] = 512;
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20), src, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_BAD));

        src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 256, 256);
        src.planeOffset[0] = 64;
        src.length += 4096;
        EXPECT_EQ(planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20), src, dst).first,
                  uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));

        src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 256, 256);
        TegraNVJPGEncodeRequest cropped = makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20);
        cropped.x_offset = 16;
        EXPECT_EQ(planOne(cropped, src, dst).first, uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));

        TegraNVJPGEncodeRequest scaled = makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20);
        scaled.out_width = 128;
        EXPECT_EQ(planOne(scaled, src, dst).first, uint32_t(TEGRA_NVJPG_PLAN_UNSUPPORTED));

        TegraNVJPGEncodeRequest sameId = makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, 1u << 20);
        sameId.dst_id = sameId.src_id;
        EXPECT_EQ(planOne(sameId, src, dst).first, uint32_t(TEGRA_NVJPG_PLAN_BAD));

        // Destination capacity <= header + 2 reports overrun.
        const TegraNVJPGSurface tinyDst = makeDestSurface(TEGRA_NVJPG_ENCODE_HEADER_BYTES + 2u);
        EXPECT_EQ(
            planOne(makeRequest(256, 256, TEGRA_NVJPG_SUB_420, 80, TEGRA_NVJPG_ENCODE_HEADER_BYTES + 2u), src, tinyDst)
                .first,
            uint32_t(TEGRA_NVJPG_PLAN_OVERRUN));
    }
}

TEST(TegraNVJPGEncode, QualityScalingMatchesLibjpegTurboAndFactorsNeverOverflow)
{
    for (uint32_t q = 0; q <= 255; ++q) {
        const uint16_t f = tegra_nvjpg_encode_quant_factor(static_cast<uint8_t>(q));
        EXPECT_GE(f, 128u);
        EXPECT_LE(f, 0x7fffu);
    }
    EXPECT_EQ(tegra_nvjpg_encode_quant_factor(0), 0x7fffu);
    EXPECT_EQ(tegra_nvjpg_encode_quant_factor(1), 0x7fffu);
    EXPECT_EQ(tegra_nvjpg_encode_quant_factor(2), 0x4000u);
    EXPECT_EQ(tegra_nvjpg_encode_quant_factor(16), 2048u);
    EXPECT_EQ(tegra_nvjpg_encode_quant_factor(255), 128u);

    for (uint32_t quality = 0; quality <= 105; ++quality) {
        uint8_t luma[64] = {};
        uint8_t chroma[64] = {};
        tegra_nvjpg_encode_quality_tables(quality, luma, chroma);

        jpeg_compress_struct cinfo = {};
        jpeg_error_mgr jerr = {};
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, static_cast<int>(quality > 100u ? 100u : quality), TRUE);
        for (uint32_t z = 0; z < 64; ++z) {
            const uint32_t nat = kZigzagToNatural[z];
            EXPECT_EQ(luma[z], cinfo.quant_tbl_ptrs[0]->quantval[nat]) << "q=" << quality << " z=" << z;
            EXPECT_EQ(chroma[z], cinfo.quant_tbl_ptrs[1]->quantval[nat]) << "q=" << quality << " z=" << z;
        }
        jpeg_destroy_compress(&cinfo);
    }
}

TEST(TegraNVJPGEncode, CustomQuantTablesValidateZeroEntriesAndMapHorizontalFactors)
{
    const TegraNVJPGSurface src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 128, 128);
    const TegraNVJPGSurface dst = makeDestSurface(65536);
    const TegraNVJPGEncodeRequest req = makeRequest(128, 128, TEGRA_NVJPG_SUB_420, 50, 65536);

    uint8_t customLuma[64];
    uint8_t customChroma[64];
    for (uint32_t i = 0; i < 64; ++i) {
        customLuma[i] = static_cast<uint8_t>(1u + i);
        customChroma[i] = static_cast<uint8_t>(2u + i * 2u);
    }
    const TegraNVJPGEncodeArgs args = {&req, &src, &dst, customLuma, customChroma, kSink};
    TegraNVJPGEncodePlan plan = {};
    nvjpg_enc_drv_pic_setup_s setup = {};
    uint32_t kind = 99;
    ASSERT_EQ(tegra_nvjpg_encode_plan(&args, &plan, &setup, &kind), nullptr);
    EXPECT_EQ(kind, uint32_t(TEGRA_NVJPG_PLAN_OK));
    for (uint32_t z = 0; z < 64; ++z) {
        const uint32_t nat = kZigzagToNatural[z];
        EXPECT_EQ(plan.quantLuma[z], customLuma[z]);
        EXPECT_EQ(plan.quantChroma[z], customChroma[z]);
        EXPECT_EQ(setup.quantLumaFactor[nat], tegra_nvjpg_encode_quant_factor(customLuma[z]));
        EXPECT_EQ(setup.quantChromaFactor[nat], tegra_nvjpg_encode_quant_factor(customChroma[z]));
    }
    EXPECT_EQ(setup.quantLumaFactor[0], 0x7fffu);  // customLuma[0] == 1 clamped to 0x7fff

    // A zero inside a custom table is rejected as BAD (prevents invalid DQT and div-by-zero).
    customChroma[17] = 0;
    EXPECT_NE(tegra_nvjpg_encode_plan(&args, &plan, &setup, &kind), nullptr);
    EXPECT_EQ(kind, uint32_t(TEGRA_NVJPG_PLAN_BAD));

    // All-zero custom tables fall back to request quality scaling.
    uint8_t zeros[64] = {};
    const TegraNVJPGEncodeArgs fallbackArgs = {&req, &src, &dst, zeros, zeros, kSink};
    ASSERT_EQ(tegra_nvjpg_encode_plan(&fallbackArgs, &plan, &setup, &kind), nullptr);
    EXPECT_EQ(kind, uint32_t(TEGRA_NVJPG_PLAN_OK));
    EXPECT_EQ(plan.quantLuma[0], 16u);  // ITU-T T.81 Table K.1 DC at quality 50
    EXPECT_EQ(setup.quantLumaFactor[0], 2048u);
}

TEST(TegraNVJPGEncode, HuffmanSetupTablesMatchAnnexK)
{
    nvjpg_enc_drv_pic_setup_s setup = {};
    tegra_nvjpg_encode_fill_huffman(&setup);
    static constexpr uint8_t kDcVals[DCVALUEITEM] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    verifyHuffmanTable(setup.hfDcLuma, DCVALUEITEM, kTegraNVJPGStdBits[0][0], kDcVals, DCVALUEITEM);
    verifyHuffmanTable(setup.hfAcLuma, ACVALUEITEM, kTegraNVJPGStdBits[1][0], kTegraNVJPGStdAcVals[0], 162u);
    verifyHuffmanTable(setup.hfDcChroma, DCVALUEITEM, kTegraNVJPGStdBits[0][1], kDcVals, DCVALUEITEM);
    verifyHuffmanTable(setup.hfAcChroma, ACVALUEITEM, kTegraNVJPGStdBits[1][1], kTegraNVJPGStdAcVals[1], 162u);

    // Spot-check ITU-T T.81 Annex K codewords (Table K.3..K.6).
    EXPECT_EQ(setup.hfDcLuma[0].length, 2u);
    EXPECT_EQ(setup.hfDcLuma[0].value, 0x00u);
    EXPECT_EQ(setup.hfDcLuma[11].length, 9u);
    EXPECT_EQ(setup.hfDcLuma[11].value, 0x1feu);
    EXPECT_EQ(setup.hfAcLuma[0x00].length, 4u);  // EOB
    EXPECT_EQ(setup.hfAcLuma[0x00].value, 0x0au);
    EXPECT_EQ(setup.hfAcLuma[0xf0].length, 11u);  // ZRL
    EXPECT_EQ(setup.hfAcLuma[0xf0].value, 0x7f9u);
    EXPECT_EQ(setup.hfAcChroma[0x00].length, 2u);  // EOB
    EXPECT_EQ(setup.hfAcChroma[0x00].value, 0x00u);
    EXPECT_EQ(setup.hfAcLuma[0x10].length, 0u);  // unused
    EXPECT_EQ(setup.hfAcLuma[0xff].length, 0u);  // unused
}

TEST(TegraNVJPGEncode, EmittedJfifHeaderParsesWithTegraNVJPGJpegAndLibjpegTurbo)
{
    for (const uint32_t sub : {static_cast<uint32_t>(TEGRA_NVJPG_SUB_420), static_cast<uint32_t>(TEGRA_NVJPG_SUB_422),
                               static_cast<uint32_t>(TEGRA_NVJPG_SUB_444)}) {
        const TegraNVJPGSurface src = makeSourceSurface(TEGRA_NVJPG_FOURCC('B', 'G', 'R', 'A'), 321, 243);
        const TegraNVJPGSurface dst = makeDestSurface(65536);
        const TegraNVJPGEncodeRequest req = makeRequest(321, 243, sub, 82, 65536);
        const TegraNVJPGEncodeArgs args = {&req, &src, &dst, nullptr, nullptr, kSink};
        TegraNVJPGEncodePlan plan = {};
        nvjpg_enc_drv_pic_setup_s setup = {};
        uint32_t kind = 99;
        ASSERT_EQ(tegra_nvjpg_encode_plan(&args, &plan, &setup, &kind), nullptr);

        uint8_t tinyBuf[TEGRA_NVJPG_ENCODE_HEADER_BYTES - 1];
        EXPECT_EQ(tegra_nvjpg_encode_write_header(&plan, tinyBuf, sizeof(tinyBuf)), 0u);

        std::vector<uint8_t> jpeg(TEGRA_NVJPG_ENCODE_HEADER_BYTES + 10);
        const size_t hdrLen = tegra_nvjpg_encode_write_header(&plan, jpeg.data(), jpeg.size());
        ASSERT_EQ(hdrLen, TEGRA_NVJPG_ENCODE_HEADER_BYTES);
        // Append synthetic entropy scan bytes (with 0xFF 0x00 byte stuffing) and EOI.
        const uint8_t scanAndEoi[10] = {0x11, 0x22, 0xff, 0x00, 0x33, 0x44, 0x55, 0x66, 0xff, 0xd9};
        memcpy(jpeg.data() + hdrLen, scanAndEoi, sizeof(scanAndEoi));

        TegraNVJPGImage parsed = {};
        EXPECT_EQ(tegra_nvjpg_parse(jpeg.data(), jpeg.size(), &parsed), nullptr) << "sub=" << sub;
        EXPECT_EQ(parsed.width, 321u);
        EXPECT_EQ(parsed.height, 243u);
        EXPECT_EQ(parsed.components, 3u);
        EXPECT_EQ(parsed.jfif, 1u);
        EXPECT_EQ(parsed.stdTables, 0u) << "DHT markers must explicitly define all 4 tables";
        EXPECT_EQ(parsed.scanOffset, TEGRA_NVJPG_ENCODE_HEADER_BYTES);
        EXPECT_EQ(parsed.eoi, 1u);
        EXPECT_EQ(parsed.scanEnd, jpeg.size());
        uint32_t wantChroma = static_cast<uint32_t>(TEGRA_NVJPG_CHROMA_444);
        if (sub == TEGRA_NVJPG_SUB_420) {
            wantChroma = static_cast<uint32_t>(TEGRA_NVJPG_CHROMA_420);
        } else if (sub == TEGRA_NVJPG_SUB_422) {
            wantChroma = static_cast<uint32_t>(TEGRA_NVJPG_CHROMA_422H);
        }
        EXPECT_EQ(parsed.chroma, wantChroma);
        EXPECT_EQ(memcmp(parsed.quant[0], plan.quantLuma, 64), 0);
        EXPECT_EQ(memcmp(parsed.quant[1], plan.quantChroma, 64), 0);

        verifyHeaderWithLibjpeg(jpeg, plan);
    }
}
