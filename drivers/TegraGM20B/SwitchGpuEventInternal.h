// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSObject.h>
#include "SwitchGpuSharedEvent.h"
#include "SwitchGpuSharedEventNative.h"

struct SwitchGpuEventRecord {
	SwitchGpuEventRecord *disposeNext;
	uint32_t refs, kind;
	uint32_t quota;  // switch_gpu_events_reserve's
};

enum {
	SwitchEventSignal = 1,
	SwitchEventUse = 2,
	SwitchEventWaits = 3
};

struct switch_gpu_event_signal : SwitchGpuEventRecord {
	switch_gpu_event_signal *next;
	switch_gpu_event *event;
	switch_gpu_backing_token token;
	uint64_t value;
	bool bound;
	int result;
	switch_gpu_event_waits *dependencies;
	struct switch_gpu_event_word *word;  // released mid-job into it (SwitchGpuEventWord.h)
	uint64_t wordBase;
	uint32_t payload, wordPrevious;
};

struct switch_gpu_event {
	switch_gpu_event *next;
	IOLock *lock;
	OSObject *native;
	switch_gpu_event_signal *signals;
	struct switch_gpu_event_watch *watches;
	uint64_t readyThrough, failedThrough;
	uint32_t refs, reservations, observers;
	int failure;
};

struct switch_gpu_event_watch final : OSObject {
OSDeclareDefaultStructors(switch_gpu_event_watch) public : bool initialize();
	void free() override;
	switch_gpu_event_watch *next = nullptr;
	switch_gpu_event *event = nullptr;
	OSObject *waiter = nullptr;
	switch_gpu_event_signal *authority = nullptr;
	uint64_t value = 0, cookie = 0;
	void (*completed)(void *, uint64_t, int) = nullptr;
	void *context = nullptr;
	int result = 0, terminalStatus = 0;
	uint32_t quota = 0;  // switch_gpu_events_reserve's
	bool arming = true, done = false, terminal = false;
};

struct switch_gpu_event_use : SwitchGpuEventRecord {
	switch_gpu_backing_token token;
	switch_gpu_event_signal *authority;
	switch_gpu_event_waits *batchAuthority;
};

struct switch_gpu_event_waits : SwitchGpuEventRecord {
	switch_gpu_event_waits *next;
	switch_gpu_backing_token consumer;
	switch_gpu_event_use **uses, *inlineUses[SWITCH_GPU_EVENT_MAX_JOB_USES];
	uint32_t count, capacity;
	bool committed;
	switch_gpu_event_waits *previous;
	int result;
	bool bound;
	void (*completed)(void *, int);
	void *context;
};

struct SwitchGpuEvents {
	IOLock *lock;
	thread_call_t work;
	OSObject *listener;
	switch_gpu_event *events;
	switch_gpu_event_waits *waits, *waitsTail;
	uint32_t pendingSignals;
};

SwitchGpuEvents *switch_gpu_events_state();
void switch_gpu_events_schedule();
int switch_gpu_event_resolve_locked(switch_gpu_event *, uint64_t, switch_gpu_backing_token *);
void switch_gpu_event_watches_retire();
void switch_gpu_event_watches_bind_locked(switch_gpu_event *);
void switch_gpu_event_signal_drop(switch_gpu_event_signal *);
void switch_gpu_event_waits_drop(switch_gpu_event_waits *);
int switch_gpu_event_waits_query_locked(switch_gpu_event_waits *);
int switch_gpu_event_waits_producers_locked(const switch_gpu_event_waits *);
void switch_gpu_event_dispose(SwitchGpuEventRecord *);
void switch_gpu_events_dispose();
// One event record from the pool, counted against the calling task unless it is a compositor's (`quota` 0)
bool switch_gpu_events_reserve(uint32_t *quota);
void switch_gpu_events_unreserve(uint32_t quota);

inline bool switchGpuTokensEqual(const switch_gpu_backing_token &a,
				 const switch_gpu_backing_token &b)
{
	return a.engine == b.engine && a.queue == b.queue &&
	       a.reset_generation == b.reset_generation && a.value == b.value;
}

inline switch_gpu_event_signal *switchGpuEventFindSignalLocked(const switch_gpu_event *event,
							       uint64_t value)
{
	switch_gpu_event_signal *chosen = nullptr;
	for (auto *signal = event->signals; signal; signal = signal->next)
		if (signal->value >= value && (!chosen || signal->value < chosen->value))
			chosen = signal;
	return chosen;
}

inline int switchGpuBindBackingToken(switch_gpu_backing_token &dst, bool &bound,
				     const switch_gpu_backing_token *token)
{
	if (!token || !token->engine)
		return -22;
	if (bound)
		return switchGpuTokensEqual(dst, *token) ? 0 : -22;
	const int result = switch_gpu_backing_token_retain(token);
	if (result)
		return result;
	dst = *token;
	bound = true;
	return 0;
}
