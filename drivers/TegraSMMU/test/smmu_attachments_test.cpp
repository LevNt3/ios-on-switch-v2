// drivers/TegraSMMU/TegraSMMUAttachments.h on the host: what tegra_smmu_resume programs again after SC7.
#include <gtest/gtest.h>

#include "../TegraSMMU.h"
#include "../TegraSMMUAttachments.h"

namespace {
constexpr struct {
    enum tegra_smmu_asid asid;
    enum tegra_smmu_register reg;
} kAllSwgroups[] = {
    {TEGRA_SMMU_ASID_VIC, TEGRA_SMMU_VIC_ASID},           {TEGRA_SMMU_ASID_DISPLAY, TEGRA_SMMU_DC_ASID},
    {TEGRA_SMMU_ASID_NVJPG, TEGRA_SMMU_NVJPG_ASID},       {TEGRA_SMMU_ASID_XUSB_HOST, TEGRA_SMMU_XUSB_HOST_ASID},
    {TEGRA_SMMU_ASID_NVDEC, TEGRA_SMMU_NVDEC_ASID},       {TEGRA_SMMU_ASID_NVENC, TEGRA_SMMU_NVENC_ASID},
    {TEGRA_SMMU_ASID_XUSB_DEV, TEGRA_SMMU_XUSB_DEV_ASID}, {TEGRA_SMMU_ASID_DISPLAY_B, TEGRA_SMMU_DCB_ASID},
    {TEGRA_SMMU_ASID_HDA, TEGRA_SMMU_HDA_ASID},           {TEGRA_SMMU_ASID_AFI, TEGRA_SMMU_AFI_ASID},
    {TEGRA_SMMU_ASID_GPU, TEGRA_SMMU_GPUB_ASID},
};

static_assert(sizeof(kAllSwgroups) / sizeof(kAllSwgroups[0]) <= TEGRA_SMMU_ATTACHMENTS);

tegra_smmu_attachment entry(uint32_t asid, uint32_t ptb, uint32_t asidReg)
{
    return tegra_smmu_attachment_of(asid, ptb, asidReg, 0x234, 1u << 30, false);
}
}  // namespace

TEST(SmmuAttachments, KeepsOneEntryPerSwgroupInAttachOrder)
{
    tegra_smmu_attachments t = {};
    const auto vic = entry(127, 0x8000a000, 0x284);
    const auto nvjpg = entry(125, 0x8000b000, 0xac0);
    const auto dc = entry(126, 0x8000c000, 0x240);
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &vic));
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &nvjpg));
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &dc));
    ASSERT_EQ(t.count, 3u);
    auto const dcAgain = entry(126, 0x8000d000, 0x240);
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &dcAgain));
    ASSERT_EQ(t.count, 3u);
    EXPECT_EQ(t.entry[2].ptb, 0x8000d000u);
    EXPECT_EQ(t.entry[0].asidReg, 0x284u);
    EXPECT_EQ(t.entry[1].asidReg, 0xac0u);
}

TEST(SmmuAttachments, DetachDropsOnlyThatSwgroup)
{
    tegra_smmu_attachments t = {};
    const auto vic = entry(127, 1, 0x284);
    const auto nvjpg = entry(125, 2, 0xac0);
    const auto dc = entry(126, 3, 0x240);
    tegra_smmu_attachments_note(&t, &vic);
    tegra_smmu_attachments_note(&t, &nvjpg);
    tegra_smmu_attachments_note(&t, &dc);
    tegra_smmu_attachments_forget(&t, 0xac0);
    ASSERT_EQ(t.count, 2u);
    EXPECT_EQ(t.entry[0].asidReg, 0x284u);
    EXPECT_EQ(t.entry[1].asidReg, 0x240u);
    tegra_smmu_attachments_forget(&t, 0x999);
    EXPECT_EQ(t.count, 2u);
}

TEST(SmmuAttachments, FullTableRefusesANewSwgroupButStillUpdatesAKnownOne)
{
    tegra_smmu_attachments t = {};
    for (uint32_t i = 0; i < TEGRA_SMMU_ATTACHMENTS; ++i) {
        auto const a = entry(100 + i, i, 0x300 + 4 * i);
        ASSERT_TRUE(tegra_smmu_attachments_note(&t, &a));
    }
    auto const extra = entry(1, 1, 0x500);
    EXPECT_FALSE(tegra_smmu_attachments_note(&t, &extra));
    auto const known = entry(100, 0xabc, 0x300);
    EXPECT_TRUE(tegra_smmu_attachments_note(&t, &known));
    EXPECT_EQ(t.entry[0].ptb, 0xabcu);
}

