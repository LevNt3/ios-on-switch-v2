// SPDX-License-Identifier: MIT
// Channel creation and teardown, timeslices and fence pages.
#include "gpu_internal.h"
#include "SwitchGpuChannelEpoch.h"

#define CHAN_SEMA_BYTES 0x1000
#define CHAN_BYTES (CHAN_PUSH_BYTES + CHAN_GPFIFO_BYTES + CHAN_SEMA_BYTES)

/* A channel's fence and room waiters (WaitFence, sync_for_cpu, its teardown, a submission waiting for room) sleep on its
 * word and wake only once its fence reaches the lowest seqno one of them waits for; the interrupt pass's own nvxnu_wake()
 * at its end wakes the rest (system sleep's drain, nvkm's waits), and only while one sleeps. */
static void chan_wake_waiters(struct tgm_chan *chan)
{
	u32 done = tgm_chan_completed(chan);

	if (done == chan->woken_done)
		return;
	chan->woken_done = done;
	if (SWITCH_FRAME_TIMELINE && !chan->kernel)
		nvxnu_kdebug(SWITCH_KDBG_GPU_DONE, chan->chid, done, chan->critical);
	if (switch_gpu_waiter_reached(&chan->wanted, done))
		chan_wake_all_waiters(chan, 1);
}

void tgm_chan_want(struct tgm_chan *chan, uint32_t seqno)
{
	switch_gpu_waiter_want(&chan->wanted, seqno);
	tgm_chan_need(chan, seqno);
}

int tgm_chan_announced(struct tgm_chan *chan, uint32_t seqno)
{
	int announced = 0;
	const u32 end = switch_gpu_jobs_announced_by(&chan->jobs, seqno, &announced);

	return announced && (s32)(tgm_chan_completed(chan) - end) >= 0;
}

struct switch_gpu_chan_table tgm_chan_table;
struct switch_gpu_live_dir tgm_live_dir;

#include "SwitchGpuChannelCompletion.h"

unsigned tgm_chans_completed(void)
{
	return chans_completed();
}

void tgm_chan_on_fence(struct tgm_chan *chan, void (*fenced)(void *arg), void *arg)
{
	chan->fenced_arg = arg;
	__atomic_store_n(&chan->fenced, fenced, __ATOMIC_RELEASE);
}

static void chan_free_tail(struct tgm_chan *chan)
{
	if (chan->high || chan->tracked)
		tgm_sched_forget(tgm_gpu.device, chan->chid);
	/* After the channel: until the teardown above took it off the runlist, the channel could still execute a job's
	 * increments (one whose fence never landed). Only now can the timeline's close hand its syncpoint on
	 * (SwitchGpuTimelineInternal.h syncpt_return_locked), so none of them lands on the next owner's. */
	switch_gpu_timeline_close(chan->timeline);
	chan->timeline = NULL;
	if (chan->ring)
		dma_free_attrs(&tgm_gpu_pdev.dev, CHAN_BYTES, chan->ring, chan->ring_pa, 0);
	kfree(chan->ring_pas);
	kfree(chan);
}

static void chan_free_shutdown(struct tgm_chan *chan)
{
	tgm_fault_unpublish(chan);
	switch_gpu_timeline_close(chan->timeline);
	chan->timeline = NULL;
}

static void chan_release_hw(struct tgm_chan *chan)
{
	struct nvkm_instobj_batch ltc_batch = {0, NULL};
	int i = 0;

	mutex_lock(&tgm_gpu.chan_lock);
	nvkm_instobj_batch_begin(tgm_gpu.device);
	nvif_event_dtor(&chan->kill);
	for (i = chan->nobj - 1; i >= 0; i--)
		nvif_object_dtor(&chan->obj[i]);
	nvif_object_unmap(&chan->user);
	nvif_object_dtor(&chan->user);
	ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
	mutex_unlock(&tgm_gpu.chan_lock);
	nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
	mutex_lock(&chan->vm->map_lock);
	nvkm_instobj_batch_begin(tgm_gpu.device);
	nvif_vmm_put(&chan->vm->vmm, &chan->ring_vma);
	ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
	mutex_unlock(&chan->vm->map_lock);
	nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
	if (chan->ring_mem) {
		struct tgm_mem *m = chan->ring_mem;
		mutex_lock(&tgm_gpu.mem_lock);
		mem_big_views_drop(m);
		nvif_mem_dtor(&m->mem);
		mutex_unlock(&tgm_gpu.mem_lock);
		kfree(m);
		chan->ring_mem = NULL;
	}
}

