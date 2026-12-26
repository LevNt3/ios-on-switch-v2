// SPDX-License-Identifier: MIT
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "TegraGM20BCopyPush.h"
#include "TegraGM20BGpu.h"
#include "TegraGM20BTiled.h"
#include "SwitchGpuCopyMappings.h"
#include "SwitchGpuEventClient.h"
#include "SwitchGpuKqueue.h"
#include "SwitchGpuSubmitTurn.h"

namespace
{
constexpr uint32_t Jobs = 8;
constexpr uint64_t Page = 4096, PushVa = 1ULL << 20;
constexpr SwitchGpuKqueueShape kShape = {"ce-copy", TGM_FENCE_KERNEL_COPY, Jobs, PushVa, 1, 0};

struct Job {
	bool busy;
	uint32_t dwords, order;
	SwitchGpuCopyMapping *source, *destination;
	switch_gpu_backing_token completion;
	tegra_gm20b_ce_done done;
};

struct PendingFlush {
	PendingFlush *next;
	void (*fn)(void *arg, int status);
	void *arg;
};

// Its copies retire on the backings' retirement work (switch_gpu_copy_retire), one thread call for both: a copy's end
// releases its backings' uses, which that work retires next. That work never waits for the lock, which a submission
// holds across its wait for room: it asks the holder (retireAsked) to bring it back once the lock is let go.
struct Copier {
	IOLock *lock;
	SwitchGpuKqueue space;
	SwitchGpuSubmitTurn turn;
	bool semanticFailed, replaceChannel;
	uint32_t waitingSources, order, retireAsked;
	// written under lock, read without it: a retirement run with none takes no lock
	uint32_t busyJobs;
	PendingFlush *pendingFlushes;
	uint32_t pendingFlushTlb;
	Job jobs[Jobs];
	SwitchGpuCopyMappings mappings;
	SwitchGpuEventChannel authority;
	SwitchGpuEventJob events;
	switch_gpu_backing_token *dependencies;
} queue;

void fenced(void *)
{
	switch_gpu_backing_schedule_retirement();
}

void discardSpace()
{
	queue.space.discardSpace(kShape);
	IODelete(queue.dependencies, switch_gpu_backing_token, TegraGM20BMaxJobDependencies);
	queue.dependencies = nullptr;
	queue.authority.destroy();
}

bool openSpace()
{
	queue.dependencies = IONew(switch_gpu_backing_token, TegraGM20BMaxJobDependencies);
	if (!queue.dependencies || !queue.authority.initialize() ||
	    !queue.space.openSpace(kShape, &queue)) {
		discardSpace();
		return false;
	}
	return true;
}

// A copy whose own work is done while its event waits are not. Restarting the event order (authority.reset) would let
// the copies after it complete first, and the order cannot put a copy behind it without also handing that copy the
// failure that ended the old order, so a new copy is refused until it retires.
bool awaitingEvents()
{
	for (const auto &job : queue.jobs)
		if (job.busy && switch_gpu_backing_token_physical_status(&job.completion, 0) &&
		    !switch_gpu_backing_token_external_status(&job.completion))
			return true;
	return false;
}

bool idle()
{
	for (const auto &job : queue.jobs)
		if (job.busy)
			return false;
	return true;
}

// A failure restarts the event order at once; copies of an earlier order that fail later (queue.order) do not restart
// the new one. A killed channel's copies are settled (fence released, timeline failed: tgm_chan_killed has run once
// tgm_chan_del returns) and retire through the tokens they hold, so it is replaced at once. A live channel whose order
// failed keeps running its copies, and is replaced at its first idle moment, when deleting it waits for nothing: its
// timeline keeps the failed seqno, and while any timeline does, every event job takes the semantic path
// (switch_gpu_backing_has_semantics).
int channel()
{
	const bool killed = queue.space.channel && tgm_chan_error(queue.space.channel);
	if (killed || queue.semanticFailed) {
		if (awaitingEvents())
			return -16;
		queue.authority.reset();
		queue.semanticFailed = false;
		queue.replaceChannel = true;
		++queue.order;
	}
	if (queue.replaceChannel && (killed || idle())) {
		tgm_chan_del(&queue.space.channel);
		queue.replaceChannel = false;
	}
	if (!queue.space.vm && !openSpace())
		return -12;
	return queue.space.openChannel(kShape, &queue, fenced);
}

#if DEVELOPMENT || DEBUG
// What the CPU wrote for a failed job, beside the PBDMA's view of it in a PBENTRY report
void logFailedPush(const Job &job, int result)
{
	const auto slot = uint32_t(&job - queue.jobs);
	const uint32_t *push = queue.space.words + slot * (Page / 4);
	char words[9 * 32 + 1] = "";
	for (uint32_t i = 0, at = 0; i < job.dwords && i < 32; ++i)
		at += uint32_t(snprintf(words + at, sizeof(words) - at, " %08x", push[i]));
	IOLog("SwitchGpu: ce-copy job %llu failed (%d): slot %u at %#llx, %u words:%s\n",
	      job.completion.value, result, slot, PushVa + slot * Page, job.dwords, words);
}
#endif

void coalescedFlushDone(void *arg, int status)
{
	for (auto *node = static_cast<PendingFlush *>(arg); node;) {
		auto *next = node->next;
		node->fn(node->arg, status);
		IODelete(node, PendingFlush, 1);
		node = next;
	}
}

void pushPendingFlushes(PendingFlush *head, bool tlbAll)
{
	if (tlbAll)
		__atomic_fetch_or(&queue.pendingFlushTlb, 1u, __ATOMIC_RELEASE);
	PendingFlush *tail = head;
	while (tail->next)
		tail = tail->next;
	PendingFlush *cur = __atomic_load_n(&queue.pendingFlushes, __ATOMIC_RELAXED);
	do {
		tail->next = cur;
	} while (!__atomic_compare_exchange_n(&queue.pendingFlushes, &cur, head, true,
					      __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

int submitFlushLocked(void (*fn)(void *arg, int status), void *arg, uint32_t extraFlags)
{
	uint32_t slot = 0;
	while (slot < Jobs && queue.jobs[slot].busy)
		++slot;
	int result = queue.turn.waiting() || slot == Jobs ? -16 : channel();
	if (!result) {
		auto &job = queue.jobs[slot];
		// counted before its submission: an interrupt for it can come before this returns
		__atomic_store_n(&queue.busyJobs, queue.busyJobs + 1, __ATOMIC_RELEASE);
		tgm_chan *const chan = queue.space.channel;
		switch_gpu_chan_submit_enter(chan);
		switch_gpu_chan_next_token(chan, &job.completion);
		result = switch_gpu_backing_token_retain(&job.completion);
		uint32_t sequence = 0;
		if (!result) {
			result = switch_gpu_chan_exec_visibility(
				chan, nullptr, 0, nullptr, 0, &sequence, nullptr,
				SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY |
					SWITCH_GPU_SUBMIT_HOST_WRITTEN |
					SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE |
					SWITCH_GPU_SUBMIT_FORCE_FENCE | extraFlags);
			if (result)
				switch_gpu_backing_token_release(&job.completion);
		}
		switch_gpu_chan_submit_leave();
		if (!result) {
			job.busy = true;
			job.order = queue.order;
			job.done = {TEGRA_GM20B_CE_NO_SYNCPT, fn, arg};
		} else {
			job = {};
			__atomic_store_n(&queue.busyJobs, queue.busyJobs - 1, __ATOMIC_RELEASE);
		}
	}
	return result;
}

void drainPendingFlushesLocked(PendingFlush *&failed, int &failedStatus)
{
	PendingFlush *batch = __atomic_exchange_n(&queue.pendingFlushes, nullptr, __ATOMIC_ACQ_REL);
	if (!batch)
		return;
	const bool tlbAll = __atomic_exchange_n(&queue.pendingFlushTlb, 0u, __ATOMIC_ACQ_REL) != 0;
	const int result = submitFlushLocked(coalescedFlushDone, batch,
					     tlbAll ? SWITCH_GPU_SUBMIT_TLB_INVAL_ALL : 0u);
	if (result == -16 || result == -11) {
		pushPendingFlushes(batch, tlbAll);
	} else if (result) {
		failed = batch;
		failedStatus = result;
	}
}

// queue.lock held: let go here, before the callbacks
void retire()
{
	tegra_gm20b_ce_done callbacks[Jobs];
	int results[Jobs];
	uint32_t count = 0;
	__atomic_store_n(&queue.waitingSources, 1u, __ATOMIC_RELEASE);
	bool pending = false;
	for (auto &job : queue.jobs) {
		if (!job.busy)
			continue;
		const int result = switch_gpu_backing_token_external_status(&job.completion);
		if (!result) {
			pending = true;
			continue;
		}
		if (result < 0) {
			queue.semanticFailed |= job.order == queue.order;
#if DEVELOPMENT || DEBUG
			logFailedPush(job, result);
#endif
		}
		switch_gpu_copy_mapping_put(job.source);
		switch_gpu_copy_mapping_put(job.destination);
		switch_gpu_backing_token_release(&job.completion);
		__atomic_store_n(&queue.busyJobs, queue.busyJobs - 1, __ATOMIC_RELEASE);
		if (job.done.fn) {
			callbacks[count] = job.done;
			results[count++] = result < 0 ? result : 0;
		}
		job = {};
	}
	PendingFlush *failedFlushes = nullptr;
	int failedFlushStatus = 0;
	drainPendingFlushesLocked(failedFlushes, failedFlushStatus);
	pending |= __atomic_load_n(&queue.busyJobs, __ATOMIC_RELAXED) != 0;
	__atomic_store_n(&queue.waitingSources, pending, __ATOMIC_RELEASE);
	IOLockUnlock(queue.lock);
	for (uint32_t i = 0; i < count; ++i)
		callbacks[i].fn(callbacks[i].arg, results[i]);
	if (failedFlushes)
		coalescedFlushDone(failedFlushes, failedFlushStatus);
}

bool initialize()
{
	if (__atomic_load_n(&queue.lock, __ATOMIC_ACQUIRE))
		return true;
	IOLock *lock = IOLockAlloc();
	if (!lock)
		return false;
	IOLock *noLock = nullptr;
	if (!__atomic_compare_exchange_n(&queue.lock, &noLock, lock, false, __ATOMIC_RELEASE,
					 __ATOMIC_ACQUIRE))
		IOLockFree(lock);
	return true;
}

struct Layout {
	tgm_layout value{};
	bool tiled = false;
};

int layout(switch_gpu_backing *backing, uint64_t offset, uint32_t rowBytes, uint32_t rows,
	   Layout &out)
{
	switch_gpu_backing_info info{};
	switch_gpu_backing_describe(backing, &info);
	for (uint32_t i = 0; i < info.layout.plane_count; ++i) {
		const auto &plane = info.layout.planes[i];
		if (plane.offset != offset || plane.layout != SWITCH_GPU_BACKING_BLOCK_LINEAR)
			continue;
		if (!plane.bytes_per_element ||
		    uint64_t(plane.width) * plane.bytes_per_element != rowBytes ||
		    plane.height != rows || plane.block_height_log2 > 5 || (plane.pitch & 63) ||
		    plane.pitch < rowBytes)
			return -22;
		out.tiled = true;
		out.value = {plane.width,
			     plane.height,
			     plane.bytes_per_element,
			     plane.pitch,
			     (plane.height + (8u << plane.block_height_log2) - 1) &
				     ~((8u << plane.block_height_log2) - 1),
			     uint8_t(plane.block_height_log2),
			     Page,
			     plane.bytes};
		return 0;
	}
	auto *coherency = info.page_count ? tgm_coh_find_pa(info.pages[0]) : nullptr;
	if (coherency) {
		tgm_coh_lock(coherency);
		const auto *tiled = __atomic_load_n(tgm_coh_tiled(coherency), __ATOMIC_ACQUIRE);
		if (tiled && tiled->tiled) {
			out.tiled = true;
			out.value = tiled->layout;
		}
		tgm_coh_unlock(coherency);
		tgm_coherency_put(coherency);
	}
	return out.tiled && (offset || uint64_t(out.value.width) * out.value.bpp != rowBytes ||
			     out.value.height != rows)
		       ? -22
		       : 0;
}

// After every IOLockUnlock(queue.lock) but retire's own
void copyUnlocked()
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&queue.retireAsked, __ATOMIC_RELAXED) &&
	    __atomic_exchange_n(&queue.retireAsked, 0u, __ATOMIC_SEQ_CST))
		switch_gpu_backing_schedule_retirement();
}

int submit(Job &job, const tgm_push &push, switch_gpu_backing *source,
	   switch_gpu_backing *destination, const switch_gpu_copy_ownership *ownership,
	   const switch_gpu_event_submission *events)
{
	int result = queue.events.prepareKernel(events);
	if (!result)
		result = queue.events.sequence(queue.authority);
	switch_gpu_backing_transaction transaction{};
	tgm_chan *const chan = queue.space.channel;
	switch_gpu_chan_submit_enter(chan);
	for (; !result;) {
		switch_gpu_chan_next_token(chan, &job.completion);
		switch_gpu_backing_use uses[2];
		uint32_t useCount = 0;
		if (source)
			uses[useCount++] = {source, SWITCH_GPU_BACKING_READ, 0};
		uses[useCount++] = {destination, SWITCH_GPU_BACKING_WRITE, 0};
		const auto *guards = ownership ? ownership->guards : nullptr;
		const uint32_t guardCount = ownership ? ownership->guard_count : 0;
		result =
			ownership && ownership->lease_count
				? switch_gpu_backing_begin_conversion_checked(
					  uses, useCount, ownership->leases, ownership->lease_count,
					  guards, guardCount, &job.completion, &transaction)
				: switch_gpu_backing_begin_checked(uses, useCount, guards,
								   guardCount, &job.completion,
								   &transaction);
		uint32_t count = 0;
		if (!result)
			result = switch_gpu_backing_dependencies(&transaction, queue.dependencies,
								 TegraGM20BMaxJobDependencies,
								 &count);
		if (!result)
			result = queue.events.append(queue.dependencies,
						     TegraGM20BMaxJobDependencies, &count);
		if (!result) {
			const int captured =
				queue.events.captureDependencies(queue.dependencies, count);
			if (captured > 0) {
				switch_gpu_backing_abort(&transaction);
				result = queue.events.inheritDependencies();
				continue;
			}
			result = captured;
		}
		if (!result)
			result = switch_gpu_backing_promise_dependencies(
				&transaction, queue.dependencies, TegraGM20BMaxJobDependencies,
				&count, 0, 0);
		if (!result)
			result = queue.events.bind(&job.completion);
		bool retained = false;
		if (!result) {
			result = switch_gpu_backing_token_retain(&job.completion);
			retained = !result;
		}
		uint32_t sequence = 0;
		if (!result)
			result = switch_gpu_chan_exec_visibility(
				chan, &push, 1, queue.dependencies, count, &sequence, nullptr,
				SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY |
					(transaction.host_written ? SWITCH_GPU_SUBMIT_HOST_WRITTEN
								  : 0u));
		if (!result) {
			switch_gpu_backing_commit(&transaction);
			queue.events.commit();
			break;
		}
		if (retained)
			switch_gpu_backing_token_release(&job.completion);
		switch_gpu_backing_abort(&transaction);
		if (result != -11)
			break;
		result = queue.turn.waitForRoom(queue.lock, [&] {
			copyUnlocked();
			return switch_gpu_chan_wait_submission_room(chan, &push, 1, count, nullptr);
		});
	}
	switch_gpu_backing_abort(&transaction);
	queue.events.clear();
	switch_gpu_chan_submit_leave();
	return result;
}

bool validOwnership(const switch_gpu_copy_ownership *ownership)
{
	return !ownership || (ownership->lease_count <= 4 && ownership->guard_count <= 8 &&
			      (!ownership->lease_count || ownership->leases) &&
			      (!ownership->guard_count || ownership->guards));
}

int acquireSlotLocked(uint32_t &slot)
{
	queue.turn.enter(queue.lock);
	slot = 0;
	while (slot < Jobs && queue.jobs[slot].busy)
		++slot;
	const int result = slot == Jobs ? -16 : channel();
	if (!result)
		// counted before its submission: an interrupt for it can come before this returns
		__atomic_store_n(&queue.busyJobs, queue.busyJobs + 1, __ATOMIC_RELEASE);
	return result;
}

void finishSubmitLocked(Job &job, const tegra_gm20b_ce_done *done, int result)
{
	if (!result) {
		job.busy = true;
		job.order = queue.order;
		job.done = done ? *done
				: tegra_gm20b_ce_done{TEGRA_GM20B_CE_NO_SYNCPT, nullptr, nullptr};
		return;
	}
	switch_gpu_copy_mapping_put(job.source);
	switch_gpu_copy_mapping_put(job.destination);
	job = {};
	__atomic_store_n(&queue.busyJobs, queue.busyJobs - 1, __ATOMIC_RELEASE);
}
}

