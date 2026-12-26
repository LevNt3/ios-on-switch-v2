// SPDX-License-Identifier: MIT
/*
 * Compositor priority (TegraGM20BSched.h).
 * Maxwell preempts graphics only at a wait-for-idle, so a draw in flight always finishes; the host decides which channel
 * runs next and when it asks the running one to stop. nvkm builds a plain round robin (fifo/nv50.c nv50_runl_update:
 * "TODO: prio, interleaving"), so a compositor kick waited for every app with work to use up its timeslice. Here, as
 * nvgpu's interleave levels (gk20a_runlist_construct_locked: a higher level's entries repeat before each lower one), every
 * high channel follows each other entry of the runlist, so whichever app the host leaves, the compositor is next; and a
 * high channel's kick preempts the app channel GR or the PBDMA is on (PFIFO_PREEMPT, as gf100_chan_preempt), so the host
 * leaves it at its next wait-for-idle instead of at the end of its timeslice. Nothing waits for a preempt: a context that
 * never saves trips the engine's context-switch timeout, which recovers its channel (TegraGM20BRecover.h). Apps run at
 * runningboardd's background, foreground, or app-high level below the compositor's, four levels interleaved the same way.
 */
#include <core/device.h>
#include <core/memory.h>
#include <engine/fifo.h>
#include <engine/fifo/runl.h>
#include <engine/fifo/runq.h>
#include <engine/fifo/cgrp.h>
#include <engine/fifo/chan.h>
#include <engine/fifo/chid.h>
#include <engine/fifo/priv.h> /* nv50_runl_update, nvkm_fifo_func */
#include <subdev/timer.h>
#include "TegraGM20BGpu.h"
#include "TegraGM20BHost.h"
#include "TegraGM20BRecover.h"
#include "TegraGM20BSched.h"
#include "TegraGM20BSchedPolicy.h"
#include "TegraGM20BRamfcOrder.h"

u64 tgm_clock_ptimer_now(void);

#define SCHED_CHIDS 4096
#define SCHED_RUNLS 4

static u8 level[SCHED_CHIDS] = {[0 ... SCHED_CHIDS - 1] = TGM_LEVEL_FOREGROUND};
struct switch_gpu_busy tgm_busy;

/* nvkm's channel functions, the preempt wrapped (sched_chan_preempt) */
static struct nvkm_chan_func chan_func;
static void (*orig_chan_preempt)(struct nvkm_chan *);

/* a runlist's units (a channel group: its header, if it has one, and its channels) and the order sched_update lists them in */
#define SCHED_UNITS 512
#define SCHED_ORDER 2048

static struct {
	struct nvkm_runl_func func; /* nvkm's, with sched_update */
	struct nvkm_runl *runl;
	struct nvkm_memory *mem;
	u32 gr_eng_reg;
	u32 pbdma_status_reg;
	u32 pbdma_chan_reg;
	u32 segment; /* bytes: two segments, one written while the host may still read the other */
	unsigned int next;
	struct nvkm_cgrp *unit[SCHED_UNITS];
	u8 level[SCHED_UNITS];
	u16 entries[SCHED_UNITS], order[SCHED_ORDER];
	struct tgm_preempt_state preempt;
} rl[SCHED_RUNLS];

static int gr_runl_id = -1;
static struct nvkm_device *sched_device;
static void *preempt_work;
static int sched_suspended;

static void sched_preempt_drain_locked(struct nvkm_device *device, struct nvkm_runl *runl);
static void sched_preempt_schedule(int delayed);

static struct {
	u32 kicks, preempted, switching, deferred, followed;
	u32 interleaved; /* runlists sched_update lists, for good */
} st;

static int is_high(int chid)
{
	return chid >= 0 && chid < SCHED_CHIDS && READ_ONCE(level[chid]) == TGM_LEVEL_HIGH;
}

static u8 cgrp_level(struct nvkm_cgrp *cgrp)
{
	struct nvkm_chan *chan = NULL;
	u8 top = TGM_LEVEL_BACKGROUND;

	nvkm_cgrp_foreach_chan(chan, cgrp)
	{
		if (chan->id >= 0 && chan->id < SCHED_CHIDS)
			top = max_t(u8, top, READ_ONCE(level[chan->id]));
	}
	return top;
}

