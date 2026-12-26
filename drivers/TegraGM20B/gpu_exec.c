// SPDX-License-Identifier: MIT
// Push room, job fences and submission (chan_exec).
#include "gpu_internal.h"
#include "SwitchGpuWordWait.h"

static int chan_room(struct tgm_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	return gm20b_ring_room(&chan->chan, gpfifo_nr, push_nr);
}

int tgm_chan_room(struct tgm_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	return chan_room(chan, gpfifo_nr, push_nr);
}

#if TGM_STATS
/* nvxnu_kdebug is a function, so its arguments (a GP_GET read over MMIO) are evaluated even where its body is empty. */
static u64 chan_ring_position(struct tgm_chan *chan)
{
	return (u64)chan->chan.func->gpfifo.read_get(&chan->chan) << 32 | chan->chan.gpfifo.cur;
}

static u32 chan_done(const struct tgm_chan *chan)
{
	return chan->fence_cpu ? READ_ONCE(*chan->fence_cpu) : 0;
}
#endif

/* Room for gpfifo_nr entries and push_nr dwords, waited for by interrupt: every submission's GET report comes before its
 * fence's nonstall interrupt (chan_fence), whose pass ends in nvxnu_wake(), so nvif's own wait then finds the room at
 * once and never spins. Not the channel's word: a pass between the fence's release and the GET report finds no room,
 * and the job's own pass then sees no progress to wake it for. A quiet newest job gets its wake entry first. The caller owns the channel's submissions and is
 * inside the gate. -ETIMEDOUT after 1 s. */
int tgm_chan_wait_ready(struct tgm_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	u64 end = nvxnu_nanotime() + NSEC_PER_SEC;
	int ret = 0;

	if (chan_room(chan, gpfifo_nr, push_nr))
		return 0;
#if TGM_STATS
	nvxnu_kdebug(SWITCH_KDBG_GPU_ROOM, chan->chid, chan_ring_position(chan),
		     (u64)chan->submitted << 32 | chan_done(chan));
#endif
	for (;;) {
		u32 seq = nvxnu_wake_seq();

		if (chan_room(chan, gpfifo_nr, push_nr))
			break;
		if (switch_gpu_quiet_need(&chan->quiet, chan->submitted))
			tgm_chan_wake_push(chan);
		if (!nvxnu_idle(seq, end) && !chan_room(chan, gpfifo_nr, push_nr)) {
			ret = -ETIMEDOUT;
			break;
		}
	}
#if TGM_STATS
	nvxnu_kdebug(SWITCH_KDBG_GPU_ROOM_DONE, chan->chid, chan_ring_position(chan),
		     (u64)chan->submitted << 32 | (u32)ret);
#endif
	return ret;
}

/* GP_PUT after the kick's one store barrier (chan506f.c's kick, here so a slow app's first kick into a frame whose
 * deadline window was kept is held between the two). DSB ST lets no later instruction run before the earlier stores are
 * complete: the kicked seqno before the look at the window, and a hold's register writes before the doorbell. */
static void chan_doorbell(struct tgm_chan *chan)
{
	wmb();
	if (chan->app && !chan->high && tgm_deadline_app_kicked()) {
		wmb();
	}
	writel_relaxed(chan->chan.gpfifo.cur, (u8 __iomem *)chan->chan.userd.map.ptr + 0x8c);
}

#if TGM_STATS
static u8 chan_note_foreign(struct tgm_chan *chan,
			    const struct switch_gpu_backing_token *dependencies,
			    u32 dependency_count, const u32 *unsettled,
			    const struct switch_gpu_word_wait *word_waits, u32 word_wait_count)
{
	const uintptr_t base = (uintptr_t)tgm_fence_pages.va;
	const uintptr_t own = (uintptr_t)chan->fence_cpu;
	const uintptr_t own_slot = base && own >= base && own - base < TGM_FENCE_BYTES
					   ? (own - base) / TGM_FENCE_SLOT
					   : ~(uintptr_t)0;
	u8 flags = 0;
	u32 fences = 0;
	u32 promises = 0;
	u32 events = 0;
	u32 host1x = 0;
	u32 i = 0;

	if (!chan->critical || !chan->high || chan->kernel)
		return 0;
	for (i = 0; i < dependency_count; ++i) {
		if (!(unsettled[i / 32] & (1u << (i % 32))))
			continue;
		if (dependencies[i].engine == SWITCH_GPU_ENGINE_GM20B) {
			struct switch_gpu_live_info source;
			if (switch_gpu_live_dir_find(&tgm_live_dir, dependencies[i].queue,
						     &source) &&
			    source.vm != chan->vm) {
				flags |= TGM_STAT_FOREIGN_FENCE;
				fences++;
				nvxnu_kdebug(SWITCH_KDBG_GPU_WAIT,
					     chan->chid | (u64)SWITCH_GPU_ENGINE_GM20B << 16 |
						     (u64)source.chid << 32,
					     dependencies[i].value, chan->submitted);
			}
		} else if (dependencies[i].engine == SWITCH_GPU_ENGINE_PROMISE) {
			if (dependencies[i].queue / TGM_FENCE_SLOT != own_slot) {
				flags |= TGM_STAT_FOREIGN_PROMISE;
				promises++;
			}
		} else if (dependencies[i].engine == SWITCH_GPU_ENGINE_VIC ||
			   dependencies[i].engine == SWITCH_GPU_ENGINE_NVDEC ||
			   dependencies[i].engine == SWITCH_GPU_ENGINE_DISPLAY ||
			   dependencies[i].engine == SWITCH_GPU_ENGINE_NVENC) {
			host1x++;
			nvxnu_kdebug(SWITCH_KDBG_GPU_WAIT,
				     chan->chid | (u64)dependencies[i].engine << 16,
				     dependencies[i].value, chan->submitted);
		}
	}
	for (i = 0; i < word_wait_count; ++i) {
		struct switch_gpu_live_info source;
		const int found =
			word_waits[i].queue &&
			switch_gpu_live_dir_find(&tgm_live_dir, word_waits[i].queue, &source);
		if (found ? source.vm != chan->vm
			  : (word_waits[i].pool / TGM_FENCE_SLOT) != own_slot) {
			flags |= TGM_STAT_FOREIGN_EVENT;
			events++;
		}
	}
	if (flags) {
		__atomic_fetch_add(&tgm_stats.foreign_jobs, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_stats.foreign_total_jobs, 1, __ATOMIC_RELAXED);
	}
	if (fences) {
		__atomic_fetch_add(&tgm_stats.foreign_fences, fences, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_stats.foreign_total_fences, fences, __ATOMIC_RELAXED);
	}
	if (promises) {
		__atomic_fetch_add(&tgm_stats.foreign_promises, promises, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_stats.foreign_total_promises, promises, __ATOMIC_RELAXED);
	}
	if (events) {
		__atomic_fetch_add(&tgm_stats.foreign_events, events, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_stats.foreign_total_events, events, __ATOMIC_RELAXED);
	}
	if (host1x) {
		__atomic_fetch_add(&tgm_stats.foreign_host1x, host1x, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_stats.foreign_total_host1x, host1x, __ATOMIC_RELAXED);
	}
	return flags;
}
#endif

