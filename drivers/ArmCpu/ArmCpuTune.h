// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace armcpu::tune {

// MIDR_EL1: Implementer [31:24], Variant [23:20], PartNum [15:4], Revision [3:0].
constexpr uint64_t kMidrImplementerMask = UINT64_C(0xff) << 24;
constexpr uint64_t kMidrImplementerArm = UINT64_C(0x41) << 24;
constexpr uint64_t kMidrPartMask = UINT64_C(0xfff) << 4;
constexpr uint64_t kMidrPartCortexA57 = UINT64_C(0xd07) << 4;

// Cortex-A57 CPUECTLR_EL1 (S3_1_C15_C2_1, ARM DDI0488H §4.3.53).
// Switchroot bl31.bin plat_reset_handler (0x1500..0x1520) sets ACTLR_EL3 |= 0x73 and ACTLR_EL2 |= 0x73 on both cold
// boot and every warm reset, granting EL1 RW access to CPUACTLR_EL1, CPUECTLR_EL1, L2CTLR_EL1, L2ECTLR_EL1, and
// L2ACTLR_EL1.
constexpr uint64_t kCpuEctlrSmpEn = UINT64_C(1) << 6;
constexpr uint64_t kCpuEctlrL2DataPrefetchShift = 32;
constexpr uint64_t kCpuEctlrL2DataPrefetchMask = UINT64_C(0x3) << kCpuEctlrL2DataPrefetchShift;
constexpr uint64_t kCpuEctlrL2DataPrefetch8 = UINT64_C(0x3) << kCpuEctlrL2DataPrefetchShift;
constexpr uint64_t kCpuEctlrL2InstPrefetchShift = 35;
constexpr uint64_t kCpuEctlrL2InstPrefetchMask = UINT64_C(0x3) << kCpuEctlrL2InstPrefetchShift;
constexpr uint64_t kCpuEctlrL2InstPrefetch3 = UINT64_C(0x3) << kCpuEctlrL2InstPrefetchShift;
constexpr uint64_t kCpuEctlrDisTwdAccPrefetch = UINT64_C(1) << 38;

// Cortex-A57 CPUACTLR_EL1 (S3_1_C15_C2_0): bit 52 (DIS_OVERREAD / A57_DISABLE_NON_TEMPORAL_HINT) prevents LDNP/STNP
// stalls on r0p0..r1p2. Never clear any bit here: bl31.bin cortex_a57_reset_func sets silicon errata workarounds in
// bits 24, 28:25, 38, 49, 52, 54, 55, and 59.
constexpr uint64_t kCpuActlrDisNonTemporalHint = UINT64_C(1) << 52;
constexpr uint32_t kCortexA57RevVarR1P2 = 0x12u;

// Tegra210 MSELECT_CONFIG_0 (0x50060000 + 0x0, Tegra X1 TRM §16.3.1).
// bl31.bin sets 0x38000000 (SLAVE0/1/2 WRAP->INCR) only on SC7 resume (0x7f24..0x7f34), not on cold boot; RMW these
// bits without touching error-response or timeout fields in [26:0].
constexpr uint64_t kMselectPA = UINT64_C(0x50060000);
constexpr uint32_t kMselectConfigOffset = 0x0u;
constexpr uint32_t kMselectWrapToIncrSlave0 = 1u << 27;
constexpr uint32_t kMselectWrapToIncrSlave1 = 1u << 28;
constexpr uint32_t kMselectWrapToIncrSlave2 = 1u << 29;
constexpr uint32_t kMselectWrapToIncrMask =
    kMselectWrapToIncrSlave0 | kMselectWrapToIncrSlave1 | kMselectWrapToIncrSlave2;

constexpr bool isCortexA57(uint64_t midr) noexcept
{
    return (midr & kMidrImplementerMask) == kMidrImplementerArm && (midr & kMidrPartMask) == kMidrPartCortexA57;
}

constexpr uint32_t cortexA57RevVar(uint64_t midr) noexcept
{
    return static_cast<uint32_t>((((midr >> 20) & 0xfu) << 4) | (midr & 0xfu));
}

constexpr uint64_t nextCpuEctlr(uint64_t current) noexcept
{
    constexpr uint64_t kClear = kCpuEctlrL2DataPrefetchMask | kCpuEctlrL2InstPrefetchMask | kCpuEctlrDisTwdAccPrefetch;
    constexpr uint64_t kSet = kCpuEctlrL2DataPrefetch8 | kCpuEctlrL2InstPrefetch3;
    return (current & ~kClear) | kSet;
}

constexpr uint64_t nextCpuActlr(uint64_t midr, uint64_t current) noexcept
{
    if (!isCortexA57(midr) || cortexA57RevVar(midr) > kCortexA57RevVarR1P2) {
        return current;
    }
    return current | kCpuActlrDisNonTemporalHint;
}

constexpr uint32_t nextMselectConfig(uint32_t current) noexcept
{
    return current | kMselectWrapToIncrMask;
}

struct CorePlan {
    bool apply;
    uint64_t cpuEctlr;
    uint64_t cpuActlr;
};

constexpr CorePlan planCore(bool enabled, uint64_t midr, uint64_t cpuEctlr, uint64_t cpuActlr) noexcept
{
    if (!enabled || !isCortexA57(midr)) {
        return {false, cpuEctlr, cpuActlr};
    }
    return {true, nextCpuEctlr(cpuEctlr), nextCpuActlr(midr, cpuActlr)};
}

struct MselectPlan {
    bool apply;
    uint32_t config;
};

constexpr MselectPlan planMselect(bool enabled, bool hasMselect, uint32_t current) noexcept
{
    if (!enabled || !hasMselect) {
        return {false, current};
    }
    return {true, nextMselectConfig(current)};
}

void initBoot(bool isTegra210);
void applyCore();
void restoreMselect();

}  // namespace armcpu::tune
