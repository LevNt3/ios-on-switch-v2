// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clutch scheduler pending ageout (sched_clutch.c).
 *
 * When a clutch bucket group stays runnable continuously across several 500 ms windows (notably tg_system's DF
 * bucket under CPU saturation), repeated window scaling divides scbcd_cpu_blocked down to 0. Stock
 * sched_clutch_bucket_group_cpu_pending_adjust() then divides 0 / 0 on the scaling call (silently yielding 0 on
 * ARM64 and clearing scbcd_cpu_used too), and every later pending ageout produces (0, 0) while
 * interactivity_from_cpu_data() returns the cached 0 score forever. Shifting along the window total preserves
 * the +1 interactivity point per pending interval invariant even when cpu_blocked has decayed to 0 without
 * collapsing the window to micro-ticks.
 * Plain C, without kernel types, so kernel/tests runs it on the host.
 */
#ifndef SWITCH_SCHED_CLUTCH_AGEOUT_H
#define SWITCH_SCHED_CLUTCH_AGEOUT_H

#include <stdint.h>

static inline uint8_t switch_sched_clutch_pending_intervals(uint64_t pending_delta, uint64_t interactivity_delta)
{
    if (interactivity_delta == 0 || pending_delta < interactivity_delta) {
        return 0;
    }
    uint64_t intervals = pending_delta / interactivity_delta;
    return intervals > UINT8_MAX ? UINT8_MAX : (uint8_t)intervals;
}

static inline uint8_t switch_sched_clutch_score(uint64_t cpu_used, uint64_t cpu_blocked, uint8_t interactive_pri,
                                                uint8_t fallback_score)
{
    if (cpu_blocked == 0 && cpu_used == 0) {
        return fallback_score;
    }
    if (interactive_pri == 0) {
        return 0;
    }
    uint64_t limit = UINT64_MAX / interactive_pri;
    while (cpu_used > limit || cpu_blocked > limit) {
        cpu_used >>= 1;
        cpu_blocked >>= 1;
    }
    if (cpu_blocked > cpu_used) {
        return (uint8_t)(interactive_pri + (((uint64_t)interactive_pri * (cpu_blocked - cpu_used)) / cpu_blocked));
    }
    return (uint8_t)(((uint64_t)interactive_pri * cpu_blocked) / cpu_used);
}

static inline void switch_sched_clutch_pending_adjust(uint64_t *cpu_used, uint64_t *cpu_blocked,
                                                      uint8_t pending_intervals, uint8_t interactive_pri,
                                                      uint8_t fallback_score, uint64_t min_window)
{
    if (pending_intervals == 0 || interactive_pri == 0) {
        return;
    }

    uint64_t used = *cpu_used;
    uint64_t blocked = *cpu_blocked;
    uint32_t max_score = (uint32_t)interactive_pri * 2u;
    uint32_t cur = switch_sched_clutch_score(used, blocked, interactive_pri, fallback_score);
    if (cur > max_score) {
        cur = max_score;
    }
    uint32_t target = cur + (uint32_t)pending_intervals;
    if (target > max_score) {
        target = max_score;
    }

    uint64_t total = used + blocked;
    if (total < used) {
        total = UINT64_MAX;
    }
    if (total < min_window) {
        total = min_window;
    }
    uint64_t max_total = UINT64_MAX / interactive_pri;
    if (total > max_total) {
        total = max_total;
    }
    if (total == 0) {
        return;
    }

    uint64_t m = interactive_pri;
    if (target <= m) {
        uint64_t denom = m + target;
        uint64_t q = total / denom;
        uint64_t r = total % denom;
        /* Round blocked up so floor(m * blocked / used) reaches target instead of truncating back to target - 1. */
        uint64_t new_blocked = q * target + (r * target + denom - 1u) / denom;
        if (new_blocked > total) {
            new_blocked = total;
        }
        *cpu_blocked = new_blocked;
        *cpu_used = total - new_blocked;
    } else {
        uint64_t rem = max_score - target;
        uint64_t denom = m + rem;
        uint64_t q = total / denom;
        uint64_t r = total % denom;
        uint64_t new_used = q * rem + (r * rem) / denom;
        *cpu_used = new_used;
        *cpu_blocked = total - new_used;
    }
}

#endif /* SWITCH_SCHED_CLUTCH_AGEOUT_H */