#if TGM_DEBUG_PROBES
void tgm_foreign_waits_totals(struct tgm_foreign_waits *out)
{
#if TGM_STATS
	out->jobs = __atomic_load_n(&tgm_stats.foreign_total_jobs, __ATOMIC_RELAXED);
	out->fences = __atomic_load_n(&tgm_stats.foreign_total_fences, __ATOMIC_RELAXED);
	out->promises = __atomic_load_n(&tgm_stats.foreign_total_promises, __ATOMIC_RELAXED);
	out->events = __atomic_load_n(&tgm_stats.foreign_total_events, __ATOMIC_RELAXED);
	out->host1x = __atomic_load_n(&tgm_stats.foreign_total_host1x, __ATOMIC_RELAXED);
#else
	memset(out, 0, sizeof(*out));
#endif
}
#endif

#if TGM_STATS
static void chan_set_foreign(struct tgm_chan *chan, u32 first, u32 next, u8 foreign)
{
	u32 s = 0;

	for (s = first; (s32)(next - s) >= 0; s++)
		WRITE_ONCE(chan->stat_foreign[s % CHAN_NSTAMPS], foreign);
}

static void chan_note_later_kick(struct tgm_chan *chan, u32 first, u32 next, int later, int app)
{
	u32 s = 0;
	u32 in_frame = 0;

	if (!later) {
		__atomic_store_n(&tgm_stats.later_in_frame, 0, __ATOMIC_RELAXED);
		return;
	}
	if (!app)
		return;
	__atomic_fetch_add(&tgm_stats.later_kicks, 1, __ATOMIC_RELAXED);
	in_frame = __atomic_add_fetch(&tgm_stats.later_in_frame, 1, __ATOMIC_RELAXED);
	if (in_frame == 1)
		__atomic_fetch_add(&tgm_stats.later_frames, 1, __ATOMIC_RELAXED);
	stats_max32(&tgm_stats.later_frame_max, in_frame);
	for (s = next; (s32)(s - first) >= 0; s--)
		WRITE_ONCE(chan->stat_foreign[s % CHAN_NSTAMPS],
			   READ_ONCE(chan->stat_foreign[s % CHAN_NSTAMPS]) | TGM_STAT_LATER);
}
#endif

static inline void chan_push_nopost(struct tgm_chan *chan)
{
	struct nvif_push *push = &chan->chan.push;

	if (push->cur != push->bgn) {
		const u32 put = (u32)(push->bgn - (u32 *)push->mem.object.map.ptr);
		const u32 cnt = (u32)(push->cur - push->bgn);

		gm20b_gpfifo_push(&chan->chan, true, push->addr + ((u64)put << 2), cnt << 2, false);
		push->bgn = push->cur;
	}
}

/* Fence push: semaphore release of the next 32-bit seqno after wait-for-idle, then nvif's GET report, then a nonstall
 * interrupt (nouveau nvc0_fence_emit32) unless the job is quiet and nobody asked for it (SwitchGpuQuiet.h), then kick. The L2's dirty lines go to DRAM first, and the end of the submission
 * is stamped for the stats. The GET report comes before the interrupt so that a wait for room (chan_room) finds the room
 * this submission frees once its interrupt has woken it. Space
 * was reserved by the caller (chan_wait_room / chan_push_wait): CHAN_FENCE_DWORDS. A job's internal fences
 * (chan_job_fence) released first .. next - 1 ahead of it, in the same kick, and raise no interrupt: this one announces
 * them all (the job's record says which). */
static u32 chan_fence_job(struct tgm_chan *chan, int external, u32 first, u32 next, int quiet,
			  const struct switch_gpu_release *releases, u32 release_count,
			  struct switch_gpu_backing_transaction *owned, int waits)
{
	struct nvif_push *push = &chan->chan.push;
	struct switch_gpu_kicked_job *job = NULL;
	const int announce = switch_gpu_quiet_announces(&chan->quiet, quiet);
	int flushed = 0;
	int drained = 0;
	u32 s = 0;
	if (external && (l2_on() || chan->kernel)) {
		/* engines idle, their writes committed to the L2 (FB flush: nvgpu gk20a_mm_fb_flush), the L2's dirty lines
		 * written to DRAM, and those writes committed before the release below. Always on the present channel: its
		 * completion promises the display every byte in DRAM (TegraScanoutCopy.h). */
		/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
		/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
		PUSH_NVSQ(push, NV906F, NVB06F_WFI, 0);
		PUSH_NVSQ(push, NV906F, NVB06F_FB_FLUSH, 0);
		if (external != TGM_FENCE_VOLATILE_WRITES) {
			PUSH_NVSQ(push, NV906F, NVB06F_MEM_OP_C, 0, NVB06F_MEM_OP_D,
				  NVB06F_MEM_OP_D_OPERATION_L2_FLUSH_DIRTY);
			PUSH_NVSQ(push, NV906F, NVB06F_FB_FLUSH, 0);
			flushed = 1;
		}
		/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
		drained = 1;
	}
	/* After the drain, so host1x's engines read DRAM, and ahead of the fence: a fence that landed means the host issued
	 * them, so a channel torn down once its fence completed (tgm_chan_del) never drops a finished job's increments, and
	 * the CPU makes them only for a job whose fence never landed (SwitchGpuBridgeRetire.cpp settleJobless). Nothing
	 * reads the syncpoint as a fence. */
	if (flushed) {
		const u32 syncpt = switch_gpu_timeline_syncpt_next(chan->timeline, first, next);
		if (syncpt)
			push->cur += tgm_syncpt_incr_only(push->cur, syncpt);
	}
	/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
	/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
	if (chan_stamps_on(chan)) {
		const u64 end_va = chan_stamps_va(chan, next) + offsetof(struct tgm_stamps, end);
		PUSH_MTHD(push, NV906F, SEMAPHOREA,
			  NVVAL(NV906F, SEMAPHOREA, OFFSET_UPPER, upper_32_bits(end_va)),
			  SEMAPHOREB, lower_32_bits(end_va), SEMAPHOREC, next, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
				  (drained ? NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, DIS)
					   : NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN)) |
				  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 16BYTE));
		drained = 1;
	}
	/* TGM_FENCE_VOLATILE_WRITES skips L2_FLUSH_DIRTY, so it must not advance visible_cpu past earlier L2-cached jobs. */
	if (external == 1 && chan->visible_cpu) {
		PUSH_MTHD(push, NV906F, SEMAPHOREA, upper_32_bits(chan->visible_gpu), SEMAPHOREB,
			  lower_32_bits(chan->visible_gpu), SEMAPHOREC, next, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
				  (drained ? NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, DIS)
					   : NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN)) |
				  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 4BYTE));
		drained = 1;
	}
	PUSH_MTHD(push, NV906F, SEMAPHOREA,
		  NVVAL(NV906F, SEMAPHOREA, OFFSET_UPPER, upper_32_bits(chan->fence_gpu)),
		  SEMAPHOREB, lower_32_bits(chan->fence_gpu), SEMAPHOREC, next, SEMAPHORED,
		  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
			  (drained ? NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, DIS)
				   : NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN)) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 4BYTE));
	for (s = 0; s < release_count; s++) {
		PUSH_MTHD(push, NV906F, SEMAPHOREA, upper_32_bits(releases[s].va), SEMAPHOREB,
			  lower_32_bits(releases[s].va), SEMAPHOREC, releases[s].value, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
				  NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, DIS) |
				  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 4BYTE));
	}
	/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
	gm20b_gpfifo_post(&chan->chan);
	if (announce) {
		/* NOLINTNEXTLINE(bugprone-signed-bitwise): nouveau's PUSH_MTHD computes in int */
		PUSH_MTHD(push, NV906F, NON_STALL_INTERRUPT, 0);
	}
	chan->submit_ns = nvxnu_nanotime();
