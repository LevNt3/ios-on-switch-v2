// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The EMC governor's decisions (SwitchEMC.cpp runs them, test/switch_emc_governor_test.cpp checks them). Plain C.
 *
 * ACTMON's MC_ALL device counts memory-controller activity per sample in kHz x ms (L4T actmon_common.c, the
 * FREQ_SAMPLER type): count / sample_ms is the EMC clock that traffic would keep fully busy. The governor arms two
 * hardware watermarks at the rate it runs and does nothing else until one fires:
 *   up:   one sample busier than 60 % of this rate. The EMC goes straight to the top rate (there are only three: a frame
 *         must never wait for a ramp);
 *   down: eight samples in a row (32 ms) that the next rate down would carry at 40 % or less. One step down.
 * Never slower: while frames are being made (a frame line in the last 100 ms), while the CPUs work (a window of the CPU
 * governor's tick with SWITCH_EMC_BUSY_FLOOR_US of CPU time or more in the last 100 ms) or within 500 ms of a touch,
 * launch or missed frame, the EMC stays at the top rate; a frame line after a quiet spell, a window of CPU work or any of
 * those hints raises it at once. ACTMON counts memory traffic, not the latency a CPU waits on, so CPU work that misses
 * the caches without filling the bus (an app's launch) never trips the up watermark: the CPUs' own idle accounting
 * decides instead. So the low rates only run while nothing is drawn and the CPUs are idle: the Home Screen at rest, the
 * screen off.
 */
#ifndef SWITCH_EMC_GOVERNOR_H
#define SWITCH_EMC_GOVERNOR_H

#include <stdbool.h>
#include <stdint.h>

#define SWITCH_EMC_SAMPLE_MS             4u
#define SWITCH_EMC_TOP_SAMPLE_MS         40u /* 40 ms * 8 = 320 ms ACTMON down window at top rate */
#define SWITCH_EMC_UP_PERCENT            60u
#define SWITCH_EMC_DOWN_PERCENT          40u
#define SWITCH_EMC_DOWN_SAMPLES          8u
#define SWITCH_EMC_FRAME_HOLD_MS         400u
#define SWITCH_EMC_HINT_HOLD_US          500000u
#define SWITCH_EMC_MAX_RATES             16u
#define SWITCH_EMC_STOCK_MAX_KHZ         1600000u
#define SWITCH_EMC_UNLOCK_MAX_KHZ        2133000u
#define SWITCH_EMC_UNLOCK_CORE_MV        725u
#define SWITCH_EMC_THERMAL_CAP_MC        64000
#define SWITCH_EMC_THERMAL_CLEAR_MC      60000
#define SWITCH_EMC_BATTERY_CAP_PERCENT   15
#define SWITCH_EMC_BATTERY_CLEAR_PERCENT 18
#define SWITCH_EMC_BATTERY_CAP_MV        3550
#define SWITCH_EMC_BATTERY_CLEAR_MV      3650
/* The CPU time, summed over the CPUs, that makes one window of the CPU governor's tick (8 ms while anything runs) a
 * window of work: one raise's latency, hint to the top rate (674-718 us mean on 23 Nov). The EMC's own work loop and
 * the tick, which run when a hold ends, stay far below it, so they do not hold the top rate themselves. */
#define SWITCH_EMC_BUSY_FLOOR_US 700u

#define SWITCH_EMC_EVENT_UP   1u
#define SWITCH_EMC_EVENT_DOWN 2u

/* What asked for a rate move (the debug move line names it). */
enum switch_emc_reason {
    SWITCH_EMC_REASON_ACTMON,
    SWITCH_EMC_REASON_HINT,
    SWITCH_EMC_REASON_DISPLAY,
    SWITCH_EMC_REASON_DISPLAY_MEMORY,
    SWITCH_EMC_REASON_GOVERN,
    SWITCH_EMC_REASON_UNTICKED,
};

struct switch_emc_wmarks {
    uint32_t up, down, sample_ms;
    bool up_on, down_on;
};

static inline bool switch_emc_is_t210b01_lpddr4(uint32_t hidrev, uint32_t fbio)
{
    return ((hidrev >> 8) & 0xffu) == 0x21u && ((hidrev >> 4) & 0xfu) == 2u && (fbio & 3u) == 1u;
}

static inline uint32_t switch_emc_unlock_ceiling(const uint32_t *table, unsigned n, uint32_t base_khz, uint32_t hidrev,
                                                 uint32_t fbio, uint32_t core_mv, bool thermal_safe)
{
    uint32_t ceiling = base_khz;
    if (!switch_emc_is_t210b01_lpddr4(hidrev, fbio) || !thermal_safe || core_mv < SWITCH_EMC_UNLOCK_CORE_MV) {
        return ceiling;
    }
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t khz = table[i];
        if (khz > ceiling && khz <= SWITCH_EMC_UNLOCK_MAX_KHZ) {
            ceiling = khz;
        }
    }
    return ceiling;
}

static inline bool switch_emc_thermal_safe(bool was_safe, int soc_millic)
{
    if (soc_millic >= SWITCH_EMC_THERMAL_CAP_MC) {
        return false;
    }
    if (soc_millic <= SWITCH_EMC_THERMAL_CLEAR_MC) {
        return true;
    }
    return was_safe;
}

static inline bool switch_emc_battery_boost_safe(bool was_safe, bool external, int percent, int millivolts)
{
    if (external) {
        return true;
    }
    if (percent <= SWITCH_EMC_BATTERY_CAP_PERCENT || (millivolts > 0 && millivolts <= SWITCH_EMC_BATTERY_CAP_MV)) {
        return false;
    }
    if (percent >= SWITCH_EMC_BATTERY_CLEAR_PERCENT && (millivolts <= 0 || millivolts >= SWITCH_EMC_BATTERY_CLEAR_MV)) {
        return true;
    }
    return was_safe;
}

static inline bool switch_emc_boost_allowed(bool thermal_safe, bool battery_safe, bool display_on, bool lpm)
{
    return thermal_safe && battery_safe && display_on && !lpm;
}

static inline unsigned switch_emc_active_count(const uint32_t *khz, unsigned count, bool boost_allowed)
{
    if (boost_allowed || count <= 1) {
        return count;
    }
    unsigned active = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (khz[i] <= SWITCH_EMC_STOCK_MAX_KHZ + SWITCH_EMC_STOCK_MAX_KHZ / 1000u) {
            active = i + 1;
        }
    }
    return active >= 2 ? active : count;
}

