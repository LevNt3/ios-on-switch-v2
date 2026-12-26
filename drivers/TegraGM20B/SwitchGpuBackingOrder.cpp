// SPDX-License-Identifier: MIT
#include <kern/thread.h>
#include "SwitchGpuOwnershipInternal.h"
#include "TegraGM20BGpu.h"

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
void switch_gpu_backing_assert_held(const switch_gpu_backing *backing)
{
	if (__atomic_load_n(&backing->fast_lock, __ATOMIC_RELAXED) & SWITCH_GPU_BACKING_FAST_HELD)
		return;
	IOLockAssert(backing->lock, kIOLockAssertOwned);
}

void switch_gpu_backing_assert_claimed(const switch_gpu_backing *backing)
{
	IOLockAssert(backing->lock, kIOLockAssertOwned);
}
#endif

void switch_gpu_backing_claim(switch_gpu_backing *backing)
{
	IOLockLock(backing->lock);
	uint32_t prev = __atomic_fetch_add(&backing->fast_lock, SWITCH_GPU_BACKING_FAST_SLOW_STEP,
					   __ATOMIC_ACQ_REL);
	while (prev & SWITCH_GPU_BACKING_FAST_HELD) {
		prev = __atomic_fetch_or(&backing->fast_lock, SWITCH_GPU_BACKING_FAST_WAITER,
					 __ATOMIC_ACQ_REL);
		if (prev & SWITCH_GPU_BACKING_FAST_HELD)
			IOLockSleep(backing->lock, &backing->fast_lock, THREAD_UNINT);
		prev = __atomic_load_n(&backing->fast_lock, __ATOMIC_ACQUIRE);
	}
}

void switch_gpu_backing_unclaim(switch_gpu_backing *backing)
{
	__atomic_fetch_sub(&backing->fast_lock, SWITCH_GPU_BACKING_FAST_SLOW_STEP,
			   __ATOMIC_RELEASE);
	IOLockUnlock(backing->lock);
}

void switch_gpu_backing_fast_unclaim(switch_gpu_backing *backing)
{
	const uint32_t prev = __atomic_fetch_and(&backing->fast_lock, ~SWITCH_GPU_BACKING_FAST_HELD,
						 __ATOMIC_RELEASE);
	if (prev & SWITCH_GPU_BACKING_FAST_WAITER) {
		IOLockLock(backing->lock);
		__atomic_fetch_and(&backing->fast_lock, ~SWITCH_GPU_BACKING_FAST_WAITER,
				   __ATOMIC_RELAXED);
		IOLockWakeup(backing->lock, &backing->fast_lock, false);
		IOLockUnlock(backing->lock);
	}
}

void switch_gpu_backing_claim_uses(const switch_gpu_backing_use *uses, uint32_t count)
{
	for (uint32_t i = 0; i < count; ++i)
		switch_gpu_backing_claim(uses[i].backing);
}

void switch_gpu_backing_unclaim_uses(const switch_gpu_backing_use *uses, uint32_t count)
{
	for (uint32_t i = count; i; --i)
		switch_gpu_backing_unclaim(uses[i - 1].backing);
}

bool switch_gpu_backing_enter_uses(const switch_gpu_backing_use *uses, uint32_t count)
{
	switch_gpu_backing_claim_uses(uses, count);
	return true;
}

void switch_gpu_backing_leave_uses(const switch_gpu_backing_use *uses, uint32_t count, bool)
{
	switch_gpu_backing_unclaim_uses(uses, count);
}

bool switch_gpu_backing_enter(switch_gpu_backing *backing)
{
	switch_gpu_backing_claim(backing);
	return true;
}

void switch_gpu_backing_leave(switch_gpu_backing *backing, bool)
{
	switch_gpu_backing_unclaim(backing);
}

