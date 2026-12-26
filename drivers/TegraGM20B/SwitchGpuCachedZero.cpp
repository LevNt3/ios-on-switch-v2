// SPDX-License-Identifier: MIT
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <string.h>
#include "SwitchGpuCachedZero.h"
#include "TegraGM20BCopyEmit.h"
#include "TegraGM20BGpu.h"
#include "TegraGM20BRelayout.h"
#include "SwitchGpuKqueue.h"
#include "SwitchGpuKqueueSync.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"

struct switch_gpu_cached_mapping {
	tgm_mem *memory;
	switch_gpu_mapping *mapping;
	uint64_t *pages;
	uint64_t bytes, address, used;
	uint32_t count, slot;
	bool pending, mapped;
};

namespace
{
constexpr uint32_t kJobs = 8;
constexpr uint64_t kPage = 4096, kPushVa = 1ULL << 20, kWindow = 256ULL << 20;
constexpr uint64_t kMappedLimit = 256ULL << 20;

struct Job {
	switch_gpu_cached_mapping *mapping;
	void (*completed)(void *, int);
	void *context;
	void *cpu;
	uint64_t bytes, deadline;
	uint32_t sequence;
	switch_gpu_cached_mapping *srcMapping;
};

constexpr SwitchGpuKqueueShape kShape = {
	"cached-scrub", TGM_FENCE_KERNEL_CACHED_ZERO, 1, kPushVa, 1, 0};

struct Queue {
	SwitchGpuKqueueSync *sync;
	SwitchGpuKqueue space;
	uint64_t mappedBytes, slots, armed, uses;
	switch_gpu_cached_mapping *owners[64];  // by slot: what each mapped window holds
	Job jobs[kJobs];
	bool opBusy;
} queue;

// Serializes GPU-touching mutators without holding queue.sync->lock across tgm_sc7_gate calls,
// so retirement, watchdogs, and switch_gpu_cached_zero_suspend never AB-BA deadlock with sleep/rail-down.
struct OpTurn {
	bool held = false;

	void acquire()
	{
		while (queue.opBusy)
			IOLockSleep(queue.sync->lock, &queue.opBusy, THREAD_UNINT);
		queue.opBusy = true;
		held = true;
	}

	bool tryAcquire()
	{
		if (queue.opBusy)
			return false;
		queue.opBusy = true;
		held = true;
		return true;
	}

	void release()
	{
		if (!held)
			return;
		queue.opBusy = false;
		held = false;
		IOLockWakeup(queue.sync->lock, &queue.opBusy, false);
	}

	template <typename Fn> auto unlocked(Fn &&fn)
	{
		IOLockUnlock(queue.sync->lock);
		if constexpr (sizeof(int) > 0) {
			struct Relock {
				~Relock()
				{
					IOLockLock(queue.sync->lock);
				}
			} relock;

			return fn();
		}
	}

