// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "drivers/TegraVIC/SwitchVICUserPlan.h"
#include "drivers/TegraVIC/test/vic_model.h"

namespace {

constexpr uint64_t kConfigIova = 0x01000000ULL;
constexpr uint64_t kFilterIova = 0x01002000ULL;
constexpr uint64_t kSrcIovaBase = 0x10000000ULL;
constexpr uint64_t kDstIovaBase = 0x20000000ULL;

SwitchVICUserBuffer makeRgbBuf(uint32_t fourcc, uint32_t w, uint32_t h, uint32_t pitch, uint64_t addr)
{
    SwitchVICUserBuffer b = {};
    b.fourcc = fourcc;
    b.width = w;
    b.height = h;
    b.planeAddr[0] = addr;
    b.planePitch[0] = pitch;
    b.planeRows[0] = h;
    return b;
}

SwitchVICUserTransformRequest makeTransformReq(uint32_t srcFourcc, uint32_t dstFourcc, uint32_t w, uint32_t h)
{
    SwitchVICUserTransformRequest r = {};
    r.magic = SWITCH_VIC_USER_ABI_MAGIC;
    r.version = SWITCH_VIC_USER_ABI_VERSION;
    r.src = makeRgbBuf(srcFourcc, w, h, w * 4u, 0x100000000ULL);
    r.dst = makeRgbBuf(dstFourcc, w, h, w * 4u, 0x200000000ULL);
    return r;
}

TEST(SwitchVICUserPlan, ValidationRejectsBadHeadersAndGeometry)
{
    const TegraVICTraits *traits = &kTegraVICTraits;
    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t sp = 0, dp = 0, tp = 0;

    auto req = makeTransformReq(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 64, 64);
    EXPECT_EQ(switch_vic_user_transform_validate(&req, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);
    EXPECT_EQ(sp, 1u);
    EXPECT_EQ(dp, 1u);
    EXPECT_EQ(tp, 8u);

    auto bad = req;
    bad.magic = 0x12345678u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.version = 2u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.flags = 1u << 10;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.transform = 8u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.src.reserved = 1u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.src.planeAddr[0] += 128u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.src.planeAddr[1] = 0x100100000ULL;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.dst.planePitch[0] = 64u * 4u + 32u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.dst.planeAddr[0] = bad.src.planeAddr[0] + 0x2000u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = makeTransformReq(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 16, 16);
    bad.src.planeAddr[0] = 0x100000000ULL;
    bad.dst.planeAddr[0] = 0x100000400ULL;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = makeTransformReq(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 4096, 4097);
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.dst.fourcc = TEGRA_VIC_FOURCC('4', '2', '0', 'v');
    bad.dst.planePitch[0] = 64u;
    bad.dst.planeRows[0] = 64u;
    bad.dst.planeAddr[1] = bad.dst.planeAddr[0] + 256u;
    bad.dst.planePitch[1] = 64u;
    bad.dst.planeRows[1] = 32u;
    EXPECT_NE(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

    bad = req;
    bad.dst.fourcc = TEGRA_VIC_FOURCC('4', '2', '0', 'v');
    bad.dst.width = 64u;
    bad.dst.height = 40u;
    bad.dst.planePitch[0] = 64u;
    bad.dst.planeRows[0] = 40u;
    bad.dst.planeAddr[1] = bad.dst.planeAddr[0] + 64u * 40u;
    bad.dst.planePitch[1] = 64u;
    bad.dst.planeRows[1] = 20u;
    EXPECT_EQ(switch_vic_user_transform_validate(&bad, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);
    EXPECT_EQ(dp, 2u);
}

TEST(SwitchVICUserPlan, LastRowExactAvoidsGuardPageOnStridedRoi)
{
    const TegraVICTraits *traits = &kTegraVICTraits;
    SwitchVICUserTransformRequest req = {};
    req.magic = SWITCH_VIC_USER_ABI_MAGIC;
    req.version = SWITCH_VIC_USER_ABI_VERSION;
    req.src = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 16, 4, 1024, 0x100000200ULL);
    req.dst = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 16, 4, 1024, 0x200000200ULL);

    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t sp = 0, dp = 0, tp = 0;
    ASSERT_EQ(switch_vic_user_transform_validate(&req, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);
    EXPECT_EQ(srcWin[0].userBytes, 3u * 1024u + 64u);
    EXPECT_EQ(srcWin[0].pageOffset, 0x200u);
    EXPECT_EQ(srcWin[0].pageCount, 1u);
    EXPECT_EQ(dstWin[0].rowBytes, 64u);
    EXPECT_EQ(dstWin[0].pitch, 1024u);
    EXPECT_EQ(dstWin[0].rows, 4u);

    std::vector<uint8_t> srcMem(4096, 0xaa);
    std::vector<uint8_t> dstMem(4096, 0x55);
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            uint8_t *px = srcMem.data() + 0x200u + y * 1024u + x * 4u;
            px[0] = static_cast<uint8_t>(x * 7u);
            px[1] = static_cast<uint8_t>(y * 40u);
            px[2] = static_cast<uint8_t>(x + y);
            px[3] = 0xffu;
        }
    }

    const uint64_t srcIova[TEGRA_VIC_MAX_PLANES] = {kSrcIovaBase, 0, 0};
    const uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {kDstIovaBase, 0, 0};
    TegraVICJob job = {};
    ASSERT_EQ(
        switch_vic_user_transform_build(&req, traits, srcIova, srcWin, dstIova, dstWin, kConfigIova, kFilterIova, &job),
        nullptr);

    VicModel m = {};
    m.region[0] = {kSrcIovaBase, srcMem.data(), srcMem.size()};
    m.region[1] = {kDstIovaBase, dstMem.data(), dstMem.size()};
    m.regions = 2;
    vic_model_run(&m, &job);
    EXPECT_EQ(m.faults, 0u);
    EXPECT_EQ(m.clipped, 0u);

    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            const uint8_t *s = srcMem.data() + 0x200u + y * 1024u + x * 4u;
            const uint8_t *d = dstMem.data() + 0x200u + y * 1024u + x * 4u;
            EXPECT_EQ(std::memcmp(s, d, 4), 0) << "at (" << x << "," << y << ")";
        }
        EXPECT_EQ(dstMem[0x200u + y * 1024u + 64u], 0x55u);
    }
}

