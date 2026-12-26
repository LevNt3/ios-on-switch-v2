// SPDX-License-Identifier: MIT
#include <engine/fifo.h>
#include <engine/fifo/cgrp.h>
#include <engine/fifo/chan.h>
#include <engine/fifo/chid.h>
#include <engine/fifo/runl.h>
#include <subdev/timer.h>
#include "TegraGM20BHost.h"
#include "TegraGM20BSched.h"
#include "TegraGM20BSchedPolicy.h"
#include "deadline_stats.h"
#include "../TegraDisplayFlip/TegraScanoutCopy.h"
#include "gpu_internal.h"
#include "gpu_fenced.h"
#include "switch_gpu_exec_fixture.h"
#include "switch_gpu_exec_sched_harness.h"

#define SCHED_TEST_CHANS 16

struct gpu_state tgm_gpu;
struct idle_state tgm_idle;
struct switch_gpu_busy tgm_busy;
struct stats_state tgm_stats;
struct wstat_state tgm_wstat;
struct frame_gpu_state tgm_frame_gpu;
struct present_state tgm_present;
struct fences_state tgm_fence_pages;
struct tgm_gate tgm_sc7_gate;
DEFINE_MUTEX(tgm_gate_lock);
LIST_HEAD(tgm_live_chans);
DEFINE_MUTEX(tgm_live_lock);
struct switch_gpu_live_dir tgm_live_dir;
u64 tgm_high_end_ns, tgm_high_end_pt;

static u8 pri_space[0x4000];
static struct nvkm_device device;
static struct nvkm_fifo fifo;
static struct nvkm_runl runl;
static struct nvkm_chid chid_pool;
static struct nvkm_cgrp nvkm_cgrps[SCHED_TEST_CHANS];
static struct nvkm_chan nvkm_chans[SCHED_TEST_CHANS];
static u8 nvkm_chan_live[SCHED_TEST_CHANS];
static u32 chan_stops[SCHED_TEST_CHANS];
static u32 chan_starts[SCHED_TEST_CHANS];
static int resident_chid = TGM_VICTIM_NONE;
static u64 test_ptimer;
static int test_initialized;

static void sched_chan_stop(struct nvkm_chan *chan)
{
	if (chan && chan->id >= 0 && chan->id < SCHED_TEST_CHANS)
		chan_stops[chan->id]++;
}

static void sched_chan_start(struct nvkm_chan *chan)
{
	if (chan && chan->id >= 0 && chan->id < SCHED_TEST_CHANS)
		chan_starts[chan->id]++;
}

static const struct nvkm_chan_func sched_chan_func = {
	.stop = sched_chan_stop,
	.start = sched_chan_start,
};

static void sched_device_init(void)
{
	if (test_initialized)
		return;
	test_initialized = 1;
	device.pri = pri_space;
	device.fifo = &fifo;
	INIT_LIST_HEAD(&fifo.runls);
	INIT_LIST_HEAD(&runl.head);
	mutex_init(&runl.mutex);
	chid_pool.nr = SCHED_TEST_CHANS;
	runl.chid = &chid_pool;
	list_add_tail(&runl.head, &fifo.runls);
	tgm_gpu.device = &device;
	tgm_hold_init();
	tgm_deadline_init(&device);
}

unsigned long find_next_bit(const unsigned long *addr, unsigned long size, unsigned long off)
{
	for (; off < size; off++) {
		if ((addr[off / BITS_PER_LONG] >> (off % BITS_PER_LONG)) & 1UL)
			return off;
	}
	return size;
}

struct nvkm_chan *nvkm_runl_chan_get_chid(struct nvkm_runl *r, int id, unsigned long *flags)
{
	(void)r;
	if (flags)
		*flags = 0;
	if (id < 0 || id >= SCHED_TEST_CHANS || !nvkm_chan_live[id])
		return NULL;
	return &nvkm_chans[id];
}

