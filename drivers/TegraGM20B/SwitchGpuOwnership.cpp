// SPDX-License-Identifier: MIT
#include "SwitchGpuOwnershipInternal.h"
#include "TegraGM20BGpu.h"
#include "SwitchGpuPathStats.h"

using namespace switch_gpu_ownership;

bool switch_gpu_backing_same_timeline(const switch_gpu_backing_token &a,
				      const switch_gpu_backing_token &b)
{
	return a.engine == b.engine && a.queue == b.queue &&
	       a.reset_generation == b.reset_generation;
}

bool switch_gpu_backing_later(const switch_gpu_backing_token &a, const switch_gpu_backing_token &b)
{
	const auto *ops = switch_gpu_backing_engine_ops(a.engine);
	return ops && (ops->value_bits == 32 ? int32_t(uint32_t(a.value - b.value)) > 0
					     : int64_t(a.value - b.value) > 0);
}

void switch_gpu_backing_drop_token(const switch_gpu_backing_token &token)
{
	const auto *ops = switch_gpu_backing_engine_ops(token.engine);
	if (ops)
		ops->release_token(&token);
}

void switch_gpu_backing_drop_held(const switch_gpu_backing_token &token, const void *handle)
{
	if (handle)
		if (const auto *timeline = switch_gpu_backing_timeline_ops(token.engine);
		    timeline && timeline->release_handle) {
			timeline->release_handle(handle, 1u);
			return;
		}
	switch_gpu_backing_drop_token(token);
}

void switch_gpu_backing_sort_uses(switch_gpu_backing_use *uses, uint32_t count)
{
	switch_gpu_ownership::heap_sort(
		uses, count, [](const switch_gpu_backing_use &a, const switch_gpu_backing_use &b) {
			return a.backing->id < b.backing->id;
		});
}

namespace
{
uint64_t logged_producer;
}  // namespace

// What a failed write wrote is undefined, and its readers go on with it, as Metal's go on after a failed command buffer:
// the failure is logged, once per producer, and returned to nobody.
void switch_gpu_backing_note_failure_locked(const switch_gpu_backing *backing,
					    switch_gpu_backing_access &access, int status)
{
	if (!access.noted && (access.access & SWITCH_GPU_BACKING_WRITE)) {
		const auto &token = access.token;
		const uint64_t producer = (uint64_t(token.engine) << 56) ^
					  (token.reset_generation << 32) ^ token.queue;
		if (__atomic_exchange_n(&logged_producer, producer, __ATOMIC_RELAXED) != producer)
			IOLog("SwitchGpu: surface %u (allocation %llu) holds undefined contents "
			      "from generation %llu (now %llu): engine %u queue %u reset %llu job "
			      "%llu "
			      "failed (%d); its users go on\n",
			      backing->surface_id, backing->id, access.content, backing->content,
			      token.engine, token.queue, token.reset_generation, token.value,
			      status);
	}
	access.noted = true;
}

void switch_gpu_backing_prune_locked(switch_gpu_backing *backing)
{
	switch_gpu_backing_assert_held(backing);
	if (backing->host_acquire.engine) {
		const int acquired = switch_gpu_backing_held_status(backing->host_acquire,
								    backing->host_acquire_handle);
		if (acquired) {
			if (acquired == 1 && backing->host_acquire_epoch == backing->host_epoch)
				backing->host_visible_epoch = backing->host_epoch;
			switch_gpu_backing_drop_held(backing->host_acquire,
						     backing->host_acquire_handle);
			backing->host_acquire = {};
			backing->host_acquire_handle = nullptr;
		}
	}
	bool pending = false;
	bool droppable = false;
	for (uint32_t i = 0; i < backing->access_count; ++i) {
		auto &access = backing->accesses[i];
		const int status = switch_gpu_backing_access_status(access);
		if (status == 0) {
			pending = true;
		} else {
			if (status < 0)
				switch_gpu_backing_note_failure_locked(backing, access, status);
			const bool current_writer = (access.access & SWITCH_GPU_BACKING_WRITE) &&
						    access.content == backing->content;
			droppable |= !current_writer;
		}
	}
	// Pending consumers may still have a hardware acquire referencing a completed producer's fence allocation.
	if (!pending && droppable) {
		for (uint32_t i = 0; i < backing->access_count;) {
			auto &access = backing->accesses[i];
			const bool current_writer = (access.access & SWITCH_GPU_BACKING_WRITE) &&
						    access.content == backing->content;
			if (!current_writer) {
				switch_gpu_backing_drop_held(access.token, access.handle);
				backing->accesses[i] = backing->accesses[--backing->access_count];
			} else {
				++i;
			}
		}
	}
}