/* runl->func->update, under runl->mutex as nvkm calls it. The wait for the host's last update comes first: it may run
 * nvkm's recovery (nvkm_runl_update_pending), which removes the channels it kills and updates the runlist itself, so the
 * groups listed after it are the ones left, and the segment written last time is free. A submit still pending after
 * the wait fails this update, which stays changed for the next one (nvkm_runl_update_locked cleared it). */
static int sched_update(struct nvkm_runl *runl)
{
	const u32 size = runl->func->size;
	struct nvkm_memory *mem = rl[runl->id].mem;
	struct nvkm_cgrp **unit = rl[runl->id].unit;
	struct nvkm_cgrp *cgrp = NULL;
	struct nvkm_chan *chan = NULL;
	u32 units = 0;
	u32 n = 0;
	u32 i = 0;
	u32 start = 0;
	u32 offset = 0;
	unsigned int segment = 0;

	if (!tgm_runlist_segment(&rl[runl->id].next,
				 runl->func->pending(runl) && runl->func->wait(runl), &segment)) {
		nvxnu_log("tegra-gm20b: runlist %d: the previous submit is still pending "
			  "(PFIFO_RUNLIST_SUBMIT_INFO 0x%06x bit 20) after %u ms: this update is "
			  "not written\n",
			  runl->id, 0x002284 + runl->id * 0x08, runl->fifo->timeout.chan_msec);
		atomic_set(&runl->changed, 1);
		return -ETIMEDOUT;
	}
	if (runl->cgrp_nr > SCHED_UNITS)
		return nv50_runl_update(runl);
	nvkm_runl_foreach_cgrp(cgrp, runl)
	{
		if (units == SCHED_UNITS)
			break;
		unit[units] = cgrp;
		rl[runl->id].level[units] = cgrp_level(cgrp);
		rl[runl->id].entries[units++] = (int)cgrp->hw + cgrp->chan_nr;
	}
	n = tgm_interleave(rl[runl->id].level, rl[runl->id].entries, units,
			   rl[runl->id].segment / size, rl[runl->id].order, SCHED_ORDER);
	start = segment * rl[runl->id].segment;
	offset = start;
	nvkm_kmap(mem);
	for (i = 0; i < n; i++) {
		cgrp = unit[rl[runl->id].order[i]];
		if (cgrp->hw) {
			runl->func->insert_cgrp(cgrp, mem, offset);
			offset += size;
		}
		nvkm_cgrp_foreach_chan(chan, cgrp)
		{
			runl->func->insert_chan(chan, mem, offset);
			offset += size;
		}
	}
	nvkm_done(mem);
	list_rotate_left(&runl->cgrps);
	runl->func->commit(runl, mem, start, (offset - start) / size);
	sched_preempt_drain_locked(runl->fifo->engine.subdev.device, runl);
	return 0;
}

/* nvkm writes PFIFO_PREEMPT and waits for its own preempt to finish; one written over a high kick's preempt still in
 * flight (tgm_sched_kicked does not wait for its own) is lost, and nvkm would take the channel for preempted
 * (tgm_preempt_how). */
static void sched_chan_preempt(struct nvkm_chan *chan)
{
	struct nvkm_device *device = chan->cgrp->runl->fifo->engine.subdev.device;
	int pending = (nvkm_rd32(device, PFIFO_PREEMPT) & PFIFO_PREEMPT_PENDING) != 0;

	switch (tgm_preempt_how(irqs_disabled(), pending)) {
	case TGM_PREEMPT_RECOVER:
		nvkm_runl_rc_cgrp(chan->cgrp);
		return;
	case TGM_PREEMPT_AFTER_WAIT:
		/* nouveau's nvkm_wait_msec computes in int and widens the timeout. */
		/* NOLINTBEGIN(bugprone-signed-bitwise) */
		/* NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result) */
		nvkm_wait_msec(device, chan->cgrp->runl->fifo->timeout.chan_msec, PFIFO_PREEMPT,
			       PFIFO_PREEMPT_PENDING, 0);
		/* NOLINTEND(bugprone-implicit-widening-of-multiplication-result) */
		/* NOLINTEND(bugprone-signed-bitwise) */
		break;
	case TGM_PREEMPT_NOW:
		break;
	}
	orig_chan_preempt(chan);
}