static void chan_free(struct tgm_chan *chan)
{
	u64 held = 0;

	if (READ_ONCE(tgm_gpu.shutting_down)) {
		chan_free_shutdown(chan);
		return;
	}
	tgm_gate_enter();
	if (READ_ONCE(tgm_gpu.shutting_down)) {
		gate_leave();
		chan_free_shutdown(chan);
		return;
	}
	held = stats_on() ? nvxnu_nanotime() : 0;
	tgm_fault_unpublish(chan);
	chan_release_hw(chan);
	if (stats_on()) {
		__atomic_fetch_add(&tgm_stats.lock_free, 1, __ATOMIC_RELAXED);
		stats_add(&tgm_stats.lock_free_sum, &tgm_stats.lock_free_max,
			  nvxnu_nanotime() - held);
	}
	gate_leave();
	switch_gpu_timeline_close(chan->timeline);
	chan->timeline = NULL;
	chan_free_tail(chan);
}

static int chan_new(struct tgm_vm *vm, const void *vm_owner, volatile uint32_t *fence_cpu,
		    uint64_t fence_gpu_va, const char *owner, int critical, int copy_only,
		    struct tgm_chan **pchan)
{
	static const u32 classes[5] = {MAXWELL_B, MAXWELL_COMPUTE_B, KEPLER_INLINE_TO_MEMORY_B,
				       FERMI_TWOD_A, MAXWELL_DMA_COPY_A};

	union {
		struct nvif_chan_v0 chan;
		u8 raw[sizeof(struct nvif_chan_v0) + 32];
	} args = {};

	union {
		struct nvif_event_v0 ev;
		u8 raw[sizeof(struct nvif_event_v0) + sizeof(struct nvif_chan_event_v0)];
	} kargs = {};
	struct nvif_chan_event_v0 *host = (struct nvif_chan_event_v0 *)kargs.ev.data;
	struct gf100_vmm_map_v0 margs = {.version = 0, .vol = 1};
	struct nvif_push *push = NULL;
	struct tgm_chan *chan = NULL;
	u64 runm = 0;
	u64 locked = 0;
	u32 i = 0;
	u32 npages = (u32)CHAN_BYTES >> PAGE_SHIFT;
	u32 bind_words[10];
	u32 bind_count = switch_gpu_channel_bind_words(bind_words, classes, copy_only);
	int ret = 0;

	if (tgm_gpu.stage < 2)
		return -ENODEV;
	/* BoFree's zombies wait for the claimant's channels only: a space is addressed by its claimant's alone */
	if (vm->owner != vm_owner)
		return -EINVAL;
	chan = kzalloc(sizeof(*chan), GFP_KERNEL);
	if (!chan)
		return -ENOMEM;
	chan->vm = vm;
	tgm_tlb_chan_init(&chan->tlb);
	chan->fence_cpu = fence_cpu;
	chan->fence_gpu = fence_gpu_va;
	chan->critical = critical;
	strscpy(chan->owner, owner, sizeof(chan->owner));
	/* a fence word only moves forward: a channel made in a slot continues its predecessor's sequence, so a semaphore
	 * acquire on the old seqno (the GPU present) is never left waiting for a word that went back to 0 */
	chan->submitted = READ_ONCE(*fence_cpu);
#if TGM_DEBUG_PROBES
	chan->timeslice = RAMFC_TIMESLICE_DEFAULT;
	chan->timeslice_at = chan->submitted;
	chan->timeslice_created = 1;
#endif
	chan->event_through = chan->submitted;
	switch_gpu_jobs_init(&chan->jobs, chan->submitted);
	switch_gpu_quiet_init(&chan->quiet, chan->submitted);
#if TGM_JOB_STAMPS
	chan->stat_done = chan->submitted;
#endif
	chan->woken_done = chan->submitted;
	chan->progress_done = chan->submitted;
	chan->seen_done = chan->submitted;
	chan->ring = dma_alloc_attrs(&tgm_gpu_pdev.dev, CHAN_BYTES, &chan->ring_pa, GFP_KERNEL,
				     DMA_ATTR_WRITE_COMBINE);
	chan->ring_pas = kcalloc(npages, sizeof(u64), GFP_KERNEL);
	chan->ring_mem = kzalloc(sizeof(*chan->ring_mem), GFP_KERNEL);
	if (!chan->ring || !chan->ring_pas || !chan->ring_mem) {
		kfree(chan->ring_mem);
		chan->ring_mem = NULL;
		chan_free_tail(chan);
		return -ENOMEM;
	}
	for (i = 0; i < npages; i++)
		chan->ring_pas[i] = chan->ring_pa + ((u64)i << PAGE_SHIFT);

