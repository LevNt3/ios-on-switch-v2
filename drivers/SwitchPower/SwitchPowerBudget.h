// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_POWER_BUDGET_H
#define SWITCH_POWER_BUDGET_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_BUDGET_CPU_STOCK_KHZ 1785000u
#define SWITCH_BUDGET_CPU_LPM_KHZ   1224000u
// T210B01's 1843.2 MHz NAPLL VCO has no 768 MHz divider (clock_ceiling_rate drops <= 768 MHz to 460.8 MHz); V1
// clamps policy_max_khz against its own maximum_khz in SwitchGpuPowerPolicy.
#define SWITCH_BUDGET_GPU_STOCK_KHZ 921600u
#define SWITCH_BUDGET_GPU_BOOST_KHZ 921600u
#define SWITCH_BUDGET_GPU_LPM_KHZ   384000u

#define SWITCH_BUDGET_TIER_MAX 3u

struct switch_power_budget_input {
    int32_t soc_mc;
    int32_t pcb_mc;
    int32_t gpu_mc;
    int32_t skin_mc;
    bool docked;
    bool game_mode;
    bool low_power_mode;
    bool fan_stalled;
};

struct switch_power_budget {
    uint8_t tier;
    uint32_t cpu_max_khz;
    uint32_t gpu_max_khz;
    bool gpu_boost_allowed;
    bool emc_lpm;
};

// Docked: a display on DisplayPort, a USB-PD contract a dock could give (switch_pd_dock_power), and that power coming
// in (switch_battery_power_in: the input not Hi-Z, inflow not disabled). A display alone (an unpowered USB-C to HDMI
// adapter on battery) is handheld, and so is a dock's contract with no display or with its input off.
static inline bool switch_power_docked(bool display_connected, bool dock_power, bool power_in)
{
    return display_connected && dock_power && power_in;
}

static inline uint8_t switch_power_budget_tier(uint8_t prev, int32_t soc_mc, int32_t skin_mc)
{
    static const int32_t kSocUp[SWITCH_BUDGET_TIER_MAX] = {72000, 78000, 84000};
    static const int32_t kSkinUp[SWITCH_BUDGET_TIER_MAX] = {46000, 49000, 52000};
    static const int32_t kHyst = 2000;
    uint8_t tier = prev <= SWITCH_BUDGET_TIER_MAX ? prev : SWITCH_BUDGET_TIER_MAX;
    while (tier < SWITCH_BUDGET_TIER_MAX && (soc_mc >= kSocUp[tier] || skin_mc >= kSkinUp[tier]))
        ++tier;
    while (tier > 0 && soc_mc < kSocUp[tier - 1] - kHyst && skin_mc < kSkinUp[tier - 1] - kHyst)
        --tier;
    return tier;
}

static inline void switch_power_budget_step(uint8_t prev_tier, const struct switch_power_budget_input *in,
                                            struct switch_power_budget *out)
{
    static const uint32_t kCpuTierKhz[SWITCH_BUDGET_TIER_MAX + 1] = {1785000u, 1581000u, 1428000u, 1122000u};
    static const uint32_t kGpuTierKhz[SWITCH_BUDGET_TIER_MAX + 1] = {SWITCH_BUDGET_GPU_STOCK_KHZ,
                                                                     SWITCH_BUDGET_GPU_STOCK_KHZ, 460800u, 153600u};

    const uint8_t tier = switch_power_budget_tier(prev_tier, in->soc_mc, in->skin_mc);
    uint32_t cpu = kCpuTierKhz[tier];
    uint32_t gpu = kGpuTierKhz[tier];
    bool boost = false;

    if (in->fan_stalled) {
        if (in->soc_mc >= 76000) {
            if (cpu > 918000u)
                cpu = 918000u;
            if (gpu > 153600u)
                gpu = 153600u;
        } else {
            if (cpu > 1224000u)
                cpu = 1224000u;
            if (gpu > 384000u)
                gpu = 384000u;
        }
    } else if (!in->low_power_mode && tier == 0 && (in->docked || in->game_mode) && in->soc_mc < 68000 &&
               in->gpu_mc < 72000 && in->skin_mc < 44000) {
        gpu = SWITCH_BUDGET_GPU_BOOST_KHZ;
        boost = true;
    }

    if (in->low_power_mode) {
        if (cpu > SWITCH_BUDGET_CPU_LPM_KHZ)
            cpu = SWITCH_BUDGET_CPU_LPM_KHZ;
        if (gpu > SWITCH_BUDGET_GPU_LPM_KHZ)
            gpu = SWITCH_BUDGET_GPU_LPM_KHZ;
        boost = false;
    }

    out->tier = tier;
    out->cpu_max_khz = cpu;
    out->gpu_max_khz = gpu;
    out->gpu_boost_allowed = boost;
    out->emc_lpm = in->low_power_mode;
}

#ifdef __cplusplus
}
#endif
#endif