	~OpTurn()
	{
		release();
	}
};

uint64_t earliest()
{
	uint64_t next = 0;
	for (const auto &job : queue.jobs)
		if (job.mapping && job.deadline && (!next || job.deadline < next))
			next = job.deadline;
	return next;
}

void arm()
{
	const uint64_t next = earliest();
	if (next == queue.armed)
		return;
	queue.armed = next;
	if (next)
		thread_call_enter_delayed(queue.sync->watchdog, next);
	else
		thread_call_cancel(queue.sync->watchdog);
}

void retire(thread_call_param_t, thread_call_param_t)
{
	Job finished[kJobs];
	uint32_t count = 0;
	IOLockLock(queue.sync->lock);
	int failed = 0;
	const uint32_t done =
		queue.space.channel ? tgm_chan_settled(queue.space.channel, &failed) : 0;
	for (auto &job : queue.jobs) {
		if (!job.mapping || (!failed && int32_t(done - job.sequence) < 0))
			continue;
		if (!job.srcMapping)
			job.mapping->pending = false;
		finished[count++] = job;
		job = {};
	}
	arm();
	if (count)
		IOLockWakeup(queue.sync->lock, &queue.jobs, false);
	IOLockUnlock(queue.sync->lock);
	bool anyCpu = false;
	for (uint32_t i = 0; i < count; ++i) {
		if (finished[i].cpu) {
			switch_dcache_invalidate_lines(finished[i].cpu, size_t(finished[i].bytes));
			anyCpu = true;
		}
	}
	if (anyCpu)
		switch_dcache_sync();
	for (uint32_t i = 0; i < count; ++i)
		finished[i].completed(finished[i].context, failed ? -5 : 0);
}

// A scrub not back a second after it was queued has the GPU's hang recovery look at its channel; later checks come only
// when tgm_chan_check_progress's rule can take its next step. A job with no deadline has no check due.
void timeout(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(queue.sync->lock);
	queue.armed = 0;
	const uint64_t now = mach_absolute_time();
	const uint32_t done = queue.space.channel ? tgm_chan_completed(queue.space.channel) : 0;
	uint32_t late = 0;
	for (const auto &job : queue.jobs)
		if (job.mapping && job.deadline && job.deadline <= now &&
		    int32_t(done - job.sequence) < 0 && (!late || int32_t(job.sequence - late) < 0))
			late = job.sequence;
	const uint64_t next =
		late ? tgm_chan_check_progress(queue.space.channel, "cached scrub", late) : 0;
	uint64_t deadline = 0;
	if (next)
		clock_interval_to_deadline(uint32_t(next / 1000), 1000, &deadline);
	for (auto &job : queue.jobs)
		if (job.mapping && job.deadline && job.deadline <= now)
			job.deadline = int32_t(done - job.sequence) < 0 ? deadline : 0;
	arm();
	IOLockUnlock(queue.sync->lock);
	thread_call_enter(queue.sync->retirement);
}

void fenced(void *)
{
	thread_call_enter(queue.sync->retirement);
}

bool initialize()
{
	return switchGpuKqueueSyncInit(&queue.sync, retire, timeout);
}

int channel(OpTurn &turn)
{
	tgm_chan *oldChannel = nullptr;
	if (queue.space.channel && tgm_chan_error(queue.space.channel)) {
		for (const auto &job : queue.jobs)
			if (job.mapping)
				return -16;
		oldChannel = queue.space.channel;
		queue.space.channel = nullptr;
	}
	if (!oldChannel && queue.space.vm && queue.space.channel)
		return 0;
	tgm_chan *newChannel = nullptr;
	const int err = turn.unlocked([&] {
		if (oldChannel)
			tgm_chan_del(&oldChannel);
		if (!queue.space.vm && !queue.space.openSpace(kShape, &queue)) {
			queue.space.discardSpace(kShape);
			queue.space.fenceCpu = nullptr;
			queue.space.fenceGpu = queue.space.fencePage = queue.space.pushPa = 0;
			return -12;
		}
		return queue.space.openChannel(kShape, &queue, fenced, &newChannel);
	});
	if (!err && newChannel)
		queue.space.channel = newChannel;
	return err;
}

void unmapWindow(switch_gpu_cached_mapping *mapping, OpTurn &turn)
{
	if (!mapping->mapped)
		return;
	tgm_vm *vm = queue.space.vm;
	switch_gpu_mapping *map = mapping->mapping;
	tgm_mem *mem = mapping->memory;
	mapping->mapping = nullptr;
	mapping->memory = nullptr;
	queue.mappedBytes -= mapping->bytes;
	queue.slots &= ~(1ULL << mapping->slot);
	queue.owners[mapping->slot] = nullptr;
	mapping->mapped = false;
	turn.unlocked([&] {
		switch_gpu_vm_unmap(vm, &map);
		tgm_mem_del(&mem);
	});
}

void drop(switch_gpu_cached_mapping *mapping, OpTurn &turn)
{
	unmapWindow(mapping, turn);
	IODelete(mapping->pages, uint64_t, mapping->count);
	IODelete(mapping, switch_gpu_cached_mapping, 1);
}

// Spares keep their window between scrubs; a window nothing is scrubbing goes, least recently used first, when a scrub
// needs its room. Its owner maps again at its next scrub.
bool evictIdle(const switch_gpu_cached_mapping *keep, OpTurn &turn)
{
	switch_gpu_cached_mapping *oldest = nullptr;
	for (auto *owner : queue.owners)
		if (owner && owner != keep && !owner->pending &&
		    (!oldest || owner->used < oldest->used))
			oldest = owner;
	if (oldest)
		unmapWindow(oldest, turn);
	return oldest != nullptr;
}

int mapWindow(switch_gpu_cached_mapping *mapping, OpTurn &turn, int readOnly = 0, int vol = 1)
{
	while (queue.slots == UINT64_MAX || mapping->bytes > kMappedLimit - queue.mappedBytes)
		if (!evictIdle(mapping, turn))
			return -28;
	mapping->slot = uint32_t(__builtin_ctzll(~queue.slots));
	mapping->address = (1ULL << 32) + uint64_t(mapping->slot) * kWindow;
	queue.slots |= 1ULL << mapping->slot;
	queue.owners[mapping->slot] = mapping;
	queue.mappedBytes += mapping->bytes;
	mapping->mapped = true;
	tgm_vm *vm = queue.space.vm;
	const uint64_t *pages = mapping->pages;
	const uint32_t count = mapping->count;
	const uint64_t address = mapping->address;
	const uint64_t bytes = mapping->bytes;
	tgm_mem *mem = nullptr;
	switch_gpu_mapping *map = nullptr;
	const int result = turn.unlocked([&] {
		int err = tgm_mem_new(vm, pages, count, &mem);
		if (!err)
			err = switch_gpu_vm_map_volatile(vm, address, bytes, mem, 0, 0, readOnly,
							 vol, &map);
		if (err) {
			switch_gpu_vm_unmap(vm, &map);
			tgm_mem_del(&mem);
		}
		return err;
	});
	if (!result) {
		mapping->memory = mem;
		mapping->mapping = map;
	} else {
		queue.mappedBytes -= mapping->bytes;
		queue.slots &= ~(1ULL << mapping->slot);
		queue.owners[mapping->slot] = nullptr;
		mapping->mapped = false;
	}
	return result;
}

bool hasActiveJob()
{
	for (const auto &job : queue.jobs)
		if (job.mapping)
			return true;
	return false;
}

bool hasActiveZeroJob()
{
	for (const auto &job : queue.jobs)
		if (job.mapping && !job.srcMapping)
			return true;
	return false;
}

int prepare(const uint64_t *pages, uint32_t count, switch_gpu_cached_mapping **out, OpTurn &turn)
{
	const uint64_t bytes = uint64_t(count) << 12;
	if (*out) {
		if ((*out)->count != count ||
		    memcmp((*out)->pages, pages, size_t(count) * sizeof(*pages)))
			return -22;
		(*out)->used = ++queue.uses;
		return (*out)->mapped ? 0 : mapWindow(*out, turn);
	}
	if (bytes > kMappedLimit)
		return -28;
	auto *mapping = IONew(switch_gpu_cached_mapping, 1);
	if (!mapping)
		return -12;
	*mapping = {};
	mapping->pages = IONew(uint64_t, count);
	if (!mapping->pages) {
		IODelete(mapping, switch_gpu_cached_mapping, 1);
		return -12;
	}
	memcpy(mapping->pages, pages, size_t(count) * sizeof(*pages));
	mapping->bytes = bytes;
	mapping->count = count;
	mapping->used = ++queue.uses;
	const int result = mapWindow(mapping, turn);
	if (result) {
		drop(mapping, turn);
		return result;
	}
	*out = mapping;
	return 0;
}

void wakeIfSettledLocked(tgm_chan *chan, uint32_t sequence)
{
	if (!chan)
		return;
	int failed = 0;
	const uint32_t done = tgm_chan_settled(chan, &failed);
	if (failed || int32_t(done - sequence) >= 0)
		thread_call_enter(queue.sync->retirement);
}
}  // namespace