#if TGM_STATS
	for (s = first; (s32)(next - s) >= 0; s++) {
		WRITE_ONCE(chan->stat_sub_ns[s % CHAN_NSTAMPS], chan->submit_ns);
		WRITE_ONCE(chan->stat_foreign[s % CHAN_NSTAMPS],
			   READ_ONCE(chan->stat_foreign[s % CHAN_NSTAMPS]) & (u8)~TGM_STAT_LATER);
	}
#endif
	if ((s32)(tgm_chan_completed(chan) - chan->submitted) >= 0) {
		WRITE_ONCE(chan->progress_held, tgm_hold_held_ns(chan->chid, chan->submit_ns));
		WRITE_ONCE(chan->busy_ns, chan->submit_ns);
	}
	job = switch_gpu_jobs_kick_waits(&chan->jobs, first, next, chan->submit_ns, !announce,
					 waits);
	if (announce)
		switch_gpu_quiet_announce(&chan->quiet, next);
	if (stats_on()) {
		__atomic_fetch_add(&tgm_wstat.jobs, 1, __ATOMIC_RELAXED);
		if (!announce)
			__atomic_fetch_add(&tgm_wstat.quiet, 1, __ATOMIC_RELAXED);
	}
	WRITE_ONCE(chan->submitted, next);
	switch_gpu_live_dir_submitted(&tgm_live_dir, chan->chid, next);
	/* The ownership order goes no earlier: a kill of the channel releases its fence word only up to chan->submitted
	 * (tgm_chan_killed), so a reader that found the job's records before this store could acquire a seqno no kill
	 * releases. */
	if (owned)
		switch_gpu_backing_finish(owned);
	switch_gpu_busy_kick(&tgm_busy, chan->chid, next);
	switch_emc_gpu_submit();
	if (announce)
		switch_idle_note_gpu_kick();
	chan_push_nopost(chan);
	chan->chan.defer_kick = false;
	chan_doorbell(chan);
	if (chan->high) {
		struct tgm_sched_queued queued;
		enum tgm_sched_kick kick = tgm_sched_kicked(tgm_gpu.device, chan->chid, &queued);
		int later = 0;

		WRITE_ONCE(job->app, kick != TGM_KICK_CLEAR);
#if TGM_STATS
		if (queued.unread)
			WRITE_ONCE(chan->stat_unread, chan->stat_unread + 1);
		for (s = next; (s32)(s - first) >= 0; s--)
			WRITE_ONCE(chan->stat_kick[s % CHAN_NSTAMPS], kick);
#endif
		WRITE_ONCE(job->asked_pt, queued.asked_pt);
		WRITE_ONCE(job->behind, queued.behind);
		later = tgm_deadline_kicked(!chan->kernel, kick != TGM_KICK_CLEAR);
#if TGM_STATS
		if (chan->critical && !chan->kernel)
			chan_note_later_kick(chan, first, next, later, kick != TGM_KICK_CLEAR);
#else
		(void)later;
#endif
	}
	return next;
}

u32 tgm_chan_fence_job(struct tgm_chan *chan, int external, u32 first, u32 next)
{
#if TGM_STATS
	chan_set_foreign(chan, first, next, 0);
#endif
	return chan_fence_job(chan, external, first, next, 0, NULL, 0, NULL, 1);
}

u32 switch_gpu_chan_fence_sealed(struct tgm_chan *chan, int external,
				 struct switch_gpu_backing_transaction *owned)
{
#if TGM_STATS
	chan_set_foreign(chan, chan->submitted + 1, chan->submitted + 1, 0);
#endif
	return chan_fence_job(chan, external, chan->submitted + 1, chan->submitted + 1, 0, NULL, 0,
			      owned, 1);
}

void switch_gpu_chan_semantic_visibility(struct tgm_chan *chan,
					 volatile struct TegraGM20BAbiFenceSemantic *state)
{
	switch_gpu_timeline_semantic_visibility(chan->timeline, state);
}

void switch_gpu_chan_visibility(struct tgm_chan *chan, volatile uint32_t *visible_cpu,
				uint64_t visible_gpu)
{
	*visible_cpu = chan->submitted;
	chan->visible_cpu = visible_cpu;
	chan->visible_gpu = visible_gpu;
	switch_gpu_timeline_visibility(chan->timeline, visible_cpu);
}

