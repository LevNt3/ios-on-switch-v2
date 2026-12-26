// SPDX-License-Identifier: MIT
// The small helpers the gpu_*.c units inline: each has its own copy, so the submit and interrupt paths call none.
#pragma once
#include "gpu_internal.h"

static inline int badf(u32 v)
{
	return (v & 0xffff0000) == 0xbadf0000;
}

static inline void gate_wake_closer(void)
{
	mutex_lock(&tgm_gate_lock);
	nvxnu_wakeup(TGM_GATE_DRAINED);
	mutex_unlock(&tgm_gate_lock);
}

static inline enum tgm_gate_entry gate_try_enter(void)
{
	return tgm_gate_try_enter(&tgm_sc7_gate, (unsigned int)cpu_number());
}

/* In (1), or refused while the gate is shut (0). */
static inline int gate_try(void)
{
	enum tgm_gate_entry entry = gate_try_enter();

	if (entry == TGM_GATE_SHUT_WAKE)
		gate_wake_closer();
	return entry == TGM_GATE_IN;
}

static inline void gate_leave(void)
{
	if (tgm_gate_leave(&tgm_sc7_gate, (unsigned int)cpu_number()))
		gate_wake_closer();
}

/* Cacheable user mappings share GPU L2. Legacy submissions acquire CPU writes and publish DRAM at every fence.
 * Explicit jobs acquire only new CPU/external-engine memory epochs and page-table changes; internal completion
 * preserves execution order without forcing DRAM writeback. CPU, host1x and display consumers require external
 * visibility, published by an external fence or the retained-token bridge. Unmap flushes completed/failed writes
 * before any physical page can be reused. Volatile command/control mappings bypass L2 but still require the CPU's
 * pre-kick DSB and the shader/constant cache transitions in the command stream. */
static inline int l2_on(void)
{
	return 1;
}

static inline void mem_big_views_drop(struct tgm_mem *mem)
{
	while (mem->big_views) {
		struct switch_gpu_memory_view *view = mem->big_views;
		mem->big_views = view->next;
		nvif_mem_dtor(&view->mem);
		kfree(view);
	}
}

/* gpu_sync.c defines these for the rest of the driver; the units inline these copies of them (gnu_inline: a copy is
 * never emitted). Keep the two the same. */
extern inline __attribute__((gnu_inline)) uint32_t tgm_chan_completed(struct tgm_chan *chan)
{
	return READ_ONCE(*chan->fence_cpu);
}

/* 1 if the address space has a bind its channels' next submission must wait for (and *target, *va set) */
static inline int bind_pending(const struct tgm_vm *vm, u32 *target, u64 *va)
{
	const volatile u32 *cpu = __atomic_load_n(&vm->bind_cpu, __ATOMIC_ACQUIRE);

	if (!cpu)
		return 0;
	*target = __atomic_load_n(&vm->bind_target, __ATOMIC_ACQUIRE);
	*va = READ_ONCE(vm->bind_va);
	return (s32)(__atomic_load_n(cpu, __ATOMIC_ACQUIRE) - *target) < 0;
}

extern inline __attribute__((gnu_inline)) uint32_t tgm_chan_waiter(struct tgm_chan *chan)
{
	return (uint32_t)(chan->id % TGM_WAITERS);
}

/* pass: the interrupt pass, the one writer of the words' pass sequences (SwitchGpuWakeWord.h) */
static inline void chan_wake_all_waiters(struct tgm_chan *chan, int pass)
{
	u32 waiter = tgm_chan_waiter(chan);

	if (stats_on()) {
		__atomic_store_n(&tgm_waiter_woken_ns[waiter], nvxnu_nanotime(), __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_wstat.wakes, 1, __ATOMIC_RELAXED);
	}
	nvxnu_wword_wake(&tgm_waiter_words[waiter], pass);
}

/* tgm_live_lock held; by id, else (id 0) by hardware channel */
static inline struct tgm_chan *live_by(u64 id, int chid)
{
	struct tgm_chan *chan = NULL;

	list_for_each_entry(chan, &tgm_live_chans, live)
	{
		if (id ? chan->id == id : (int)chan->chid == chid)
			return chan;
	}
	return NULL;
}

static inline int stats_on(void)
{
	return TGM_STATS;
}

static inline int stamps_on(void)
{
	return TGM_JOB_STAMPS;
}