namespace
{
// A backing one job uses twice goes on beside CPU owners only when both uses do.
uint32_t merge(uint32_t a, uint32_t b)
{
	return ((a | b) & ~kBesideCpu) | (a & b & kBesideCpu);
}

int prepare_access_slot_locked(switch_gpu_backing *backing,
			       const switch_gpu_backing_token &completion, uint32_t access,
			       bool bits32, const switch_gpu_backing_timeline_refs *timeline,
			       uint32_t *out_slot, bool *no_conflict)
{
	*no_conflict = false;
	const uint32_t kind = access_kind(access);
	if (!backing->host_acquire.engine) {
		if (!backing->access_count) {
			*out_slot = 0;
			*no_conflict = true;
			return 0;
		}
		const bool is_write = (access & SWITCH_GPU_BACKING_WRITE) != 0;
		uint32_t match = backing->access_count;
		bool pending = false;
		bool can_drop_other = false;
		bool invalid_order = false;
		bool has_conflict = false;
		for (uint32_t j = 0; j < backing->access_count; ++j) {
			auto &entry = backing->accesses[j];
			const bool same = switch_gpu_backing_same_timeline(entry.token, completion);
			if (same) {
				const bool later =
					bits32 ? int32_t(uint32_t(completion.value -
								  entry.token.value)) > 0
					       : int64_t(completion.value - entry.token.value) > 0;
				if (!later) {
					invalid_order = true;
					break;
				}
				if (entry.access == kind)
					match = j;
			}
			const int st = (timeline && entry.handle &&
					entry.token.engine == completion.engine)
					       ? timeline->status(entry.handle, &entry.token)
					       : switch_gpu_backing_access_status(entry);
			if (st == 0) {
				pending = true;
				if (!same &&
				    (is_write || (entry.access & SWITCH_GPU_BACKING_WRITE)))
					has_conflict = true;
			} else {
				if (st < 0)
					switch_gpu_backing_note_failure_locked(backing, entry, st);
				const bool current_writer =
					(entry.access & SWITCH_GPU_BACKING_WRITE) &&
					entry.content == backing->content;
				if (!current_writer && !(same && entry.access == kind))
					can_drop_other = true;
			}
		}
		if (!invalid_order && (pending || !can_drop_other)) {
			*out_slot = match;
			*no_conflict = !has_conflict;
			return 0;
		}
	}
	switch_gpu_backing_prune_locked(backing);
	for (uint32_t j = 0; j < backing->access_count; ++j)
		if (switch_gpu_backing_same_timeline(backing->accesses[j].token, completion) &&
		    !switch_gpu_backing_later(completion, backing->accesses[j].token))
			return -22;
	*out_slot = access_slot(backing, completion, access);
	return 0;
}

// An engine with timeline references takes the job's at once, after every use is checked: one for each record commit
// adds (one it replaces is on the same timeline and passes its reference on) and each host acquire. A job that only
// replaces records takes none and finds the timeline's handle in a record it replaces: its timeline's lock is taken when
// it first records on a backing, never on every job.
int retain_completion(switch_gpu_backing_transaction *transaction, uint32_t refs,
		      const void *replaced)
{
	if (!refs && (replaced || !transaction->count)) {
		transaction->handle = replaced;
		return 0;
	}
	if (replaced && transaction->timeline->retain_handle) {
		transaction->timeline->retain_handle(replaced, refs);
		transaction->handle = replaced;
		transaction->refs = refs;
		return 0;
	}
	const int result =
		transaction->timeline->retain(&transaction->completion, refs, &transaction->handle);
	if (!result)
		transaction->refs = refs;
	return result;
}

int begin(switch_gpu_backing_use *uses, uint32_t count, switch_gpu_cpu_lease *const *leases,
	  uint32_t lease_count, const switch_gpu_backing_guard *guards, uint32_t guard_count,
	  const switch_gpu_backing_token *completion, bool held, bool ordered,
	  switch_gpu_backing_transaction *transaction)
{
	if (!transaction)
		return -22;
	*transaction = {};
	if (!completion || (count && !uses) || (lease_count && !leases) || (guard_count && !guards))
		return -22;
	for (uint32_t i = 0; i < lease_count; ++i) {
		if (!leases[i])
			return -22;
		for (uint32_t j = 0; j < i; ++j)
			if (leases[i] == leases[j])
				return -22;
	}
	const auto *ops = switch_gpu_backing_engine_ops(completion->engine);
	if (!ops)
		return -19;
	for (uint32_t i = 0; i < count; ++i) {
		if (!uses[i].backing || !(uses[i].access & kAccessMask) ||
		    (uses[i].access & ~kUseMask) || uses[i].reserved)
			return -22;
	}
	switch_gpu_backing_sort_uses(uses, count);
	uint32_t unique = 0;
	for (uint32_t i = 0; i < count; ++i) {
		if (unique && uses[unique - 1].backing == uses[i].backing)
			uses[unique - 1].access = merge(uses[unique - 1].access, uses[i].access);
		else
			uses[unique++] = uses[i];
	}
	for (uint32_t i = 0; i < guard_count; ++i) {
		if (!guards[i].backing || !guards[i].generation ||
		    (uintptr_t(guards[i].generation) & 7) || !guards[i].expected)
			return -22;
		uint32_t first = 0, last = unique;
		while (first < last) {
			const uint32_t middle = first + (last - first) / 2;
			if (uses[middle].backing->id < guards[i].backing->id)
				first = middle + 1;
			else
				last = middle;
		}
		if (first == unique || uses[first].backing != guards[i].backing)
			return -22;
	}
	transaction->uses = uses;
	transaction->count = unique;
	transaction->completion = *completion;
	transaction->held = held;
	transaction->timeline = switch_gpu_backing_timeline_ops(completion->engine);
	for (uint32_t i = 0; !held && i < unique; ++i)
		switch_gpu_backing_retain(uses[i].backing);
	int result = 0;
	uint32_t matched_leases = 0, refs = 0;
	const void *replaced = nullptr;
	if (unique && ordered)
		hold_ordered(transaction);
	else if (unique)
		hold_claimed(transaction);
	for (uint32_t i = 0; !result && i < guard_count; ++i)
		if (__atomic_load_n(guards[i].generation, __ATOMIC_ACQUIRE) != guards[i].expected)
			result = SWITCH_GPU_BACKING_STALE;
	for (uint32_t i = 0; !result && i < unique; ++i) {
		auto *backing = uses[i].backing;
		uint32_t readers = switch_gpu_backing_exclusive_readers(backing),
			 writers = backing->cpu_writers;
		uint32_t owned = 0;
		for (uint32_t j = 0; j < lease_count; ++j) {
			const auto *lease =
				switch_gpu_backing_find_lease_locked(backing, leases[j]);
			if (!lease)
				continue;
			++matched_leases;
			auto &owners = lease->access & SWITCH_GPU_BACKING_WRITE ? writers : readers;
			if ((lease->producer.engine &&
			     (uses[i].access & SWITCH_GPU_BACKING_WRITE)) ||
			    ++owned > 1 || !owners ||
			    !(lease->access & SWITCH_GPU_BACKING_CPU_NO_CACHE) || lease->offset ||
			    lease->bytes != (uint64_t(backing->pages->count) << 12))
				result = -22;
			else
				--owners;
		}
		if (!result && !(uses[i].access & kBesideCpu) &&
		    (writers || (readers && (uses[i].access & SWITCH_GPU_BACKING_WRITE))))
			result = -16;
		uint32_t slot = backing->access_count;
		bool no_conflict = false;
		if (!result)
			result = prepare_access_slot_locked(
				backing, *completion, uses[i].access, ops->value_bits == 32,
				transaction->timeline, &slot, &no_conflict);
		if (completion->engine == SWITCH_GPU_ENGINE_GM20B &&
		    backing->host_visible_epoch != backing->host_epoch)
			transaction->host_written = 1;
		const bool fresh = slot == backing->access_count;
		if (!fresh && !replaced)
			replaced = backing->accesses[slot].handle;
		if (!result && fresh)
			result = reserve_access(backing);
		if (!result && !transaction->timeline)
			result = ops->retain_token(completion);
		if (result)
			break;
		if (slot < (1u << (32 - kUseSlotShift)))
			uses[i].reserved = (uses[i].reserved & ((1u << kUseSlotShift) - 1u)) |
					   kUseHasSlot | (no_conflict ? kUseNoConflict : 0u) |
					   (slot << kUseSlotShift);
		refs += fresh + host_acquire_wanted(*backing, *completion);
		++transaction->prepared;
		if (uses[i].access & SWITCH_GPU_BACKING_WRITE)
			result = switch_gpu_backing_writer_prepare_locked(backing, *completion);
		if (result)
			break;
		if (__atomic_load_n(&backing->dirty, __ATOMIC_RELAXED) &
		    SWITCH_GPU_BACKING_CPU_DIRTY) {
			transaction->host_written = 1;
			const uint64_t size = uint64_t(backing->pages->count) << 12;
			if (!(uses[i].reserved & kUseCleaned) && backing->clean_start < size) {
#if TGM_STATS
				if (backing->cpu_writers)
					switch_gpu_concurrent_clean_note(
						backing->surface_id, size - backing->clean_start);
#endif
				switch_gpu_backing_cache(
					backing->pages->addresses, backing->pages->count,
					backing->clean_start, size - backing->clean_start, 0);
			}
			backing->clean_start = 0;
			// A CPU writer still holding the backing (a submission proceeds beside it) may write more before the
			// next job reads it: that job cleans again.
			if (!backing->cpu_writers)
				__atomic_fetch_and(&backing->dirty,
						   ~uint32_t(SWITCH_GPU_BACKING_CPU_DIRTY),
						   __ATOMIC_RELEASE);
			backing->initial_clean = true;
		}
	}
	if (!result && matched_leases != lease_count)
		result = -22;
	if (!result && transaction->timeline)
		result = retain_completion(transaction, refs, replaced);
	if (result)
		switch_gpu_backing_abort(transaction);
	return result;
}
}  // namespace