void switch_gpu_chan_progress(struct tgm_chan *chan, volatile uint32_t *progress_cpu)
{
	const u32 initial = progress_cpu ? READ_ONCE(*progress_cpu) : 0;

	chan->progress_cpu = progress_cpu;
	WRITE_ONCE(chan->progress_word_seen, initial);
	WRITE_ONCE(chan->stall_progress_word, initial);
	if (TGM_DEBUG_PROBES)
		tgm_hold_progress(chan->chid, progress_cpu);
}

__attribute__((weak)) void switch_sched_render_submitted(void)
{
}

static void frame_submitted(struct tgm_chan *chan, u32 seqno, u64 start)
{
#if SWITCH_FRAME_TIMELINE
	nvxnu_kdebug(SWITCH_KDBG_SUBMIT, chan->chid, seqno, chan->critical);
#else
	(void)seqno;
#endif
	if (chan->critical)
		switch_sched_render_submitted();
#if SWITCH_FRAME_TIMELINE
	{
		u64 now = nvxnu_nanotime();
		u64 none = 0;

		if (!chan->critical) {
			__atomic_fetch_add(&tgm_frame_gpu.others, 1, __ATOMIC_RELAXED);
			return;
		}
		__atomic_compare_exchange_n(&tgm_frame_gpu.first, &none, start, false,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		__atomic_store_n(&tgm_frame_gpu.last, start, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_frame_gpu.submits, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_frame_gpu.exec_ns, now - start, __ATOMIC_RELAXED);
	}
#else
	(void)start;
#endif
}

void tegra_gm20b_frame_take(struct SwitchFrameGpu *out)
{
#if SWITCH_FRAME_TIMELINE
	out->firstSubmit = __atomic_exchange_n(&tgm_frame_gpu.first, 0, __ATOMIC_RELAXED);
	out->lastSubmit = __atomic_exchange_n(&tgm_frame_gpu.last, 0, __ATOMIC_RELAXED);
	out->submits = __atomic_exchange_n(&tgm_frame_gpu.submits, 0, __ATOMIC_RELAXED);
	out->others = __atomic_exchange_n(&tgm_frame_gpu.others, 0, __ATOMIC_RELAXED);
	out->execNs = __atomic_exchange_n(&tgm_frame_gpu.exec_ns, 0, __ATOMIC_RELAXED);
	out->imports = __atomic_exchange_n(&tgm_frame_gpu.imports, 0, __ATOMIC_RELAXED);
	out->binds = __atomic_exchange_n(&tgm_frame_gpu.binds, 0, __ATOMIC_RELAXED);
	out->allocs = __atomic_exchange_n(&tgm_frame_gpu.allocs, 0, __ATOMIC_RELAXED);
	out->frees = __atomic_exchange_n(&tgm_frame_gpu.frees, 0, __ATOMIC_RELAXED);
	out->importNs = __atomic_exchange_n(&tgm_frame_gpu.import_ns, 0, __ATOMIC_RELAXED);
	out->bindNs = __atomic_exchange_n(&tgm_frame_gpu.bind_ns, 0, __ATOMIC_RELAXED);
	out->allocNs = __atomic_exchange_n(&tgm_frame_gpu.alloc_ns, 0, __ATOMIC_RELAXED);
	out->cleanNs = __atomic_exchange_n(&tgm_frame_gpu.clean_ns, 0, __ATOMIC_RELAXED);
	out->cleanBytes = __atomic_exchange_n(&tgm_frame_gpu.clean_bytes, 0, __ATOMIC_RELAXED);
#else
	memset(out, 0, sizeof(*out));
#endif
}

/* Present order: held by a user submission from its present wait to its kick, and by the present
 * from its snapshot of the user channels to its kick, so every user submission is either in a present's snapshot (the
 * copy waits for it) or kicked after that present (it waits for the copy). */

/* One unsettled dependency's acquire. A refusal leaves the acquires already pushed for earlier
 * tokens in the job's room, which the caller's rollback takes back with the rest. */
static int backing_dependency(struct tgm_chan *chan, const struct switch_gpu_backing_token *token)
{
	if (token->engine == SWITCH_GPU_ENGINE_GM20B) {
		struct switch_gpu_live_info source;
		u64 va;

		if (!chan->vm->fences_va || token->value > UINT32_MAX ||
		    !switch_gpu_live_dir_find(&tgm_live_dir, token->queue, &source) ||
		    source.fence_offset >= TGM_FENCE_BYTES ||
		    token->reset_generation != (source.id >> 32) + 1)
			return -ENODEV;
		va = chan->vm->fences_va + source.fence_offset;
		PUSH_MTHD(&chan->chan.push, NV906F, SEMAPHOREA, upper_32_bits(va), SEMAPHOREB,
			  lower_32_bits(va), SEMAPHOREC, (u32)token->value, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, ACQ_GEQ) |
				  NVDEF(NV906F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED));
		if (chan->high)
			tgm_hold_need(tgm_gpu.device, source.chid);
	} else if (token->engine == SWITCH_GPU_ENGINE_PROMISE) {
		const u64 va = chan->vm->fences_va + token->queue;

		if (!chan->vm->fences_va || token->queue >= TGM_FENCE_BYTES ||
		    token->value > UINT32_MAX)
			return -ENODEV;
		PUSH_MTHD(&chan->chan.push, NV906F, SEMAPHOREA, upper_32_bits(va), SEMAPHOREB,
			  lower_32_bits(va), SEMAPHOREC, (u32)token->value, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, ACQ_GEQ) |
				  NVDEF(NV906F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED));
		if (chan->high) {
			const u32 slot = (u32)(token->queue / TGM_FENCE_SLOT);
			u32 word;

			for (word = 0; word < SWITCH_GPU_LIVE_SLOTS / 64u; ++word) {
				u64 bits = __atomic_load_n(&tgm_live_dir.live_mask[word],
							   __ATOMIC_ACQUIRE);

				while (bits) {
					const u32 chid = word * 64u + (u32)__builtin_ctzll(bits);
					struct switch_gpu_live_info source;

					bits &= bits - 1u;
					if (chid != chan->chid &&
					    switch_gpu_live_dir_read_entry(&tgm_live_dir, chid,
									   &source) &&
					    source.fence_offset < TGM_FENCE_BYTES &&
					    source.fence_offset / TGM_FENCE_SLOT == slot)
						tgm_hold_need(tgm_gpu.device, source.chid);
				}
			}
		}
	} else if (token->engine == SWITCH_GPU_ENGINE_VIC ||
		   token->engine == SWITCH_GPU_ENGINE_NVDEC ||
		   token->engine == SWITCH_GPU_ENGINE_DISPLAY ||
		   token->engine == SWITCH_GPU_ENGINE_NVENC) {
		u32 words[TGM_SYNCPT_WAIT_DWORDS];
		u32 n;
		if (token->queue > 255)
			return -EINVAL;
		tgm_syncpt_wait(words, token->queue, (u32)token->value);
		for (n = 0; n < TGM_SYNCPT_WAIT_DWORDS; ++n)
			PUSH_DATA(&chan->chan.push, words[n]);
	} else {
		return -EOPNOTSUPP;
	}
	return 0;
}