int switch_gpu_cached_zero(const uint64_t *pages, uint32_t count, void *cpu,
			   switch_gpu_cached_mapping **mapping, void (*completed)(void *, int),
			   void *context)
{
	if (!pages || !count || uint64_t(count) * kPage > kWindow || !mapping || !completed)
		return -22;
	if (!initialize())
		return -12;
	IOLockLock(queue.sync->lock);
	int result = 0;
	{
		OpTurn turn;
		unsigned slot = 0;
		for (;;) {
			turn.acquire();
			result = channel(turn);
			if (result == -16 && hasActiveJob() && !hasActiveZeroJob()) {
				turn.release();
				IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
				continue;
			}
			if (result)
				break;
			slot = 0;
			while (slot < kJobs && queue.jobs[slot].mapping)
				++slot;
			if (slot == kJobs) {
				if (!hasActiveZeroJob()) {
					turn.release();
					IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
					continue;
				}
				result = -16;
			}
			break;
		}
		if (!result)
			result = prepare(pages, count, mapping, turn);
		if (!result && (*mapping)->pending)
			result = -16;
		if (!result) {
			// No task or producer can access this allocation. Discard old cached CPU bytes before CE overwrites it.
			if (cpu)
				switch_dcache_invalidate(cpu, size_t(count) * kPage);
			uint32_t *words = queue.space.words + slot * 32;
			const tgm_push push = {kPushVa + slot * 128,
					       tgm_relayout_clear(words, (*mapping)->address,
								  uint64_t(count) * kPage),
					       0,
					       0,
					       0,
					       0};
			tgm_chan *chan = queue.space.channel;
			uint32_t sequence = 0;
			result = turn.unlocked([&] {
				return tgm_chan_exec(chan, &push, 1, &sequence, nullptr);
			});
			if (!result) {
				uint64_t deadline = 0;
				clock_interval_to_deadline(1, 1000000000, &deadline);
				(*mapping)->pending = true;
				queue.jobs[slot] = {};
				queue.jobs[slot].mapping = *mapping;
				queue.jobs[slot].completed = completed;
				queue.jobs[slot].context = context;
				queue.jobs[slot].cpu = cpu;
				queue.jobs[slot].bytes = uint64_t(count) * kPage;
				queue.jobs[slot].deadline = deadline;
				queue.jobs[slot].sequence = sequence;
				arm();
				wakeIfSettledLocked(chan, sequence);
			}
		}
	}
	IOLockUnlock(queue.sync->lock);
	return result;
}