	{
		struct nvkm_instobj_batch ltc_batch = {0, NULL};
		struct nvif_mem_ram_v0 rargs = {.version = 0, .dma = (dma_addr_t *)chan->ring_pas};

		chan->ring_mem->bytes = CHAN_BYTES;
		mutex_lock(&tgm_gpu.mem_lock);
		ret = nvif_mem_ctor_type(&tgm_gpu.mmu, "chanRing", NVIF_CLASS_MEM_GF100,
					 tgm_gpu.mem_type, PAGE_SHIFT, CHAN_BYTES, &rargs,
					 sizeof(rargs), &chan->ring_mem->mem);
		mutex_unlock(&tgm_gpu.mem_lock);
		if (ret) {
			kfree(chan->ring_mem);
			chan->ring_mem = NULL;
			goto fail;
		}
		mutex_lock(&vm->map_lock);
		nvkm_instobj_batch_begin(tgm_gpu.device);
		ret = nvif_vmm_get(&vm->vmm, ADDR, false, PAGE_SHIFT, 0, CHAN_BYTES,
				   &chan->ring_vma);
		if (!ret) {
			ret = nvif_vmm_map(&vm->vmm, chan->ring_vma.addr, CHAN_BYTES, &margs,
					   sizeof(margs), &chan->ring_mem->mem, 0);
			chan->ring_va = chan->ring_vma.addr;
		}
		ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
		mutex_unlock(&vm->map_lock);
		nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
		if (ret)
			goto fail;

		mutex_lock(&tgm_gpu.chan_lock);
		locked = stats_on() ? nvxnu_nanotime() : 0;
		nvkm_instobj_batch_begin(tgm_gpu.device);
		/* nouveau_channel_ctor(): GPFIFO channel on the GR runlist, in this VM, GPFIFO after the pushbuf */
		runm = nvif_fifo_runlist(&tgm_gpu.dev, NV_DEVICE_HOST_RUNLIST_ENGINES_GR);
		args.chan.version = 0;
		args.chan.namelen = 32;
		args.chan.runlist = runm ? __ffs64(runm) : 0;
		args.chan.runq = 0;
		args.chan.priv = 0;
		/* NOLINTNEXTLINE(bugprone-signed-bitwise): nouveau's BIT is int */
		args.chan.devm = BIT(0);
		args.chan.vmm = nvif_handle(&vm->vmm.object);
		args.chan.ctxdma = 0;
		args.chan.offset = chan->ring_va + CHAN_PUSH_BYTES;
		args.chan.length = CHAN_GPFIFO_BYTES;
		args.chan.huserd = 0;
		args.chan.ouserd = 0;
		snprintf((char *)args.chan.name, 32, "%s",
			 chan->owner); /* nvkm names it in its reports */
		ret = nvif_object_ctor(&tgm_gpu.dev.object, "chan", 0, MAXWELL_CHANNEL_GPFIFO_A,
				       &args, sizeof(args), &chan->user);
		chan->chid = args.chan.chid;
		if (ret)
			goto fail_chan;
		ret = nvif_object_map(&chan->user, NULL, 0); /* USERD (BAR1) for GP_PUT */
		if (ret)
			goto fail_chan;
		/* CE-only channels share the verified runlist but never instantiate a GR context. */
		for (i = switch_gpu_channel_first_object(copy_only); i < 5; i++) {
			ret = nvif_object_ctor(&chan->user, "obj", 0x00010000 + i, classes[i], NULL,
					       0, &chan->obj[chan->nobj]);
			if (ret) {
				pr_err("class %04x on channel: %d\n", classes[i], ret);
				goto fail_chan;
			}
			chan->nobj++;
		}
		host->version = 0;
		host->type = NVIF_CHAN_EVENT_V0_KILLED;
		ret = nvif_event_ctor(&chan->user, "chanKilled", args.chan.chid, tgm_chan_killed,
				      false, &kargs.ev, sizeof(kargs), &chan->kill);
		if (ret)
			goto fail_chan;
		ret = nvif_event_allow(&chan->kill);
		if (ret)
			goto fail_chan;
	fail_chan:
		ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
		if (stats_on()) {
			__atomic_fetch_add(&tgm_stats.lock_new, 1, __ATOMIC_RELAXED);
			stats_add(&tgm_stats.lock_new_sum, &tgm_stats.lock_new_max,
				  nvxnu_nanotime() - locked);
		}
		mutex_unlock(&tgm_gpu.chan_lock);
		nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
		if (ret)
			goto fail;
		ret = nvif_chan906f_ctor(&chan->chan, chan->user.map.ptr,
					 (u8 *)chan->ring + CHAN_PUSH_BYTES, CHAN_GPFIFO_BYTES,
					 chan->ring, chan->ring_va, CHAN_PUSH_BYTES,
					 (u8 *)chan->ring + CHAN_PUSH_BYTES + CHAN_GPFIFO_BYTES,
					 chan->ring_va + CHAN_PUSH_BYTES + CHAN_GPFIFO_BYTES);
		if (ret)
			goto fail;
		ret = tgm_chan_ramfc_open(chan, critical);
		if (ret)
			goto fail;
		if (critical && vm_owner)
			chan_prioritize(chan);
	}

