// SPDX-License-Identifier: GPL-2.0-only
#include "aot_policy.h"

#include <stddef.h>

struct switch_aot_policy_config switch_aot_policy_default_config(void)
{
    struct switch_aot_policy_config cfg;
    // Defer background translation past System Boot Complete (~60-66 s) and SwitchBootBand Wave 2 (+12 s).
    cfg.boot_grace_ms = 90000u;
    cfg.idle_burst_gap_ms = 1000u;
    cfg.launch_settle_ms = 8000u;
    cfg.inter_miss_pace_ms = 1500u;
    cfg.sample_window_ms = 250u;
    cfg.max_cpu_busy_permille = 250u;
    cfg.max_vm_pageins = 32u;
    cfg.max_vm_comp_ops = 64u;
    cfg.backoff_initial_ms = 2000u;
    cfg.backoff_max_ms = 8000u;
    return cfg;
}

uint64_t switch_aot_policy_initial_delay_ms(const struct switch_aot_policy_config *cfg, uint64_t uptime_ms,
                                            uint64_t dequeue_wait_ms)
{
    if (cfg == NULL) {
        return 0u;
    }
    uint64_t boot_rem = uptime_ms < cfg->boot_grace_ms ? cfg->boot_grace_ms - uptime_ms : 0u;
    uint64_t pace = dequeue_wait_ms >= cfg->idle_burst_gap_ms ? cfg->launch_settle_ms : cfg->inter_miss_pace_ms;
    return boot_rem > pace ? boot_rem : pace;
}

void switch_aot_policy_cpu_delta(const struct switch_aot_cpu_ticks *before, const struct switch_aot_cpu_ticks *after,
                                 uint64_t *busy_out, uint64_t *total_out)
{
    uint64_t busy = 0u;
    uint64_t total = 0u;
    if (before != NULL && after != NULL) {
        for (size_t i = 0; i < SWITCH_AOT_CPU_STATE_COUNT; i++) {
            uint64_t d = (uint32_t)(after->ticks[i] - before->ticks[i]);
            total += d;
            if (i != SWITCH_AOT_CPU_STATE_IDLE) {
                busy += d;
            }
        }
    }
    if (busy_out != NULL) {
        *busy_out = busy;
    }
    if (total_out != NULL) {
        *total_out = total;
    }
}

static uint64_t u64_delta(uint64_t after, uint64_t before)
{
    return after >= before ? after - before : 0u;
}

bool switch_aot_policy_sample_is_quiet(const struct switch_aot_policy_config *cfg, bool cpu_ok,
                                       const struct switch_aot_cpu_ticks *cpu_before,
                                       const struct switch_aot_cpu_ticks *cpu_after, bool vm_ok,
                                       const struct switch_aot_vm_sample *vm_before,
                                       const struct switch_aot_vm_sample *vm_after)
{
    if (cfg == NULL) {
        return true;
    }
    if (cpu_ok) {
        if (cpu_before == NULL || cpu_after == NULL) {
            return false;
        }
        uint64_t busy = 0u;
        uint64_t total = 0u;
        switch_aot_policy_cpu_delta(cpu_before, cpu_after, &busy, &total);
        // Zero tick delta indicates a cached/rate-limited host_statistics sample; back off and re-probe.
        if (total == 0u) {
            return false;
        }
        uint64_t limit = cfg->max_cpu_busy_permille > 1000u ? 1000u : cfg->max_cpu_busy_permille;
        if (busy * 1000u > total * limit) {
            return false;
        }
    }
    if (vm_ok) {
        if (vm_before == NULL || vm_after == NULL) {
            return false;
        }
        uint64_t pageins = u64_delta(vm_after->pageins, vm_before->pageins);
        uint64_t comps = u64_delta(vm_after->compressions, vm_before->compressions);
        uint64_t decomps = u64_delta(vm_after->decompressions, vm_before->decompressions);
        uint64_t comp_ops = comps > UINT64_MAX - decomps ? UINT64_MAX : comps + decomps;
        if (pageins > cfg->max_vm_pageins || comp_ops > cfg->max_vm_comp_ops) {
            return false;
        }
    }
    return true;
}

uint64_t switch_aot_policy_next_backoff_ms(const struct switch_aot_policy_config *cfg, uint64_t current_ms)
{
    if (cfg == NULL) {
        return 0u;
    }
    if (current_ms == 0u) {
        return cfg->backoff_initial_ms <= cfg->backoff_max_ms ? cfg->backoff_initial_ms : cfg->backoff_max_ms;
    }
    uint64_t next = current_ms > UINT64_MAX / 2u ? UINT64_MAX : current_ms * 2u;
    if (next < cfg->backoff_initial_ms) {
        next = cfg->backoff_initial_ms;
    }
    if (next > cfg->backoff_max_ms) {
        next = cfg->backoff_max_ms;
    }
    return next;
}
