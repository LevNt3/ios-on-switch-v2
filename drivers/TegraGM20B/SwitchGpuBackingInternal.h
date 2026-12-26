/* SPDX-License-Identifier: MIT */
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include "SwitchGpuBacking.h"
#include "SwitchGpuWriterRanges.h"
#include "SwitchGpuResourceSet.h"
#include "SwitchGpuWriterPromise.h"

struct switch_gpu_backing_pages {
	switch_gpu_backing_pages *older;
	uint64_t *addresses;
	uint32_t count;
};

struct switch_gpu_promise_wait {
	uint32_t offset, value;
};

struct switch_gpu_backing_access {
	switch_gpu_backing_token token;
	uint64_t content;
	uint32_t access;
	uint32_t promise_count;
	switch_gpu_promise_wait promises[SWITCH_GPU_BACKING_PROMISES];
	bool noted;  // its failure was already logged, or needs no log
	// the token's timeline (switch_gpu_backing_timeline_refs), held by the record's reference; null: the engine's status
	const void *handle;
};

struct switch_gpu_backing {
	switch_gpu_backing *next;
	switch_gpu_backing *surface_next;
	switch_gpu_backing *retiring_next, *expiry_next, *expiry_prev;
	IOLock *lock;
	uint64_t id, generation, content, host_epoch, host_visible_epoch;
	uint64_t clean_start, retirement_deadline, host_acquire_epoch;
	switch_gpu_backing_token host_acquire;
	uint32_t refs, surface_id;
	switch_gpu_backing_pages *pages;
	void *owner;
	void (*release_owner)(void *);
	void *gpu_memory;
	void (*release_gpu_memory)(void *);
	uint32_t gpu_memory_count, gpu_memory_flags;
	uint64_t *cpu_current;
	uint64_t cpu_current_content;
	uint32_t cpu_current_pages;
	switch_gpu_writer_range *writers, *writer_next;
	uint32_t writer_count, writer_capacity, writer_next_count, writer_next_capacity;
	bool cpu_tracking, writers_pending, writers_precise;
	switch_gpu_backing_layout layout;
	switch_gpu_backing_access *accesses;
	switch_gpu_cpu_lease *cpu_leases;
	uint32_t access_count, access_capacity;
	uint32_t cpu_readers, cpu_writers, concurrent_readers, concurrent_writers, dirty;
	uint32_t gpu_admission_readers, gpu_admission_writers;
	bool initial_clean, retiring;
	// Appended so every older field keeps its offset. set and set_access change in an ownership section
	// (switch_gpu_backing_order); shared is sticky.
	switch_gpu_resource_set *set;
	uint32_t set_access;
	bool shared;
	uint32_t
		fast_lock;  // bit 0: private fast-held, bit 1: slow waiter, bits 2..31: slow claims
	uint32_t scanout_holds;  // atomic: switch_gpu_backing_scanout
	// writer promises on it (SwitchGpuWriterPromise.h), and the display leases taken behind them, which no admission
	// waits for
	switch_gpu_promise_ref promises[SWITCH_GPU_BACKING_PROMISES];
	uint32_t promise_count, promised_readers;
	// CPU threads asleep on it behind a pending promise (SwitchGpuPromiseSleepers.cpp, under its lock)
	switch_gpu_backing *promise_sleep_next, *promise_sleep_prev;
	uint32_t promise_sleepers;
	const void *host_acquire_handle;  // host_acquire's timeline, as a record's handle
	void *mapping_contexts[SWITCH_GPU_ENGINE_COUNT];
	void (*mapping_destroy[SWITCH_GPU_ENGINE_COUNT])(void *);
	uint32_t mapping_engines;
	uint32_t
		mapped_engines;  // atomic: 1 << engine for each engine that mapped it (switch_gpu_backing_note_mapped)
	// The content a refused write was to make current (switch_gpu_backing_write_refused). It is never counted up: any
	// later write moves content to it, which ends the refusal with no store of its own.
	uint64_t refused_content;
	// Monotonic latch under switch_gpu_backing_enter: once direct PA addresses this backing, SMMU IOVA is forbidden.
	bool gpu_direct_pa;
	// The last snapshot lease given back, which the next snapshot takes instead of allocating (SwitchGpuCpuLease.cpp);
	// freed with the backing. Exchanged, never locked: leases are taken and given back on different threads (the
	// display's gate and worker, VIC and NVDEC readers), outside the backing's lock.
	switch_gpu_cpu_lease *spare_lease;
	// The generation the last snapshot lease linked on this backing took (under its lock): each takes the next.
	uint64_t lease_generation;
	// Display CDE state (SwitchGpuCde.cpp): cde_zbc_packed is lock-free ((state << 32) | color),
	// compbit allocation and valid generation are guarded by backing->lock.
	uint64_t cde_zbc_packed;
	uint8_t cde_valid_mode;
	void *cde_compbits_va;
	uint64_t cde_compbits_pa;
	uint64_t cde_compbits_bytes;
	uint32_t cde_compbits_pages;
	uint64_t cde_valid_content;
};