	push = &chan->chan.push;
	ret = chan_push_wait(chan, bind_count);
	if (ret)
		goto fail;
	for (i = 0; i < bind_count; i++)
		PUSH_DATA(push, bind_words[i]);
	PUSH_KICK(push);
	WRITE_ONCE(chan->progress_held, tgm_hold_held_ns(chan->chid, nvxnu_nanotime()));
	chan->app = vm_owner != NULL && vm->connection != NULL;
	ret = switch_gpu_timeline_init();
	if (ret)
		goto fail;
	mutex_lock(&tgm_live_lock);
	chan->id = ++tgm_live_ids;
#if DEVELOPMENT || DEBUG
	switch_gpu_chan_named(chan);
#endif
	chan->timeline = switch_gpu_timeline_create(chan->id, chan->fence_cpu);
	if (!chan->timeline) {
		mutex_unlock(&tgm_live_lock);
		ret = -ENOMEM;
		goto fail;
	}
	list_add_tail(&chan->live, &tgm_live_chans);
	{
		const uintptr_t base = (uintptr_t)tgm_fence_pages.va;
		const uintptr_t ptr = (uintptr_t)chan->fence_cpu;
		const u32 fence_offset = base && ptr >= base && ptr - base < TGM_FENCE_BYTES
						 ? (u32)(ptr - base)
						 : SWITCH_GPU_LIVE_NO_FENCE;

		switch_gpu_live_dir_open(&tgm_live_dir, chan->chid, chan->id, fence_offset,
					 chan->fence_cpu, chan->vm, chan->submitted, chan->error);
	}
	switch_gpu_busy_open(&tgm_busy, chan->chid, chan->submitted);
	switch_gpu_busy_level(&tgm_busy, chan->chid, !chan->high);
	switch_gpu_chan_table_set(&tgm_chan_table, chan->chid, chan);
	tgm_fault_publish(chan);
	mutex_unlock(&tgm_live_lock);
	*pchan = chan;
	return 0;

fail:
	chan_release_hw(chan);
	chan_free_tail(chan);
	return ret;
}