/* 1 if `runl` now lists its channel groups with sched_update; its next update writes them so */
static int interleave(struct nvkm_device *device, struct nvkm_runl *runl)
{
	u32 entries = 0;

	if (runl->id < 0 || runl->id >= SCHED_RUNLS || rl[runl->id].mem ||
	    runl->func->update != nv50_runl_update || !runl->func->pending)
		return 0;
	/* nvkm's whole ring holds two of these: every entry once, and a high group after each low one */
	entries = 2 * ((runl->cgid ? runl->cgid->nr : 0) + runl->chid->nr);
	rl[runl->id].segment = ALIGN(entries * runl->func->size, 0x1000);
	if (nvkm_memory_new(device, NVKM_MEM_TARGET_INST, 2 * (u64)rl[runl->id].segment, 0x1000,
			    true, &rl[runl->id].mem)) {
		nvxnu_log("tegra-gm20b: runlist %d keeps nvkm's round robin: no memory\n",
			  runl->id);
		return 0;
	}
	rl[runl->id].mem->switch_wo = true;
	rl[runl->id].runl = runl;
	tgm_preempt_state_init(&rl[runl->id].preempt);
	rl[runl->id].gr_eng_reg = 0;
	{
		struct nvkm_engn *engn = NULL;

		nvkm_runl_foreach_engn(engn, runl)
		{
			if (engn->engine->subdev.type == NVKM_ENGINE_GR) {
				rl[runl->id].gr_eng_reg = PFIFO_ENG_STATUS(engn->id);
				WRITE_ONCE(gr_runl_id, runl->id);
				break;
			}
		}
	}
	if (runl->runq_nr && runl->runq[0]) {
		rl[runl->id].pbdma_status_reg = PBDMA_STATUS(runl->runq[0]->id);
		rl[runl->id].pbdma_chan_reg = PBDMA_CHANNEL(runl->runq[0]->id);
	}
	mutex_lock(&runl->mutex);
	rl[runl->id].func = *runl->func;
	rl[runl->id].func.update = sched_update;
	runl->func = &rl[runl->id].func;
	atomic_set(&runl->changed, 1);
	mutex_unlock(&runl->mutex);
	tgm_sched_runl_unlocked(device, runl);
	if (TGM_STATS)
		__atomic_fetch_add(&st.interleaved, 1, __ATOMIC_RELAXED);
	return 1;
}

static int (*runl_ctor_nvkm)(struct nvkm_fifo *);

/* At M2 the FIFO has no user yet: nvkm makes its runlists at the first channel (nvkm_fifo_oneinit), before its first
 * init, so their first update waits for a channel to list. */
static int sched_runl_ctor(struct nvkm_fifo *fifo)
{
	struct nvkm_runl *runl = NULL;
	int ret = runl_ctor_nvkm(fifo);

	if (ret)
		return ret;
	nvkm_runl_foreach(runl, fifo)
	{
		interleave(fifo->engine.subdev.device, runl);
	}
	return 0;
}

static void sched_preempt_work_fn(void *arg)
{
	int i = 0;

	(void)arg;
	if (__atomic_load_n(&sched_suspended, __ATOMIC_ACQUIRE) || !sched_device)
		return;
	for (i = 0; i < SCHED_RUNLS; i++) {
		struct nvkm_runl *runl = rl[i].runl;

		if (!runl || !tgm_preempt_state_pending(&rl[i].preempt))
			continue;
		mutex_lock(&runl->mutex);
		if (!__atomic_load_n(&sched_suspended, __ATOMIC_ACQUIRE))
			sched_preempt_drain_locked(sched_device, runl);
		mutex_unlock(&runl->mutex);
	}
}

static void sched_preempt_schedule(int delayed)
{
	if (!preempt_work || __atomic_load_n(&sched_suspended, __ATOMIC_ACQUIRE))
		return;
	if (delayed)
		nvxnu_work_schedule_after(preempt_work, 250ull * 1000ull);
	else
		nvxnu_work_schedule(preempt_work);
}