TEST(SmmuAttachments, RetainsBothAfiClientRegistersAndMergesTheirBits)
{
    tegra_smmu_attachments t = {};
    tegra_smmu_attachment read = tegra_smmu_attachment_of(118, 0xe009a000, 0x238, 0x228, 1u << 14, false);
    tegra_smmu_attachment write = tegra_smmu_attachment_of(read.asid, read.ptb, read.asidReg, 0x22c, 1u << 17, false);
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &read));
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &write));
    read.translationBits |= 1u << 15;
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &read));
    ASSERT_EQ(t.count, 2u);
    EXPECT_EQ(t.entry[0].translationBits, (1u << 14) | (1u << 15));
    EXPECT_EQ(t.entry[1].translationReg, 0x22cu);
    EXPECT_EQ(t.entry[1].translationBits, 1u << 17);
    write.ptb += 1;
    EXPECT_FALSE(tegra_smmu_attachments_note(&t, &write));
    EXPECT_EQ(t.entry[1].ptb, read.ptb);
    tegra_smmu_attachments_forget(&t, read.asidReg);
    EXPECT_EQ(t.count, 0u);
}

TEST(SmmuAttachments, RetainsBothGpuTranslationRegistersForSameSwgroup)
{
    tegra_smmu_attachments t = {};
    const tegra_smmu_attachment gpu0 =
        tegra_smmu_attachment_of(117, 0x8000e000, 0xaac, 0x230, (1u << 24) | (1u << 25), false);
    const tegra_smmu_attachment gpu1 =
        tegra_smmu_attachment_of(117, 0x8000e000, 0xaac, 0xb98, (1u << 8) | (1u << 9), false);
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &gpu0));
    ASSERT_TRUE(tegra_smmu_attachments_note(&t, &gpu1));
    ASSERT_EQ(t.count, 2u);
    EXPECT_EQ(t.entry[0].translationReg, 0x230u);
    EXPECT_EQ(t.entry[0].translationBits, (1u << 24) | (1u << 25));
    EXPECT_EQ(t.entry[1].translationReg, 0xb98u);
    EXPECT_EQ(t.entry[1].translationBits, (1u << 8) | (1u << 9));
    tegra_smmu_attachments_forget(&t, 0xaac);
    EXPECT_EQ(t.count, 0u);
}

TEST(SmmuAttachments, HoldsEveryDefinedSwgroupSimultaneously)
{
    tegra_smmu_attachments t = {};
    uint32_t ptb = 0x80001000u;
    for (const auto &swgroup : kAllSwgroups) {
        const auto a = entry(swgroup.asid, ptb, swgroup.reg);
        ASSERT_TRUE(tegra_smmu_attachments_note(&t, &a));
        if (swgroup.asid == TEGRA_SMMU_ASID_NVENC || swgroup.asid == TEGRA_SMMU_ASID_AFI ||
            swgroup.asid == TEGRA_SMMU_ASID_GPU) {
            auto second = a;
            second.translationReg = 0xb98;
            ASSERT_TRUE(tegra_smmu_attachments_note(&t, &second));
        }
        ptb += 0x1000u;
    }
    EXPECT_EQ(t.count, sizeof(kAllSwgroups) / sizeof(kAllSwgroups[0]) + 3u);
}

// SE2's swgroups, settled 25 Nov: L4T's tegra210b01-soc-base.dtsi gives tegra_se2 (0x70412000) iommus ISP2B (29) and
// ISP2B1 (53); L4T's tegra-swgroup.h gives 29 MC 0xaa4 (the T210 TRM's MC_SMMU_ISP2B_ASID) and 53 MC 0x808.
TEST(SmmuSwgroups, EachSecurityEngineNamesBothOfItsSwgroupRegisters)
{
    EXPECT_EQ(tegra_smmu_se_swgroups[0][0], 0xabcu);
    EXPECT_EQ(tegra_smmu_se_swgroups[0][1], 0xac8u);
    EXPECT_EQ(tegra_smmu_se_swgroups[1][0], 0xaa4u);
    EXPECT_EQ(tegra_smmu_se_swgroups[1][1], 0x808u);
}

TEST(SmmuParked, TracksDistinctRegistersAndForgetsInOrder)
{
    tegra_smmu_parked p = {};
    ASSERT_TRUE(tegra_smmu_parked_note(&p, TEGRA_SMMU_GPUB_ASID));
    ASSERT_TRUE(tegra_smmu_parked_note(&p, TEGRA_SMMU_GPUB_ASID));
    ASSERT_TRUE(tegra_smmu_parked_note(&p, TEGRA_SMMU_DC_ASID));
    EXPECT_EQ(p.count, 2u);
    EXPECT_TRUE(tegra_smmu_parked_contains(&p, TEGRA_SMMU_GPUB_ASID));
    tegra_smmu_parked_forget(&p, TEGRA_SMMU_GPUB_ASID);
    EXPECT_FALSE(tegra_smmu_parked_contains(&p, TEGRA_SMMU_GPUB_ASID));
    ASSERT_EQ(p.count, 1u);
    EXPECT_EQ(p.asidReg[0], static_cast<uint32_t>(TEGRA_SMMU_DC_ASID));
}