/* The gate: its subchannel binds are kicked after tgm_gpu.lock is dropped. */
int tgm_chan_new(struct tgm_vm *vm, const void *vm_owner, volatile uint32_t *fence_cpu,
		 uint64_t fence_gpu_va, const char *owner, int critical, struct tgm_chan **pchan)
{
	int ret = 0;

	if (READ_ONCE(tgm_gpu.shutting_down))
		return -ENODEV;
	tgm_gate_enter();
	switch_gpu_channel_create_begins();
	ret = chan_new(vm, vm_owner, fence_cpu, fence_gpu_va, owner, critical, 0, pchan);
	switch_gpu_channel_create_ends();
	gate_leave();
	return ret;
}

int tgm_chan_new_copy(struct tgm_vm *vm, const void *vm_owner, volatile uint32_t *fence_cpu,
		      uint64_t fence_gpu_va, const char *owner, int critical,
		      struct tgm_chan **pchan)
{
	if (READ_ONCE(tgm_gpu.shutting_down))
		return -ENODEV;
	tgm_gate_enter();
	switch_gpu_channel_create_begins();
	const int ret = chan_new(vm, vm_owner, fence_cpu, fence_gpu_va, owner, critical, 1, pchan);
	switch_gpu_channel_create_ends();
	gate_leave();
	return ret;
}

static void chan_abandon(struct tgm_chan *chan)
{
	u64 now = nvxnu_nanotime();
	u64 end = now + TGM_ISOLATE_NVKM_NS;

	if (chan->kernel)
		tgm_chan_hung(chan, "channel destroy", chan->submitted, NSEC_PER_SEC);
	/* its owner is gone: the kill fails a dead client's work (WRITER_GONE), the compositor's too */
	WRITE_ONCE(chan->critical, 0);
	mutex_lock(&tgm_live_lock);
	tgm_chan_isolate(chan, HANG_REPORT "destroyed with its work still running 1 s later", now);
	mutex_unlock(&tgm_live_lock);
	for (;;) {
		u32 seq = nvxnu_wake_seq();
		if (__atomic_load_n(&chan->error, __ATOMIC_ACQUIRE))
			return;
		if (!nvxnu_idle(seq, end) && !__atomic_load_n(&chan->error, __ATOMIC_ACQUIRE)) {
			tgm_chan_hung(chan, "channel destroy: kill", chan->submitted,
				      nvxnu_nanotime() - now);
		}
	}
}

int tgm_chan_visible_at(struct tgm_chan *chan, uint32_t seqno)
{
	if (!chan || READ_ONCE(chan->error))
		return 0;
	if (!chan->visible_cpu)
		return (s32)(tgm_chan_completed(chan) - seqno) >= 0;
	return (s32)(__atomic_load_n(chan->visible_cpu, __ATOMIC_ACQUIRE) - seqno) >= 0;
}

#if TGM_DEBUG_PROBES
/* What closed channels counted, by process name (the last kept goes when a new name needs its place),
 * tgm_live_lock's */
#define TGM_JOBLESS_GONE 16

static struct {
	char owner[17];
	u64 jobless;
} jobless_gone[TGM_JOBLESS_GONE];

static unsigned int jobless_gone_next;

static void jobless_keep_locked(const struct tgm_chan *chan)
{
	unsigned int i = 0;

	if (!chan->stat_jobless)
		return;
	for (i = 0; i < TGM_JOBLESS_GONE; i++) {
		if (!strncmp(jobless_gone[i].owner, chan->owner, sizeof(chan->owner) - 1)) {
			jobless_gone[i].jobless += chan->stat_jobless;
			return;
		}
	}
	i = jobless_gone_next++ % TGM_JOBLESS_GONE;
	strscpy(jobless_gone[i].owner, chan->owner, sizeof(jobless_gone[i].owner));
	jobless_gone[i].jobless = chan->stat_jobless;
}