void tgm_sched_suspend(void)
{
	int i = 0;

	__atomic_store_n(&sched_suspended, 1, __ATOMIC_RELEASE);
	for (i = 0; i < SCHED_RUNLS; i++)
		tgm_preempt_state_clear(&rl[i].preempt);
	if (preempt_work)
		nvxnu_work_cancel_wait(preempt_work);
}

void tgm_sched_resume(void)
{
	__atomic_store_n(&sched_suspended, 0, __ATOMIC_RELEASE);
}

void tgm_sched_init(struct nvkm_device *device)
{
	struct nvkm_fifo *fifo = device->fifo;
	struct nvkm_runl *runl = NULL;

	sched_device = device;
	__atomic_store_n(&sched_suspended, 0, __ATOMIC_RELEASE);
	if (!preempt_work)
		preempt_work = nvxnu_work_alloc(sched_preempt_work_fn, NULL);
	tgm_hold_init();
	tgm_deadline_init(device);
	if (fifo->func->chan.func->preempt && fifo->func->chan.func != &chan_func) {
		chan_func = *fifo->func->chan.func;
		orig_chan_preempt = chan_func.preempt;
		chan_func.preempt = sched_chan_preempt;
		tgm_fifo_func(fifo)->chan.func = &chan_func;
	}

	if (tgm_fifo_func(fifo)->runl_ctor != sched_runl_ctor) {
		runl_ctor_nvkm = fifo->func->runl_ctor;
		tgm_fifo_func(fifo)->runl_ctor = sched_runl_ctor;
	}
	nvkm_runl_foreach(runl, device->fifo)
	{
		if (interleave(device, runl)) {
			mutex_lock(&runl->mutex);
			nvkm_runl_update_locked(runl, true);
			mutex_unlock(&runl->mutex);
			tgm_sched_runl_unlocked(device, runl);
		}
	}
}

void tgm_sched_level(struct nvkm_device *device, unsigned int chid, unsigned int to)
{
	struct nvkm_runl *runl = NULL;

	if (chid >= SCHED_CHIDS || to >= TGM_LEVELS || READ_ONCE(level[chid]) == to)
		return;
	WRITE_ONCE(level[chid], to);
	if (to == TGM_LEVEL_HIGH)
		tgm_hold_track(device, chid, 0);
	nvkm_runl_foreach(runl, device->fifo)
	{
		if (runl->func->update != sched_update)
			continue;
		mutex_lock(&runl->mutex);
		atomic_set(&runl->changed, 1);
		nvkm_runl_update_locked(runl, true);
		mutex_unlock(&runl->mutex);
		tgm_sched_runl_unlocked(device, runl);
	}
}

void tgm_sched_forget(struct nvkm_device *device, unsigned int chid)
{
	if (chid >= SCHED_CHIDS)
		return;
	tgm_hold_track(device, chid, 0);
	WRITE_ONCE(level[chid], TGM_LEVEL_FOREGROUND);
}

static enum tgm_sched_kick counted(enum tgm_sched_kick kick)
{
	if (!TGM_STATS)
		return kick;
	__atomic_fetch_add(&st.kicks, 1, __ATOMIC_RELAXED);
	if (kick == TGM_KICK_PREEMPTED) {
		__atomic_fetch_add(&st.preempted, 1, __ATOMIC_RELAXED);
	} else if (kick == TGM_KICK_SWITCHING) {
		__atomic_fetch_add(&st.switching, 1, __ATOMIC_RELAXED);
	} else if (kick == TGM_KICK_DEFERRED) {
		__atomic_fetch_add(&st.deferred, 1, __ATOMIC_RELAXED);
	} else if (kick == TGM_KICK_FOLLOWED) {
		__atomic_fetch_add(&st.followed, 1, __ATOMIC_RELAXED);
	}
	return kick;
}