static u32 backing_unsettled(const struct switch_gpu_backing_token *tokens, u32 count,
			     u32 *unsettled)
{
	u32 promises = 0;
	u32 i;

	for (i = 0; i < count; ++i)
		if (!switch_gpu_backing_token_status(&tokens[i])) {
			unsettled[i / 32] |= 1u << (i % 32);
			promises += tokens[i].engine == SWITCH_GPU_ENGINE_PROMISE;
		}
	return promises;
}

static int backing_waits(struct tgm_chan *chan, const struct switch_gpu_backing_token *tokens,
			 u32 count, const u32 *unsettled)
{
	u32 i;
	int ret = 0;

	for (i = 0; !ret && i < count; ++i)
		if (unsettled[i / 32] & (1u << (i % 32)))
			ret = backing_dependency(chan, &tokens[i]);
	return ret;
}

int tgm_backing_dependencies(struct tgm_chan *chan, const struct switch_gpu_backing_token *tokens,
			     u32 count)
{
	u32 unsettled[(TegraGM20BMaxJobDependencies + 31) / 32];

	if (!count)
		return 0;
	if (count > TegraGM20BMaxJobDependencies)
		return -E2BIG;
	memset(unsettled, 0, ((count + 31u) / 32u) * sizeof(unsettled[0]));
	const u32 promises = backing_unsettled(tokens, count, unsettled);
	const int ret = backing_waits(chan, tokens, count, unsettled);
	if (!ret && promises)
		switch_gpu_chan_park_promises_locked(chan, tokens, count, unsettled);
	return ret;
}

/* A job's user entries and internal fences (SwitchGpuJobFences.h), in chan_exec's reserved room. */
struct chan_job {
	struct tgm_chan *chan;
	const struct tgm_push *pushes;
	u32 first;        /* the GPFIFO entry the current batch starts at, for the hang log */
	int unprefetched; /* the first push follows the L2 and TLB maintenance */
};

/* Inlined into both copies of chan_exec_body, as it was into chan_exec alone: a call per GPFIFO entry otherwise. */
static inline __attribute__((always_inline)) void chan_job_entry(void *context, u32 i)
{
	struct chan_job *job = context;
	struct tgm_chan *chan = job->chan;
	const struct tgm_push *pushes = job->pushes;

	gm20b_gpfifo_push(&chan->chan, false, pushes[i].va, pushes[i].dwords << 2,
			  pushes[i].no_prefetch || (job->unprefetched && !i));
}

/* A batch's end inside a job: the WFI release of its seqno, as an entry of the job's kick (deferred: no GP_PUT write; the
 * entry keeps it between the batches). No interrupt: nothing waits on a batch alone. The job's own fence announces it,
 * and the stuck rule reads it from the fence word (chan_progress_ns). */
static void chan_job_fence(void *context, u32 seqno)
{
	struct chan_job *job = context;
	struct tgm_chan *chan = job->chan;
	struct nvif_push *push = &chan->chan.push;

	tgm_hang_log_submit(&chan->hang, seqno, job->first, chan->chan.gpfifo.cur);
	if (stamps_on())
		push_stamp(push, chan_stamps_va(chan, seqno) + offsetof(struct tgm_stamps, end),
			   seqno);
	/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
	/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
	PUSH_MTHD(push, NV906F, SEMAPHOREA,
		  NVVAL(NV906F, SEMAPHOREA, OFFSET_UPPER, upper_32_bits(chan->fence_gpu)),
		  SEMAPHOREB, lower_32_bits(chan->fence_gpu), SEMAPHOREC, seqno, SEMAPHORED,
		  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 4BYTE));
	/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
	gm20b_push_kick(&chan->chan);
	job->first = chan->chan.gpfifo.cur;
}

/* The room chan_exec reserves, and the one a waiter for it (switch_gpu_chan_wait_submission_room) waits for: one
 * computation, so a waiter that returns leaves room the retried submission finds. nouveau_exec_job_run(): every user
 * entry plus our fence push and, each kicked as its own entry before them, a present wait and (stats) a start stamp,
 * one more nvif GET semaphore with each. A profile's stamps: an entry each, a stamp and a GET semaphore. A profile is
 * given up (*prof NULL) where chan_exec gives it up; one whose completion the stats' interrupt pass no longer looks at
 * (more than CHAN_NSTAMPS behind) does not hold the channel's. */
static void chan_submission_room(struct tgm_chan *chan, const struct tgm_push *pushes, u32 count,
				 u32 dependency_count, u32 job_fences, const struct tgm_prof **prof,
				 u32 *entries, u32 *words)
{
	(void)chan;
	(void)pushes;
	*prof = NULL;
	*entries = count + 6 + job_fences + CHAN_WAKE_ENTRIES + 1;
	*words = CHAN_FENCE_DWORDS + 64 + 5 * (dependency_count + 1) +
		 SWITCH_GPU_FENCE_POINT_DWORDS * job_fences + CHAN_WAKE_DWORDS + 16 +
		 5 * SWITCH_GPU_MAX_RELEASES;
}

/* SubmitJob's acquires on the latest set job of the connection's other channels, in the same entry as the dependencies:
 * a sibling shares the waiter's address space, so its fence_gpu is that word's VA here. */
static inline __attribute__((always_inline)) void
chan_sibling_waits(struct tgm_chan *chan, const struct switch_gpu_sibling_wait *siblings, u32 count)
{
	u32 i;

	for (i = 0; i < count; ++i) {
		const struct tgm_chan *source = siblings[i].source;
		const u64 fence_gpu = source ? source->fence_gpu : siblings[i].fence_gpu;
		/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
		/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
		PUSH_MTHD(&chan->chan.push, NV906F, SEMAPHOREA, upper_32_bits(fence_gpu),
			  SEMAPHOREB, lower_32_bits(fence_gpu), SEMAPHOREC, siblings[i].seqno,
			  SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, ACQ_GEQ) |
				  NVDEF(NV906F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED));
		/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
		if (chan->high && source)
			tgm_hold_need(tgm_gpu.device, source->chid);
	}
}

