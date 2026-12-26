// SPDX-License-Identifier: MIT
#include "SwitchGpuEventInternal.h"
#include <kern/clock.h>
#include <kern/thread.h>

namespace
{
bool sameUse(const switch_gpu_event_use *a, const switch_gpu_event_use *b)
{
	if (a->authority || b->authority)
		return a->authority == b->authority;
	if (a->batchAuthority || b->batchAuthority)
		return a->batchAuthority == b->batchAuthority;
	return a->token.engine == b->token.engine && a->token.queue == b->token.queue &&
	       a->token.reset_generation == b->token.reset_generation &&
	       a->token.value == b->token.value;
}
}

extern "C" int switch_gpu_event_waits_prepare(switch_gpu_event_use *const *uses, uint32_t count,
					      switch_gpu_event_waits **out)
{
	if (!out || count > SWITCH_GPU_EVENT_MAX_SOURCES || (count && !uses))
		return -22;
	*out = nullptr;
	if (!switch_gpu_events_state())
		return -12;
	uint32_t quota = 0;
	if (!switch_gpu_events_reserve(&quota))
		return -16;
	auto *batch = IONewZero(switch_gpu_event_waits, 1);
	if (!batch) {
		switch_gpu_events_unreserve(quota);
		return -12;
	}
	batch->quota = quota;
	batch->refs = 1;
	batch->kind = SwitchEventWaits;
	batch->capacity = count;
	batch->uses = count > SWITCH_GPU_EVENT_MAX_JOB_USES
			      ? IONewZero(switch_gpu_event_use *, count)
			      : batch->inlineUses;
	if (!batch->uses) {
		switch_gpu_event_waits_abort(&batch);
		return -12;
	}
	for (uint32_t i = 0; i < count; ++i) {
		if (!uses[i]) {
			switch_gpu_event_waits_abort(&batch);
			return -22;
		}
		__atomic_add_fetch(&uses[i]->refs, 1u, __ATOMIC_RELAXED);
		batch->uses[batch->count++] = uses[i];
	}
	*out = batch;
	return 0;
}

extern "C" int switch_gpu_event_waits_bind(switch_gpu_event_waits *batch,
					   const switch_gpu_backing_token *consumer)
{
	return batch ? switchGpuBindBackingToken(batch->consumer, batch->bound, consumer) : -22;
}

extern "C" void switch_gpu_event_waits_commit(switch_gpu_event_waits **owned)
{
	if (!owned || !*owned)
		return;
	auto *batch = *owned;
	if (!batch->bound) {
		switch_gpu_event_waits_abort(owned);
		return;
	}
	*owned = nullptr;
	auto *s = switch_gpu_events_state();
	IOLockLock(s->lock);
	if (batch->result || batch->committed) {
		IOLockUnlock(s->lock);
		switch_gpu_event_waits_drop(batch);
		return;
	}
	batch->committed = true;
	batch->next = nullptr;
	if (s->waitsTail)
		s->waitsTail->next = batch;
	else
		s->waits = batch;
	s->waitsTail = batch;
	__atomic_add_fetch(&s->pendingSignals, 1u, __ATOMIC_ACQ_REL);
	IOLockUnlock(s->lock);
	switch_gpu_events_schedule();
}

extern "C" void switch_gpu_event_waits_abort(switch_gpu_event_waits **owned)
{
	if (!owned || !*owned)
		return;
	auto *batch = *owned;
	*owned = nullptr;
	auto *s = switch_gpu_events_state();
	void (*completed)(void *, int) = nullptr;
	IOLockLock(s->lock);
	if (!batch->committed && !batch->result) {
		__atomic_store_n(&batch->result, -125, __ATOMIC_RELEASE);
		IOLockWakeup(s->lock, batch, false);
		completed = batch->completed;
		batch->completed = nullptr;
	}
	IOLockUnlock(s->lock);
	if (completed)
		completed(batch->context, -125);
	switch_gpu_event_waits_drop(batch);
}

void switch_gpu_event_waits_drop(switch_gpu_event_waits *batch)
{
	if (__atomic_sub_fetch(&batch->refs, 1u, __ATOMIC_ACQ_REL))
		return;
	switch_gpu_event_dispose(batch);
}

int switch_gpu_event_waits_query_locked(switch_gpu_event_waits *batch)
{
	const int consumer = switch_gpu_backing_token_physical_status(&batch->consumer, 0);
	return consumer <= 0 ? consumer : switch_gpu_event_waits_producers_locked(batch);
}

// A producer that failed or is gone ends the wait as its completion does: the waiter runs on what it left behind. Only
// the waiter's own failure fails it (switch_gpu_event_waits_query_locked).
int switch_gpu_event_waits_producers_locked(const switch_gpu_event_waits *batch)
{
	bool pending =
		batch->previous && !__atomic_load_n(&batch->previous->result, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < batch->count; ++i) {
		const auto *use = batch->uses[i];
		const int result =
			use->authority ? __atomic_load_n(&use->authority->result, __ATOMIC_ACQUIRE)
			: use->batchAuthority
				? __atomic_load_n(&use->batchAuthority->result, __ATOMIC_ACQUIRE)
				: switch_gpu_backing_token_status(&use->token);
		pending |= result == 0;
	}
	return pending ? 0 : 1;
}