/* The table's rates from the lowest to `ceiling_khz`, ascending and without repeats, into `out`; how many. */
static inline unsigned switch_emc_rates(const uint32_t *table, unsigned n, uint32_t ceiling_khz, uint32_t *out)
{
    unsigned count = 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t khz = table[i];
        if (!khz || khz > ceiling_khz) {
            continue;
        }
        unsigned at = count;
        bool repeat = false;
        while (at > 0 && out[at - 1] >= khz) {
            repeat = repeat || out[at - 1] == khz;
            --at;
        }
        if (repeat || count == SWITCH_EMC_MAX_RATES) {
            continue;
        }
        for (unsigned j = count; j > at; --j) {
            out[j] = out[j - 1];
        }
        out[at] = khz;
        ++count;
    }
    return count;
}

/* The row the EMC runs at: the table's rate within 0.1 % of what the firmware reports (it may round), else n. */
static inline unsigned switch_emc_row(const uint32_t *khz, unsigned n, uint32_t now_khz)
{
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t slack = khz[i] / 1000u;
        if (now_khz + slack >= khz[i] && now_khz <= khz[i] + slack) {
            return i;
        }
    }
    return n;
}

/* The watermarks to arm at rate `cur`; `held` (frames or a hint) keeps the down watermark off. */
static inline struct switch_emc_wmarks switch_emc_watermarks(const uint32_t *khz, unsigned n, unsigned cur, bool held)
{
    struct switch_emc_wmarks w;
    w.up_on = cur + 1 < n;
    w.sample_ms = w.up_on ? SWITCH_EMC_SAMPLE_MS : SWITCH_EMC_TOP_SAMPLE_MS;
    w.up = (uint32_t)((uint64_t)khz[cur] * w.sample_ms * SWITCH_EMC_UP_PERCENT / 100u);
    w.down_on = cur > 0 && !held;
    w.down = cur > 0 ? (uint32_t)((uint64_t)khz[cur - 1] * w.sample_ms * SWITCH_EMC_DOWN_PERCENT / 100u) : 0;
    return w;
}

/* The rate to run after `events` (SWITCH_EMC_EVENT_*) at `cur`. */
static inline unsigned switch_emc_next(unsigned n, unsigned cur, uint32_t events, bool held)
{
    if (held || (events & SWITCH_EMC_EVENT_UP)) {
        return n - 1;
    }
    if ((events & SWITCH_EMC_EVENT_DOWN) && cur > 0) {
        return cur - 1;
    }
    return cur;
}

#endif /* SWITCH_EMC_GOVERNOR_H */