/* A job's acquires on event words, in the dependencies' entry: every address space maps the fence pool (tgm_fences_map). */
static inline __attribute__((always_inline)) void
chan_word_waits(struct tgm_chan *chan, const struct switch_gpu_word_wait *words, u32 count)
{
	u32 i;

	for (i = 0; i < count; ++i) {
		const u64 va = chan->vm->fences_va + words[i].pool;
		/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
		/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
		PUSH_MTHD(&chan->chan.push, NV906F, SEMAPHOREA, upper_32_bits(va), SEMAPHOREB,
			  lower_32_bits(va), SEMAPHOREC, words[i].payload, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, ACQ_GEQ) |
				  NVDEF(NV906F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED));
		/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
		if (chan->high && words[i].queue) {
			struct switch_gpu_live_info source;
			if (switch_gpu_live_dir_find(&tgm_live_dir, words[i].queue, &source))
				tgm_hold_need(tgm_gpu.device, source.chid);
		}
	}
}

static int words_valid(const struct tgm_chan *chan, const struct switch_gpu_word_wait *words,
		       u32 count)
{
	u32 i;

	/* the job's event waits and the kernel's own pack image wait (TegraGM20BUserClientJobSubmit.cpp) */
	if (count && (!chan->vm->fences_va || count > TegraGM20BMaxJobEvents + 1))
		return 0;
	for (i = 0; i < count; ++i)
		if ((words[i].pool & 3) || words[i].pool >= TGM_FENCE_BYTES)
			return 0;
	return 1;
}

/* An ordered `owned` keeps the ownership order from its begin: its records go up once nothing can fail the job, and
 * the order goes once the channel's submitted seqno names the job (chan_fence_job). Nothing else here takes the order. */
static inline __attribute__((always_inline)) int
chan_exec_body(struct tgm_chan *chan, const struct tgm_push *pushes, uint32_t count,
	       uint32_t *seqno, const struct tgm_prof *prof,
	       const struct switch_gpu_backing_token *dependencies, u32 dependency_count,
	       int may_wait, u32 visibility, const struct switch_gpu_sibling_wait *siblings,
	       u32 sibling_count, const struct switch_gpu_word_wait *word_waits,
	       u32 word_wait_count, const struct switch_gpu_release *releases, u32 release_count,
	       struct switch_gpu_backing_transaction *owned, int validated_fences)
{
	u64 start = SWITCH_FRAME_TIMELINE ? nvxnu_nanotime() : 0;
	u32 i = 0;
	u32 fences = 0;
	u32 last = 0;
	struct chan_job job = {0};
	struct switch_gpu_job_emitter emitter = {&job, chan_job_entry, chan_job_fence};
	int ret = 0;
	int tlb = 0;
	int l2_flush_inval = 0;
	int l2_inval = 0;
	u32 unsettled[(TegraGM20BMaxJobDependencies + 31) / 32];
	u32 promises = 0;
	u32 ring_cur;
	int ring_free;
	u32 *push_bgn, *push_cur, *push_end, *push_seg;
	u32 *acquires_bgn = NULL;
	u32 entries, words;
	u32 bind_target = 0;
	u64 bind_va = 0;
	int bind = 0;
	int waits = 0;
#if TGM_STATS
	u8 foreign = 0;
#endif
	int host_written = !(visibility & SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT) ||
			   (visibility & SWITCH_GPU_SUBMIT_HOST_WRITTEN);
	int external = !(visibility & SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT) ||
				       (visibility & SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY)
			       ? 1
		       : (visibility & SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY)
			       ? TGM_FENCE_VOLATILE_WRITES
		       : !chan->visible_cpu ? 1
					    : 0;
	int quiet = (visibility & SWITCH_GPU_SUBMIT_QUIET) &&
		    __atomic_load_n(&chan->wake, __ATOMIC_ACQUIRE);

	if (stats_on() && (visibility & SWITCH_GPU_SUBMIT_QUIET) && !quiet && count)
		tgm_stats_loud(chan, SWITCH_GPU_LOUD_NO_WAKE);

