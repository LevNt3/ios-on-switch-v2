// SPDX-License-Identifier: MIT
// Real gpu_exec.c + high_fenced() (gpu_fenced.h) + hold.c + deadline.c on the host.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct switch_exec_chan;

struct switch_sched_build_flags {
	int debug_probes;
	int stats;
	int job_stamps;
};

struct switch_sched_stamp_writes {
	uint32_t start_written;
	uint32_t end_written;
};

void switch_sched_get_build_flags(struct switch_sched_build_flags *out);
uint32_t switch_sched_fence_slot_bytes(void);
void switch_sched_reset(void);
void switch_sched_chan_app(struct switch_exec_chan *chan);
void switch_sched_set_resident(int chid);
uint32_t switch_sched_chan_stops(uint32_t chid);
uint32_t switch_sched_chan_starts(uint32_t chid);
uint32_t switch_sched_preempt_reg(void);
void switch_sched_clear_preempt_reg(void);

/* Simulate GPU execution of [from_dword, to_dword) on a high channel: writes start/end stamps only
 * for releases actually present in the push buffer, advances fence_cpu to done, and runs real
 * high_fenced(). */
void switch_sched_complete_high(struct switch_exec_chan *chan, uint32_t from_dword,
				uint32_t to_dword, uint32_t from_seqno, uint32_t done_seqno,
				uint64_t start_pt, uint64_t end_pt,
				struct switch_sched_stamp_writes *out);

void switch_sched_clock(uint64_t ns, uint64_t pt);
void switch_sched_vsync(uint64_t stamp_ns, uint32_t lead_us, uint64_t interval_ns);
void switch_sched_presented(uint64_t queued_ns, int pass);
int switch_sched_hold_wanted(int pending);
uint64_t switch_sched_hold_latency(uint32_t chid);
uint64_t switch_sched_expected_ns(void);

uint64_t switch_sched_now_ns(void);
void switch_sched_set_now_ns(uint64_t ns);
void switch_sched_clear_works(void);
uint64_t switch_sched_next_timer_ns(void);
void switch_sched_run_due(void);

#ifdef __cplusplus
}
#endif