u64 tgm_chan_jobless_gone_locked(const char *owner)
{
	unsigned int i = 0;
	u64 jobless = 0;

	for (i = 0; i < TGM_JOBLESS_GONE; i++) {
		if (!strncmp(jobless_gone[i].owner, owner, sizeof(jobless_gone[i].owner) - 1))
			jobless += jobless_gone[i].jobless;
	}
	return jobless;
}

#endif

void tgm_chan_del(struct tgm_chan **pchan)
{
	struct tgm_chan *chan = *pchan;
	u32 waiter = 0;
	u64 end = 0;
	u64 held = 0;
	if (!chan)
		return;
	waiter = tgm_chan_waiter(chan);
	if (chan->app)
		tgm_hold_forget(chan->chid);
	/* bounded wait for idle (CONTRACT.md: <= 1 s), then nvkm tears the channel down (preempt + runlist). The caller owns
	 * the channel's submissions: a quiet last job gets its wake entry here. */
	end = nvxnu_nanotime() + NSEC_PER_SEC;
	if (!READ_ONCE(tgm_gpu.railed) && !READ_ONCE(tgm_gpu.shutting_down) &&
	    !nvxnu_irq_is_off()) {
		if ((s32)(tgm_chan_completed(chan) - chan->submitted) < 0 &&
		    switch_gpu_quiet_need(&chan->quiet, chan->submitted))
			tgm_chan_quiet_wake(chan);
		for (;;) {
			u32 seq = tgm_waiter_seq(waiter);
			switch_gpu_waiter_want(&chan->wanted, chan->submitted);
			if (__atomic_load_n(&chan->error, __ATOMIC_ACQUIRE) ||
			    (s32)(tgm_chan_completed(chan) - chan->submitted) >= 0 ||
			    READ_ONCE(tgm_gpu.railed) || READ_ONCE(tgm_gpu.shutting_down) ||
			    nvxnu_irq_is_off() || nvxnu_nanotime() >= end)
				break;
			if (!tgm_waiter_idle(waiter, seq, end) && !READ_ONCE(tgm_gpu.railed) &&
			    !READ_ONCE(tgm_gpu.shutting_down) &&
			    tgm_chan_announced(chan, chan->submitted))
				tgm_waiter_unwoken(waiter, seq, chan->submitted);
		}
	}
	/* tearing down a channel that still runs would free pages the GPU is using: its owner is gone, so it is killed
	 * as a hung client's is, and the teardown waits for that */
	if (tgm_gpu.stage >= 3 && !__atomic_load_n(&chan->error, __ATOMIC_ACQUIRE) &&
	    (s32)(tgm_chan_completed(chan) - chan->submitted) < 0) {
		if (!READ_ONCE(tgm_gpu.railed) && !READ_ONCE(tgm_gpu.shutting_down) &&
		    !nvxnu_irq_is_off())
			chan_abandon(chan);
		else
			tgm_chan_abort_offline(chan);
	}
	/* A watched producer whose fence passed with its pass still to come (an asked wake entry not taken yet) gets no
	 * pass of this channel after the teardown: the teardown hands the watch to its work item, as a kill does. */
	if (!chan->kernel)
		present_watch_fenced(chan, 1);
	switch_gpu_busy_close(&tgm_busy, chan->chid);
	mutex_lock(&tgm_live_lock);
	list_del(&chan->live);
#if TGM_DEBUG_PROBES
	jobless_keep_locked(chan);
#endif
	switch_gpu_live_dir_clear(&tgm_live_dir, chan->chid);
	mutex_unlock(&tgm_live_lock);
	tgm_chan_ramfc_drain();
	switch_gpu_chan_table_set(&tgm_chan_table, chan->chid, NULL);
	nvxnu_pass_barrier();
	/* A closing user channel leaves binding retirement unable to check its visibility word
	 * later, so flush L2 once here if its last work did not end externally visible. */
	if (tgm_gpu.stage >= 3 && !chan->kernel && tgm_gpu.device && tgm_gpu.device->ltc &&
	    !tgm_chan_visible_at(chan, chan->submitted) && !READ_ONCE(tgm_gpu.shutting_down) &&
	    !READ_ONCE(tgm_gpu.railed) && !nvxnu_irq_is_off() && gate_try()) {
		if (!READ_ONCE(tgm_gpu.shutting_down) && !READ_ONCE(tgm_gpu.railed) &&
		    !nvxnu_irq_is_off())
			nvkm_ltc_flush(tgm_gpu.device->ltc);
		gate_leave();
	}
	chan_free(chan);
	(void)held;
	*pchan = NULL;
	switch_gpu_channel_epoch_move();
	nvxnu_wword_wake(&tgm_waiter_words[waiter], 0);
}
struct fences_state tgm_fence_pages;
u64 tgm_fences_pas
	[TGM_FENCE_GPU_PAGES]; /* the range's GPU pages, for the address spaces that map all of it */