static u32 sched_gr_status(struct nvkm_device *device, struct nvkm_runl *runl)
{
	if (runl->id >= 0 && runl->id < SCHED_RUNLS && rl[runl->id].gr_eng_reg)
		return nvkm_rd32(device, rl[runl->id].gr_eng_reg);
	{
		struct nvkm_engn *engn = NULL;

		nvkm_runl_foreach_engn(engn, runl)
		{
			if (engn->engine->subdev.type == NVKM_ENGINE_GR) {
				const u32 reg = PFIFO_ENG_STATUS(engn->id);
				if (runl->id >= 0 && runl->id < SCHED_RUNLS)
					rl[runl->id].gr_eng_reg = reg;
				return nvkm_rd32(device, reg);
			}
		}
	}
	return 0;
}

/* The app channel GR or the PBDMA serving the runlist is on (TegraGM20BSchedPolicy.h) */
static int sched_victim(struct nvkm_device *device, struct nvkm_runl *runl, u32 *eng_out)
{
	const u32 eng = sched_gr_status(device, runl);
	const int eng_high = is_high(PFIFO_ENG_ID(eng));
	u32 pbdma = 0;
	u32 chid = 0;

	if (eng_out)
		*eng_out = eng;
	if (eng & PFIFO_ENG_BUSY) {
		if (eng & PFIFO_ENG_CHSW)
			return TGM_VICTIM_SWITCHING;
		if (PFIFO_ENG_CTX_STATUS(eng) == PFIFO_ENG_CTX_VALID && !(eng & PFIFO_ENG_ID_TSG))
			return eng_high ? TGM_VICTIM_NONE : (int)PFIFO_ENG_ID(eng);
	}
	if (runl->id >= 0 && runl->id < SCHED_RUNLS && rl[runl->id].pbdma_status_reg) {
		pbdma = nvkm_rd32(device, rl[runl->id].pbdma_status_reg) & PBDMA_BUSY;
		if (pbdma)
			chid = PBDMA_CHID(nvkm_rd32(device, rl[runl->id].pbdma_chan_reg));
	} else if (runl->runq_nr && runl->runq[0]) {
		pbdma = nvkm_rd32(device, PBDMA_STATUS(runl->runq[0]->id)) & PBDMA_BUSY;
		if (pbdma)
			chid = PBDMA_CHID(nvkm_rd32(device, PBDMA_CHANNEL(runl->runq[0]->id)));
	}
	return tgm_kick_victim(eng, eng_high, pbdma != 0, chid, is_high(chid));
}

struct ramfc_chan {
	struct nvkm_chan *chan;
	void (*write)(void *arg);
	void *arg;
	int wait;
};

static int ramfc_own(void *arg)
{
	struct ramfc_chan *c = arg;

	if (!c->wait)
		return mutex_trylock(&c->chan->cgrp->runl->mutex);
	mutex_lock(&c->chan->cgrp->runl->mutex);
	return 1;
}

static void ramfc_release(void *arg)
{
	struct nvkm_runl *runl = ((struct ramfc_chan *)arg)->chan->cgrp->runl;
	struct nvkm_device *device = runl->fifo->engine.subdev.device;

	sched_preempt_drain_locked(device, runl);
	mutex_unlock(&runl->mutex);
	tgm_sched_runl_unlocked(device, runl);
}

static void ramfc_disable(void *arg)
{
	nvkm_chan_block(((struct ramfc_chan *)arg)->chan);
}

static void ramfc_enable(void *arg)
{
	nvkm_chan_allow(((struct ramfc_chan *)arg)->chan);
}

static int ramfc_preempt(void *arg)
{
	return nvkm_chan_preempt_locked(((struct ramfc_chan *)arg)->chan, true);
}

static void ramfc_write(void *arg)
{
	struct ramfc_chan *c = arg;

	c->write(c->arg);
}

int tgm_sched_ramfc(struct nvkm_device *device, unsigned int chid, void (*write)(void *arg),
		    void *arg, int wait)
{
	struct ramfc_chan c = {NULL, write, arg, wait};
	const struct tgm_ramfc_steps steps = {
		&c,           ramfc_own,     ramfc_release, ramfc_disable,
		ramfc_enable, ramfc_preempt, ramfc_write};
	struct nvkm_runl *runl = NULL;
	unsigned long flags = 0;

	nvkm_runl_foreach(runl, device->fifo)
	{
		struct nvkm_chan *found = nvkm_runl_chan_get_chid(runl, chid, &flags);

		if (found) {
			c.chan = found;
			nvkm_chan_put(&found, flags);
			break;
		}
	}
	if (!c.chan || !c.chan->func->preempt)
		return -ENOENT;
	return tgm_ramfc_write_quiesced(&steps);
}

