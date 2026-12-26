// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "drivers/ArmCpu/ArmCpuTune.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using namespace armcpu::tune;

constexpr uint64_t kMidrA57R0P0 = 0x410fd070ULL;
constexpr uint64_t kMidrA57R1P0 = 0x411fd070ULL;
constexpr uint64_t kMidrA57R1P1 = 0x411fd071ULL;
constexpr uint64_t kMidrA57R1P2 = 0x411fd072ULL;
constexpr uint64_t kMidrA57R1P3 = 0x411fd073ULL;
constexpr uint64_t kMidrA53R0P4 = 0x410fd034ULL;
constexpr uint64_t kMidrA72R0P3 = 0x410fd083ULL;

// Exact errata bits set by pinned switchroot bl31.bin cortex_a57_reset_func (0x988) on r1p1.
constexpr uint64_t kBl31A57R1P1Errata = (UINT64_C(1) << 24) | (UINT64_C(0xf) << 25) | (UINT64_C(1) << 38) |
                                        (UINT64_C(1) << 49) | (UINT64_C(1) << 52) | (UINT64_C(1) << 54) |
                                        (UINT64_C(1) << 55) | (UINT64_C(1) << 59);

constexpr uint32_t kMselectReset = 0x07ff4020u;

TEST(ArmCpuTune, IdentifiesCortexA57MidrOnly)
{
    EXPECT_TRUE(isCortexA57(kMidrA57R0P0));
    EXPECT_TRUE(isCortexA57(kMidrA57R1P0));
    EXPECT_TRUE(isCortexA57(kMidrA57R1P1));
    EXPECT_TRUE(isCortexA57(kMidrA57R1P2));
    EXPECT_TRUE(isCortexA57(kMidrA57R1P3));

    EXPECT_EQ(cortexA57RevVar(kMidrA57R0P0), 0x00u);
    EXPECT_EQ(cortexA57RevVar(kMidrA57R1P0), 0x10u);
    EXPECT_EQ(cortexA57RevVar(kMidrA57R1P1), 0x11u);
    EXPECT_EQ(cortexA57RevVar(kMidrA57R1P2), 0x12u);
    EXPECT_EQ(cortexA57RevVar(kMidrA57R1P3), 0x13u);

    EXPECT_FALSE(isCortexA57(kMidrA53R0P4));
    EXPECT_FALSE(isCortexA57(kMidrA72R0P3));
    EXPECT_FALSE(isCortexA57(0x410fd050ULL));  // Cortex-A55
    EXPECT_FALSE(isCortexA57(0x610fd070ULL));  // non-ARM implementer with matching part
    EXPECT_FALSE(isCortexA57(0x510fd070ULL));  // Qualcomm implementer
    EXPECT_FALSE(isCortexA57(0x4e0fd070ULL));  // NVIDIA implementer
    EXPECT_FALSE(isCortexA57(0ULL));
    EXPECT_FALSE(isCortexA57(~UINT64_C(0)));
}

TEST(ArmCpuTune, CpuEctlrTunesPrefetchAndPreservesSmpenAndPowerBits)
{
    // bl31.bin sets retention [2:0]=7 and SMPEN [6]=1 -> 0x47; real silicon adds hw reset 0x1b << 32.
    constexpr uint64_t kBl31Qemu = kCpuEctlrSmpEn | 0x7ULL;
    constexpr uint64_t kExpected = UINT64_C(0x0000001b00000047);

    EXPECT_EQ(nextCpuEctlr(kBl31Qemu), kExpected);
    EXPECT_EQ(nextCpuEctlr(kExpected), kExpected);

    // Recover from bl31.bin cortex_a57_cpu_pwr_dwn (0x954: DIS_TWD_ACC_PFTCH=1, L2 prefetch distances=0).
    const uint64_t pwrDwn = kBl31Qemu | kCpuEctlrDisTwdAccPrefetch;
    EXPECT_EQ(nextCpuEctlr(pwrDwn), kExpected);

    // Every combination of initial prefetch distance and TWD disable converges to tuned bits.
    for (uint64_t dDist = 0; dDist < 4; ++dDist) {
        for (uint64_t iDist = 0; iDist < 4; ++iDist) {
            for (uint64_t disTwd = 0; disTwd < 2; ++disTwd) {
                const uint64_t initial = kBl31Qemu | (dDist << kCpuEctlrL2DataPrefetchShift) |
                                         (iDist << kCpuEctlrL2InstPrefetchShift) | (disTwd << 38);
                EXPECT_EQ(nextCpuEctlr(initial), kExpected);
            }
        }
    }

    // SMPEN must never be set or cleared by tuning.
    EXPECT_EQ(nextCpuEctlr(0x7ULL) & kCpuEctlrSmpEn, 0ULL);
    EXPECT_EQ(nextCpuEctlr(kBl31Qemu) & kCpuEctlrSmpEn, kCpuEctlrSmpEn);

    // Every untuned bit position is preserved identically.
    constexpr uint64_t kTunedMask =
        kCpuEctlrL2DataPrefetchMask | kCpuEctlrL2InstPrefetchMask | kCpuEctlrDisTwdAccPrefetch;
    for (unsigned bit = 0; bit < 64; ++bit) {
        const uint64_t mask = UINT64_C(1) << bit;
        if ((mask & kTunedMask) != 0ULL) {
            continue;
        }
        EXPECT_EQ(nextCpuEctlr(0ULL) & mask, 0ULL) << "bit " << bit;
        EXPECT_EQ(nextCpuEctlr(mask) & mask, mask) << "bit " << bit;
    }
}