void switch_gpu_cached_mapping_drop(switch_gpu_cached_mapping **mapping)
{
	if (!mapping || !*mapping)
		return;
	IOLockLock(queue.sync->lock);
	{
		OpTurn turn;
		turn.acquire();
		if ((*mapping)->pending)
			panic("SwitchGpu: cached scrub mapping released before retirement");
		drop(*mapping, turn);
		*mapping = nullptr;
	}
	IOLockUnlock(queue.sync->lock);
}

namespace
{
int runSyncJobLocked(OpTurn &turn, tgm_chan *chan, unsigned slot,
		     switch_gpu_cached_mapping *dstMap, switch_gpu_cached_mapping *srcMap,
		     uint64_t bytes, uint32_t sequence)
{
	struct SyncWait {
		bool done;
		int error;
	};

	SyncWait wait = {false, 0};
	const auto completed = [](void *ctx, int err) {
		auto *w = static_cast<SyncWait *>(ctx);
		IOLockLock(queue.sync->lock);
		w->error = err;
		w->done = true;
		IOLockWakeup(queue.sync->lock, w, false);
		IOLockUnlock(queue.sync->lock);
	};
	uint64_t deadline = 0;
	clock_interval_to_deadline(1, 1000000000, &deadline);
	dstMap->pending = true;
	queue.jobs[slot] = {};
	queue.jobs[slot].mapping = dstMap;
	queue.jobs[slot].completed = completed;
	queue.jobs[slot].context = &wait;
	queue.jobs[slot].bytes = bytes;
	queue.jobs[slot].deadline = deadline;
	queue.jobs[slot].sequence = sequence;
	queue.jobs[slot].srcMapping = srcMap;
	arm();
	wakeIfSettledLocked(chan, sequence);
	turn.release();
	while (!wait.done)
		IOLockSleep(queue.sync->lock, &wait, THREAD_UNINT);
	turn.acquire();
	return wait.error;
}
}  // namespace

