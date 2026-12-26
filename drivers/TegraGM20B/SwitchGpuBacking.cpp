// SPDX-License-Identifier: MIT
#include <string.h>
#include "SwitchGpuBackingInternal.h"
#include "SwitchGpuDependencyTrace.h"
#include "SwitchGpuBackingMemory.h"

namespace
{
constexpr uint32_t kBuckets = 256;
constexpr uint32_t kShards = 32;

struct RegistryShards {
	IOLock *retire;
	IOLock *pa[kShards];
	IOLock *surface[kShards];
};

RegistryShards *shards;
uint32_t retirement_ready;
switch_gpu_backing *buckets[kBuckets];
switch_gpu_backing *surface_buckets[kBuckets];
switch_gpu_backing *retiring, **retiring_tail = &retiring;
switch_gpu_backing *expiry_first, *expiry_last;
uint32_t retirement_pending, retirement_count, scan_remaining;
uint64_t completion_generation, scan_generation, armed_deadline;
constexpr uint32_t kRetirementBatch = 64;
constexpr uint32_t kRetireWatch = 32;
constexpr uint64_t kRetirementTimeoutNs = 10000000000ULL;

struct RetireWatch {
	uint32_t seq;
	uint32_t valid;
	uint32_t count;
	switch_gpu_backing_token tokens[kRetireWatch];
} retire_watch;

switch_gpu_backing_engine engines[SWITCH_GPU_ENGINE_COUNT];
uint32_t engine_ready[SWITCH_GPU_ENGINE_COUNT];
switch_gpu_backing_visibility visibility[SWITCH_GPU_ENGINE_COUNT];
uint32_t visibility_ready[SWITCH_GPU_ENGINE_COUNT];
switch_gpu_backing_filter_status filter_status[SWITCH_GPU_ENGINE_COUNT];
switch_gpu_backing_semantics semantics[SWITCH_GPU_ENGINE_COUNT];
uint32_t semantics_ready[SWITCH_GPU_ENGINE_COUNT];
uint64_t next_id, next_generation;

void free_shards(RegistryShards *s)
{
	if (!s)
		return;
	if (s->retire)
		IOLockFree(s->retire);
	for (uint32_t i = 0; i < kShards; ++i) {
		if (s->pa[i])
			IOLockFree(s->pa[i]);
		if (s->surface[i])
			IOLockFree(s->surface[i]);
	}
	IODelete(s, RegistryShards, 1);
}

RegistryShards *registry_shards()
{
	RegistryShards *s = __atomic_load_n(&shards, __ATOMIC_ACQUIRE);
	if (s)
		return s;
	RegistryShards *made = IONewZero(RegistryShards, 1);
	if (!made)
		return nullptr;
	made->retire = IOLockAlloc();
	bool ok = made->retire != nullptr;
	for (uint32_t i = 0; ok && i < kShards; ++i) {
		made->pa[i] = IOLockAlloc();
		made->surface[i] = IOLockAlloc();
		ok = made->pa[i] != nullptr && made->surface[i] != nullptr;
	}
	if (!ok) {
		free_shards(made);
		return nullptr;
	}
	if (!__atomic_compare_exchange_n(&shards, &s, made, false, __ATOMIC_RELEASE,
					 __ATOMIC_ACQUIRE)) {
		free_shards(made);
		return s;
	}
	return made;
}

uint32_t bucket(uint64_t pa)
{
	return uint32_t((pa >> 12) ^ (pa >> 20)) & (kBuckets - 1);
}

uint32_t surface_bucket(uint32_t surface_id)
{
	return (surface_id ^ (surface_id >> 8) ^ (surface_id >> 16)) & (kBuckets - 1);
}

IOLock *pa_shard_lock(RegistryShards *s, uint64_t pa)
{
	return s->pa[bucket(pa) & (kShards - 1)];
}

bool try_retain(switch_gpu_backing *backing)
{
	uint32_t cur = __atomic_load_n(&backing->refs, __ATOMIC_ACQUIRE);
	while (cur > 0u) {
		if (__atomic_compare_exchange_n(&backing->refs, &cur, cur + 1u, true,
						__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return true;
	}
	return false;
}

void surface_link(RegistryShards *s, switch_gpu_backing *backing)
{
	if (!backing->surface_id)
		return;
	const uint32_t b = surface_bucket(backing->surface_id);
	IOLock *lock = s->surface[b & (kShards - 1)];
	IOLockLock(lock);
	backing->surface_next = surface_buckets[b];
	surface_buckets[b] = backing;
	IOLockUnlock(lock);
}

void surface_unlink(RegistryShards *s, switch_gpu_backing *backing)
{
	if (!backing->surface_id)
		return;
	const uint32_t b = surface_bucket(backing->surface_id);
	IOLock *lock = s->surface[b & (kShards - 1)];
	IOLockLock(lock);
	auto **entry = &surface_buckets[b];
	while (*entry && *entry != backing)
		entry = &(*entry)->surface_next;
	if (*entry)
		*entry = backing->surface_next;
	backing->surface_next = nullptr;
	IOLockUnlock(lock);
}

switch_gpu_backing_pages *copy_pages(const uint64_t *pages, uint32_t count)
{
	if (!pages || !count)
		return nullptr;
	for (uint32_t i = 0; i < count; ++i)
		if (!pages[i] || (pages[i] & 4095))
			return nullptr;
	auto *copy = IONew(switch_gpu_backing_pages, 1);
	if (!copy)
		return nullptr;
	copy->older = nullptr;
	copy->count = count;
	copy->addresses = IONew(uint64_t, count);
	if (!copy->addresses) {
		IODelete(copy, switch_gpu_backing_pages, 1);
		return nullptr;
	}
	memcpy(copy->addresses, pages, uint64_t(count) * sizeof(*pages));
	return copy;
}

void free_pages(switch_gpu_backing_pages *pages)
{
	while (pages) {
		auto *older = pages->older;
		IODelete(pages->addresses, uint64_t, pages->count);
		IODelete(pages, switch_gpu_backing_pages, 1);
		pages = older;
	}
}

uint64_t next_deadline()
{
	const uint64_t now = switch_gpu_backing_time_ns();
	return now > UINT64_MAX - kRetirementTimeoutNs ? UINT64_MAX : now + kRetirementTimeoutNs;
}

void arm_expiry_locked()
{
	const uint64_t deadline = expiry_first ? expiry_first->retirement_deadline : 0;
	if (deadline == armed_deadline)
		return;
	armed_deadline = deadline;
	switch_gpu_backing_arm_expiry(deadline);
}

void expiry_remove(switch_gpu_backing *backing)
{
	if (backing->expiry_prev)
		backing->expiry_prev->expiry_next = backing->expiry_next;
	else
		expiry_first = backing->expiry_next;
	if (backing->expiry_next)
		backing->expiry_next->expiry_prev = backing->expiry_prev;
	else
		expiry_last = backing->expiry_prev;
	backing->expiry_next = backing->expiry_prev = nullptr;
}

void expiry_append(switch_gpu_backing *backing)
{
	backing->retirement_deadline = next_deadline();
	backing->expiry_prev = expiry_last;
	backing->expiry_next = nullptr;
	if (expiry_last)
		expiry_last->expiry_next = backing;
	else
		expiry_first = backing;
	expiry_last = backing;
}

void retire_append(switch_gpu_backing *backing)
{
	backing->retiring_next = nullptr;
	*retiring_tail = backing;
	retiring_tail = &backing->retiring_next;
}

switch_gpu_backing *retire_pop()
{
	auto *backing = retiring;
	retiring = backing->retiring_next;
	if (!retiring)
		retiring_tail = &retiring;
	backing->retiring_next = nullptr;
	return backing;
}

// registry held, `found` entered
switch_gpu_backing_collision collision(const switch_gpu_backing *found, const uint64_t *pages,
				       uint32_t count, uint32_t surface_id, const void *owner)
{
	const uint32_t common = count < found->pages->count ? count : found->pages->count;
	const bool grows = count > found->pages->count;
	if (memcmp(pages, found->pages->addresses, uint64_t(common) * sizeof(*pages)))
		return SWITCH_GPU_BACKING_OTHER_PAGES;
	if (grows && (found->gpu_memory_flags & SWITCH_GPU_BACKING_MEMORY_FIXED))
		return SWITCH_GPU_BACKING_GROWS_FIXED;
	if (grows && found->owner && !owner)
		return SWITCH_GPU_BACKING_GROWS_UNOWNED;
	if (grows && (found->cpu_readers || found->cpu_writers || found->gpu_admission_readers ||
		      found->gpu_admission_writers))
		return SWITCH_GPU_BACKING_GROWS_HELD;
	if (surface_id && found->surface_id && surface_id != found->surface_id)
		return SWITCH_GPU_BACKING_OTHER_SURFACE;
	return SWITCH_GPU_BACKING_SHARES;
}

// registry held: what is found again by pages or surface is no longer private to one connection
bool reached_locked(switch_gpu_backing *backing)
{
	if (__atomic_load_n(&backing->shared, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&backing->set, __ATOMIC_ACQUIRE))
		return false;
	const bool claimed = switch_gpu_backing_enter(backing);
	__atomic_store_n(&backing->shared, true, __ATOMIC_RELEASE);
	const bool member = backing->set != nullptr;
	switch_gpu_backing_leave(backing, claimed);
	return member;
}

extern "C" __attribute__((weak)) void switch_gpu_cde_forget_backing(switch_gpu_backing *)
{
}

// A retired backing's GPU side, its memory included. Its owner (the pinned pages) goes in release_pages, only after the
// batch's L2 flush and SMMU unmaps (switch_gpu_backing_release_retired): neither may write back into or map a page that
// went back to the VM.
void release_gpu_side(switch_gpu_backing *backing)
{
	switch_gpu_backing_forget_mapped(backing);
	switch_gpu_backing_writer_free_locked(backing);
	if (backing->host_acquire.engine)
		switch_gpu_backing_drop_held(backing->host_acquire, backing->host_acquire_handle);
	for (uint32_t i = 0; i < backing->access_count; ++i)
		switch_gpu_backing_drop_held(backing->accesses[i].token,
					     backing->accesses[i].handle);
	IODelete(backing->accesses, switch_gpu_backing_access, backing->access_capacity);
	IODelete(backing->cpu_current, uint64_t, backing->cpu_current_pages);
	if (switch_gpu_cde_forget_backing)
		switch_gpu_cde_forget_backing(backing);
	if (backing->gpu_memory)
		backing->release_gpu_memory(backing->gpu_memory);
}

void release_pages(switch_gpu_backing *backing)
{
	if (backing->owner && backing->release_owner)
		backing->release_owner(backing->owner);
	free_pages(backing->pages);
	IOLockFree(backing->lock);
	if (backing->spare_lease)
		IODelete(backing->spare_lease, switch_gpu_cpu_lease, 1);
	IODelete(backing, switch_gpu_backing, 1);
}
}  // namespace

extern "C" switch_gpu_backing *switch_gpu_backing_register(const uint64_t *pages, uint32_t count,
							   uint32_t surface_id, void *owner,
							   void (*release_owner)(void *))
{
	if ((owner != nullptr) != (release_owner != nullptr))
		return nullptr;
	auto *copy = copy_pages(pages, count);
	RegistryShards *s = registry_shards();
	if (!copy || !s) {
		free_pages(copy);
		return nullptr;
	}
	if (!__atomic_load_n(&retirement_ready, __ATOMIC_ACQUIRE)) {
		IOLockLock(s->retire);
		int prep = 0;
		if (!__atomic_load_n(&retirement_ready, __ATOMIC_RELAXED)) {
			prep = switch_gpu_backing_prepare_retirement();
			if (!prep)
				__atomic_store_n(&retirement_ready, 1u, __ATOMIC_RELEASE);
		}
		IOLockUnlock(s->retire);
		if (prep) {
			free_pages(copy);
			return nullptr;
		}
	}
	auto *made = IONew(switch_gpu_backing, 1);
	if (!made) {
		free_pages(copy);
		return nullptr;
	}
	bzero(made, sizeof(*made));
	made->lock = IOLockAlloc();
	if (!made->lock) {
		free_pages(copy);
		IODelete(made, switch_gpu_backing, 1);
		return nullptr;
	}
	const uint32_t b = bucket(pages[0]);
	IOLock *paLock = s->pa[b & (kShards - 1)];
	IOLockLock(paLock);
	switch_gpu_backing *found = nullptr;
	for (switch_gpu_backing *at = buckets[b]; at; at = at->next) {
		if (at->pages->addresses[0] == pages[0] && try_retain(at)) {
			found = at;
			break;
		}
	}
	if (found) {
		const bool claimed = switch_gpu_backing_enter(found);
		if (collision(found, pages, count, surface_id, owner) !=
		    SWITCH_GPU_BACKING_SHARES) {
			switch_gpu_backing_leave(found, claimed);
			IOLockUnlock(paLock);
			switch_gpu_backing_release(found);
			free_pages(copy);
			IOLockFree(made->lock);
			IODelete(made, switch_gpu_backing, 1);
			return nullptr;
		}
		void *old_owner = nullptr;
		void (*old_release)(void *) = nullptr;
		if (count > found->pages->count) {
			if (found->initial_clean)
				found->clean_start = uint64_t(found->pages->count) << 12;
			copy->older = found->pages;
			found->pages = copy;
			copy = nullptr;
			found->generation =
				__atomic_add_fetch(&next_generation, 1u, __ATOMIC_RELAXED);
			const bool cpu_current = found->cpu_current_content == found->content;
			++found->content;
			if (cpu_current)
				found->cpu_current_content = found->content;
			++found->host_epoch;
			__atomic_fetch_or(&found->dirty, SWITCH_GPU_BACKING_CPU_DIRTY,
					  __ATOMIC_RELEASE);
			found->initial_clean = false;
			old_owner = found->owner;
			old_release = found->release_owner;
			found->owner = owner;
			found->release_owner = release_owner;
			owner = nullptr;
		} else if (!found->owner && owner && count == found->pages->count) {
			found->owner = owner;
			found->release_owner = release_owner;
			owner = nullptr;
		}
		if (surface_id && found->surface_id != surface_id) {
			surface_unlink(s, found);
			found->surface_id = surface_id;
			surface_link(s, found);
		}
		// A retiring backing found again is its pages handed out anew, not shared.
		if (!__atomic_load_n(&found->retiring, __ATOMIC_ACQUIRE))
			__atomic_store_n(&found->shared, true, __ATOMIC_RELEASE);
		const bool member = found->set != nullptr;
		switch_gpu_backing_leave(found, claimed);
		IOLockUnlock(paLock);
		if (member)
			switch_gpu_set_reached(found, SWITCH_GPU_SET_CAUSE_SHARED);
		if (old_owner && old_release)
			old_release(old_owner);
		if (owner)
			release_owner(owner);
		free_pages(copy);
		IOLockFree(made->lock);
		IODelete(made, switch_gpu_backing, 1);
		return found;
	}
	made->id = __atomic_add_fetch(&next_id, 1u, __ATOMIC_RELAXED);
	made->generation = __atomic_add_fetch(&next_generation, 1u, __ATOMIC_RELAXED);
	made->refs = 1;
	made->pages = copy;
	made->surface_id = surface_id;
	made->owner = owner;
	made->release_owner = release_owner;
	made->dirty = SWITCH_GPU_BACKING_CPU_DIRTY;
	made->host_epoch = 1;
	made->next = buckets[b];
	buckets[b] = made;
	surface_link(s, made);
	IOLockUnlock(paLock);
	return made;
}

extern "C" switch_gpu_backing_collision
switch_gpu_backing_collision_at(const uint64_t *pages, uint32_t count, uint32_t surface_id,
				const void *owner, switch_gpu_backing_found *out)
{
	*out = {};
	RegistryShards *s = registry_shards();
	if (!count || !s)
		return SWITCH_GPU_BACKING_SHARES;
	const uint32_t b = bucket(pages[0]);
	IOLock *paLock = s->pa[b & (kShards - 1)];
	IOLockLock(paLock);
	switch_gpu_backing *found = buckets[b];
	while (found && (found->pages->addresses[0] != pages[0] ||
			 __atomic_load_n(&found->refs, __ATOMIC_ACQUIRE) == 0u))
		found = found->next;
	switch_gpu_backing_collision why = SWITCH_GPU_BACKING_SHARES;
	if (found) {
		const bool claimed = switch_gpu_backing_enter(found);
		why = collision(found, pages, count, surface_id, owner);
		if (why != SWITCH_GPU_BACKING_SHARES)
			*out = {found->id,
				found->surface_id,
				found->pages->count,
				found->gpu_memory_flags,
				found->mapping_engines,
				found->cpu_readers,
				found->cpu_writers,
				found->gpu_admission_readers,
				found->gpu_admission_writers,
				found->owner != nullptr};
		switch_gpu_backing_leave(found, claimed);
	}
	IOLockUnlock(paLock);
	return why;
}

extern "C" switch_gpu_backing *switch_gpu_backing_find_pa(uint64_t first_page)
{
	RegistryShards *s = registry_shards();
	if (!s)
		return nullptr;
	const uint32_t b = bucket(first_page);
	IOLock *paLock = s->pa[b & (kShards - 1)];
	IOLockLock(paLock);
	switch_gpu_backing *found = nullptr;
	for (auto *at = buckets[b]; at; at = at->next) {
		if (at->pages->addresses[0] == first_page && try_retain(at)) {
			found = at;
			break;
		}
	}
	IOLockUnlock(paLock);
	if (found && reached_locked(found))
		switch_gpu_set_reached(found, SWITCH_GPU_SET_CAUSE_SHARED);
	return found;
}

extern "C" switch_gpu_backing *switch_gpu_backing_find_surface(uint32_t surface_id)
{
	RegistryShards *s = registry_shards();
	if (!surface_id || !s)
		return nullptr;
	const uint32_t b = surface_bucket(surface_id);
	IOLock *surfLock = s->surface[b & (kShards - 1)];
	IOLockLock(surfLock);
	switch_gpu_backing *found = nullptr;
	for (;;) {
		switch_gpu_backing *best = nullptr;
		for (auto *at = surface_buckets[b]; at; at = at->surface_next)
			if (at->surface_id == surface_id &&
			    __atomic_load_n(&at->refs, __ATOMIC_ACQUIRE) > 0u &&
			    (!best || at->pages->count > best->pages->count))
				best = at;
		if (!best)
			break;
		if (try_retain(best)) {
			found = best;
			break;
		}
	}
	IOLockUnlock(surfLock);
	if (found && reached_locked(found))
		switch_gpu_set_reached(found, SWITCH_GPU_SET_CAUSE_SHARED);
	return found;
}

extern "C" void switch_gpu_backing_retain(switch_gpu_backing *backing)
{
	if (!backing)
		return;
	__atomic_add_fetch(&backing->refs, 1u, __ATOMIC_RELAXED);
}

extern "C" void switch_gpu_backing_scanout(switch_gpu_backing *backing, int add)
{
	if (!backing)
		return;
	if (add)
		__atomic_add_fetch(&backing->scanout_holds, 1u, __ATOMIC_RELEASE);
	else
		__atomic_sub_fetch(&backing->scanout_holds, 1u, __ATOMIC_RELEASE);
}

extern "C" int switch_gpu_backing_scanned(const switch_gpu_backing *backing)
{
	return backing && __atomic_load_n(&backing->scanout_holds, __ATOMIC_ACQUIRE) != 0;
}

extern "C" void switch_gpu_backing_release(switch_gpu_backing *backing)
{
	if (!backing)
		return;
	uint32_t cur = __atomic_load_n(&backing->refs, __ATOMIC_ACQUIRE);
	while (cur > 1u) {
		if (__atomic_compare_exchange_n(&backing->refs, &cur, cur - 1u, true,
						__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return;
	}
	RegistryShards *s = __atomic_load_n(&shards, __ATOMIC_ACQUIRE);
	IOLockLock(s->retire);
	bool last = false;
	cur = __atomic_load_n(&backing->refs, __ATOMIC_ACQUIRE);
	for (;;) {
		if (cur > 1u) {
			if (__atomic_compare_exchange_n(&backing->refs, &cur, cur - 1u, true,
							__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
				break;
			continue;
		}
		__atomic_store_n(&backing->retiring, true, __ATOMIC_RELEASE);
		retire_append(backing);
		expiry_append(backing);
		++retirement_count;
		__atomic_store_n(&retire_watch.valid, 0u, __ATOMIC_RELEASE);
		__atomic_add_fetch(&completion_generation, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&retirement_pending, 1u, __ATOMIC_RELEASE);
		arm_expiry_locked();
		last = true;
		break;
	}
	IOLockUnlock(s->retire);
	if (last)
		switch_gpu_backing_schedule_retirement();
}

extern "C" void switch_gpu_bridge_completed(void) __attribute__((weak));
extern "C" void switch_gpu_events_completed(void) __attribute__((weak));
extern "C" void switch_gpu_copy_completed(void) __attribute__((weak));
extern "C" void switch_gpu_copy_retire(void) __attribute__((weak));
extern "C" void switch_gpu_memory_retire_begin(void) __attribute__((weak));
extern "C" bool switch_gpu_memory_retire_end(switch_gpu_backing *retired) __attribute__((weak));
extern "C" void switch_gpu_memory_retire_parked(void) __attribute__((weak));

extern "C" void switch_gpu_backing_completed(void)
{
	if (switch_gpu_bridge_completed)
		switch_gpu_bridge_completed();
	if (switch_gpu_events_completed)
		switch_gpu_events_completed();
	if (switch_gpu_copy_completed)
		switch_gpu_copy_completed();
	if (!__atomic_load_n(&retirement_pending, __ATOMIC_ACQUIRE))
		return;
	bool wake = true;
	if (__atomic_load_n(&retire_watch.valid, __ATOMIC_ACQUIRE)) {
		const uint32_t s1 = __atomic_load_n(&retire_watch.seq, __ATOMIC_ACQUIRE);
		if (!(s1 & 1u)) {
			const uint32_t count =
				__atomic_load_n(&retire_watch.count, __ATOMIC_RELAXED);
			switch_gpu_backing_token tokens[kRetireWatch];
			const uint32_t n = count <= kRetireWatch ? count : 0u;
			for (uint32_t i = 0; i < n; ++i)
				tokens[i] = retire_watch.tokens[i];
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (n && __atomic_load_n(&retire_watch.seq, __ATOMIC_RELAXED) == s1 &&
			    __atomic_load_n(&retire_watch.valid, __ATOMIC_ACQUIRE)) {
				wake = false;
				for (uint32_t i = 0; i < n; ++i) {
					if (switch_gpu_backing_token_status(&tokens[i]) != 0) {
						wake = true;
						break;
					}
				}
			}
		}
	}
	if (wake) {
		__atomic_add_fetch(&completion_generation, 1u, __ATOMIC_RELEASE);
		switch_gpu_backing_schedule_retirement();
	}
}

extern "C" void switch_gpu_backing_release_retired(switch_gpu_backing *retired)
{
	while (retired) {
		auto *next = retired->retiring_next;
		release_pages(retired);
		retired = next;
	}
}

extern "C" void switch_gpu_backing_retire(void)
{
	if (switch_gpu_copy_retire)
		switch_gpu_copy_retire();
	if (switch_gpu_memory_retire_parked)
		switch_gpu_memory_retire_parked();
	RegistryShards *s = __atomic_load_n(&shards, __ATOMIC_ACQUIRE);
	if (!s)
		return;
	switch_gpu_backing *ready = nullptr;
	switch_gpu_backing_token watched[kRetireWatch];
	uint32_t watched_count = 0;
	bool watch_overflow = false;
	IOLockLock(s->retire);
	__atomic_store_n(&retire_watch.valid, 0u, __ATOMIC_RELEASE);
	const bool full_pass_start = scan_remaining == 0;
	if (!scan_remaining) {
		scan_remaining = retirement_count;
		scan_generation = __atomic_load_n(&completion_generation, __ATOMIC_ACQUIRE);
	}
	for (uint32_t scanned = 0; retiring && scan_remaining && scanned < kRetirementBatch;
	     ++scanned) {
		auto *backing = retire_pop();
		--scan_remaining;
		const bool claimed = switch_gpu_backing_enter(backing);
		switch_gpu_backing_token blocker = {};
		for (uint32_t i = 0; __atomic_load_n(&backing->refs, __ATOMIC_ACQUIRE) == 1u &&
				     i < backing->access_count;
		     ++i) {
			if (switch_gpu_backing_token_status(&backing->accesses[i].token) == 0) {
				blocker = backing->accesses[i].token;
				break;
			}
		}
		if (blocker.engine) {
			retire_append(backing);
			switch_gpu_backing_leave(backing, claimed);
			if (full_pass_start && !watch_overflow) {
				bool merged = false;
				for (uint32_t k = 0; k < watched_count; ++k) {
					if (switch_gpu_backing_same_timeline(watched[k], blocker)) {
						if (switch_gpu_backing_later(watched[k], blocker))
							watched[k] = blocker;
						merged = true;
						break;
					}
				}
				if (!merged) {
					if (watched_count < kRetireWatch)
						watched[watched_count++] = blocker;
					else
						watch_overflow = true;
				}
			}
			continue;
		}
		--retirement_count;
		expiry_remove(backing);
		__atomic_store_n(&backing->retiring, false, __ATOMIC_RELEASE);
		const bool dead = __atomic_sub_fetch(&backing->refs, 1u, __ATOMIC_ACQ_REL) == 0u;
		switch_gpu_backing_leave(backing, claimed);
		if (dead) {
			backing->retiring_next = ready;
			ready = backing;
		}
	}
	__atomic_store_n(&retirement_pending, retiring != nullptr, __ATOMIC_RELEASE);
	const bool again = retiring && (scan_remaining ||
					scan_generation != __atomic_load_n(&completion_generation,
									   __ATOMIC_ACQUIRE));
	if (full_pass_start && retiring && !again && !watch_overflow && watched_count) {
		const uint32_t seq = __atomic_load_n(&retire_watch.seq, __ATOMIC_RELAXED);
		__atomic_store_n(&retire_watch.seq, seq + 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		__atomic_store_n(&retire_watch.count, watched_count, __ATOMIC_RELAXED);
		for (uint32_t k = 0; k < watched_count; ++k)
			retire_watch.tokens[k] = watched[k];
		__atomic_store_n(&retire_watch.seq, seq + 2u, __ATOMIC_RELEASE);
		__atomic_store_n(&retire_watch.valid, 1u, __ATOMIC_RELEASE);
	}
	arm_expiry_locked();
	IOLockUnlock(s->retire);
	for (auto *backing = ready; backing; backing = backing->retiring_next) {
		const uint32_t b = bucket(backing->pages->addresses[0]);
		IOLock *paLock = s->pa[b & (kShards - 1)];
		IOLockLock(paLock);
		auto **entry = &buckets[b];
		while (*entry && *entry != backing)
			entry = &(*entry)->next;
		if (*entry)
			*entry = backing->next;
		IOLockUnlock(paLock);
		surface_unlink(s, backing);
	}
	const bool batch = ready && switch_gpu_memory_retire_begin && switch_gpu_memory_retire_end;
	if (batch)
		switch_gpu_memory_retire_begin();
	for (auto *backing = ready; backing; backing = backing->retiring_next)
		release_gpu_side(backing);
	if (!batch || !switch_gpu_memory_retire_end(ready))
		switch_gpu_backing_release_retired(ready);
	if (again)
		switch_gpu_backing_schedule_retirement();
}

extern "C" void switch_gpu_backing_expire(void)
{
	RegistryShards *s = __atomic_load_n(&shards, __ATOMIC_ACQUIRE);
	if (!s)
		return;
	switch_gpu_backing_token expired = {};
	const uint64_t now = switch_gpu_backing_time_ns();
	IOLockLock(s->retire);
	armed_deadline = 0;
	for (uint32_t scanned = 0; expiry_first && !expired.engine && scanned < kRetirementBatch;
	     ++scanned) {
		auto *backing = expiry_first;
		if (backing->retirement_deadline > now)
			break;
		const bool claimed = switch_gpu_backing_enter(backing);
		expiry_remove(backing);
		expiry_append(backing);
		for (uint32_t i = 0; __atomic_load_n(&backing->refs, __ATOMIC_ACQUIRE) == 1u &&
				     i < backing->access_count;
		     ++i) {
			const auto &token = backing->accesses[i].token;
			if (switch_gpu_backing_token_status(&token) != 0)
				continue;
			const auto *ops = switch_gpu_backing_engine_ops(token.engine);
			if (!ops->retain_token(&token))
				expired = token;
			break;
		}
		switch_gpu_backing_leave(backing, claimed);
	}
	arm_expiry_locked();
	IOLockUnlock(s->retire);
	// Recovery may sleep; its separate call never delays reclamation on other engines.
	if (expired.engine) {
		(void)switch_gpu_backing_token_wait(&expired);
		switch_gpu_backing_drop_token(expired);
	}
	switch_gpu_backing_completed();
}

extern "C" void switch_gpu_backing_describe(switch_gpu_backing *backing,
					    switch_gpu_backing_info *info)
{
	if (!backing || !info)
		return;
	const bool claimed = switch_gpu_backing_enter(backing);
	*info = {backing->id,
		 backing->generation,
		 backing->content,
		 backing->pages->addresses,
		 backing->pages->count,
		 backing->surface_id,
		 backing->cpu_readers + backing->cpu_writers,
		 __atomic_load_n(&backing->dirty, __ATOMIC_RELAXED),
		 backing->layout};
	switch_gpu_backing_leave(backing, claimed);
}

extern "C" int switch_gpu_backing_set_layout(switch_gpu_backing *backing,
					     const switch_gpu_backing_layout *layout)
{
	if (!backing || !layout || layout->plane_count > SWITCH_GPU_BACKING_MAX_PLANES)
		return -22;
	if (switch_gpu_backing_set(backing))
		switch_gpu_set_reached(backing, SWITCH_GPU_SET_CAUSE_LAYOUT);
	const bool claimed = switch_gpu_backing_enter(backing);
	int result = 0;
	const uint64_t bytes = uint64_t(backing->pages->count) << 12;
	for (uint32_t i = 0; i < layout->plane_count; ++i) {
		const auto &plane = layout->planes[i];
		if (!plane.width || !plane.height || !plane.pitch || !plane.bytes_per_element ||
		    plane.offset > bytes || plane.bytes > bytes - plane.offset ||
		    plane.layout > SWITCH_GPU_BACKING_BLOCK_LINEAR || plane.block_height_log2 > 5 ||
		    uint64_t(plane.width) * plane.bytes_per_element > plane.pitch ||
		    uint64_t(plane.pitch) * plane.height > plane.bytes ||
		    (plane.layout == SWITCH_GPU_BACKING_BLOCK_LINEAR &&
		     ((plane.pitch & 63) ||
		      uint64_t(plane.pitch) * ((uint64_t(plane.height) +
						(8u << plane.block_height_log2) - 1) &
					       ~uint64_t((8u << plane.block_height_log2) - 1)) >
			      plane.bytes)))
			result = -22;
	}
	if (!result && memcmp(layout, &backing->layout, sizeof(*layout))) {
		switch_gpu_backing_prune_locked(backing);
		if ((backing->access_count || backing->cpu_readers || backing->cpu_writers ||
		     backing->gpu_admission_readers || backing->gpu_admission_writers))
			result = -16;
		if (!result)
			backing->layout = *layout;
	}
	switch_gpu_backing_leave(backing, claimed);
	return result;
}

const switch_gpu_backing_engine *switch_gpu_backing_engine_ops(uint32_t engine)
{
	return engine < SWITCH_GPU_ENGINE_COUNT &&
			       __atomic_load_n(&engine_ready[engine], __ATOMIC_ACQUIRE)
		       ? &engines[engine]
		       : nullptr;
}

extern "C" int switch_gpu_backing_register_engine(uint32_t engine,
						  const switch_gpu_backing_engine *operations)
{
	if (!engine || engine >= SWITCH_GPU_ENGINE_COUNT || !operations || !operations->status ||
	    !operations->wait || !operations->retain_token || !operations->release_token ||
	    (operations->value_bits != 32 && operations->value_bits != 64))
		return -22;
	RegistryShards *s = registry_shards();
	if (!s)
		return -12;
	IOLockLock(s->retire);
	const int result = engine_ready[engine] ? -16 : 0;
	if (!result) {
		engines[engine] = *operations;
		__atomic_store_n(&engine_ready[engine], 1u, __ATOMIC_RELEASE);
	}
	IOLockUnlock(s->retire);
	return result;
}

extern "C" int switch_gpu_backing_token_status(const switch_gpu_backing_token *token)
{
	const auto *ops = token ? switch_gpu_backing_engine_ops(token->engine) : nullptr;
	return ops ? ops->status(token) : -19;
}

extern "C" int switch_gpu_backing_token_wait(const switch_gpu_backing_token *token)
{
	SwitchGpuDependencyTrace dependency;
	const auto *ops = token ? switch_gpu_backing_engine_ops(token->engine) : nullptr;
	return ops ? ops->wait(token) : -19;
}

extern "C" int switch_gpu_backing_token_retain(const switch_gpu_backing_token *token)
{
	const auto *ops = token ? switch_gpu_backing_engine_ops(token->engine) : nullptr;
	return ops ? ops->retain_token(token) : -19;
}

extern "C" void switch_gpu_backing_token_release(const switch_gpu_backing_token *token)
{
	if (const auto *ops = token ? switch_gpu_backing_engine_ops(token->engine) : nullptr)
		ops->release_token(token);
}

extern "C" int switch_gpu_backing_register_filter_status(uint32_t engine,
							 switch_gpu_backing_filter_status status)
{
	if (!engine || engine >= SWITCH_GPU_ENGINE_COUNT || !status)
		return -22;
	switch_gpu_backing_filter_status expected = nullptr;
	return __atomic_compare_exchange_n(&filter_status[engine], &expected, status, false,
					   __ATOMIC_RELEASE, __ATOMIC_RELAXED)
		       ? 0
		       : -16;
}

extern "C" int switch_gpu_backing_token_filter_status(const switch_gpu_backing_token *token)
{
	const switch_gpu_backing_filter_status status =
		token && token->engine < SWITCH_GPU_ENGINE_COUNT
			? __atomic_load_n(&filter_status[token->engine], __ATOMIC_ACQUIRE)
			: nullptr;
	return status ? status(token) : 0;
}

extern "C" int
switch_gpu_backing_register_visibility(uint32_t engine,
				       const switch_gpu_backing_visibility *operations)
{
	if (!engine || engine >= SWITCH_GPU_ENGINE_COUNT || !operations || !operations->status ||
	    !operations->wait)
		return -22;
	RegistryShards *s = registry_shards();
	if (!s)
		return -12;
	IOLockLock(s->retire);
	const int result = visibility_ready[engine] ? -16 : 0;
	if (!result) {
		visibility[engine] = *operations;
		__atomic_store_n(&visibility_ready[engine], 1u, __ATOMIC_RELEASE);
	}
	IOLockUnlock(s->retire);
	return result;
}

extern "C" int switch_gpu_backing_token_external_status(const switch_gpu_backing_token *token)
{
	if (token && token->engine < SWITCH_GPU_ENGINE_COUNT &&
	    __atomic_load_n(&visibility_ready[token->engine], __ATOMIC_ACQUIRE))
		return visibility[token->engine].status(token);
	return switch_gpu_backing_token_status(token);
}

extern "C" int switch_gpu_backing_token_external_wait(const switch_gpu_backing_token *token)
{
	SwitchGpuDependencyTrace dependency;
	if (token && token->engine < SWITCH_GPU_ENGINE_COUNT &&
	    __atomic_load_n(&visibility_ready[token->engine], __ATOMIC_ACQUIRE))
		return visibility[token->engine].wait(token);
	return switch_gpu_backing_token_wait(token);
}

extern "C" int switch_gpu_backing_register_semantics(uint32_t engine,
						     const switch_gpu_backing_semantics *operations)
{
	if (!engine || engine >= SWITCH_GPU_ENGINE_COUNT || !operations || !operations->snapshot ||
	    !operations->physical_status || !operations->pending)
		return -22;
	RegistryShards *s = registry_shards();
	if (!s)
		return -12;
	IOLockLock(s->retire);
	const int result = semantics_ready[engine] ? -16 : 0;
	if (!result) {
		semantics[engine] = *operations;
		__atomic_store_n(&semantics_ready[engine], 1u, __ATOMIC_RELEASE);
	}
	IOLockUnlock(s->retire);
	return result;
}

extern "C" int switch_gpu_backing_has_semantics(void)
{
	for (uint32_t i = 1; i < SWITCH_GPU_ENGINE_COUNT; ++i)
		if (__atomic_load_n(&semantics_ready[i], __ATOMIC_ACQUIRE) &&
		    semantics[i].pending())
			return 1;
	return 0;
}

extern "C" int switch_gpu_backing_semantic_snapshot(const switch_gpu_backing_token *token,
						    switch_gpu_event_waits **waits)
{
	if (!token || !waits)
		return -22;
	*waits = nullptr;
	if (token->engine < SWITCH_GPU_ENGINE_COUNT &&
	    __atomic_load_n(&semantics_ready[token->engine], __ATOMIC_ACQUIRE))
		return semantics[token->engine].snapshot(token, waits);
	return 0;
}

extern "C" int switch_gpu_backing_token_physical_status(const switch_gpu_backing_token *token,
							int external)
{
	if (token && token->engine < SWITCH_GPU_ENGINE_COUNT &&
	    __atomic_load_n(&semantics_ready[token->engine], __ATOMIC_ACQUIRE))
		return semantics[token->engine].physical_status(token, external);
	return external ? switch_gpu_backing_token_external_status(token)
			: switch_gpu_backing_token_status(token);
}

extern "C" int switch_gpu_backing_parkable(switch_gpu_backing *backing)
{
	if (!backing)
		return -95;
	RegistryShards *s = registry_shards();
	if (!s)
		return -16;
	IOLock *lock = pa_shard_lock(s, backing->pages->addresses[0]);
	IOLockLock(lock);
	const bool claimed = switch_gpu_backing_enter(backing);
	switch_gpu_backing_prune_locked(backing);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	bool pending = backing->host_acquire.engine != 0u;
	for (uint32_t i = 0; i < backing->access_count && !pending; ++i)
		pending = switch_gpu_backing_access_status(backing->accesses[i]) == 0;
	const bool busy = backing->refs != 1u || backing->retiring || backing->set || pending ||
			  backing->cpu_readers || backing->cpu_writers ||
			  backing->gpu_admission_readers || backing->gpu_admission_writers ||
			  backing->mapping_engines ||
			  __atomic_load_n(&backing->mapped_engines, __ATOMIC_ACQUIRE) ||
			  backing->promise_count ||
			  __atomic_load_n(&backing->scanout_holds, __ATOMIC_ACQUIRE);
	int err = 0;
	if (backing->shared || backing->surface_id)
		err = -95;
	else if (busy)
		err = -16;
	switch_gpu_backing_leave(backing, claimed);
	IOLockUnlock(lock);
	return err;
}