TEST(ArmCpuTune, CpuActlrPreservesAllFirmwareErrataBits)
{
    // Pinned bl31.bin on r1p1 already has bit 52 set alongside all errata bits: RMW is an exact no-op.
    EXPECT_EQ(nextCpuActlr(kMidrA57R1P1, kBl31A57R1P1Errata), kBl31A57R1P1Errata);

    // If bit 52 were absent on r1p1 or r1p2, it is added without disturbing any other errata bit.
    const uint64_t withoutBit52 = kBl31A57R1P1Errata & ~kCpuActlrDisNonTemporalHint;
    EXPECT_EQ(nextCpuActlr(kMidrA57R1P1, withoutBit52), kBl31A57R1P1Errata);
    EXPECT_EQ(nextCpuActlr(kMidrA57R1P2, withoutBit52), kBl31A57R1P1Errata);

    // r1p3+ fixes LDNP/STNP in silicon: leave CPUACTLR_EL1 untouched.
    EXPECT_EQ(nextCpuActlr(kMidrA57R1P3, withoutBit52), withoutBit52);

    // Non-A57 cores are never touched.
    EXPECT_EQ(nextCpuActlr(kMidrA53R0P4, 0ULL), 0ULL);
    EXPECT_EQ(nextCpuActlr(kMidrA72R0P3, withoutBit52), withoutBit52);

    // Never clears any bit in CPUACTLR_EL1.
    EXPECT_EQ(nextCpuActlr(kMidrA57R1P1, ~UINT64_C(0)), ~UINT64_C(0));
}

TEST(ArmCpuTune, MselectSetsWrapToIncrWithoutClobberingErrorOrTimeoutBits)
{
    // Hardware reset default -> SLAVE0/1/2 WRAP->INCR set, [26:0] error/timeout bits preserved.
    EXPECT_EQ(nextMselectConfig(kMselectReset), 0x3fff4020u);
    EXPECT_EQ(nextMselectConfig(0x3fff4020u), 0x3fff4020u);

    // QEMU tegra.mselect reset (0xEAFFFFFE, missing bit 28) -> sets bit 28 cleanly.
    EXPECT_EQ(nextMselectConfig(0xeafffffeu), 0xfafffffeu);

    // Preserve cleared ERR_RESP_EN_SLAVE1 (bit 24) left by TegraPCIe or bl31 SC7 resume.
    const uint32_t pcieState = (kMselectReset & ~(1u << 24)) | kMselectWrapToIncrSlave1;
    const uint32_t afterPcie = nextMselectConfig(pcieState);
    EXPECT_EQ(afterPcie & (1u << 24), 0u);
    EXPECT_EQ(afterPcie & kMselectWrapToIncrMask, kMselectWrapToIncrMask);
    EXPECT_EQ(afterPcie & 0x00ffffffu, kMselectReset & 0x00ffffffu);

    // SC7 power-down resets MSELECT back to hardware default; restoreMselect recovers cleanly.
    const MselectPlan bootPlan = planMselect(true, true, kMselectReset);
    ASSERT_TRUE(bootPlan.apply);
    EXPECT_EQ(bootPlan.config, 0x3fff4020u);
    const MselectPlan sc7Restore = planMselect(true, true, kMselectReset);
    ASSERT_TRUE(sc7Restore.apply);
    EXPECT_EQ(sc7Restore.config, bootPlan.config);

    // Every bit outside WRAP_TO_INCR [29:27] is preserved identically.
    for (unsigned bit = 0; bit < 32; ++bit) {
        const uint32_t mask = 1u << bit;
        if ((mask & kMselectWrapToIncrMask) != 0u) {
            continue;
        }
        EXPECT_EQ(nextMselectConfig(0u) & mask, 0u) << "bit " << bit;
        EXPECT_EQ(nextMselectConfig(mask) & mask, mask) << "bit " << bit;
    }

    // Absent MSELECT on non-Tegra210 platforms does not apply.
    const MselectPlan noMselect = planMselect(true, false, kMselectReset);
    EXPECT_FALSE(noMselect.apply);
    EXPECT_EQ(noMselect.config, kMselectReset);
}

TEST(ArmCpuTune, OptOutAndNonA57LeaveRegistersUntouched)
{
    const uint64_t dirtyEctlr = kCpuEctlrSmpEn | kCpuEctlrDisTwdAccPrefetch | 0x7ULL;
    const uint64_t dirtyActlr = kBl31A57R1P1Errata & ~kCpuActlrDisNonTemporalHint;

    const CorePlan disabledCore = planCore(false, kMidrA57R1P1, dirtyEctlr, dirtyActlr);
    EXPECT_FALSE(disabledCore.apply);
    EXPECT_EQ(disabledCore.cpuEctlr, dirtyEctlr);
    EXPECT_EQ(disabledCore.cpuActlr, dirtyActlr);

    const MselectPlan disabledMselect = planMselect(false, true, kMselectReset);
    EXPECT_FALSE(disabledMselect.apply);
    EXPECT_EQ(disabledMselect.config, kMselectReset);

    const CorePlan nonA57 = planCore(true, kMidrA53R0P4, dirtyEctlr, dirtyActlr);
    EXPECT_FALSE(nonA57.apply);
    EXPECT_EQ(nonA57.cpuEctlr, dirtyEctlr);
    EXPECT_EQ(nonA57.cpuActlr, dirtyActlr);

    const CorePlan enabledA57 = planCore(true, kMidrA57R1P1, dirtyEctlr, dirtyActlr);
    EXPECT_TRUE(enabledA57.apply);
    EXPECT_EQ(enabledA57.cpuEctlr, UINT64_C(0x0000001b00000047));
    EXPECT_EQ(enabledA57.cpuActlr, kBl31A57R1P1Errata);
}

}  // namespace