// The backing's last write was refused after its current content was made: it does not hold the frame asked of it.
inline bool switch_gpu_backing_write_refused_locked(const switch_gpu_backing *backing)
{
	return backing->refused_content == backing->content + 1;
}

struct switch_gpu_cpu_lease {
	switch_gpu_cpu_lease *next;
	switch_gpu_backing *backing;
	uint64_t offset, bytes;
	uint32_t access;
	switch_gpu_backing_token producer;
	// A snapshot lease's (snapshot_read), under the backing's lock: the backing's next lease_generation when linked.
	uint64_t generation = 0;
	bool snapshot = false;
	const void *producer_handle = nullptr;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
	// a snapshot's (snapshot_read); initialized here so the leases' positional brace inits need not name it
	switch_gpu_scanout_look look = {};
#endif
};

// Per-backing locking (SwitchGpuBackingOrder.cpp): multi-backing operations acquire backing->lock in ascending
// backing->id order and release in reverse. Registry and promise-sleeper locks precede single-backing locks.
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
void switch_gpu_backing_assert_held(const switch_gpu_backing *backing);
void switch_gpu_backing_assert_claimed(const switch_gpu_backing *backing);
#else
inline void switch_gpu_backing_assert_held(const switch_gpu_backing *)
{
}

inline void switch_gpu_backing_assert_claimed(const switch_gpu_backing *)
{
}
#endif
constexpr uint32_t SWITCH_GPU_BACKING_FAST_HELD = 1u;
constexpr uint32_t SWITCH_GPU_BACKING_FAST_WAITER = 2u;
constexpr uint32_t SWITCH_GPU_BACKING_FAST_SLOW_STEP = 4u;

void switch_gpu_backing_claim(switch_gpu_backing *backing);
void switch_gpu_backing_unclaim(switch_gpu_backing *backing);
void switch_gpu_backing_fast_unclaim(switch_gpu_backing *backing);
// uses sorted by allocation id, each backing once (switch_gpu_backing_sort_uses)
void switch_gpu_backing_claim_uses(const switch_gpu_backing_use *uses, uint32_t count);
void switch_gpu_backing_unclaim_uses(const switch_gpu_backing_use *uses, uint32_t count);
bool switch_gpu_backing_enter(switch_gpu_backing *backing);
void switch_gpu_backing_leave(switch_gpu_backing *backing, bool claimed);
bool switch_gpu_backing_enter_uses(const switch_gpu_backing_use *uses, uint32_t count);
void switch_gpu_backing_leave_uses(const switch_gpu_backing_use *uses, uint32_t count,
				   bool claimed);

const switch_gpu_backing_engine *switch_gpu_backing_engine_ops(uint32_t engine);
// destroy: every engine that mapped the backing forgets its allocation, before the pages go back.
void switch_gpu_backing_forget_mapped(const switch_gpu_backing *backing);
const switch_gpu_backing_timeline_refs *switch_gpu_backing_timeline_ops(uint32_t engine);
// A token's status through its timeline's handle where it has one (switch_gpu_backing_timeline_refs)
int switch_gpu_backing_held_status(const switch_gpu_backing_token &token, const void *handle);
int switch_gpu_backing_access_status(const switch_gpu_backing_access &access);
bool switch_gpu_backing_same_timeline(const switch_gpu_backing_token &a,
				      const switch_gpu_backing_token &b);
