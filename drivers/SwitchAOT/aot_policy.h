// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_AOT_POLICY_H
#define SWITCH_AOT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_AOT_CPU_STATE_COUNT 4u
#define SWITCH_AOT_CPU_STATE_IDLE  2u

struct switch_aot_policy_config {
    uint64_t boot_grace_ms;
    uint64_t idle_burst_gap_ms;
    uint64_t launch_settle_ms;
    uint64_t inter_miss_pace_ms;
    uint64_t sample_window_ms;
    uint32_t max_cpu_busy_permille;
    uint64_t max_vm_pageins;
    uint64_t max_vm_comp_ops;
    uint64_t backoff_initial_ms;
    uint64_t backoff_max_ms;
};

struct switch_aot_cpu_ticks {
    uint32_t ticks[SWITCH_AOT_CPU_STATE_COUNT];
};

struct switch_aot_vm_sample {
    uint64_t pageins;
    uint64_t compressions;
    uint64_t decompressions;
};

struct switch_aot_policy_config switch_aot_policy_default_config(void);
uint64_t switch_aot_policy_initial_delay_ms(const struct switch_aot_policy_config *cfg, uint64_t uptime_ms,
                                            uint64_t dequeue_wait_ms);
void switch_aot_policy_cpu_delta(const struct switch_aot_cpu_ticks *before, const struct switch_aot_cpu_ticks *after,
                                 uint64_t *busy_out, uint64_t *total_out);
bool switch_aot_policy_sample_is_quiet(const struct switch_aot_policy_config *cfg, bool cpu_ok,
                                       const struct switch_aot_cpu_ticks *cpu_before,
                                       const struct switch_aot_cpu_ticks *cpu_after, bool vm_ok,
                                       const struct switch_aot_vm_sample *vm_before,
                                       const struct switch_aot_vm_sample *vm_after);
uint64_t switch_aot_policy_next_backoff_ms(const struct switch_aot_policy_config *cfg, uint64_t current_ms);

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_AOT_POLICY_H */