static inline int chan_stamps_on(const struct tgm_chan *chan)
{
	return stamps_on() || (chan->high && !chan->kernel);
}

static inline void tgm_stats_l2_inval(const struct tgm_chan *chan, int host_written, int tlb)
{
#if TGM_STATS
	__atomic_fetch_add(&tgm_stats.l2_inval, 1, __ATOMIC_RELAXED);
	if (chan->kernel) {
		__atomic_fetch_add(&tgm_stats.l2_inval_kernel, 1, __ATOMIC_RELAXED);
		return;
	}
	if (host_written) {
		__atomic_fetch_add(&tgm_stats.l2_inval_host, 1, __ATOMIC_RELAXED);
		if (chan->critical)
			__atomic_fetch_add(&tgm_stats.l2_inval_host_comp, 1, __ATOMIC_RELAXED);
	}
	if (tlb)
		__atomic_fetch_add(&tgm_stats.l2_inval_tlb, 1, __ATOMIC_RELAXED);
#else
	(void)chan;
	(void)host_written;
	(void)tlb;
#endif
}

/* The atomics below write through sum and max. */
/* NOLINTNEXTLINE(readability-non-const-parameter) */
static inline void stats_add(u64 *sum, u64 *max, u64 v)
{
	u64 m = __atomic_load_n(max, __ATOMIC_RELAXED);
	__atomic_fetch_add(sum, v, __ATOMIC_RELAXED);
	while (v > m &&
	       !__atomic_compare_exchange_n(max, &m, v, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

/* NOLINTNEXTLINE(readability-non-const-parameter) */
static inline void stats_max(u64 *max, u64 v)
{
	u64 m = __atomic_load_n(max, __ATOMIC_RELAXED);
	while (v > m &&
	       !__atomic_compare_exchange_n(max, &m, v, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

/* NOLINTNEXTLINE(readability-non-const-parameter) */
static inline void stats_max32(u32 *max, u32 v)
{
	u32 m = __atomic_load_n(max, __ATOMIC_RELAXED);
	while (v > m &&
	       !__atomic_compare_exchange_n(max, &m, v, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

static inline volatile struct tgm_stamps *chan_stamps(struct tgm_chan *chan, u32 seqno)
{
	return (volatile struct tgm_stamps *)((u8 *)chan->ring + CHAN_STAMPS) +
	       seqno % CHAN_NSTAMPS;
}

static inline u64 chan_stamps_va(struct tgm_chan *chan, u32 seqno)
{
	return chan->ring_va + CHAN_STAMPS +
	       (u64)(seqno % CHAN_NSTAMPS) * sizeof(struct tgm_stamps);
}

/* Before a submission's work is kicked (the submitter's thread): busy now, and the run rate first. The order (busy
 * stamp, then the drop flags) pairs with gov_drop's (flag, then the stamp): one of the two always sees the other. */
static inline void idle_wake(void)
{
	if (!READ_ONCE(tgm_idle.on))
		return;
	__atomic_store_n(&tgm_idle.last_busy, nvxnu_nanotime(), __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&tgm_idle.low, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&tgm_idle.dropping, __ATOMIC_ACQUIRE))
		(void)tgm_idle_raise();
}

/* The periodic line (log only), from a kick at most every IDLE_LOG_NS. */
static inline void idle_stats(void)
{
	u64 now = 0;
	u64 span = 0;
	u64 low = 0;
	u64 sum = 0;
	u64 max = 0;
	u32 drops = 0;
	u32 raises = 0;
	u32 hinted = 0;

	if (!READ_ONCE(tgm_idle.on) ||
	    nvxnu_nanotime() - READ_ONCE(tgm_idle.log_start) < IDLE_LOG_NS ||
	    !nvxnu_mutex_trylock(tgm_idle.clk))
		return;
	now = nvxnu_nanotime();
	if (now - tgm_idle.log_start < IDLE_LOG_NS) {
		nvxnu_mutex_unlock(tgm_idle.clk);
		return;
	}
	span = now - tgm_idle.log_start;
	low = tgm_idle.low_ns + (tgm_idle.low ? now - tgm_idle.low_since : 0);
	if (tgm_idle.low)
		tgm_idle.low_since = now;
	sum = tgm_idle.raise_sum;
	max = tgm_idle.raise_max;
	drops = tgm_idle.drops;
	raises = tgm_idle.raises;
	hinted = tgm_idle.hinted;
	tgm_idle.low_ns = tgm_idle.raise_sum = tgm_idle.raise_max = 0;
	tgm_idle.drops = tgm_idle.raises = tgm_idle.hinted = 0;
	tgm_idle.log_start = now;
	nvxnu_mutex_unlock(tgm_idle.clk);
	nvxnu_stats("tegra-gm20b: idle clock %llu ms: %llu.%llu%% at %u kHz, %u drops, %u raises "
		    "(%u by a hint), "
		    "raise mean %llu ns max %llu ns; work in flight %d; now %d kHz",
		    span / 1000000, low * 100 / span, low * 1000 / span % 10, tgm_idle.idle_khz,
		    drops, raises, hinted, raises ? sum / raises : 0, max, idle_in_flight(),
		    nvkm_clk_read(tgm_gpu.device->clk, nv_clk_src_gpc));
}

/* tgm_gpu.lock held */
static inline void chan_prioritize(struct tgm_chan *chan)
{
	chan->high = 1;
	tgm_sched_level(tgm_gpu.device, chan->chid, TGM_LEVEL_HIGH);
}

static inline int sync_done(u64 id, u32 seqno)
{
	struct switch_gpu_live_info info;

	if (!switch_gpu_live_dir_find_id(&tgm_live_dir, id, &info))
		return 1;
	return switch_gpu_live_dir_info_done(&info, tgm_fence_pages.va, TGM_FENCE_BYTES, seqno);
}

/* tgm_live_lock held */
static inline struct tgm_chan *live_by_uid(u32 uid)
{
	struct tgm_chan *chan = NULL;

	list_for_each_entry(chan, &tgm_live_chans, live)
	{
		if ((u32)chan->id == uid)
			return chan;
	}
	return NULL;
}

/* Per-VM GMMU TLB invalidate (PDB_ONE + GPC enabled), falling back to PDB_ALL if PDB wasn't cached. */
static inline void chan_push_tlb_inval(struct nvif_push *push, const struct tgm_vm *vm)
{
	const u32 op_c = (vm && vm->tlb_mem_op_d) ? vm->tlb_mem_op_c
						  : NVB06F_MEM_OP_C_TLB_INVALIDATE_PDB_ALL;
	const u32 op_d = (vm && vm->tlb_mem_op_d) ? vm->tlb_mem_op_d
						  : NVB06F_MEM_OP_D_OPERATION_MMU_TLB_INVALIDATE;

	/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
	/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
	PUSH_NVSQ(push, NV906F, NVB06F_MEM_OP_C, op_c, NVB06F_MEM_OP_D, op_d);
	/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
}

/* One 16-byte semaphore release (writes payload and the GPU's PTIMER ns), after wait-for-idle */
static inline void push_stamp(struct nvif_push *push, u64 va, u32 payload)
{
	/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
	/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
	PUSH_MTHD(push, NV906F, SEMAPHOREA,
		  NVVAL(NV906F, SEMAPHOREA, OFFSET_UPPER, upper_32_bits(va)), SEMAPHOREB,
		  lower_32_bits(va), SEMAPHOREC, payload, SEMAPHORED,
		  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, EN) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 16BYTE));
	/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
}

#define GM20B_RING_PBPTR_BITS 15u
#define GM20B_RING_PBPTR_MASK ((1u << GM20B_RING_PBPTR_BITS) - 1u)
#define GM20B_RING_POST_SIZE 5u

static inline void gm20b_gpfifo_push(struct nvif_chan *c, bool main, u64 addr, u32 size,
				     bool no_prefetch)
{
#ifdef SWITCH_MMIO_HOST_MODEL
	c->func->gpfifo.push(c, main, addr, size, no_prefetch);
#else
	u32 *entry = (u32 *)((u8 *)c->gpfifo.map.ptr + (c->gpfifo.cur << 3));

	entry[0] = lower_32_bits(addr);
	entry[1] = upper_32_bits(addr) | (main ? 0u : (1u << 9)) | ((size >> 2) << 10) |
		   (no_prefetch ? (1u << 31) : 0u);
	c->gpfifo.cur = (c->gpfifo.cur + 1u) & c->gpfifo.max;
	c->gpfifo.free--;
	if (!c->gpfifo.free)
		c->push.end = c->push.cur;
#endif
}

static inline void gm20b_gpfifo_post(struct nvif_chan *c)
{
	struct nvif_push *push = &c->push;
	const u32 pbptr = (u32)(push->cur - (u32 *)push->mem.object.map.ptr) + GM20B_RING_POST_SIZE;
	const u32 gpptr = (c->gpfifo.cur + 1u) & c->gpfifo.max;
	const u32 data = (gpptr << GM20B_RING_PBPTR_BITS) | pbptr;
	const u64 addr = c->sema.addr;

	/* nouveau's NVDEF/NVVAL/PUSH_* macros compute in int and repeat their branches. */
	/* NOLINTBEGIN(bugprone-signed-bitwise,bugprone-branch-clone) */
	PUSH_MTHD(push, NV906F, SEMAPHOREA,
		  NVVAL(NV906F, SEMAPHOREA, OFFSET_UPPER, upper_32_bits(addr)), SEMAPHOREB,
		  lower_32_bits(addr), SEMAPHOREC, data, SEMAPHORED,
		  NVDEF(NV906F, SEMAPHORED, OPERATION, RELEASE) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_WFI, DIS) |
			  NVDEF(NV906F, SEMAPHORED, RELEASE_SIZE, 16BYTE));
	/* NOLINTEND(bugprone-signed-bitwise,bugprone-branch-clone) */
}

static inline void gm20b_push_kick(struct nvif_chan *c)
{
	struct nvif_push *push = &c->push;
	const u32 put = (u32)(push->bgn - (u32 *)push->mem.object.map.ptr);

	if (push->end - push->cur < (ptrdiff_t)GM20B_RING_POST_SIZE)
		push->end = push->cur + GM20B_RING_POST_SIZE;
	gm20b_gpfifo_post(c);
	gm20b_gpfifo_push(c, true, push->addr + ((u64)put << 2), (u32)(push->cur - push->bgn) << 2,
			  false);
	push->bgn = push->cur;
	if (!c->defer_kick) {
		wmb();
		writel_relaxed(c->gpfifo.cur, (u8 __iomem *)c->userd.map.ptr + 0x8c);
	}
}

static inline u32 gm20b_push_read_get(struct nvif_chan *c, u32 *sema_out, int *have_sema)
{
#ifdef SWITCH_MMIO_HOST_MODEL
	(void)sema_out;
	(void)have_sema;
	return c->func->push.read_get(c);
#else
	if (!*have_sema) {
		*sema_out = READ_ONCE(*(volatile u32 *)c->sema.map.ptr);
		*have_sema = 1;
	}
	return *sema_out & GM20B_RING_PBPTR_MASK;
#endif
}

static inline u32 gm20b_gpfifo_read_get(struct nvif_chan *c, u32 *sema_out, int *have_sema)
{
#ifdef SWITCH_MMIO_HOST_MODEL
	(void)sema_out;
	(void)have_sema;
	return c->func->gpfifo.read_get(c);
#else
	if (!*have_sema) {
		*sema_out = READ_ONCE(*(volatile u32 *)c->sema.map.ptr);
		*have_sema = 1;
	}
	return *sema_out >> GM20B_RING_PBPTR_BITS;
#endif
}

static inline int gm20b_ring_room(struct nvif_chan *c, u32 gpfifo_nr, u32 push_nr)
{
	struct nvif_push *push = &c->push;
	u32 sema = 0;
	int have_sema = 0;

	if (gpfifo_nr)
		push_nr += GM20B_RING_POST_SIZE;
	if (push_nr)
		gpfifo_nr++;
	if (push->cur + push_nr > push->end) {
		const u32 nr = push_nr + GM20B_RING_POST_SIZE;
		const u32 cur = (u32)(push->cur - (u32 *)push->mem.object.map.ptr);
		const u32 get = gm20b_push_read_get(c, &sema, &have_sema);

		if (get <= cur) {
			if (push->hw.max - cur < nr) {
				if (!get || get - 1u < nr)
					return 0;
				if (push->cur != push->bgn)
					gpfifo_nr++;
			}
		} else if (get - cur - 1u < nr) {
			return 0;
		}
	}
	if (c->gpfifo.free >= 0 && (u32)c->gpfifo.free >= gpfifo_nr)
		return 1;
	{
		s32 free =
			(s32)gm20b_gpfifo_read_get(c, &sema, &have_sema) - (s32)c->gpfifo.cur - 1;

		if (free < 0)
			free += (s32)c->gpfifo.max + 1;
		return free >= 0 && (u32)free >= gpfifo_nr;
	}
}

/* Single-pass inline ring reserve: returns 0 with push/GPFIFO space ready, or -EAGAIN without mutating state. */
static inline int gm20b_ring_reserve(struct nvif_chan *c, u32 gpfifo_nr, u32 push_nr)
{
	struct nvif_push *push = &c->push;
	u32 sema = 0;
	int have_sema = 0;

	if (gpfifo_nr)
		push_nr += GM20B_RING_POST_SIZE;
	if (push_nr)
		gpfifo_nr++;
	if (unlikely(push->cur + push_nr > push->end)) {
		u32 *const map = (u32 *)push->mem.object.map.ptr;
		const u32 nr = push_nr + GM20B_RING_POST_SIZE;
		const u32 cur = (u32)(push->cur - map);
		const u32 get = gm20b_push_read_get(c, &sema, &have_sema);
		u32 free = 0;
		int wrap = 0;
		int did_wrap = 0;
		u32 need_gp = gpfifo_nr;
		s32 gp_free = c->gpfifo.free;
		int gp_updated = 0;

		if (get <= cur) {
			free = push->hw.max - cur;
			if (free < nr) {
				if (!get || get - 1u < nr)
					return -EAGAIN;
				if (push->cur != push->bgn) {
					wrap = 1;
					need_gp++;
				}
				did_wrap = 1;
				free = get - 1u;
			}
		} else {
			free = get - cur - 1u;
			if (free < nr)
				return -EAGAIN;
		}
		if (gp_free < 0 || (u32)gp_free < need_gp) {
			gp_free = (s32)gm20b_gpfifo_read_get(c, &sema, &have_sema) -
				  (s32)c->gpfifo.cur - 1;
			if (gp_free < 0)
				gp_free += (s32)c->gpfifo.max + 1;
			if (gp_free < 0 || (u32)gp_free < need_gp)
				return -EAGAIN;
			gp_updated = 1;
		}
		if (gp_updated)
			c->gpfifo.free = gp_free;
		if (did_wrap) {
			if (wrap)
				gm20b_push_kick(c);
			push->bgn = map;
			push->cur = map;
			push->end = map + free - GM20B_RING_POST_SIZE;
		} else {
			push->end = push->cur + free - GM20B_RING_POST_SIZE;
		}
		return 0;
	}
	if (unlikely(c->gpfifo.free < 0 || (u32)c->gpfifo.free < gpfifo_nr)) {
		s32 gp_free =
			(s32)gm20b_gpfifo_read_get(c, &sema, &have_sema) - (s32)c->gpfifo.cur - 1;

		if (gp_free < 0)
			gp_free += (s32)c->gpfifo.max + 1;
		if (gp_free < 0 || (u32)gp_free < gpfifo_nr)
			return -EAGAIN;
		c->gpfifo.free = gp_free;
	}
	return 0;
}

static inline int chan_wait_room(struct tgm_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	int ret = gm20b_ring_reserve(&chan->chan, gpfifo_nr, push_nr);

	while (ret == -EAGAIN) {
		ret = tgm_chan_wait_ready(chan, gpfifo_nr, push_nr);
		if (ret)
			return ret;
		ret = gm20b_ring_reserve(&chan->chan, gpfifo_nr, push_nr);
	}
	return ret;
}

/* nvif's PUSH_WAIT for push_nr dwords, waited for as chan_wait_room does. */
static inline int chan_push_wait(struct tgm_chan *chan, u32 push_nr)
{
	return chan_wait_room(chan, 1, push_nr);
}

static inline u32 chan_fence_visibility(struct tgm_chan *chan, int external)
{
	return tgm_chan_fence_job(chan, external, chan->submitted + 1, chan->submitted + 1);
}

static inline u32 chan_fence(struct tgm_chan *chan)
{
	return chan_fence_visibility(chan, 1);
}

static inline u32 chan_fence_volatile(struct tgm_chan *chan)
{
	return chan_fence_visibility(chan, TGM_FENCE_VOLATILE_WRITES);
}

/* Pages went back dirty: the work item claims and queues them (any context; nothing before the scrubber is up). */
static inline void scrub_kick(void)
{
	if (READ_ONCE(tgm_scrub.chan))
		nvxnu_work_schedule(tgm_scrub.work);
}