extern "C" int switch_gpu_backing_begin(switch_gpu_backing_use *uses, uint32_t count,
					const switch_gpu_backing_token *completion,
					switch_gpu_backing_transaction *transaction)
{
	return begin(uses, count, nullptr, 0, nullptr, 0, completion, false, false, transaction);
}

extern "C" int switch_gpu_backing_begin_conversion(switch_gpu_backing_use *uses, uint32_t count,
						   switch_gpu_cpu_lease *const *leases,
						   uint32_t lease_count,
						   const switch_gpu_backing_token *completion,
						   switch_gpu_backing_transaction *transaction)
{
	if (!lease_count)
		return -22;
	return begin(uses, count, leases, lease_count, nullptr, 0, completion, false, false,
		     transaction);
}

extern "C" int switch_gpu_backing_begin_checked(switch_gpu_backing_use *uses, uint32_t count,
						const switch_gpu_backing_guard *guards,
						uint32_t guard_count,
						const switch_gpu_backing_token *completion,
						switch_gpu_backing_transaction *transaction)
{
	return begin(uses, count, nullptr, 0, guards, guard_count, completion, false, false,
		     transaction);
}

extern "C" int switch_gpu_backing_begin_conversion_checked(
	switch_gpu_backing_use *uses, uint32_t count, switch_gpu_cpu_lease *const *leases,
	uint32_t lease_count, const switch_gpu_backing_guard *guards, uint32_t guard_count,
	const switch_gpu_backing_token *completion, switch_gpu_backing_transaction *transaction)
{
	return begin(uses, count, leases, lease_count, guards, guard_count, completion, false,
		     false, transaction);
}

extern "C" int switch_gpu_backing_begin_held(
	switch_gpu_backing_use *uses, uint32_t count, switch_gpu_cpu_lease *const *leases,
	uint32_t lease_count, const switch_gpu_backing_guard *guards, uint32_t guard_count,
	const switch_gpu_backing_token *completion, switch_gpu_backing_transaction *transaction)
{
	return begin(uses, count, leases, lease_count, guards, guard_count, completion, true, true,
		     transaction);
}