extern "C" int switch_gpu_event_waits_completion(switch_gpu_event_waits *batch,
						 void (*completed)(void *, int), void *context)
{
	if (!batch || !completed || batch->completed)
		return -22;
	batch->completed = completed;
	batch->context = context;
	return 0;
}

extern "C" int switch_gpu_event_waits_inherit(switch_gpu_event_waits *batch,
					      switch_gpu_event_waits *previous)
{
	if (!batch || !previous || batch == previous ||
	    (batch->previous && batch->previous != previous))
		return -22;
	if (!batch->previous) {
		switch_gpu_event_waits_retain(previous);
		batch->previous = previous;
	}
	return 0;
}

extern "C" void switch_gpu_event_waits_retain(switch_gpu_event_waits *batch)
{
	if (batch)
		__atomic_add_fetch(&batch->refs, 1u, __ATOMIC_RELAXED);
}

extern "C" void switch_gpu_event_waits_release(switch_gpu_event_waits **owned)
{
	if (!owned || !*owned)
		return;
	auto *batch = *owned;
	*owned = nullptr;
	switch_gpu_event_waits_drop(batch);
}

extern "C" int switch_gpu_event_waits_status(switch_gpu_event_waits *batch)
{
	return batch ? __atomic_load_n(&batch->result, __ATOMIC_ACQUIRE) : -22;
}

extern "C" int switch_gpu_event_waits_wait(switch_gpu_event_waits *batch, uint64_t deadline_ns)
{
	if (!batch)
		return -22;
	uint64_t deadline = 0;
	if (deadline_ns)
		nanoseconds_to_absolutetime(deadline_ns, &deadline);
	auto *s = switch_gpu_events_state();
	IOLockLock(s->lock);
	while (!batch->result) {
		if (deadline && mach_absolute_time() >= deadline) {
			IOLockUnlock(s->lock);
			return -110;
		}
		if (deadline)
			IOLockSleepDeadline(s->lock, batch, deadline, THREAD_UNINT);
		else
			IOLockSleep(s->lock, batch, THREAD_UNINT);
	}
	const int result = batch->result;
	IOLockUnlock(s->lock);
	return result;
}

namespace
{
int makeTokenUse(const switch_gpu_backing_token &token, switch_gpu_event_waits *authority,
		 switch_gpu_event_use **out)
{
	uint32_t quota = 0;
	if (!switch_gpu_events_reserve(&quota)) {
		if (authority)
			switch_gpu_event_waits_release(&authority);
		return -16;
	}
	auto *use = IONewZero(switch_gpu_event_use, 1);
	if (!use) {
		switch_gpu_events_unreserve(quota);
		if (authority)
			switch_gpu_event_waits_release(&authority);
		return -12;
	}
	const int error = switch_gpu_backing_token_retain(&token);
	if (error) {
		IODelete(use, switch_gpu_event_use, 1);
		switch_gpu_events_unreserve(quota);
		if (authority)
			switch_gpu_event_waits_release(&authority);
		return error;
	}
	use->quota = quota;
	use->refs = 1;
	use->kind = SwitchEventUse;
	use->token = token;
	use->batchAuthority = authority;
	*out = use;
	return 0;
}

template <typename Collect>
int prepareTokenWaits(const switch_gpu_backing_token *tokens, uint32_t count,
		      switch_gpu_event_waits **out, Collect collect)
{
	auto **uses = IONewZero(switch_gpu_event_use *, count);
	if (!uses)
		return -12;
	uint32_t used = 0;
	int error = 0;
	for (uint32_t i = 0; i < count && !error; ++i)
		error = collect(tokens[i], uses, used);
	if (!error && used)
		error = switch_gpu_event_waits_prepare(uses, used, out);
	for (uint32_t i = 0; i < used; ++i)
		switch_gpu_event_use_release(&uses[i]);
	IODelete(uses, switch_gpu_event_use *, count);
	return error;
}
}  // namespace

extern "C" int switch_gpu_event_waits_prepare_dependencies(const switch_gpu_backing_token *tokens,
							   uint32_t count,
							   switch_gpu_event_waits **out)
{
	if (!out || count > SWITCH_GPU_EVENT_MAX_SOURCES || (count && !tokens))
		return -22;
	*out = nullptr;
	if (!count || !switch_gpu_backing_has_semantics())
		return 0;
	return prepareTokenWaits(
		tokens, count, out,
		[](const switch_gpu_backing_token &token, switch_gpu_event_use **uses,
		   uint32_t &used) {
			switch_gpu_event_waits *authority = nullptr;
			if (switch_gpu_backing_semantic_snapshot(&token, &authority) <= 0)
				return 0;
			for (uint32_t j = 0; j < used; ++j)
				if (uses[j]->batchAuthority == authority) {
					switch_gpu_event_waits_release(&authority);
					return 0;
				}
			switch_gpu_event_use *use = nullptr;
			const int error = makeTokenUse(token, authority, &use);
			if (!error)
				uses[used++] = use;
			return error;
		});
}