/* tgm_live_lock held: the fence range, made once and kept */
static int fences_alloc(void)
{
	u32 i = 0;

	if (tgm_fence_pages.va)
		return 0;
	tgm_fence_pages.va = tgm_pool_alloc(TGM_FENCE_BYTES, 0, &tgm_fence_pages.pa);
	if (!tgm_fence_pages.va)
		return -ENOMEM;
	for (i = 0; i < TGM_FENCE_GPU_PAGES; i++)
		tgm_fences_pas[i] = tgm_fence_pages.pa + i * PAGE_SIZE;
	return 0;
}

int tgm_fence_page_get(volatile uint32_t **va, uint64_t *pa)
{
	u32 i = 0;
	u32 n = 0;
	int ret = -ENOMEM;

	mutex_lock(&tgm_live_lock);
	for (n = 0; !fences_alloc() && n < TGM_FENCE_USER_PAGES; n++) {
		i = (tgm_fence_pages.next + n) % TGM_FENCE_USER_PAGES;
		if (__atomic_load_n(&tgm_fence_pages.used, __ATOMIC_ACQUIRE) & BIT_ULL(i))
			continue;
		__atomic_fetch_or(&tgm_fence_pages.used, BIT_ULL(i), __ATOMIC_ACQ_REL);
		__atomic_store_n(&tgm_fence_pages.refs[i], 1, __ATOMIC_RELEASE);
		__atomic_store_n(&tgm_fence_pages.owner[i], tgm_fence_pages.owner[i] + 1,
				 __ATOMIC_RELEASE);
		tgm_fence_pages.next = i + 1;
		memset((u8 *)tgm_fence_pages.va + i * TGM_FENCE_SLOT, 0, PAGE_SIZE);
		memset(tgm_fence_pages.made[i], 0, sizeof(tgm_fence_pages.made[i]));
		tgm_clock_anchors_fill(i);
		*va = (volatile uint32_t *)((u8 *)tgm_fence_pages.va + i * TGM_FENCE_SLOT);
		switch_gpu_channel_epoch_fill(*va);
		*pa = tgm_fence_pages.pa + i * TGM_FENCE_SLOT;
		ret = 0;
		break;
	}
	mutex_unlock(&tgm_live_lock);
	return ret;
}

void tgm_fence_page_put(const volatile uint32_t *va)
{
	switch_gpu_fence_put(va);
}

void switch_gpu_fence_hold(const volatile uint32_t *va)
{
	uintptr_t off = (uintptr_t)va - (uintptr_t)tgm_fence_pages.va;
	if (va && off / TGM_FENCE_SLOT < TGM_FENCE_USER_PAGES)
		__atomic_add_fetch(&tgm_fence_pages.refs[off / TGM_FENCE_SLOT], 1,
				   __ATOMIC_ACQ_REL);
}

volatile uint32_t *tgm_fence_word(uint32_t offset)
{
	return tgm_fence_pages.va && offset < TGM_FENCE_USER_PAGES * TGM_FENCE_SLOT && !(offset & 3)
		       ? (volatile uint32_t *)((u8 *)tgm_fence_pages.va + offset)
		       : NULL;
}

uint32_t tgm_fence_owner(uint32_t offset)
{
	return offset < TGM_FENCE_USER_PAGES * TGM_FENCE_SLOT
		       ? __atomic_load_n(&tgm_fence_pages.owner[offset / TGM_FENCE_SLOT],
					 __ATOMIC_ACQUIRE)
		       : 0;
}