int tgm_sched_resident(struct nvkm_device *device)
{
	struct nvkm_runl *runl = NULL;
	struct nvkm_engn *engn = NULL;
	const int cached = READ_ONCE(gr_runl_id);

	if (!switch_gpu_busy_low(&tgm_busy))
		return TGM_VICTIM_NONE;
	if (cached >= 0 && cached < SCHED_RUNLS && rl[cached].runl &&
	    rl[cached].runl->func->update == sched_update)
		return sched_victim(device, rl[cached].runl, NULL);
	nvkm_runl_foreach(runl, device->fifo)
	{
		if (runl->func->update != sched_update)
			continue;
		nvkm_runl_foreach_engn(engn, runl)
		{
			if (engn->engine->subdev.type == NVKM_ENGINE_GR)
				return sched_victim(device, runl, NULL);
		}
	}
	return TGM_VICTIM_NONE;
}

/* The kick's submission waits for `victim` to leave: the time it was first asked to, by this kick or a hold before it. */
static enum tgm_sched_kick queued_behind(enum tgm_sched_kick kick, int victim,
					 struct tgm_sched_queued *queued)
{
	u64 asked = kick == TGM_KICK_PREEMPTED ? tgm_clock_ptimer_now() : 0;

	queued->behind = -1;
	if (victim >= 0) {
		queued->asked_pt = tgm_hold_asked(victim, asked);
		if (queued->asked_pt)
			queued->behind = victim;
	}
	return counted(kick);
}

static void sched_preempt_drain_locked(struct nvkm_device *device, struct nvkm_runl *runl)
{
	u32 eng = 0;
	int victim = 0;

	if (!device || !runl || runl->id < 0 || runl->id >= SCHED_RUNLS ||
	    !tgm_preempt_state_pending(&rl[runl->id].preempt))
		return;
	if (tgm_preempt_state_take(&rl[runl->id].preempt) < 0)
		return;
	if (!switch_gpu_busy_low(&tgm_busy))
		return;
	victim = sched_victim(device, runl, &eng);
	if (victim == TGM_VICTIM_SWITCHING)
		victim = tgm_kick_loading(eng, is_high(PFIFO_ENG_NEXT_ID(eng)));
	if (victim < 0 || !tgm_kick_may_preempt(victim, tgm_hold_needed(victim)))
		return;
	if (nvkm_rd32(device, PFIFO_PREEMPT) & PFIFO_PREEMPT_PENDING) {
		if (tgm_preempt_state_request(&rl[runl->id].preempt, victim))
			sched_preempt_schedule(1);
		return;
	}
	nvkm_wr32(device, PFIFO_PREEMPT, victim);
	tgm_hold_asked(victim, tgm_clock_ptimer_now());
	if (TGM_STATS)
		__atomic_fetch_add(&st.preempted, 1, __ATOMIC_RELAXED);
}

void tgm_sched_runl_unlocked(struct nvkm_device *device, struct nvkm_runl *runl)
{
	if (!device || !runl || runl->id < 0 || runl->id >= SCHED_RUNLS ||
	    !tgm_preempt_state_pending(&rl[runl->id].preempt) ||
	    __atomic_load_n(&sched_suspended, __ATOMIC_ACQUIRE))
		return;
	if (!mutex_trylock(&runl->mutex))
		return;
	if (!__atomic_load_n(&sched_suspended, __ATOMIC_ACQUIRE))
		sched_preempt_drain_locked(device, runl);
	mutex_unlock(&runl->mutex);
}

static enum tgm_sched_kick sched_kick_runl(struct nvkm_device *device, struct nvkm_runl *runl,
					   struct tgm_sched_queued *queued)
{
	u32 eng = 0;
	int victim = 0;
	const int valid_id = runl->id >= 0 && runl->id < SCHED_RUNLS;