TEST(SwitchVICUserPlan, ArgbChannelPermuteAndPlanar8ScaleAndFillMatchModel)
{
    const TegraVICTraits *traits = &kTegraVICTraits;

    {
        SwitchVICUserTransformRequest req = {};
        req.magic = SWITCH_VIC_USER_ABI_MAGIC;
        req.version = SWITCH_VIC_USER_ABI_VERSION;
        req.flags = SWITCH_VIC_USER_NEAREST;
        req.src = makeRgbBuf(TEGRA_VIC_FOURCC('A', 'R', 'G', 'B'), 16, 8, 256, 0x100000100ULL);
        req.dst = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 16, 8, 64, 0x200000300ULL);

        SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
        SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
        uint32_t sp = 0, dp = 0, tp = 0;
        ASSERT_EQ(switch_vic_user_transform_validate(&req, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);

        std::vector<uint8_t> srcMem(4096, 0);
        std::vector<uint8_t> dstMem(4096, 0);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 16u; ++x) {
                uint8_t *p = srcMem.data() + 0x100u + y * 256u + x * 4u;
                p[0] = 0x80u;
                p[1] = 0x20u;
                p[2] = 0x40u;
                p[3] = 0x60u;
            }
        }
        const uint64_t srcIova[TEGRA_VIC_MAX_PLANES] = {kSrcIovaBase, 0, 0};
        const uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {kDstIovaBase, 0, 0};
        TegraVICJob job = {};
        ASSERT_EQ(switch_vic_user_transform_build(&req, traits, srcIova, srcWin, dstIova, dstWin, kConfigIova,
                                                  kFilterIova, &job),
                  nullptr);
        VicModel m = {};
        m.region[0] = {kSrcIovaBase, srcMem.data(), srcMem.size()};
        m.region[1] = {kDstIovaBase, dstMem.data(), dstMem.size()};
        m.regions = 2;
        vic_model_run(&m, &job);
        EXPECT_EQ(m.faults, 0u);
        const uint8_t *d = dstMem.data() + 0x300u;
        EXPECT_EQ(d[0], 0x60u);
        EXPECT_EQ(d[1], 0x40u);
        EXPECT_EQ(d[2], 0x20u);
        EXPECT_EQ(d[3], 0x80u);
    }

    {
        SwitchVICUserTransformRequest req = {};
        req.magic = SWITCH_VIC_USER_ABI_MAGIC;
        req.version = SWITCH_VIC_USER_ABI_VERSION;
        req.flags = SWITCH_VIC_USER_FILL;
        req.dst = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 32, 8, 128, 0x200000000ULL);
        req.fillArgb8 = 0xaabbccddU;

        SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
        SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
        uint32_t sp = 0, dp = 0, tp = 0;
        ASSERT_EQ(switch_vic_user_transform_validate(&req, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);
        EXPECT_EQ(sp, 0u);

        std::vector<uint8_t> dstMem(4096, 0);
        const uint64_t zeroIova[TEGRA_VIC_MAX_PLANES] = {};
        const uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {kDstIovaBase, 0, 0};
        TegraVICJob job = {};
        ASSERT_EQ(switch_vic_user_transform_build(&req, traits, zeroIova, srcWin, dstIova, dstWin, kConfigIova,
                                                  kFilterIova, &job),
                  nullptr);
        VicModel m = {};
        m.region[0] = {kDstIovaBase, dstMem.data(), dstMem.size()};
        m.regions = 1;
        vic_model_run(&m, &job);
        EXPECT_EQ(m.faults, 0u);
        uint32_t word = 0;
        std::memcpy(&word, dstMem.data(), sizeof(word));
        EXPECT_EQ(word, 0xaabbccddU);
    }

    {
        SwitchVICUserTransformRequest req = {};
        req.magic = SWITCH_VIC_USER_ABI_MAGIC;
        req.version = SWITCH_VIC_USER_ABI_VERSION;
        req.flags = SWITCH_VIC_USER_ALPHA_OVERRIDE;
        req.alphaOverride8 = 0x77u;
        req.src.fourcc = TEGRA_VIC_FOURCC('4', '2', '0', 'v');
        req.src.width = 256;
        req.src.height = 16;
        req.src.colorMatrix = SWITCH_VIC_MATRIX_709;
        req.src.chromaSite = 2;
        req.src.planeAddr[0] = 0x100000000ULL;
        req.src.planePitch[0] = 256;
        req.src.planeRows[0] = 16;
        req.src.planeAddr[1] = 0x100001000ULL;
        req.src.planePitch[1] = 256;
        req.src.planeRows[1] = 8;
        req.dst = makeRgbBuf(TEGRA_VIC_FOURCC('A', 'R', 'G', 'B'), 256, 16, 1024, 0x200000000ULL);

        SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
        SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
        uint32_t sp = 0, dp = 0, tp = 0;
        ASSERT_EQ(switch_vic_user_transform_validate(&req, traits, srcWin, &sp, dstWin, &dp, &tp), nullptr);
        EXPECT_EQ(sp, 2u);

        std::vector<uint8_t> yMem(4096, 235u);
        std::vector<uint8_t> uvMem(4096, 128u);
        std::vector<uint8_t> dstMem(16384, 0u);
        const uint64_t srcIova[TEGRA_VIC_MAX_PLANES] = {kSrcIovaBase, kSrcIovaBase + 0x10000ULL, 0};
        const uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {kDstIovaBase, 0, 0};
        TegraVICJob job = {};
        ASSERT_EQ(switch_vic_user_transform_build(&req, traits, srcIova, srcWin, dstIova, dstWin, kConfigIova,
                                                  kFilterIova, &job),
                  nullptr);
        VicModel m = {};
        m.region[0] = {srcIova[0], yMem.data(), yMem.size()};
        m.region[1] = {srcIova[1], uvMem.data(), uvMem.size()};
        m.region[2] = {dstIova[0], dstMem.data(), dstMem.size()};
        m.regions = 3;
        vic_model_run(&m, &job);
        EXPECT_EQ(m.faults, 0u);
        EXPECT_EQ(dstMem[0], 0x77u);
        EXPECT_GE(dstMem[1], 250u);
        EXPECT_GE(dstMem[2], 250u);
        EXPECT_GE(dstMem[3], 250u);
    }
}