extern "C" int switch_gpu_event_waits_merge_uncommitted(switch_gpu_event_waits *destination,
							switch_gpu_event_waits *source)
{
	if (!destination || !source || destination == source)
		return -22;
	if (destination->committed || source->committed ||
	    __atomic_load_n(&destination->result, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&source->result, __ATOMIC_ACQUIRE) || source->previous)
		return -22;
	uint32_t capacity = destination->count;
	for (uint32_t i = 0; i < source->count; ++i) {
		bool duplicate = false;
		for (uint32_t j = 0; j < destination->count; ++j)
			duplicate |= sameUse(destination->uses[j], source->uses[i]);
		for (uint32_t j = 0; j < i; ++j)
			duplicate |= sameUse(source->uses[j], source->uses[i]);
		capacity += !duplicate;
	}
	if (capacity > SWITCH_GPU_EVENT_MAX_SOURCES)
		return -28;
	if (capacity == destination->count)
		return 0;
	auto **replacement = IONewZero(switch_gpu_event_use *, capacity);
	if (!replacement)
		return -12;
	uint32_t count = destination->count;
	for (uint32_t i = 0; i < count; ++i)
		replacement[i] = destination->uses[i];
	for (uint32_t i = 0; i < source->count; ++i) {
		auto *use = source->uses[i];
		bool duplicate = false;
		for (uint32_t j = 0; j < count; ++j)
			duplicate |= sameUse(replacement[j], use);
		if (duplicate)
			continue;
		__atomic_add_fetch(&use->refs, 1u, __ATOMIC_RELAXED);
		replacement[count++] = use;
	}
	auto **old = destination->uses;
	const uint32_t oldCapacity = destination->capacity;
	destination->uses = replacement;
	destination->count = count;
	destination->capacity = capacity;
	if (old != destination->inlineUses)
		IODelete(old, switch_gpu_event_use *, oldCapacity);
	return 0;
}

extern "C" int switch_gpu_event_waits_covers(switch_gpu_event_waits *batch,
					     const switch_gpu_backing_token *token)
{
	if (!token)
		return -22;
	switch_gpu_event_waits *authority = nullptr;
	if (switch_gpu_backing_semantic_snapshot(token, &authority) <= 0)
		return 1;
	auto *s = switch_gpu_events_state();
	IOLockLock(s->lock);
	bool covered = authority->result != 0;
	if (batch) {
		covered |= batch->previous == authority;
		for (uint32_t i = 0; i < batch->count && !covered; ++i) {
			const auto *use = batch->uses[i];
			covered = use->batchAuthority == authority ||
				  (use->authority && use->authority->dependencies == authority);
		}
	}
	IOLockUnlock(s->lock);
	switch_gpu_event_waits_release(&authority);
	return covered ? 1 : 0;
}

extern "C" int switch_gpu_event_waits_cached_status(const switch_gpu_event_waits *batch)
{
	return batch ? __atomic_load_n(&batch->result, __ATOMIC_ACQUIRE) : -22;
}

extern "C" int switch_gpu_event_waits_settled_status(const switch_gpu_event_waits *batch)
{
	if (!batch)
		return 0;
	const int result = __atomic_load_n(&batch->result, __ATOMIC_ACQUIRE);
	if (result)
		return result > 0 ? 1 : 0;
	const switch_gpu_event_waits *previous =
		__atomic_load_n(&batch->previous, __ATOMIC_ACQUIRE);
	return !__atomic_load_n(&batch->count, __ATOMIC_ACQUIRE) &&
			       (!previous ||
				__atomic_load_n(&previous->result, __ATOMIC_ACQUIRE) > 0)
		       ? 1
		       : 0;
}

extern "C" int switch_gpu_event_waits_prepare_tokens(const switch_gpu_backing_token *tokens,
						     uint32_t count, switch_gpu_event_waits **out)
{
	if (!out || count > SWITCH_GPU_EVENT_MAX_SOURCES || (count && !tokens))
		return -22;
	*out = nullptr;
	if (!count)
		return 0;
	return prepareTokenWaits(tokens, count, out,
				 [](const switch_gpu_backing_token &token,
				    switch_gpu_event_use **uses, uint32_t &used) {
					 if (switch_gpu_backing_token_status(&token))
						 return 0;
					 switch_gpu_event_use *use = nullptr;
					 const int error = makeTokenUse(token, nullptr, &use);
					 if (!error)
						 uses[used++] = use;
					 return error;
				 });
}

extern "C" int switch_gpu_event_waits_covers_token(switch_gpu_event_waits *batch,
						   const switch_gpu_backing_token *token)
{
	if (!token || !token->engine)
		return -22;
	if (switch_gpu_backing_token_status(token))
		return 1;
	if (!batch)
		return 0;
	if (batch->committed)
		return -22;
	bool covered = false;
	for (uint32_t i = 0; i < batch->count && !covered; ++i)
		covered = switchGpuTokensEqual(batch->uses[i]->token, *token);
	return covered ? 1 : 0;
}