	if (chan->error)
		return -EIO;
	if (validated_fences >= 0) {
		fences = (u32)validated_fences;
	} else {
		for (i = 0; i < count; ++i)
			if (pushes[i].reserved || (pushes[i].incomplete &&
						   (i + 1 == count || !pushes[i + 1].no_prefetch)))
				return -EINVAL;
		ret = switch_gpu_job_fences(pushes, count, &fences);
		if (ret)
			return ret;
	}
	if (!count && !(visibility & SWITCH_GPU_SUBMIT_FORCE_FENCE)) {
		if (owned)
			switch_gpu_backing_commit(owned);
		*seqno = chan->submitted;
		return 0;
	}
	if (count > TegraGM20BMaxJobPushes || dependency_count > TegraGM20BMaxJobDependencies ||
	    sibling_count > SWITCH_GPU_MAX_SIBLINGS || release_count > SWITCH_GPU_MAX_RELEASES)
		return -E2BIG;
	if (!words_valid(chan, word_waits, word_wait_count))
		return -ENODEV;
	if (may_wait) {
		idle_wake();
		tgm_chan_ramfc_kick(chan);
	}
	/* from its first submission: a channel made before its connection's GPU priority came (the compositor's, at boot)
	 * is never held for the compositor's own frame */
	if (chan->app && !chan->high && !chan->tracked) {
		WRITE_ONCE(chan->tracked, 1);
		tgm_hold_track(tgm_gpu.device, chan->chid, 1);
	}
	chan_submission_room(chan, pushes, count,
			     dependency_count + sibling_count + word_wait_count, fences, &prof,
			     &entries, &words);
	ring_cur = chan->chan.gpfifo.cur;
	ring_free = chan->chan.gpfifo.free;
	push_bgn = chan->chan.push.bgn;
	push_cur = chan->chan.push.cur;
	push_end = chan->chan.push.end;
	push_seg = chan->chan.push.seg;
	chan->chan.defer_kick = true;
	ret = gm20b_ring_reserve(&chan->chan, entries, words);
	while (ret == -EAGAIN && may_wait) {
		chan->chan.defer_kick = false;
		ret = tgm_chan_wait_ready(chan, entries, words);
		if (ret == -ETIMEDOUT && tgm_gpu.stage >= 3) {
			tgm_chan_stalled(chan, "exec: GPFIFO still full after 1 s", chan->submitted,
					 NSEC_PER_SEC);
		}
		if (ret)
			return READ_ONCE(chan->error) ? -EIO : ret == -ETIMEDOUT ? -EBUSY : ret;
		ring_cur = chan->chan.gpfifo.cur;
		ring_free = chan->chan.gpfifo.free;
		push_bgn = chan->chan.push.bgn;
		push_cur = chan->chan.push.cur;
		push_end = chan->chan.push.end;
		push_seg = chan->chan.push.seg;
		chan->chan.defer_kick = true;
		ret = gm20b_ring_reserve(&chan->chan, entries, words);
	}
	if (ret)
		goto rollback;
	acquires_bgn = chan->chan.push.cur;
	if (dependency_count) {
		memset(unsettled, 0, ((dependency_count + 31u) / 32u) * sizeof(unsettled[0]));
		promises = backing_unsettled(dependencies, dependency_count, unsettled);
		ret = backing_waits(chan, dependencies, dependency_count, unsettled);
		if (ret)
			goto rollback;
	}
	if (sibling_count)
		chan_sibling_waits(chan, siblings, sibling_count);
	if (word_wait_count)
		chan_word_waits(chan, word_waits, word_wait_count);
	/* a VA rebound over work still queued: nothing after the bind runs before retirement switched its PTEs; the TLB
	 * invalidate below runs after this acquire */
	bind = !chan->kernel && bind_pending(chan->vm, &bind_target, &bind_va);
	if (bind && chan->bind_capped && (s32)(bind_target - chan->bind_cap) > 0) {
		const volatile u32 *cpu = __atomic_load_n(&chan->vm->bind_cpu, __ATOMIC_ACQUIRE);

		bind_target = chan->bind_cap;
		bind = cpu && (s32)(__atomic_load_n(cpu, __ATOMIC_ACQUIRE) - bind_target) < 0;
	}
	if (bind)
		PUSH_MTHD(&chan->chan.push, NV906F, SEMAPHOREA, upper_32_bits(bind_va), SEMAPHOREB,
			  lower_32_bits(bind_va), SEMAPHOREC, bind_target, SEMAPHORED,
			  NVDEF(NV906F, SEMAPHORED, OPERATION, ACQ_GEQ) |
				  NVDEF(NV906F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED));
	waits = chan->chan.push.cur != acquires_bgn;
#if TGM_STATS
	WRITE_ONCE(chan->stat_sub_ptimer[(chan->submitted + 1) % CHAN_NSTAMPS],
		   tgm_clock_ptimer_now());
#endif
	if (chan_stamps_on(chan)) {
		push_stamp(&chan->chan.push,
			   chan_stamps_va(chan, chan->submitted + 1) +
				   offsetof(struct tgm_stamps, start),
			   chan->submitted + 1);
	} else if (chan->high) {
		waits = 1;
	}
	/* The L2 first: page-table lines a GPU-ordered map wrote around (TegraGM20BTlb.h) go before the TLB refetches. */
	{
		const int tlb_kind = tgm_tlb_take(&chan->tlb, &chan->vm->tlb);
		const int tlb_all = (visibility & SWITCH_GPU_SUBMIT_TLB_INVAL_ALL) != 0;
		const int tlb_full = tlb_kind == TGM_TLB_UNMAP || bind || tlb_all;

		tlb = tlb_kind != TGM_TLB_NONE || bind || tlb_all;
		l2_flush_inval = (visibility & SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE) != 0;
		l2_inval = (l2_on() && host_written) || tlb || l2_flush_inval;
		if (l2_inval) {
			tgm_stats_l2_inval(chan, l2_on() && host_written, tlb);
			/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
			/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
			if (tlb_full) {
				PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_WFI, 0);
				PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_FB_FLUSH, 0);
			}
			if (tlb_full || l2_flush_inval) {
				PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_MEM_OP_C, 0,
					  NVB06F_MEM_OP_D,
					  NVB06F_MEM_OP_D_OPERATION_L2_FLUSH_DIRTY);
			}
			if (tlb_full)
				PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_FB_FLUSH, 0);
			PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_MEM_OP_C, 0, NVB06F_MEM_OP_D,
				  NVB06F_MEM_OP_D_OPERATION_L2_SYSMEM_INVALIDATE);
			if (tlb_all)
				chan_push_tlb_inval(&chan->chan.push, NULL);
			else if (tlb)
				chan_push_tlb_inval(&chan->chan.push, chan->vm);
			/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
		}
	}
	if (chan->chan.push.cur != chan->chan.push.bgn)
		gm20b_push_kick(&chan->chan);
	if (promises)
		switch_gpu_chan_park_promises_locked(chan, dependencies, dependency_count,
						     unsettled);
#if TGM_STATS
	foreign = chan_note_foreign(chan, dependencies, dependency_count, unsettled, word_waits,
				    word_wait_count);
#endif
	if (owned)
		switch_gpu_backing_publish(owned);
	job.chan = chan;
	job.pushes = pushes;
	job.first = chan->chan.gpfifo.cur;
	job.unprefetched = l2_inval;
#if TGM_STATS
	WRITE_ONCE(chan->stat_job[(chan->submitted + 1) % CHAN_NSTAMPS].last,
		   chan->submitted + 1 + fences);
	WRITE_ONCE(chan->stat_job[(chan->submitted + 1) % CHAN_NSTAMPS].first, chan->submitted + 1);
#endif
	last = switch_gpu_job_emit(pushes, count, chan->submitted, &emitter);
	tgm_hang_log_submit(&chan->hang, last, job.first, chan->chan.gpfifo.cur);

#if TGM_STATS
	chan_set_foreign(chan, chan->submitted + 1, last, foreign);
#endif
	*seqno = chan_fence_job(chan, external, chan->submitted + 1, last, quiet, releases,
				release_count, owned, waits);
#if SWITCH_FRAME_TIMELINE || (defined(SWITCH_STATS_SCHED) && SWITCH_STATS_SCHED)
	if (!chan->kernel)
		frame_submitted(chan, *seqno, start);
#else
	(void)start;
	(void)frame_submitted;
#endif
#if TGM_STATS
	tgm_stats_tick();
#endif
	return 0;