void nvkm_chan_put(struct nvkm_chan **pchan, unsigned long flags)
{
	(void)flags;
	if (pchan)
		*pchan = NULL;
}

void switch_sched_get_build_flags(struct switch_sched_build_flags *out)
{
	out->debug_probes = TGM_DEBUG_PROBES;
	out->stats = TGM_STATS;
	out->job_stamps = TGM_JOB_STAMPS;
}

uint32_t switch_sched_fence_slot_bytes(void)
{
	return (uint32_t)TGM_FENCE_SLOT;
}

void switch_exec_reset_driver(void)
{
	unsigned int i = 0;

	sched_device_init();
	tgm_deadline_suspend();
	for (i = 0; i < SCHED_TEST_CHANS; i++) {
		tgm_hold_forget(i);
		nvkm_chan_live[i] = 0;
		chan_stops[i] = 0;
		chan_starts[i] = 0;
		memset(&nvkm_cgrps[i], 0, sizeof(nvkm_cgrps[i]));
		memset(&nvkm_chans[i], 0, sizeof(nvkm_chans[i]));
	}
	tgm_hold_unneed(nvxnu_nanotime());
	memset(pri_space, 0, sizeof(pri_space));
	memset(&tgm_stats, 0, sizeof(tgm_stats));
	memset(&tgm_busy, 0, sizeof(tgm_busy));
	memset(&tgm_live_dir, 0, sizeof(tgm_live_dir));
	tgm_high_end_ns = 0;
	tgm_high_end_pt = 0;
	resident_chid = TGM_VICTIM_NONE;
	test_ptimer = 0;
	tgm_deadline_resume();
}

void switch_sched_reset(void)
{
	const struct switch_exec_hooks none = {0};

	switch_exec_reset(&none);
}

void switch_sched_chan_app(struct switch_exec_chan *chan)
{
	struct tgm_chan *tgm = switch_exec_chan_tgm(chan);
	const unsigned int chid = tgm->chid;

	if (chid >= SCHED_TEST_CHANS)
		nvxnu_panic("sched test: chid %u out of range", chid);
	tgm->app = 1;
	nvkm_cgrps[chid].runl = &runl;
	atomic_set(&nvkm_cgrps[chid].rc, 0);
	nvkm_chans[chid].id = (int)chid;
	nvkm_chans[chid].cgrp = &nvkm_cgrps[chid];
	nvkm_chans[chid].func = &sched_chan_func;
	atomic_set(&nvkm_chans[chid].errored, 0);
	atomic_set(&nvkm_chans[chid].blocked, 0);
	nvkm_chan_live[chid] = 1;
	switch_gpu_busy_open(&tgm_busy, chid, 0);
	switch_gpu_busy_level(&tgm_busy, chid, 1);
}

void switch_sched_set_resident(int chid)
{
	resident_chid = chid;
}

uint32_t switch_sched_chan_stops(uint32_t chid)
{
	return chid < SCHED_TEST_CHANS ? chan_stops[chid] : 0;
}

uint32_t switch_sched_chan_starts(uint32_t chid)
{
	return chid < SCHED_TEST_CHANS ? chan_starts[chid] : 0;
}

uint32_t switch_sched_preempt_reg(void)
{
	return *(volatile u32 *)(pri_space + PFIFO_PREEMPT);
}

void switch_sched_clear_preempt_reg(void)
{
	*(volatile u32 *)(pri_space + PFIFO_PREEMPT) = 0;
}

void switch_sched_complete_high(struct switch_exec_chan *chan, uint32_t from_dword,
				uint32_t to_dword, uint32_t from_seqno, uint32_t done_seqno,
				uint64_t start_pt, uint64_t end_pt,
				struct switch_sched_stamp_writes *out)
{
	struct tgm_chan *tgm = switch_exec_chan_tgm(chan);
	const u32 *words = tgm->chan.push.mem.object.map.ptr;
	const u64 stamps_base = tgm->ring_va + CHAN_STAMPS;
	const u64 stamps_end = stamps_base + (u64)CHAN_NSTAMPS * sizeof(struct tgm_stamps);
	volatile struct tgm_stamps *stamps = (volatile struct tgm_stamps *)(tgm->ring + CHAN_STAMPS);
	u32 sema_hi = 0;
	u32 sema_lo = 0;
	u32 sema_payload = 0;
	u32 i = from_dword;