bool switch_gpu_backing_later(const switch_gpu_backing_token &a, const switch_gpu_backing_token &b);
void switch_gpu_backing_prune_locked(switch_gpu_backing *backing);
void switch_gpu_backing_note_failure_locked(const switch_gpu_backing *backing,
					    switch_gpu_backing_access &access, int status);
void switch_gpu_backing_drop_token(const switch_gpu_backing_token &token);
void switch_gpu_backing_drop_held(const switch_gpu_backing_token &token, const void *handle);
extern "C" void switch_gpu_backing_cache(const uint64_t *pages, uint32_t count, uint64_t offset,
					 uint64_t bytes, int operation);
extern "C" int switch_gpu_backing_prepare_retirement(void);
extern "C" void switch_gpu_backing_schedule_retirement(void);
extern "C" void switch_gpu_backing_retire(void);

extern "C" uint64_t switch_gpu_backing_time_ns(void);
extern "C" void switch_gpu_backing_arm_expiry(uint64_t deadline_ns);
extern "C" void switch_gpu_backing_expire(void);

const switch_gpu_cpu_lease *switch_gpu_backing_find_lease_locked(const switch_gpu_backing *backing,
								 const switch_gpu_cpu_lease *lease);

void switch_gpu_backing_sort_uses(switch_gpu_backing_use *uses, uint32_t count);
/* Records already-published jobs as the backing's users, as commit records a job; pending ones only. */
int switch_gpu_backing_adopt_locked(switch_gpu_backing *backing,
				    const switch_gpu_backing_token *jobs, uint32_t count,
				    uint32_t access);
/* Something outside the set reaches a member, or its layout changes: the set's jobs become its users and it leaves. */
void switch_gpu_set_reached(switch_gpu_backing *backing, uint32_t cause);

extern uint32_t switch_gpu_cpu_sleepers;
void switch_gpu_backing_sleep_cpu_locked(switch_gpu_backing *backing);

#define SWITCH_GPU_PROMISE_PARKED (2 * SWITCH_GPU_BACKING_PROMISES)

// The promises a CPU reader parked on (SwitchGpuPromiseGiveUp.h), once each for its whole wait
struct switch_gpu_promise_parked {
	uint32_t count;
	uint32_t offset[SWITCH_GPU_PROMISE_PARKED], value[SWITCH_GPU_PROMISE_PARKED];
};

// The same where a pending writer promise may be what it waits for: a promise given up on wakes it too. A CPU reader
// (`who`; null for one that orders behind the promise on the GPU) parks on each pending promise into `parked`, and
// leaves them all with switch_gpu_promise_parked_leave once its wait is over. A wait across more promises than `parked`
// holds leaves the ones no longer pending first, so it parks on every promise it waits behind.
void switch_gpu_backing_sleep_promised_locked(switch_gpu_backing *backing,
					      switch_gpu_promise_parked *parked, const char *who);
void switch_gpu_promise_parked_leave(switch_gpu_promise_parked *parked);
extern "C" int tgm_promise_abandoned(uint32_t offset, uint32_t value);
extern "C" int switch_gpu_ready_waiting(void);