rollback:
	chan->chan.gpfifo.cur = ring_cur;
	chan->chan.gpfifo.free = ring_free;
	chan->chan.push.bgn = push_bgn;
	chan->chan.push.cur = push_cur;
	chan->chan.push.end = push_end;
	chan->chan.push.seg = push_seg;
	chan->chan.defer_kick = false;
	return ret;
}

static int chan_exec(struct tgm_chan *chan, const struct tgm_push *pushes, uint32_t count,
		     uint32_t *seqno, const struct tgm_prof *prof,
		     const struct switch_gpu_backing_token *dependencies, u32 dependency_count,
		     int may_wait, u32 visibility)
{
	return chan_exec_body(chan, pushes, count, seqno, prof, dependencies, dependency_count,
			      may_wait, visibility, NULL, 0, NULL, 0, NULL, 0, NULL, -1);
}

int tgm_chan_exec(struct tgm_chan *chan, const struct tgm_push *pushes, uint32_t count,
		  uint32_t *seqno, const struct tgm_prof *prof)
{
	int ret = 0;

	if (READ_ONCE(tgm_gpu.shutting_down))
		return -ENODEV;
	tgm_gate_enter();
	ret = chan_exec(chan, pushes, count, seqno, prof, NULL, 0, 1, 0);
	gate_leave();
	return ret;
}

void switch_gpu_chan_bind_cap(struct tgm_chan *chan, uint32_t epoch)
{
	if (!chan)
		return;
	chan->bind_cap = epoch;
	chan->bind_capped = 1;
}

static int chan_submit_enter(struct tgm_chan *chan, bool wait)
{
	if (wait)
		tgm_gate_enter();
	else if (!gate_try())
		return -EBUSY;
	idle_wake();
	tgm_chan_ramfc_kick(chan);
	return 0;
}

void switch_gpu_chan_submit_enter(struct tgm_chan *chan)
{
	(void)chan_submit_enter(chan, true);
}

int switch_gpu_chan_submit_try_enter(struct tgm_chan *chan)
{
	return chan_submit_enter(chan, false);
}

void switch_gpu_chan_submit_leave(void)
{
	gate_leave();
}

int switch_gpu_chan_wait_submission_room(struct tgm_chan *chan, const struct tgm_push *pushes,
					 u32 count, u32 dependency_count,
					 const struct tgm_prof *prof)
{
	u32 fences = 0;
	u32 entries = 0;
	u32 words = 0;
	int ret;
	if (count > TegraGM20BMaxJobPushes || dependency_count > TegraGM20BMaxJobDependencies)
		return -E2BIG;
	if (switch_gpu_job_fences(pushes, count, &fences))
		return -EINVAL;
	chan_submission_room(chan, pushes, count, dependency_count, fences, &prof, &entries,
			     &words);
	ret = tgm_chan_wait_ready(chan, entries, words);
	if (ret == -ETIMEDOUT && tgm_gpu.stage >= 3)
		tgm_chan_stalled(chan, "exec: GPFIFO still full after 1 s", chan->submitted,
				 NSEC_PER_SEC);
	return READ_ONCE(chan->error) ? -EIO : ret == -ETIMEDOUT ? -EBUSY : ret;
}

int switch_gpu_chan_exec(struct tgm_chan *chan, const struct tgm_push *pushes, uint32_t count,
			 const struct switch_gpu_backing_token *dependencies,
			 uint32_t dependency_count, uint32_t *seqno, const struct tgm_prof *prof)
{
	return chan_exec(chan, pushes, count, seqno, prof, dependencies, dependency_count, 0, 0);
}

int switch_gpu_chan_exec_visibility(struct tgm_chan *chan, const struct tgm_push *pushes, u32 count,
				    const struct switch_gpu_backing_token *dependencies,
				    u32 dependency_count, u32 *seqno, const struct tgm_prof *prof,
				    u32 visibility)
{
	return chan_exec(chan, pushes, count, seqno, prof, dependencies, dependency_count, 0,
			 visibility);
}

int switch_gpu_chan_exec_events(struct tgm_chan *chan, const struct tgm_push *pushes, u32 count,
				const struct switch_gpu_backing_token *dependencies,
				u32 dependency_count,
				const struct switch_gpu_sibling_wait *siblings, u32 sibling_count,
				const struct switch_gpu_word_wait *words, u32 word_count,
				u32 *seqno, const struct tgm_prof *prof, u32 visibility,
				const struct switch_gpu_release *releases, u32 release_count,
				struct switch_gpu_backing_transaction *owned)
{
	return chan_exec_body(chan, pushes, count, seqno, prof, dependencies, dependency_count, 0,
			      visibility, siblings, sibling_count, words, word_count, releases,
			      release_count, owned, -1);
}

int switch_gpu_chan_exec_events_validated(
	struct tgm_chan *chan, const struct tgm_push *pushes, u32 count, u32 fences,
	const struct switch_gpu_backing_token *dependencies, u32 dependency_count,
	const struct switch_gpu_sibling_wait *siblings, u32 sibling_count,
	const struct switch_gpu_word_wait *words, u32 word_count, u32 *seqno,
	const struct tgm_prof *prof, u32 visibility, const struct switch_gpu_release *releases,
	u32 release_count, struct switch_gpu_backing_transaction *owned)
{
	return chan_exec_body(chan, pushes, count, seqno, prof, dependencies, dependency_count, 0,
			      visibility, siblings, sibling_count, words, word_count, releases,
			      release_count, owned, (int)fences);
}

int switch_gpu_chan_exec_job(struct tgm_chan *chan, const struct tgm_push *pushes, u32 count,
			     const struct switch_gpu_backing_token *dependencies,
			     u32 dependency_count, const struct switch_gpu_sibling_wait *siblings,
			     u32 sibling_count, u32 *seqno, const struct tgm_prof *prof,
			     u32 visibility, const struct switch_gpu_release *releases,
			     u32 release_count)
{
	return switch_gpu_chan_exec_events(chan, pushes, count, dependencies, dependency_count,
					   siblings, sibling_count, NULL, 0, seqno, prof,
					   visibility, releases, release_count, NULL);
}

void switch_gpu_chan_event_releases(struct tgm_chan *chan, u32 seqno)
{
	WRITE_ONCE(chan->event_through, seqno);
}

int switch_gpu_chan_has_syncpt(const struct tgm_chan *chan)
{
	return chan && chan->timeline && switch_gpu_timeline_has_syncpt(chan->timeline);
}
