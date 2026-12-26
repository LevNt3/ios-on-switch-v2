// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_SCHED_AFFINITY_H
#define SWITCH_SCHED_AFFINITY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_SCHED_UI_WARM_US     16667u
#define SWITCH_SCHED_STEAL_GRACE_US 40u

static inline bool switch_sched_ipi_redundant(bool dst_idle, bool is_preempt_event, bool pending_urgent,
                                              bool pending_preempt, bool thread_urgent)
{
    if (dst_idle || !is_preempt_event) {
        return false;
    }
    if (pending_urgent) {
        return true;
    }
    return !thread_urgent && pending_preempt;
}

/*
 * Equal-priority wakeups on a core still in its first timeslice rarely preempt in
 * sched_clutch, yet firing SIGPast on `>=` generates thousands of wasted IPIs/s
 * during SFI wake bursts. Keep equal-priority IPIs for expired first_timeslice,
 * eager-preempt targets, explicit rebalances, bound threads, and UI-critical
 * threads displacing non-UI work.
 */
static inline bool switch_sched_should_ipi_running(int thread_pri, int cpu_pri, bool first_timeslice,
                                                   bool eager_preempt, bool rebalance_or_stir, bool thread_bound,
                                                   bool thread_ui_critical, bool cpu_ui_critical)
{
    if (thread_pri > cpu_pri) {
        return true;
    }
    if (thread_pri < cpu_pri) {
        return false;
    }
    return eager_preempt || !first_timeslice || rebalance_or_stir || thread_bound ||
           (thread_ui_critical && !cpu_ui_critical);
}

/*
 * Preserve L1I/L1D/TLB/BTB locality on single-cluster SMP:
 * - When all cores are busy, keep foreground/UI threads on their warm last_processor
 *   whenever it runs non-UI work below BASEPRI_FOREGROUND instead of chasing a lower
 *   background priority onto a cold core.
 * - When an idle core exists, let UI-critical threads at foreground+ priority reclaim
 *   their warm core from non-UI background/default work; the preempted thread spills
 *   to the idle core in thread_dispatch without losing parallelism.
 */
static inline bool switch_sched_prefer_last_cpu(bool last_running, bool last_pending_urgent, int thread_pri,
                                                int last_pri, bool thread_ui_critical, bool last_ui_critical,
                                                bool any_idle, int fg_pri)
{
    if (!last_running || last_pending_urgent || last_ui_critical) {
        return false;
    }
    if (last_pri >= thread_pri || last_pri >= fg_pri) {
        return false;
    }
    if (any_idle) {
        return thread_ui_critical && thread_pri >= fg_pri;
    }
    return thread_ui_critical || thread_pri >= fg_pri;
}

static inline bool switch_sched_cpu_ui_warm(uint64_t stamp, uint64_t now, uint64_t hold_ticks)
{
    return stamp != 0u && hold_ticks != 0u && now >= stamp && (now - stamp) < hold_ticks;
}

static inline uint64_t switch_sched_filter_idle_map(uint64_t idle_map, uint64_t ui_warm_mask, bool thread_ui_critical,
                                                    int thread_pri, int fg_pri)
{
    if (thread_ui_critical || thread_pri >= fg_pri) {
        return idle_map;
    }
    const uint64_t cold_idle = idle_map & ~ui_warm_mask;
    return cold_idle != 0u ? cold_idle : idle_map;
}

/*
 * Hold off stealing a freshly enqueued thread from its chosen_processor while the
 * wake/AST IPI is in flight, bounded by grace_ticks:
 * - A core with a runnable prev_thread should not preempt it to steal work a
 *   DISPATCHING core is already waking for, or work already headed for a core
 *   running lower-priority work (or the candidate's warm UI home core).
 * - A blocking core with no other runnable threads defers briefly so a warm UI
 *   home core taking its IPI keeps its cache state.
 */
static inline bool switch_sched_defer_steal(int cpu_id, int chosen_cpu, int last_cpu, bool chosen_dispatching,
                                            bool chosen_running_urgent, int chosen_pri, int cur_pri, int cand_pri,
                                            bool cand_ui_critical, bool has_prev_thread, uint32_t runq_count,
                                            uint64_t now, uint64_t made_runnable_time, uint64_t grace_ticks)
{
    if (chosen_cpu < 0 || chosen_cpu == cpu_id || grace_ticks == 0u) {
        return false;
    }
    if (now < made_runnable_time || (now - made_runnable_time) >= grace_ticks) {
        return false;
    }
    if (has_prev_thread) {
        if (chosen_dispatching) {
            return true;
        }
        if (chosen_running_urgent && chosen_pri < cand_pri) {
            if (chosen_pri < cur_pri) {
                return true;
            }
            if (cand_ui_critical && chosen_cpu == last_cpu) {
                return true;
            }
        }
        return false;
    }
    if (runq_count == 1u && cand_ui_critical && chosen_cpu == last_cpu) {
        return chosen_dispatching || (chosen_running_urgent && chosen_pri < cand_pri);
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_SCHED_AFFINITY_H */