	if (!switch_gpu_busy_low(&tgm_busy)) {
		if (valid_id)
			tgm_preempt_state_clear(&rl[runl->id].preempt);
		queued->unread = 1;
		return counted(TGM_KICK_CLEAR);
	}
	victim = sched_victim(device, runl, &eng);
	if (victim == TGM_VICTIM_SWITCHING)
		victim = tgm_kick_loading(eng, is_high(PFIFO_ENG_NEXT_ID(eng)));
	if (victim == TGM_VICTIM_SWITCHING)
		return counted(TGM_KICK_SWITCHING);
	if (victim == TGM_VICTIM_NONE) {
		if (valid_id)
			tgm_preempt_state_clear(&rl[runl->id].preempt);
		return counted(TGM_KICK_CLEAR);
	}
	if (!tgm_kick_may_preempt(victim, tgm_hold_needed(victim)))
		return counted(TGM_KICK_FOLLOWED);
	/* nvkm writes PFIFO_PREEMPT under runl->mutex and waits for it there; record the pending
	 * preempt so runl->mutex release or preempt_work issues it without blocking this kick. */
	if (!mutex_trylock(&runl->mutex)) {
		if (valid_id && tgm_preempt_state_request(&rl[runl->id].preempt, victim))
			sched_preempt_schedule(0);
		return queued_behind(TGM_KICK_DEFERRED, victim, queued);
	}
	if (nvkm_rd32(device, PFIFO_PREEMPT) & PFIFO_PREEMPT_PENDING) {
		mutex_unlock(&runl->mutex);
		if (valid_id && tgm_preempt_state_request(&rl[runl->id].preempt, victim))
			sched_preempt_schedule(1);
		return queued_behind(TGM_KICK_SWITCHING, victim, queued);
	}
	if (valid_id)
		tgm_preempt_state_clear(&rl[runl->id].preempt);
	nvkm_wr32(device, PFIFO_PREEMPT, victim);
	mutex_unlock(&runl->mutex);
	return queued_behind(TGM_KICK_PREEMPTED, victim, queued);
}

enum tgm_sched_kick tgm_sched_kicked(struct nvkm_device *device, unsigned int chid,
				     struct tgm_sched_queued *queued)
{
	struct nvkm_runl *runl = NULL;
	const int cached = READ_ONCE(gr_runl_id);

	queued->behind = -1;
	queued->unread = 0;
	if (!is_high(chid))
		return TGM_KICK_CLEAR;
	if (cached >= 0 && cached < SCHED_RUNLS) {
		runl = rl[cached].runl;
		if (runl && runl->func->update == sched_update && (int)chid < runl->chid->nr &&
		    test_bit(chid, runl->chid->used))
			return sched_kick_runl(device, runl, queued);
	}
	nvkm_runl_foreach(runl, device->fifo)
	{
		if (runl->func->update != sched_update || (int)chid >= runl->chid->nr ||
		    !test_bit(chid, runl->chid->used))
			continue;
		return sched_kick_runl(device, runl, queued);
	}
	return TGM_KICK_CLEAR;
}

void tgm_sched_stats(char *buf, unsigned int len)
{
	u32 kicks = __atomic_exchange_n(&st.kicks, 0, __ATOMIC_RELAXED);
	u32 preempted = __atomic_exchange_n(&st.preempted, 0, __ATOMIC_RELAXED);
	u32 switching = __atomic_exchange_n(&st.switching, 0, __ATOMIC_RELAXED);
	u32 deferred = __atomic_exchange_n(&st.deferred, 0, __ATOMIC_RELAXED);
	u32 followed = __atomic_exchange_n(&st.followed, 0, __ATOMIC_RELAXED);

	scnprintf(buf, len,
		  "%u runlists interleaved, %u high kicks: %u preempted an app, %u found a switch "
		  "under "
		  "way, %u deferred, %u left the app they wait for running",
		  __atomic_load_n(&st.interleaved, __ATOMIC_RELAXED), kicks, preempted, switching,
		  deferred, followed);
}
