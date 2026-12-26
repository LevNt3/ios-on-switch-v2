// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct switch_ring_state {
	uint32_t push_bgn;
	uint32_t push_cur;
	uint32_t push_end;
	uint32_t push_max;
	uint32_t gpfifo_cur;
	int32_t gpfifo_free;
	uint32_t gp_put;
	int defer_kick;
};

struct switch_ring_gp_entry {
	uint64_t addr;
	uint32_t dwords;
	int main;
	int no_prefetch;
};

void switch_ring_reset(void);
void switch_ring_place(uint32_t bgn, uint32_t cur, uint32_t end, uint32_t gpfifo_cur,
		       int32_t gpfifo_free, int defer_kick);
void switch_ring_set_get(uint32_t push_get, uint32_t gpfifo_get);
void switch_ring_write_words(uint32_t at, const uint32_t *words, uint32_t count);
uint32_t switch_ring_read_word(uint32_t at);
void switch_ring_read_state(struct switch_ring_state *out);
void switch_ring_read_gp_entry(uint32_t slot, struct switch_ring_gp_entry *out);
uint64_t switch_ring_push_va(void);

int switch_ring_room(uint32_t gpfifo_nr, uint32_t push_nr);
int switch_ring_reserve(uint32_t gpfifo_nr, uint32_t push_nr);
void switch_ring_set_wait_ready(int ret, uint32_t next_push_get, uint32_t next_gpfifo_get);
uint32_t switch_ring_wait_ready_calls(void);
int switch_ring_chan_push_wait(uint32_t push_nr);

struct switch_copy_reset_reply {
	int32_t state;
	int32_t status;
	uint32_t engine_status;
	uint32_t redone;
	uint32_t killed;
	int32_t verdict;
};

void switch_copy_reset_fixture_reset(int recover_reset, uint32_t recover_status);
int switch_copy_reset_call_op(uint32_t op, struct switch_copy_reset_reply *reply);
int switch_copy_reset_armed(void);
int switch_copy_reset_take(void);
void switch_copy_reset_nonstall(void);
void switch_copy_reset_presented(int status);
void switch_copy_reset_redone(void);
uint32_t switch_copy_reset_work_pending(void);
void switch_copy_reset_run_work(void);
void switch_copy_reset_run_work_with_mid_present(int present_status);

#ifdef __cplusplus
}
#endif