namespace switch_gpu_ownership
{
namespace
{
struct PreCleanSnapshot {
	const switch_gpu_backing_pages *pages;
	uint64_t host_epoch;
	uint64_t clean_start;
};

bool precleanUnlocked(switch_gpu_backing *backing, PreCleanSnapshot *out)
{
	if (!backing ||
	    !(__atomic_load_n(&backing->dirty, __ATOMIC_ACQUIRE) & SWITCH_GPU_BACKING_CPU_DIRTY))
		return false;
	switch_gpu_backing_claim(backing);
	const bool dirty = (__atomic_load_n(&backing->dirty, __ATOMIC_RELAXED) &
			    SWITCH_GPU_BACKING_CPU_DIRTY) != 0;
	const auto *pages = backing->pages;
	const uint64_t clean_start = backing->clean_start;
	const uint64_t host_epoch = backing->host_epoch;
	const uint64_t size = uint64_t(pages->count) << 12;
	const bool concurrent = backing->cpu_writers != 0;
	const uint32_t surface_id = backing->surface_id;
	switch_gpu_backing_unclaim(backing);
	if (!dirty || clean_start >= size)
		return false;
#if TGM_STATS
	if (concurrent)
		switch_gpu_concurrent_clean_note(surface_id, size - clean_start);
#else
	(void)concurrent;
	(void)surface_id;
#endif
	switch_gpu_backing_cache(pages->addresses, pages->count, clean_start, size - clean_start,
				 0);
	*out = {pages, host_epoch, clean_start};
	return true;
}
}  // namespace

extern "C" int switch_gpu_backing_preclean_needed(const switch_gpu_backing_use *uses,
						  uint32_t count)
{
	for (uint32_t i = 0; i < count; ++i) {
		const auto *backing = uses[i].backing;
		if (backing && (__atomic_load_n(&backing->dirty, __ATOMIC_ACQUIRE) &
				SWITCH_GPU_BACKING_CPU_DIRTY))
			return 1;
	}
	return 0;
}

extern "C" void switch_gpu_backing_preclean(const switch_gpu_backing_use *uses, uint32_t count)
{
	for (uint32_t i = 0; i < count; ++i) {
		auto *backing = uses[i].backing;
		PreCleanSnapshot snap = {};
		if (!precleanUnlocked(backing, &snap))
			continue;
		switch_gpu_backing_claim(backing);
		if (backing->pages == snap.pages && backing->host_epoch == snap.host_epoch &&
		    backing->clean_start == snap.clean_start && !backing->cpu_writers) {
			++backing->host_epoch;
			backing->clean_start = 0;
			__atomic_fetch_and(&backing->dirty, ~uint32_t(SWITCH_GPU_BACKING_CPU_DIRTY),
					   __ATOMIC_RELEASE);
			backing->initial_clean = true;
		}
		switch_gpu_backing_unclaim(backing);
	}
}

void hold_ordered(switch_gpu_backing_transaction *transaction)
{
	struct PreClean {
		uint32_t index;
		PreCleanSnapshot snap;
	};

	constexpr uint32_t kMaxPreClean = 32;
	PreClean pre[kMaxPreClean];
	uint32_t preCount = 0;
	auto *uses = transaction->uses;

	// Clean CPU-dirty backings with zero backing locks held so large cache flushes never stall
	// unrelated backings in the multi-backing lock order.
	for (uint32_t i = 0; i < transaction->count && preCount < kMaxPreClean; ++i) {
		PreCleanSnapshot snap = {};
		if (precleanUnlocked(uses[i].backing, &snap))
			pre[preCount++] = {i, snap};
	}

	for (uint32_t i = 0; i < transaction->count; ++i) {
		auto *backing = uses[i].backing;
		bool fast = false;
		if (!__atomic_load_n(&backing->shared, __ATOMIC_ACQUIRE)) {
			uint32_t expected = 0;
			if (__atomic_compare_exchange_n(&backing->fast_lock, &expected,
							SWITCH_GPU_BACKING_FAST_HELD, false,
							__ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
				if (!__atomic_load_n(&backing->shared, __ATOMIC_RELAXED) &&
				    !backing->surface_id && !backing->set &&
				    !backing->promise_count && !backing->cpu_readers &&
				    !backing->cpu_writers && !backing->gpu_admission_readers &&
				    !backing->gpu_admission_writers) {
					fast = true;
				} else {
					switch_gpu_backing_fast_unclaim(backing);
				}
			}
		}
		if (fast) {
			uses[i].reserved = kUseLocked | kUseFastLocked;
		} else {
			switch_gpu_backing_claim(backing);
			uses[i].reserved = kUseLocked;
		}
	}
	transaction->locked = transaction->count;
	transaction->ordered = 1;
	for (uint32_t p = 0; p < preCount; ++p) {
		const auto *backing = uses[pre[p].index].backing;
		if (backing->pages == pre[p].snap.pages &&
		    backing->host_epoch == pre[p].snap.host_epoch &&
		    backing->clean_start == pre[p].snap.clean_start)
			uses[pre[p].index].reserved |= kUseCleaned;
	}
}

void hold_claimed(switch_gpu_backing_transaction *transaction)
{
	switch_gpu_backing_claim_uses(transaction->uses, transaction->count);
	transaction->locked = transaction->count;
	transaction->claimed = 1;
}
}  // namespace switch_gpu_ownership