// Writer promises (SwitchGpuWriterPromise.h), under the backing's lock: the pending ones but the asking connection's own
// as tokens (at most capacity, -28 past it), or with no tokens their count. One given up on is not pending: nothing waits
// for it, and a snapshot of the surface is refused (switch_gpu_backing_promise_given_up_locked). A CPU reader cannot
// acquire one on the GPU: it sleeps as for a CPU writer until the promised job is submitted or the promise is given back
// or up.
inline int switch_gpu_backing_promises_locked(const switch_gpu_backing *backing, uint32_t own_first,
					      uint32_t own_end, switch_gpu_backing_token *tokens,
					      uint32_t capacity)
{
	switch_gpu_backing_assert_held(backing);
	uint32_t offsets[SWITCH_GPU_BACKING_PROMISES], values[SWITCH_GPU_BACKING_PROMISES];
	const int found = switch_gpu_promise_ref_pending(backing->promises, backing->promise_count,
							 own_first, own_end, offsets, values,
							 SWITCH_GPU_BACKING_PROMISES);
	int pending = 0;
	for (int i = 0; i < found; ++i) {
		if (tgm_promise_abandoned(offsets[i], values[i]))
			continue;
		offsets[pending] = offsets[i];
		values[pending++] = values[i];
	}
	if (found < 0)
		return found;
	if (pending <= 0 || !tokens)
		return pending;
	if (uint32_t(pending) > capacity)
		return -28;
	for (int i = 0; i < pending; ++i)
		tokens[i] = {values[i], 0, SWITCH_GPU_ENGINE_PROMISE, offsets[i]};
	return pending;
}

inline bool switch_gpu_backing_promise_pending_locked(const switch_gpu_backing *backing)
{
	return backing->promise_count &&
	       switch_gpu_backing_promises_locked(backing, 0, 0, nullptr, 0) > 0;
}

// A promise on it was given up on (SwitchGpuPromiseGiveUp.h): its job never wrote, and the frame it promised is missing
// while the ref stays (until the promise's cancel, which marks the backing refused, or the job's late submission).
inline bool switch_gpu_backing_promise_given_up_locked(const switch_gpu_backing *backing)
{
	switch_gpu_backing_assert_held(backing);
	for (uint32_t i = 0; i < backing->promise_count; ++i)
		if (tgm_promise_abandoned(backing->promises[i].offset, backing->promises[i].value))
			return true;
	return false;
}

// cpu_readers and cpu_writers change only under the backing's lock, and a job reads them before it takes that lock
// (SwitchGpuOwnership.cpp sweep_wanted): each change is one store the lock's holder alone makes.
inline void switch_gpu_backing_cpu_owners_add(uint32_t &owners, uint32_t count)
{
	__atomic_store_n(&owners, owners + count, __ATOMIC_RELAXED);
}

inline void switch_gpu_backing_cpu_owners_sub(uint32_t &owners, uint32_t count)
{
	__atomic_store_n(&owners, owners - count, __ATOMIC_RELAXED);
}

// CPU readers a GPU write is held off by: a display lease taken behind writer promises is not one, as its reader orders
// behind the promised job on the GPU.
inline uint32_t switch_gpu_backing_exclusive_readers(const switch_gpu_backing *backing)
{
	return backing->cpu_readers - backing->promised_readers;
}

// A CPU owner's release or cancel inside an ownership section, entered with enter_releasing (a release that cleans
// claims the backing); the caller lets go of the owner's backing reference after the section.
bool switch_gpu_backing_enter_releasing(switch_gpu_backing *backing, uint32_t access);
int switch_gpu_backing_cpu_release_locked(switch_gpu_backing *backing, uint64_t offset,
					  uint64_t bytes, uint32_t access);
void switch_gpu_backing_cpu_cancel_locked(switch_gpu_backing *backing, uint32_t access);

bool switch_gpu_backing_cpu_current_prepare_locked(switch_gpu_backing *);
void switch_gpu_backing_cpu_cache_locked(switch_gpu_backing *, uint64_t offset, uint64_t bytes,
					 int operation);
void switch_gpu_backing_cpu_current_written_locked(switch_gpu_backing *, uint64_t offset,
						   uint64_t bytes);
void switch_gpu_backing_cpu_written_locked(switch_gpu_backing *, uint64_t offset, uint64_t bytes);
int switch_gpu_backing_writer_prepare_locked(switch_gpu_backing *,
					     const switch_gpu_backing_token &);
void switch_gpu_backing_writer_commit_locked(switch_gpu_backing *,
					     const switch_gpu_backing_token &);
void switch_gpu_backing_writer_abort_locked(switch_gpu_backing *);
void switch_gpu_backing_writer_free_locked(switch_gpu_backing *);
bool switch_gpu_backing_writer_prefix_locked(const switch_gpu_backing *,
					     const switch_gpu_backing_token &, uint64_t offset,
					     uint64_t bytes);