	if (out)
		memset(out, 0, sizeof(*out));
	while (i < to_dword) {
		const u32 hdr = words[i++];
		const u32 sec = (hdr >> 29) & 7u;
		const u32 count = (hdr >> 16) & 0x1fffu;
		const u32 subc = (hdr >> 13) & 7u;
		const u32 mthd = (hdr & 0xfffu) << 2;
		u32 j = 0;

		if (sec == NV906F_DMA_SEC_OP_IMMD_DATA_METHOD)
			continue;
		if (sec != NV906F_DMA_SEC_OP_INC_METHOD &&
		    sec != NV906F_DMA_SEC_OP_NON_INC_METHOD && sec != NV906F_DMA_SEC_OP_ONE_INC)
			continue;
		for (j = 0; j < count && i < to_dword; ++j) {
			const u32 data = words[i++];
			u32 cur = mthd;

			if (sec == NV906F_DMA_SEC_OP_INC_METHOD) {
				cur += j * 4u;
			} else if (sec == NV906F_DMA_SEC_OP_ONE_INC && j) {
				cur += 4u;
			}
			if (subc != PUSH906F_SUBC_NV906F)
				continue;
			if (cur == NV906F_SEMAPHOREA) {
				sema_hi = data & 0xffu;
			} else if (cur == NV906F_SEMAPHOREB) {
				sema_lo = data;
			} else if (cur == NV906F_SEMAPHOREC) {
				sema_payload = data;
			} else if (cur == NV906F_SEMAPHORED &&
				   (data & 0xfu) == NV906F_SEMAPHORED_OPERATION_RELEASE) {
				const u64 va = ((u64)sema_hi << 32) | sema_lo;

				if (va >= stamps_base && va < stamps_end) {
					const u64 delta = va - stamps_base;
					const u32 slot = (u32)(delta / sizeof(struct tgm_stamps));
					const u64 off = delta % sizeof(struct tgm_stamps);

					if (off == offsetof(struct tgm_stamps, start)) {
						stamps[slot].start.payload = sema_payload;
						stamps[slot].start.ns = start_pt;
						if (out)
							out->start_written++;
					} else if (off == offsetof(struct tgm_stamps, end)) {
						stamps[slot].end.payload = sema_payload;
						stamps[slot].end.ns = end_pt;
						if (out)
							out->end_written++;
					}
				}
			}
		}
	}
	WRITE_ONCE(*tgm->fence_cpu, done_seqno);
	switch_gpu_busy_done(&tgm_busy, tgm->chid, done_seqno);
	high_fenced(tgm, from_seqno, done_seqno);
}

void switch_sched_clock(uint64_t ns, uint64_t pt)
{
	tgm_deadline_clock(ns, pt);
}

void switch_sched_vsync(uint64_t stamp_ns, uint32_t lead_us, uint64_t interval_ns)
{
	tegra_gm20b_compositor_vsync(stamp_ns, lead_us, interval_ns);
}

void switch_sched_presented(uint64_t queued_ns, int pass)
{
	tgm_deadline_presented(queued_ns, pass);
}

int switch_sched_hold_wanted(int pending)
{
	return tgm_hold_wanted(pending);
}

uint64_t switch_sched_hold_latency(uint32_t chid)
{
	return tgm_hold_latency(chid);
}

uint64_t switch_sched_expected_ns(void)
{
	struct tgm_deadline_counts counts = {0};

	if (!tgm_deadline_counts(&counts))
		return 0;
	return counts.expected;
}