TEST(SwitchVICUserPlan, EightSlotComposeBuildsValidJob)
{
    const TegraVICTraits *traits = &kTegraVICTraits;
    SwitchVICUserComposeRequest req = {};
    req.magic = SWITCH_VIC_USER_ABI_MAGIC;
    req.version = SWITCH_VIC_USER_ABI_VERSION;
    req.layerCount = TEGRA_VIC_COMPOSE_MAX_SLOTS;
    req.flags = SWITCH_VIC_USER_COMPOSE_BG;
    req.bgArgb8 = 0xff112233u;
    req.dst = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 128, 128, 512, 0x300000000ULL);

    for (uint32_t i = 0; i < TEGRA_VIC_COMPOSE_MAX_SLOTS; ++i) {
        auto &layer = req.layers[i];
        if (i == 0) {
            layer.src.fourcc = TEGRA_VIC_FOURCC('y', '4', '2', '0');
            layer.src.width = 256;
            layer.src.height = 64;
            layer.src.colorMatrix = SWITCH_VIC_MATRIX_709;
            layer.src.planeAddr[0] = 0x100000000ULL;
            layer.src.planePitch[0] = 256;
            layer.src.planeRows[0] = 64;
            layer.src.planeAddr[1] = 0x100010000ULL;
            layer.src.planePitch[1] = 256;
            layer.src.planeRows[1] = 32;
            layer.src.planeAddr[2] = 0x100020000ULL;
            layer.src.planePitch[2] = 256;
            layer.src.planeRows[2] = 32;
            layer.blend = TEGRA_VIC_BLEND_OPAQUE;
        } else {
            layer.src = makeRgbBuf(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'), 64, 32, 256, 0x100100000ULL + i * 0x10000ULL);
            layer.blend = TEGRA_VIC_BLEND_PREMULTIPLIED;
        }
        layer.dstX = i * 8u;
        layer.dstY = i * 8u;
        layer.dstW = 32u;
        layer.dstH = 32u;
        layer.alpha10 = 1023u;
    }

    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES] = {};
    uint32_t srcPlanes[TEGRA_VIC_COMPOSE_MAX_SLOTS] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t dstPlanes = 0;
    uint32_t totalPages = 0;
    ASSERT_EQ(switch_vic_user_compose_validate(&req, traits, srcWin, srcPlanes, dstWin, &dstPlanes, &totalPages),
              nullptr);
    EXPECT_EQ(srcPlanes[0], 3u);
    EXPECT_EQ(dstPlanes, 1u);

    uint64_t srcIova[TEGRA_VIC_COMPOSE_MAX_SLOTS][TEGRA_VIC_MAX_PLANES] = {};
    for (uint32_t i = 0; i < TEGRA_VIC_COMPOSE_MAX_SLOTS; ++i) {
        for (uint32_t p = 0; p < srcPlanes[i]; ++p)
            srcIova[i][p] = kSrcIovaBase + (i * 4u + p) * 0x10000ULL;
    }
    const uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {kDstIovaBase, 0, 0};
    TegraVICJob job = {};
    ASSERT_EQ(
        switch_vic_user_compose_build(&req, traits, srcIova, srcWin, dstIova, dstWin, kConfigIova, kFilterIova, &job),
        nullptr);
    EXPECT_LE(job.count, TEGRA_VIC_MAX_METHODS);

    auto bad = req;
    bad.layerCount = 0;
    EXPECT_NE(switch_vic_user_compose_validate(&bad, traits, srcWin, srcPlanes, dstWin, &dstPlanes, &totalPages),
              nullptr);
    bad.layerCount = TEGRA_VIC_COMPOSE_MAX_SLOTS + 1u;
    EXPECT_NE(switch_vic_user_compose_validate(&bad, traits, srcWin, srcPlanes, dstWin, &dstPlanes, &totalPages),
              nullptr);
}

}  // namespace