int switch_gpu_cached_copy(const uint64_t *srcPages, const uint64_t *dstPages, uint32_t count)
{
	const uint64_t bytes = uint64_t(count) * kPage;
	if (!srcPages || !dstPages || !count || bytes > kMappedLimit / 2 || count > 0xffffu)
		return -22;
	if (!initialize())
		return -12;
	switch_gpu_cached_mapping srcMap = {};
	switch_gpu_cached_mapping dstMap = {};
	srcMap.pages = const_cast<uint64_t *>(srcPages);
	srcMap.bytes = bytes;
	srcMap.count = count;
	dstMap.pages = const_cast<uint64_t *>(dstPages);
	dstMap.bytes = bytes;
	dstMap.count = count;

	IOLockLock(queue.sync->lock);
	int result = 0;
	{
		OpTurn turn;
		unsigned slot = kJobs;
		for (;;) {
			turn.acquire();
			result = channel(turn);
			if (result == -16 && hasActiveJob()) {
				turn.release();
				IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
				continue;
			}
			if (result)
				break;
			slot = 0;
			while (slot < kJobs && queue.jobs[slot].mapping)
				++slot;
			if (slot == kJobs) {
				turn.release();
				IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
				continue;
			}
			srcMap.used = ++queue.uses;
			result = mapWindow(&srcMap, turn, 1, 1);
			if (result == -28 && hasActiveJob()) {
				turn.release();
				IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
				continue;
			}
			if (result)
				break;
			// Hold srcMap non-evictable while mapping dstMap so evictIdle cannot drop srcMap.
			srcMap.pending = true;
			dstMap.used = ++queue.uses;
			result = mapWindow(&dstMap, turn, 0, 0);
			if (result == -28 && hasActiveJob()) {
				srcMap.pending = false;
				unmapWindow(&srcMap, turn);
				turn.release();
				IOLockSleep(queue.sync->lock, &queue.jobs, THREAD_UNINT);
				continue;
			}
			break;
		}
		if (!result) {
			uint32_t *words = queue.space.words + slot * 32;
			const uint32_t pushed = tgm_copy_rows(
				words, srcMap.address, uint32_t(kPage), dstMap.address,
				uint32_t(kPage), uint32_t(kPage), count);
			const tgm_push push = {kPushVa + slot * 128, pushed, 0, 0, 0, 0};
			tgm_chan *chan = queue.space.channel;
			uint32_t sequence = 0;
			result = turn.unlocked([&] {
				return tgm_chan_exec(chan, &push, 1, &sequence, nullptr);
			});
			if (!result)
				result = runSyncJobLocked(turn, chan, slot, &dstMap, &srcMap, bytes,
							  sequence);
		}
		srcMap.pending = false;
		dstMap.pending = false;
		if (!result)
			switch_gpu_mapping_mark_l2_flushed(dstMap.mapping);
		unmapWindow(&dstMap, turn);
		unmapWindow(&srcMap, turn);
		IOLockWakeup(queue.sync->lock, &queue.jobs, false);
	}
	IOLockUnlock(queue.sync->lock);
	return result;
}

int switch_gpu_cached_zero_phys(const uint64_t *pages, uint32_t count)
{
	const uint64_t bytes = uint64_t(count) * kPage;
	if (!pages || !count || count > 0xffffu || bytes > kMappedLimit)
		return -22;
	if (!initialize())
		return -12;
	if (!IOLockTryLock(queue.sync->lock))
		return -16;
	int result = 0;
	{
		OpTurn turn;
		if (!turn.tryAcquire() || hasActiveJob()) {
			IOLockUnlock(queue.sync->lock);
			return -16;
		}
		result = channel(turn);
		if (result) {
			turn.release();
			IOLockUnlock(queue.sync->lock);
			return result;
		}
		switch_gpu_cached_mapping dstMap = {};
		dstMap.pages = const_cast<uint64_t *>(pages);
		dstMap.bytes = bytes;
		dstMap.count = count;
		dstMap.used = ++queue.uses;
		result = mapWindow(&dstMap, turn, 0, 1);
		if (result) {
			turn.release();
			IOLockUnlock(queue.sync->lock);
			return result == -28 ? -16 : result;
		}
		// Discard dirty CPU cache lines before CE writes zeros so a late writeback cannot clobber DRAM.
		tgm_cpu_inval_pages(pages, count);
		uint32_t *words = queue.space.words;
		const tgm_push push = {
			kPushVa, tgm_relayout_clear(words, dstMap.address, bytes), 0, 0, 0, 0};
		tgm_chan *chan = queue.space.channel;
		uint32_t sequence = 0;
		result = turn.unlocked([&] {
			return tgm_chan_exec(chan, &push, 1, &sequence, nullptr);
		});
		if (!result)
			result = runSyncJobLocked(turn, chan, 0, &dstMap, nullptr, bytes, sequence);
		dstMap.pending = false;
		unmapWindow(&dstMap, turn);
		IOLockWakeup(queue.sync->lock, &queue.jobs, false);
	}
	IOLockUnlock(queue.sync->lock);
	if (!result)
		tgm_cpu_inval_pages(pages, count);
	return result;
}

extern "C" void switch_gpu_cached_zero_suspend(void)
{
	SwitchGpuKqueueSync *sync = __atomic_load_n(&queue.sync, __ATOMIC_ACQUIRE);
	if (!sync)
		return;
	if (thread_call_cancel_wait(sync->retirement))
		retire(nullptr, nullptr);
	thread_call_cancel_wait(sync->watchdog);
	IOLockLock(sync->lock);
	queue.armed = 0;
	IOLockUnlock(sync->lock);
	thread_call_cancel_wait(sync->watchdog);
}