void switch_exec_set_ptimer(uint64_t pt)
{
	test_ptimer = pt;
}

int switch_gpu_timeline_has_syncpt(const struct switch_gpu_timeline *timeline)
{
	(void)timeline;
	return 0;
}

uint32_t switch_gpu_timeline_syncpt_next(struct switch_gpu_timeline *timeline, uint32_t first,
					 uint32_t last)
{
	(void)timeline;
	(void)first;
	(void)last;
	return 0;
}

uint32_t tgm_chan_completed(struct tgm_chan *chan)
{
	return READ_ONCE(*chan->fence_cpu);
}

int switch_gpu_promise_park_locked(uint32_t offset, uint32_t value, const char *waiter,
				   const char *who, const struct switch_gpu_giveup_job *reader,
				   int display)
{
	(void)offset;
	(void)value;
	(void)waiter;
	(void)who;
	(void)reader;
	(void)display;
	return 1;
}

void tgm_gate_enter(void)
{
}

int cpu_number(void)
{
	return 0;
}

void _disable_preemption(void)
{
}

void _enable_preemption(void)
{
}

u64 tgm_idle_raise(void)
{
	tgm_idle.low = 0;
	return 0;
}

void tgm_chan_ramfc_due(struct tgm_chan *chan)
{
	(void)chan;
}

void tgm_chan_ramfc_kick(struct tgm_chan *chan)
{
	(void)chan;
}

void tgm_chan_stalled(struct tgm_chan *chan, const char *who, uint32_t seqno, uint64_t waited_ns)
{
	(void)chan;
	(void)who;
	(void)seqno;
	(void)waited_ns;
}

void tgm_chan_wake_push(struct tgm_chan *chan)
{
	(void)chan;
}

#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_owned_waits.h"

int tgm_sched_resident(struct nvkm_device *dev)
{
	(void)dev;
	if (!switch_gpu_busy_low(&tgm_busy))
		return TGM_VICTIM_NONE;
	return resident_chid;
}

enum tgm_sched_kick tgm_sched_kicked(struct nvkm_device *dev, unsigned int chid,
				     struct tgm_sched_queued *queued)
{
	(void)dev;
	(void)chid;
	memset(queued, 0, sizeof(*queued));
	queued->behind = -1;
	if (!switch_gpu_busy_low(&tgm_busy) || resident_chid < 0)
		return TGM_KICK_CLEAR;
	if (!tgm_kick_may_preempt(resident_chid, tgm_hold_needed((unsigned int)resident_chid)))
		return TGM_KICK_FOLLOWED;
	queued->asked_pt = tgm_hold_asked((unsigned int)resident_chid, tgm_clock_ptimer_now());
	if (queued->asked_pt)
		queued->behind = resident_chid;
	return TGM_KICK_PREEMPTED;
}

void tgm_stats_tick(void)
{
}

int nvif_event_allow(struct nvif_event *event)
{
	(void)event;
	return 0;
}

u64 nvkm_timer_read(struct nvkm_timer *timer)
{
	(void)timer;
	return test_ptimer ? test_ptimer : nvxnu_nanotime();
}

u64 tgm_clock_ptimer_now(void)
{
	return test_ptimer ? test_ptimer : nvxnu_nanotime();
}

int nvkm_clk_read(struct nvkm_clk *clk, enum nv_clk_src src)
{
	(void)clk;
	(void)src;
	return 0;
}

void switch_gpu_timeline_semantic_visibility(struct switch_gpu_timeline *timeline,
					     volatile struct TegraGM20BAbiFenceSemantic *state)
{
	(void)timeline;
	(void)state;
}

void switch_gpu_timeline_visibility(struct switch_gpu_timeline *timeline,
				    const volatile uint32_t *visible)
{
	(void)timeline;
	(void)visible;
}

void switch_emc_gpu_submit(void)
{
}

void switch_idle_note_gpu_kick(void)
{
}