extern "C" void switch_gpu_copy_completed(void)
{
	if (__atomic_load_n(&queue.waitingSources, __ATOMIC_ACQUIRE))
		switch_gpu_backing_schedule_retirement();
}

extern "C" void switch_gpu_copy_retire(void)
{
	IOLock *lock = __atomic_load_n(&queue.lock, __ATOMIC_ACQUIRE);

	if (!lock || (!__atomic_load_n(&queue.busyJobs, __ATOMIC_ACQUIRE) &&
		      !__atomic_load_n(&queue.pendingFlushes, __ATOMIC_ACQUIRE)))
		return;
	if (!IOLockTryLock(lock)) {
		__atomic_store_n(&queue.retireAsked, 1u, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (!IOLockTryLock(lock))
			return;
	}
	retire();
}

static int copyFlush(void (*fn)(void *arg, int status), void *arg, uint32_t extraFlags)
{
	if (!fn)
		return -22;
	if (!initialize())
		return -12;
	// a holder's unlock brings the retirement work back (copyUnlocked), as switch_gpu_copy_retire asks it to
	if (!IOLockTryLock(queue.lock)) {
		__atomic_store_n(&queue.retireAsked, 1u, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (!IOLockTryLock(queue.lock))
			return -16;
	}
	const int result = submitFlushLocked(fn, arg, extraFlags);
	IOLockUnlock(queue.lock);
	copyUnlocked();
	return result;
}

extern "C" int switch_gpu_copy_l2_flush(void (*fn)(void *arg, int status), void *arg)
{
	return copyFlush(fn, arg, 0u);
}

extern "C" int switch_gpu_copy_l2_tlb_flush(void (*fn)(void *arg, int status), void *arg)
{
	return copyFlush(fn, arg, SWITCH_GPU_SUBMIT_TLB_INVAL_ALL);
}

extern "C" int switch_gpu_copy_l2_flush_queued(void (*fn)(void *arg, int status), void *arg,
					       int tlb_all)
{
	if (!fn)
		return -22;
	if (!initialize())
		return -12;
	const uint32_t extraFlags = tlb_all ? SWITCH_GPU_SUBMIT_TLB_INVAL_ALL : 0u;
	if (IOLockTryLock(queue.lock)) {
		const int direct = submitFlushLocked(fn, arg, extraFlags);
		IOLockUnlock(queue.lock);
		copyUnlocked();
		if (direct != -16 && direct != -11)
			return direct;
	}
	auto *node = IONew(PendingFlush, 1);
	if (!node)
		return -12;
	*node = {nullptr, fn, arg};
	pushPendingFlushes(node, tlb_all != 0);
	__atomic_store_n(&queue.retireAsked, 1u, __ATOMIC_SEQ_CST);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (IOLockTryLock(queue.lock)) {
		PendingFlush *failed = nullptr;
		int failedStatus = 0;
		drainPendingFlushesLocked(failed, failedStatus);
		IOLockUnlock(queue.lock);
		copyUnlocked();
		if (failed)
			coalescedFlushDone(failed, failedStatus);
	} else {
		switch_gpu_backing_schedule_retirement();
	}
	return 0;
}

namespace
{
uint64_t planeExtentBytes(const Layout &l, uint32_t pitch, uint32_t rowBytes, uint32_t rows)
{
	return l.tiled ? l.value.bytes : uint64_t(pitch) * (rows - 1) + rowBytes;
}

int mapPlane(const tegra_gm20b_ce_plane *plane, switch_gpu_backing *backing, uint64_t offset,
	     const Layout &l, uint32_t rowBytes, uint32_t rows, SwitchGpuCopyMapping **out)
{
	const uint64_t bytes = planeExtentBytes(l, plane->pitch, rowBytes, rows);
	return switch_gpu_copy_mapping(queue.space.vm, &queue.mappings,
				       static_cast<IOMemoryDescriptor *>(plane->memory),
				       plane->offset, backing, offset, bytes, l.tiled, out);
}

int submitDwordsLocked(Job &job, uint32_t slot, uint32_t dwords, switch_gpu_backing *source,
		       switch_gpu_backing *destination, const switch_gpu_copy_ownership *ownership,
		       const switch_gpu_event_submission *events)
{
	if (!dwords || dwords > Page / 4)
		return -22;
	const tgm_push push = {PushVa + slot * Page, dwords, 0, 0, 0, 0};
	const int result = submit(job, push, source, destination, ownership, events);
	job.dwords = dwords;
	return result;
}

template <typename Prepare>
int runCheckedPlaneLocked(const tegra_gm20b_ce_done *done, Prepare prepare)
{
	if (!initialize())
		return -12;
	IOLockLock(queue.lock);
	uint32_t slot = 0;
	int result = acquireSlotLocked(slot);
	if (result) {
		IOLockUnlock(queue.lock);
		copyUnlocked();
		return result;
	}
	auto &job = queue.jobs[slot];
	result = prepare(slot, job);
	finishSubmitLocked(job, done, result);
	IOLockUnlock(queue.lock);
	copyUnlocked();
	return result;
}
}  // namespace

extern "C" int tegra_gm20b_ce_copy_plane_checked(
	const tegra_gm20b_ce_plane *src, const tegra_gm20b_ce_plane *dst, uint32_t rowBytes,
	uint32_t rows, const tegra_gm20b_ce_wait *wait, const tegra_gm20b_ce_done *done,
	switch_gpu_backing *source, uint64_t sourceOffset, switch_gpu_backing *destination,
	uint64_t destinationOffset, const switch_gpu_copy_ownership *ownership,
	const switch_gpu_event_submission *events)
{
	if (!src || !dst || !source || !destination || !src->memory || !dst->memory || !rowBytes ||
	    !rows || ((src->offset | dst->offset | sourceOffset | destinationOffset) & 15) ||
	    !validOwnership(ownership))
		return -22;
	return runCheckedPlaneLocked(done, [&](uint32_t slot, Job &job) {
		Layout from, to;
		int result = layout(source, sourceOffset, rowBytes, rows, from);
		if (!result)
			result = layout(destination, destinationOffset, rowBytes, rows, to);
		if (!result && ((from.tiled && !tgm_layout_tiles_bpp(from.value.bpp)) ||
				(to.tiled && !tgm_layout_tiles_bpp(to.value.bpp)) ||
				(from.tiled && to.tiled && from.value.bpp != to.value.bpp) ||
				(!from.tiled && src->pitch < rowBytes) ||
				(!to.tiled && dst->pitch < rowBytes) ||
				(wait && wait->predicated && (from.tiled || (wait->when & 15)))))
			result = -22;
		if (!result)
			result = mapPlane(src, source, sourceOffset, from, rowBytes, rows,
					  &job.source);
		if (!result)
			result = mapPlane(dst, destination, destinationOffset, to, rowBytes, rows,
					  &job.destination);
		if (!result) {
			const auto *a = job.source->mapping, *b = job.destination->mapping;
			const tgm_copy_job copy = {
				(from.tiled ? a->tiled : a->pitch) + sourceOffset,
				(to.tiled ? b->tiled : b->pitch) + destinationOffset,
				src->pitch,
				dst->pitch,
				rowBytes,
				rows,
				from.tiled ? &from.value : nullptr,
				to.tiled ? &to.value : nullptr,
				wait ? wait->syncpt : TEGRA_GM20B_CE_NO_SYNCPT,
				wait ? wait->threshold : 0,
				done ? done->syncpt : TEGRA_GM20B_CE_NO_SYNCPT,
				wait && wait->predicated ? a->pitch + wait->when : 0};
			const uint32_t dwords = tgm_copy_push(queue.space.words + slot * (Page / 4),
							      &copy, nullptr, 0);
			result = submitDwordsLocked(job, slot, dwords, source, destination,
						    ownership, events);
		}
		return result;
	});
}

extern "C" int tegra_gm20b_ce_fill_plane_checked(
	const tegra_gm20b_ce_plane *dst, uint32_t rowBytes, uint32_t rows, uint32_t value,
	int byteFill, const tegra_gm20b_ce_wait *wait, const tegra_gm20b_ce_done *done,
	switch_gpu_backing *destination, uint64_t destinationOffset,
	const switch_gpu_copy_ownership *ownership, const switch_gpu_event_submission *events)
{
	if (!dst || !destination || !dst->memory || !rowBytes || !rows ||
	    ((dst->offset | destinationOffset) & 15) || (wait && wait->predicated) ||
	    !validOwnership(ownership))
		return -22;
	return runCheckedPlaneLocked(done, [&](uint32_t slot, Job &job) {
		Layout to;
		int result = layout(destination, destinationOffset, rowBytes, rows, to);
		if (!result) {
			if (to.tiled) {
				if (!tgm_layout_tiles_bpp(to.value.bpp) ||
				    (!byteFill && to.value.bpp < 4))
					result = -22;
			} else if (dst->pitch < rowBytes) {
				result = -22;
			} else if (rows == 1 || dst->pitch == rowBytes) {
				const uint64_t total = uint64_t(rowBytes) * rows;
				const uint64_t maxBytes =
					uint64_t(TGM_FILL_MAX_LINE_BYTES) * TGM_FILL_MAX_LINES;
				if (total > maxBytes || (!byteFill && (total & 3)))
					result = -22;
			} else if (rows > TGM_FILL_MAX_LINES ||
				   rowBytes > TGM_FILL_MAX_LINE_BYTES ||
				   (!byteFill && ((dst->pitch | rowBytes) & 3))) {
				result = -22;
			}
		}
		if (!result)
			result = mapPlane(dst, destination, destinationOffset, to, rowBytes, rows,
					  &job.destination);
		if (!result) {
			const auto *b = job.destination->mapping;
			const tgm_fill_job fill = {(to.tiled ? b->tiled : b->pitch) +
							   destinationOffset,
						   dst->pitch,
						   rowBytes,
						   rows,
						   to.tiled ? &to.value : nullptr,
						   value,
						   byteFill ? 1u : 0u,
						   wait ? wait->syncpt : TEGRA_GM20B_CE_NO_SYNCPT,
						   wait ? wait->threshold : 0,
						   done ? done->syncpt : TEGRA_GM20B_CE_NO_SYNCPT};
			const uint32_t dwords = tgm_fill_push(queue.space.words + slot * (Page / 4),
							      &fill, nullptr, 0);
			result = submitDwordsLocked(job, slot, dwords, nullptr, destination,
						    ownership, events);
		}
		return result;
	});
}
