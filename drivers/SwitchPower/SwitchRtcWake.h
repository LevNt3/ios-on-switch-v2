// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_RTC_WAKE_H
#define SWITCH_RTC_WAKE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum switch_rtc_wake_kind {
    SWITCH_RTC_WAKE_NONE = 0,
    SWITCH_RTC_WAKE_ALARM = 1,
    SWITCH_RTC_WAKE_MAINTENANCE = 2,
    SWITCH_RTC_WAKE_SLEEP_SERVICE = 3,
};

enum switch_rtc_wake_slot {
    SWITCH_RTC_SLOT_AUTO_SEC = 0,
    SWITCH_RTC_SLOT_AUTO_CAL = 1,
    SWITCH_RTC_SLOT_MAINT_CAL = 2,
    SWITCH_RTC_SLOT_SLEEP_SVC_CAL = 3,
    SWITCH_RTC_SLOT_POWER_SEC = 4,
    SWITCH_RTC_SLOT_POWER_CAL = 5,
    SWITCH_RTC_SLOT_COUNT = 6,
};

#define SWITCH_RTC_PMIC_MIN_MS  2000u
#define SWITCH_RTC_SOC_MIN_MS   250u
#define SWITCH_RTC_STALE_MS     5000u
#define SWITCH_RTC_CONSUME_SLOP 2000u

struct switch_rtc_wake_table {
    uint64_t deadline_ms[SWITCH_RTC_SLOT_COUNT];
    uint8_t slot_kind[SWITCH_RTC_SLOT_COUNT];
    uint32_t relative_wake_secs;
    uint32_t relative_power_secs;
    uint8_t armed_kind;
    bool armed_relative_wake;
    bool armed_relative_power;
};

struct switch_rtc_wake_plan {
    bool use_pmic_alarm;
    bool use_soc_rtc;
    uint32_t pmic_delay_secs;
    uint32_t soc_delay_ms;
    uint8_t kind;
};

static inline uint8_t switch_rtc_wake_priority(uint8_t kind)
{
    if (kind == SWITCH_RTC_WAKE_ALARM)
        return 3;
    if (kind == SWITCH_RTC_WAKE_SLEEP_SERVICE)
        return 2;
    if (kind == SWITCH_RTC_WAKE_MAINTENANCE)
        return 1;
    return 0;
}

static inline void switch_rtc_wake_set_slot(struct switch_rtc_wake_table *t, unsigned slot, uint64_t deadline_ms,
                                            uint8_t kind)
{
    if (slot >= SWITCH_RTC_SLOT_COUNT)
        return;
    t->deadline_ms[slot] = deadline_ms;
    t->slot_kind[slot] = deadline_ms ? kind : SWITCH_RTC_WAKE_NONE;
}

static inline void switch_rtc_wake_set_relative(struct switch_rtc_wake_table *t, bool power_event, uint32_t seconds)
{
    if (power_event)
        t->relative_power_secs = seconds;
    else
        t->relative_wake_secs = seconds;
}

static inline struct switch_rtc_wake_plan switch_rtc_wake_pick(struct switch_rtc_wake_table *t, uint64_t now_ms)
{
    struct switch_rtc_wake_plan plan = {false, false, 0, 0, SWITCH_RTC_WAKE_NONE};
    t->armed_kind = SWITCH_RTC_WAKE_NONE;
    t->armed_relative_wake = false;
    t->armed_relative_power = false;

    uint64_t best_deadline = 0;
    uint8_t best_kind = SWITCH_RTC_WAKE_NONE;
    bool from_rel_wake = false;
    bool from_rel_power = false;

    if (t->relative_wake_secs) {
        best_deadline = now_ms + (uint64_t)t->relative_wake_secs * 1000u;
        best_kind = SWITCH_RTC_WAKE_ALARM;
        from_rel_wake = true;
    } else if (t->relative_power_secs) {
        best_deadline = now_ms + (uint64_t)t->relative_power_secs * 1000u;
        best_kind = SWITCH_RTC_WAKE_ALARM;
        from_rel_power = true;
    } else {
        for (unsigned i = 0; i < SWITCH_RTC_SLOT_COUNT; ++i) {
            const uint64_t dl = t->deadline_ms[i];
            if (!dl)
                continue;
            if (dl + SWITCH_RTC_STALE_MS < now_ms) {
                t->deadline_ms[i] = 0;
                t->slot_kind[i] = SWITCH_RTC_WAKE_NONE;
                continue;
            }
            const uint8_t kind = t->slot_kind[i] ? t->slot_kind[i] : (uint8_t)SWITCH_RTC_WAKE_ALARM;
            if (!best_deadline || dl < best_deadline ||
                (dl == best_deadline && switch_rtc_wake_priority(kind) > switch_rtc_wake_priority(best_kind))) {
                best_deadline = dl;
                best_kind = kind;
            }
        }
    }

    if (!best_deadline)
        return plan;

    const uint64_t delta_ms = best_deadline > now_ms ? best_deadline - now_ms : 0;
    plan.kind = best_kind;
    t->armed_kind = best_kind;
    t->armed_relative_wake = from_rel_wake;
    t->armed_relative_power = from_rel_power;

    if (delta_ms >= SWITCH_RTC_PMIC_MIN_MS) {
        plan.use_pmic_alarm = true;
        plan.pmic_delay_secs = (uint32_t)((delta_ms + 500u) / 1000u);
        if (plan.pmic_delay_secs < 2u)
            plan.pmic_delay_secs = 2u;
    } else {
        plan.use_soc_rtc = true;
        plan.soc_delay_ms = delta_ms < SWITCH_RTC_SOC_MIN_MS ? SWITCH_RTC_SOC_MIN_MS : (uint32_t)delta_ms;
    }
    return plan;
}

static inline uint8_t switch_rtc_wake_consume(struct switch_rtc_wake_table *t, uint64_t now_ms, bool fired)
{
    const uint8_t kind = fired ? t->armed_kind : (uint8_t)SWITCH_RTC_WAKE_NONE;
    if (fired) {
        if (t->armed_relative_wake)
            t->relative_wake_secs = 0;
        if (t->armed_relative_power)
            t->relative_power_secs = 0;
        for (unsigned i = 0; i < SWITCH_RTC_SLOT_COUNT; ++i) {
            if (t->deadline_ms[i] && t->deadline_ms[i] <= now_ms + SWITCH_RTC_CONSUME_SLOP) {
                t->deadline_ms[i] = 0;
                t->slot_kind[i] = SWITCH_RTC_WAKE_NONE;
            }
        }
    }
    t->armed_kind = SWITCH_RTC_WAKE_NONE;
    t->armed_relative_wake = false;
    t->armed_relative_power = false;
    return kind;
}

#ifdef __cplusplus
}
#endif
#endif