uint32_t tgm_fence_offset(const volatile uint32_t *word)
{
	return (uint32_t)((uintptr_t)word - (uintptr_t)tgm_fence_pages.va);
}

void switch_gpu_fence_put(const volatile uint32_t *va)
{
	uintptr_t off = (uintptr_t)va - (uintptr_t)tgm_fence_pages.va;
	if (va && off / TGM_FENCE_SLOT < TGM_FENCE_USER_PAGES &&
	    !__atomic_sub_fetch(&tgm_fence_pages.refs[off / TGM_FENCE_SLOT], 1, __ATOMIC_ACQ_REL))
		__atomic_fetch_and(&tgm_fence_pages.used, ~BIT_ULL(off / TGM_FENCE_SLOT),
				   __ATOMIC_ACQ_REL);
}

uint64_t switch_gpu_chan_identity(struct tgm_chan *chan)
{
	return chan->id;
}

void switch_gpu_chan_token(struct tgm_chan *chan, uint32_t seqno,
			   struct switch_gpu_backing_token *token)
{
	switch_gpu_timeline_token(chan->timeline, seqno, token);
}

void switch_gpu_chan_next_token(struct tgm_chan *chan, struct switch_gpu_backing_token *token)
{
	switch_gpu_timeline_token(chan->timeline, chan->submitted + 1, token);
}

void switch_gpu_chan_job_token(struct tgm_chan *chan, uint32_t fences,
			       struct switch_gpu_backing_token *token)
{
	switch_gpu_timeline_token(chan->timeline, chan->submitted + fences + 1, token);
}

int tgm_fence_kernel(unsigned int which, volatile uint32_t **va, uint64_t *page_pa,
		     uint32_t *offset)
{
	const size_t off =
		TGM_FENCE_USER_PAGES * TGM_FENCE_SLOT + which * sizeof(struct TegraGM20BAbiFence);
	int ret = 0;

	if (which >= TGM_FENCE_KERNEL_CHANNELS)
		return -EINVAL;
	mutex_lock(&tgm_live_lock);
	ret = fences_alloc();
	mutex_unlock(&tgm_live_lock);
	if (ret)
		return ret;
	*va = (volatile uint32_t *)((u8 *)tgm_fence_pages.va + off);
	*page_pa = tgm_fence_pages.pa + (off & ~(PAGE_SIZE - 1));
	*offset = (u32)(off & (PAGE_SIZE - 1));
	return 0;
}

uint64_t tgm_fence_kernel_va(const struct tgm_vm *vm, unsigned int which)
{
	if (!vm || !vm->fences_va || which >= TGM_FENCE_KERNEL_CHANNELS)
		return 0;
	return vm->fences_va + TGM_FENCE_USER_PAGES * TGM_FENCE_SLOT +
	       which * sizeof(struct TegraGM20BAbiFence);
}

/* Every address space maps the whole fence pool read-only (tgm_fences_map, from tgm_vm_new), as the present's does, so a
 * job's semaphore acquires on other channels' fence words need no CPU wait. */
static DEFINE_MUTEX(fences_mem_lock);
struct tgm_mem *tgm_fences_mem; /* the whole pool as GPU memory, made once and kept */

int tgm_fences_map(struct tgm_vm *vm)
{
	int ret = 0;

	mutex_lock(&fences_mem_lock);
	if (!tgm_fences_mem) {
		/* the pool exists from the first connection on; make sure it does now */
		mutex_lock(&tgm_live_lock);
		ret = fences_alloc();
		mutex_unlock(&tgm_live_lock);
		if (!ret)
			ret = tgm_mem_new(vm, tgm_fences_pas, TGM_FENCE_GPU_PAGES, &tgm_fences_mem);
	}
	mutex_unlock(&fences_mem_lock);
	if (!ret)
		ret = tgm_vm_kmap_raw(vm, tgm_fences_mem, TGM_FENCE_BYTES, 1, &vm->fences_va);
	return ret;
}
