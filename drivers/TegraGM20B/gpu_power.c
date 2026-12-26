// SPDX-License-Identifier: MIT
// System sleep and wake, and rail gating.
#include "gpu_internal.h"
#include "SwitchGpuClock.h"
#include "TegraGM20BNapllMath.h"
#include "TegraGM20BSched.h"
#include "TegraGM20BSleep.h"

extern int tegra_gm20b_bringup_busy(void);
extern int tgm_display_is_on(void);

int tgm_shutting_down(void)
{
	return __atomic_load_n(&tgm_gpu.shutting_down, __ATOMIC_SEQ_CST);
}

/* system sleep (TegraGM20BSleep.h):
 * SC7 powers the SoC off with DRAM in self-refresh: the GPU's registers, falcons, L2 and PTIMER are lost; its memory is
 * kept (pool and nvkm instmem pages: instance blocks, RAMFC, page tables, runlists, GR context buffers, ACR's blob, rings,
 * fence pages). Every nvif object is in the one client m2() made (the user client's connections, the present and the
 * scrubber are its vmm, mem and channel objects), so nouveau's own suspend and resume (nouveau_do_suspend/_resume: the
 * channels idle, nvif_client_suspend, nvif_client_resume) take all of them. Around them:
 *  sleep  the gate shut (submissions and new channels wait for the wake, the present and the scrubber are refused), every
 *         channel's last fence (interrupt-driven, TGM_HANG_NS, else tgm_chan_hung), tgm_gpu.lock taken and held to the wake
 *         (every other nvif call waits), the idle clock off, nvif_client_suspend (each GR context unbound after a
 *         preempt that saves it, each channel blocked, preempted and off its runlist, events blocked), the L2's dirty
 *         lines written back (the GPU writes RAMFC and contexts through it: nvkm's gk20a instmem flushes it before every
 *         CPU look, instmem/gk20a.c), nvkm_device_fini(NVKM_SUSPEND) (what nvkm_udevice_fini would run if m2() held no
 *         device reference), interrupts off, then the rail gate (TRM 12.2.7.17: the MC client drained, clamp, reset,
 *         clocks off; VDD_GPU off).
 *  wake   the rail ungate (VDD_GPU, then TRM 12.2.7.17's steps, M1's power-up), interrupts on, then the boot's order:
 *         M1's PRI ring, timer and GPCPLL, tgm_clk_raise() (the relock under M1's quiet conditions, before any falcon
 *         runs), tgm_m2_device_init() (ACR's HS load again, which checks the GPU still reports the WPR it was built for;
 *         the PMU; every engine with a user, GR's FECS/GPCCS through the PMU), nvif_client_resume (channels bound and
 *         back on their runlists, GR contexts rebound, events allowed), one fence on a kernel channel, the idle clock,
 *         tgm_gpu.lock, the gate. */
static struct {
	enum tgm_sleep_plan plan; /* the last sleep's, until its wake */
	int khz; /* the GPC clock before sleep: its run rate, also when the idle clock had it low */
	int idle_on;
} sc7;

#if TGM_DEBUG_PROBES
int tgm_sc7_waking;
#endif

static u64 us_since(u64 start)
{
	return (nvxnu_nanotime() - start) / 1000;
}

static void sleep_gate(void)
{
	const int shutting_down = READ_ONCE(tgm_gpu.shutting_down);
	u64 start = nvxnu_nanotime();
	u64 end = start + TGM_HANG_NS;
	u64 inside = 0;

	mutex_lock(&tgm_gate_lock);
	tgm_gate_close(&tgm_sc7_gate);
	inside = tgm_gate_inside(&tgm_sc7_gate);
	while (!tgm_gate_drained(&tgm_sc7_gate)) {
		if (!nvxnu_mutex_sleep(tgm_gate_lock.lck, TGM_GATE_DRAINED, end) &&
		    !tgm_gate_drained(&tgm_sc7_gate)) {
			if (shutting_down) {
				nvxnu_log("tegra-gm20b: shutdown: %llu callers still in the GPU "
					  "%llu ms after its gate shut\n",
					  (unsigned long long)tgm_gate_inside(&tgm_sc7_gate),
					  (unsigned long long)(TGM_HANG_NS / 1000000));
				break;
			}
			nvxnu_panic(
				"tegra-gm20b: sleep: %llu callers still in the GPU %llu ms after "
				"its gate shut",
				(unsigned long long)tgm_gate_inside(&tgm_sc7_gate),
				(unsigned long long)(TGM_HANG_NS / 1000000));
		}
	}
	mutex_unlock(&tgm_gate_lock);
	tgm_journal("tegra-gm20b: sleep: submissions held (%llu were in the driver): %llu us",
		    (unsigned long long)inside, us_since(start));
}

#define SLEEP_RECOVERIES 3

static void sleep_fences(void)
{
	const int shutting_down = READ_ONCE(tgm_gpu.shutting_down);
	struct tgm_chan *chan = NULL;
	u64 start = nvxnu_nanotime();
	u64 end = start + TGM_HANG_NS;
	u64 id = 0;
	u32 seqno = 0;
	u32 chans = 0;
	u32 waits = 0;
	u32 recoveries = 0;
	int busy = 0;

	tgm_promise_sleep_drain();
	for (;;) {
		u32 seq = nvxnu_wake_seq();

		busy = 0;
		chans = 0;
		mutex_lock(&tgm_live_lock);
		if (shutting_down && nvxnu_nanotime() >= end) {
			u32 aborted = 0;

			list_for_each_entry(chan, &tgm_live_chans, live)
			{
				chans++;
				if (READ_ONCE(chan->error) ||
				    (s32)(tgm_chan_completed(chan) - chan->submitted) >= 0)
					continue;
				tgm_chan_abort_offline(chan);
				aborted++;
			}
			mutex_unlock(&tgm_live_lock);
			if (aborted)
				nvxnu_log("tegra-gm20b: shutdown: aborted %u active channels after "
					  "%llu ms\n",
					  aborted, (nvxnu_nanotime() - start) / 1000000);
			break;
		}
		list_for_each_entry(chan, &tgm_live_chans, live)
		{
			chans++;
			if (busy || READ_ONCE(chan->error) ||
			    (s32)(tgm_chan_completed(chan) - chan->submitted) >= 0)
				continue;
			/* the gate is shut, so no work comes after this: what is stuck is killed, slow work gets more
			 * time, each up to SLEEP_RECOVERIES times */
			if (nvxnu_nanotime() >= end) {
				if (++recoveries > SLEEP_RECOVERIES ||
				    tgm_hang_recover(chan, "system sleep", chan->submitted,
						     nvxnu_nanotime() - start) == TGM_HANG_STUCK) {
					tgm_chan_hung(chan, "system sleep", chan->submitted,
						      nvxnu_nanotime() - start);
				}
				end = nvxnu_nanotime() + TGM_HANG_NS;
			}
			busy = 1;
			id = chan->id;
			seqno = chan->submitted;
			/* the gate is drained, so no owner's submission or wake entry is under way */
			if (switch_gpu_quiet_need(&chan->quiet, seqno))
				tgm_chan_wake_push(chan);
		}
		mutex_unlock(&tgm_live_lock);
		if (!busy)
			break;
		waits++;
		if (!nvxnu_idle(seq, end) && !shutting_down && tgm_chan_announced_id(id, seqno))
			nvxnu_wake_due(seq, "fence", seqno);
	}
	nvxnu_irq_drain();
	tgm_journal("tegra-gm20b: sleep: %u channels idle (%u fence waits): %llu us", chans, waits,
		    us_since(start));
}

static void sleep_timers_cancel(int full_quiesce)
{
	tgm_iso_suspend();
	tgm_scrub_suspend();
	tgm_present_suspend();
	switch_gpu_bridge_suspend();
	switch_gpu_cached_zero_suspend();
	switch_gpu_vm_compress_suspend();
	switch_gpu_cde_suspend();
	switch_gpu_backing_suspend();
	if (full_quiesce)
		tgm_promise_quiesce();
}

static void sleep_idle_workers_cancel(void)
{
	if (!tgm_idle.clk)
		return;
	nvxnu_work_cancel_wait(tgm_idle.settle_w);
	nvxnu_work_cancel_wait(tgm_idle.drop_w);
	nvxnu_work_cancel_wait(tgm_idle.raise_w);
	__atomic_store_n(&tgm_idle.settling, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&tgm_idle.dropping, 0, __ATOMIC_SEQ_CST);
}

static void sleep_idle_off(void)
{
	sc7.khz = nvkm_clk_read(tgm_gpu.device->clk, nv_clk_src_gpc);
	sc7.idle_on = 0;
	if (!tgm_idle.clk)
		return;
	nvxnu_mutex_lock(tgm_idle.clk);
	sc7.idle_on = READ_ONCE(tgm_idle.on);
	WRITE_ONCE(tgm_idle.on, 0);
	if (READ_ONCE(tgm_idle.low)) {
		if (stats_on())
			tgm_idle.low_ns += nvxnu_nanotime() - tgm_idle.low_since;
		WRITE_ONCE(tgm_idle.low, 0);
		sc7.khz = (int)tgm_idle.run_khz;
	}
	nvxnu_mutex_unlock(tgm_idle.clk);
	sleep_idle_workers_cancel();
}

static void sleep_nvkm(void)
{
	const int shutting_down = READ_ONCE(tgm_gpu.shutting_down);
	struct nvkm_device *device = tgm_gpu.device;
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	int ret = nvif_client_suspend(&tgm_gpu.client, false);

	if (ret) {
		if (shutting_down)
			nvxnu_log("tegra-gm20b: shutdown: nvkm object suspend failed: %d\n", ret);
		else
			nvxnu_panic("tegra-gm20b: sleep: nvkm object suspend failed: %d", ret);
	}
	tgm_journal("tegra-gm20b: sleep: nvkm objects suspended (GR contexts saved, channels off "
		    "the runlist): %llu us",
		    us_since(start));
	start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	nvkm_mmu_pt_quarantine_drain_pending(device->mmu);
	tgm_stamp_last = tgm_stamp_monotonic(tgm_stamp_last, nvkm_timer_read(device->timer));
	/* nvgpu_mm_suspend cleans the comptag lines (FLUSH_L2_CLEAN_COMPTAGS) before its L2 flush: the backing store must
	 * hold every line the L2 loses with its power */
	if (device->ltc->num_tags) {
		nvkm_wr32(device, 0x07000c, 0x00000001);
		/* nouveau's nvkm_wait_msec assigns in its loop's condition and widens the timeout. */
		/* NOLINTBEGIN(bugprone-signed-bitwise) */
		/* NOLINTBEGIN(bugprone-assignment-in-if-condition) */
		/* NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result) */
		if (nvkm_wait_msec(device, 2000, 0x07000c, 0x00000003, 0x00000000) < 0) {
			if (shutting_down)
				nvxnu_log("tegra-gm20b: shutdown: comptag clean still busy after "
					  "2 s (%08x)\n",
					  nvkm_rd32(device, 0x07000c));
			else
				nvxnu_panic(
					"tegra-gm20b: sleep: comptag clean still busy after 2 s "
					"(%08x)",
					nvkm_rd32(device, 0x07000c));
		}
		/* NOLINTEND(bugprone-implicit-widening-of-multiplication-result) */
		/* NOLINTEND(bugprone-assignment-in-if-condition) */
		/* NOLINTEND(bugprone-signed-bitwise) */
	}
	nvkm_ltc_flush(device->ltc);
	if (nvkm_rd32(device, 0x070010) &
	    0x3) { /* FLUSH_L2_FLUSH_DIRTY: 0 pending, 1 outstanding */
		if (shutting_down)
			nvxnu_log("tegra-gm20b: shutdown: L2 flush still busy after 2 s (%08x)\n",
				  nvkm_rd32(device, 0x070010));
		else
			nvxnu_panic("tegra-gm20b: sleep: L2 flush still busy after 2 s (%08x)",
				    nvkm_rd32(device, 0x070010));
	}
	tgm_clk_suspend(device);
	nvxnu_irq_suspend();
	tgm_recover_suspend();
	ret = nvkm_device_fini(device, NVKM_SUSPEND);
	if (ret) {
		if (shutting_down)
			nvxnu_log("tegra-gm20b: shutdown: nvkm device suspend failed: %d\n", ret);
		else
			nvxnu_panic("tegra-gm20b: sleep: nvkm device suspend failed: %d", ret);
	}
	tgm_journal("tegra-gm20b: sleep: L2 written back, nvkm device suspended at %d kHz: %llu us",
		    sc7.khz, us_since(start));
}

static void sleep_power_down(void)
{
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	int drained = 0;
	int ret = 0;

	nvxnu_irq_suspend();
	tgm_recover_suspend();
	drained = tegra_gm20b_rail_gate(&ret);
	if (drained)
		nvxnu_log("tegra-gm20b: sleep: the MC's GPU client did not drain (%d)\n", drained);
	if (ret)
		nvxnu_log("tegra-gm20b: sleep: VDD_GPU may still be on (MAX77812 %d)\n", ret);
	tgm_journal("tegra-gm20b: sleep: interrupts off, MC client %s, clocks off, VDD_GPU %s: "
		    "%llu us",
		    drained ? "NOT drained" : "drained", ret ? "MAYBE STILL ON" : "off",
		    us_since(start));
}

static void wake_power_up(void)
{
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	int ret = 0;
	int uv = 0;

	tgm_sc7_trail("gpu wake: rail_ungate");
	ret = tegra_gm20b_rail_ungate();
	tgm_sc7_trail("gpu wake: irq_resume ret=%d", ret);
	if (ret) {
		nvxnu_panic("tegra-gm20b: wake: GPU power-up failed: %d (VDD_GPU, clocks, clamp)",
			    ret);
	}
	nvxnu_irq_resume();
	tgm_sc7_trail("gpu wake: power_up ok");
	if (TGM_DEBUG_PROBES)
		tegra_gm20b_rail_get_uv(&uv);
	tgm_journal("tegra-gm20b: wake: VDD_GPU %d uV, clocks on, out of reset and clamp: %llu us",
		    uv, us_since(start));
}

/* After nvkm_timer_init, which restarts PTIMER from ktime: forward past the last GPU time before the power-down when the
 * GPU's clock had run ahead of ktime, so every time after the wake is after every one before it; then the power-up's clock
 * anchor, before any channel runs. */
static void stamp_reseed(struct nvkm_device *device)
{
	u64 floor = tgm_stamp_reseed(tgm_stamp_last, nvkm_timer_read(device->timer));

	if (floor) {
		device->timer->func->time(device->timer, floor);
		nvkm_timer_alarm_trigger(device->timer);
	}
	tgm_clock_anchor_publish(device);
}

/* M1 after nvkm_device_tegra_new() */
static void wake_m1(void)
{
	struct nvkm_device *device = tgm_gpu.device;
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	u32 boot0 = 0;
	u32 ring = 0;
	int ret = 0;

	tgm_sc7_trail("gpu wake: m1 rd boot0");
	boot0 = nvkm_rd32(device, 0x000000);
	tgm_sc7_trail("gpu wake: m1 boot0=%08x", boot0);
	if (boot0 != tgm_gpu.boot0) {
		nvxnu_panic("tegra-gm20b: wake: BOOT_0 reads %08x after the power-up, %08x before "
			    "sleep",
			    boot0, tgm_gpu.boot0);
	}
	tgm_sc7_trail("gpu wake: m1 privring");
	ret = nvkm_subdev_init(device->privring);
	tgm_sc7_trail("gpu wake: m1 timer ret=%d", ret);
	if (!ret)
		ret = nvkm_subdev_init(&device->timer->subdev);
	if (!ret)
		stamp_reseed(device);
	ring = nvkm_rd32(device,
			 0x120050); /* PRI_RINGMASTER_START_RESULTS, bit 0 = connectivity pass */
	tgm_sc7_trail("gpu wake: m1 clk ring=%08x ret=%d", ring, ret);
	if (!ret)
		ret = nvkm_subdev_init(&device->clk->subdev);
	if (!ret) {
		/* nouveau's nvkm_mask computes in int and declares two locals. */
		/* NOLINTNEXTLINE(bugprone-signed-bitwise,readability-isolate-declaration) */
		nvkm_mask(device, 0x137250, 0x0000003f, 0x00000000); /* M1's 1:1 bypass divider */
	}
	if (ret || badf(ring) || !(ring & 1)) {
		nvxnu_panic("tegra-gm20b: wake: PRI ring %08x, timer or GPCPLL init failed: %d",
			    ring, ret);
	}
	tgm_journal("tegra-gm20b: wake: BOOT_0 %08x, PRI ring %08x, timer, GPCPLL_CFG %08x at %d "
		    "kHz: %llu us",
		    boot0, ring, nvkm_rd32(device, 0x137000),
		    nvkm_clk_read(device->clk, nv_clk_src_gpc), us_since(start));
}

static void wake_clock(void)
{
	struct nvkm_device *device = tgm_gpu.device;
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	char line[200] = "";
	int ret = 0;
	int ceiling_ret = 0;
	int khz = 0;
	int expected_floor = 0;
	u32 cfg = 0;
	u32 dvfs1 = 0;
	u32 vco = 0;

	tgm_sc7_trail("gpu wake: clk_raise");
	ret = tgm_clk_raise(line, sizeof(line));
	tgm_sc7_trail("gpu wake: clk_raised ret=%d", ret);

#if TGM_DEBUG_PROBES
	tgm_rail_wake_seen(nvkm_rd32(device, GPCPLL_COEFF_R));
#endif
	if (!ret && sc7.idle_on) {
		ceiling_ret = tgm_clock_ceiling_restore();
		if (ceiling_ret)
			nvxnu_log("tegra-gm20b: wake: clock ceiling restore skipped (%d)\n",
				  ceiling_ret);
	}
	khz = nvkm_clk_read(device->clk, nv_clk_src_gpc);
	cfg = nvkm_rd32(device, TGM_GPCPLL_CFG_R);
	dvfs1 = nvkm_rd32(device, TGM_GPCPLL_DVFS1_R);
	vco = nvkm_rd32(device, TGM_SEL_VCO_R);
	expected_floor =
		tgm_wake_clock_floor_khz(sc7.khz, tgm_clk_raised_khz(),
					 sc7.idle_on ? tgm_clock_policy_ceiling_khz() : 0, 76800);
	if (ret || khz <= 0 || !tgm_napll_cfg_running(cfg, dvfs1) || !(vco & 1) ||
	    khz < expected_floor) {
		nvxnu_panic("tegra-gm20b: wake: GPU clock %d kHz, expected >= %d kHz (%d kHz "
			    "before sleep; GPCPLL_CFG %08x COEFF %08x DVFS1 %08x SEL_VCO %x)%s%s",
			    khz, expected_floor, sc7.khz, cfg, nvkm_rd32(device, GPCPLL_COEFF_R),
			    dvfs1, vco, line[0] ? ": " : "", line);
	}
	tgm_journal("tegra-gm20b: wake: GPU clock %d kHz (GPCPLL COEFF %08x): %llu us", khz,
		    nvkm_rd32(device, GPCPLL_COEFF_R), us_since(start));
}

static void wake_device(void)
{
	struct nvkm_device *device = tgm_gpu.device;
	struct nvkm_acr *acr = device->acr;
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	u64 lo = 0;
	u64 hi = 0;
	const char *at = "";
	u32 mc[5];
	int ret = 0;

#if TGM_DEBUG_PROBES
	if (__atomic_load_n(&tgm_sc7_waking, __ATOMIC_ACQUIRE)) {
		nvkm_wr32(device, 0x100cd4, 2);
		lo = (u64)(nvkm_rd32(device, 0x100cd4) & 0xffffff00) << 8;
		nvkm_wr32(device, 0x100cd4, 3);
		hi = ((u64)(nvkm_rd32(device, 0x100cd4) & 0xffffff00) << 8) + 0x20000;
		tegra_gm20b_mc_gpu_wpr(mc);
		tgm_journal("tegra-gm20b: wake: pre-m2 WPR %llx-%llx (acr %llx-%llx) MC2 "
			    "CFG0 %08x BOM %08x SZ %u CA2 %08x CA4 %08x",
			    lo, hi, acr ? acr->wpr_start : 0, acr ? acr->wpr_end : 0, mc[0], mc[1],
			    mc[2], mc[3], mc[4]);
		tgm_journal_flush();
	}
#endif
	ret = tgm_m2_device_init(device, &at);

	if (ret || !acr || !acr->done) {
		/* gm200_acr_wpr_check(): the WPR the GPU reports now; ACR built its image for acr->wpr_start/_end */
		nvkm_wr32(device, 0x100cd4, 2);
		lo = (u64)(nvkm_rd32(device, 0x100cd4) & 0xffffff00) << 8;
		nvkm_wr32(device, 0x100cd4, 3);
		hi = ((u64)(nvkm_rd32(device, 0x100cd4) & 0xffffff00) << 8) + 0x20000;
		tegra_gm20b_mc_gpu_wpr(mc);
		nvxnu_panic(
			"tegra-gm20b: wake: nvkm init failed at %s: %d, ACR %s; the GPU reports "
			"WPR %llx-%llx, ACR's image is for %llx-%llx; MC carveout 2 CFG0 %08x "
			"BOM %08x SIZE %u x 128 KiB CLIENT_ACCESS2 %08x CLIENT_ACCESS4 %08x",
			at, ret, acr && acr->done ? "loaded" : "NOT loaded", lo, hi,
			acr ? acr->wpr_start : 0, acr ? acr->wpr_end : 0, mc[0], mc[1], mc[2],
			mc[3], mc[4]);
	}
	tgm_journal("tegra-gm20b: wake: nvkm device up (ACR loaded, WPR %llx-%llx; PMU; GR "
		    "FECS/GPCCS): %llu us",
		    acr->wpr_start, acr->wpr_end, us_since(start));
}

static void wake_nvkm(void)
{
	struct tgm_chan *chan = NULL;
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	u32 chans = 0;
	u32 dead = 0;
	int ret = 0;

	tgm_sc7_trail("gpu wake: client_resume");
	ret = nvif_client_resume(&tgm_gpu.client);
	tgm_sc7_trail("gpu wake: client_resume ret=%d", ret);

	if (ret)
		nvxnu_panic("tegra-gm20b: wake: nvkm object resume failed: %d", ret);
	if (TGM_DEBUG_PROBES) {
		mutex_lock(&tgm_live_lock);
		list_for_each_entry(chan, &tgm_live_chans, live)
		{
			chans++;
			dead += READ_ONCE(chan->error) != 0;
		}
		mutex_unlock(&tgm_live_lock);
	}

	tgm_journal("tegra-gm20b: wake: nvkm objects resumed (%u channels back on the runlist, %u "
		    "dead ones left off): %llu us",
		    chans - dead, dead, us_since(start));
}

/* One kernel fence through the host, PBDMA, semaphore release and nonstall interrupt before any user work. The scrubber's
 * channel when there is one: no caller waiting at the gate holds tgm_scrub.lock (tgm_present.lock is held around a channel
 * creation, which waits at the gate, while tgm_present.chan is still NULL). */
static void wake_fence(void)
{
	struct tgm_chan *chan = tgm_scrub.chan ? tgm_scrub.chan : tgm_present.chan;
	struct mutex *lock = tgm_scrub.chan ? &tgm_scrub.lock : &tgm_present.lock;
	u64 start = nvxnu_nanotime();
	u64 end = start + TGM_PRESENT_NS;
	u32 seqno = 0;
	int ret = 0;

	if (!chan || READ_ONCE(chan->error)) {
		tgm_journal("tegra-gm20b: wake: no kernel channel to test the GPU on");
		return;
	}
	tgm_sc7_trail("gpu wake: fence lock %s", chan->owner);
	mutex_lock(lock);
	ret = chan_push_wait(chan, CHAN_FENCE_DWORDS);
	if (ret) {
		nvxnu_panic("tegra-gm20b: wake: %s channel push buffer unavailable: %d",
			    chan->owner, ret);
	}
	seqno = chan_fence(chan);
	mutex_unlock(lock);
	tgm_sc7_trail("gpu wake: fence wait %u", seqno);
	for (;;) {
		u32 seq = nvxnu_wake_seq();
		if ((s32)(tgm_chan_completed(chan) - seqno) >= 0)
			break;
		if (nvxnu_nanotime() >= end)
			tgm_chan_hung(chan, "wake: kernel fence", seqno, nvxnu_nanotime() - start);
		if (!nvxnu_idle(seq, end) && (s32)(tgm_chan_completed(chan) - seqno) >= 0)
			nvxnu_wake_due(seq, "fence", seqno);
	}
	tgm_journal("tegra-gm20b: wake: %s channel fence %u done: %llu us", chan->owner, seqno,
		    us_since(start));
}

/* The idle clock back and the gate open, tgm_gpu.lock still held (system sleep's wake_open releases it first). */
static const char *wake_open_locked(void)
{
	const char *clock = "not in use";

	if (tgm_idle.clk && sc7.idle_on)
		clock = tgm_idle_wake();
	return clock;
}

static void gate_open(void)
{
	mutex_lock(&tgm_gate_lock);
	tgm_gate_open(&tgm_sc7_gate);
	nvxnu_wakeup(&tgm_sc7_gate.shut);
	mutex_unlock(&tgm_gate_lock);
	scrub_kick();
	tgm_present_redo_kick();
}

static void wake_open(void)
{
	u64 start = nvxnu_nanotime();
	const char *clock = NULL;

	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_OPEN);
	clock = wake_open_locked();
	mutex_unlock(&tgm_gpu.lock);
	gate_open();
	tgm_journal("tegra-gm20b: wake: submissions open, idle clock %s: %llu us", clock,
		    us_since(start));
}

void tgm_sleep(void)
{
	sc7.plan = tgm_sleep_plan(tgm_gpu.stage, tgm_gpu.device != NULL);
	switch (sc7.plan) {
	case TGM_SLEEP_NOTHING:
		return;
	case TGM_SLEEP_POWER:
		switch_sleep_mark(SWITCH_STEP_GPU_POWER_DOWN);
		sleep_power_down();
		switch_sleep_mark(SWITCH_STEP_GPU_DOWN);
		tgm_journal("tegra-gm20b: sleep: no nvkm client (bring-up stopped after stage %d): "
			    "powered down",
			    tgm_gpu.stage);
		return;
	case TGM_SLEEP_FULL:
		break;
	}
	switch_gpu_pack_sleep_begin();
	switch_sleep_mark(SWITCH_STEP_GPU_GATE);
	sleep_gate();
	tgm_chan_ramfc_suspend();
	tgm_deadline_suspend();
#if TGM_STATS
	tgm_stats_suspend();
#endif
	switch_sleep_mark(SWITCH_STEP_GPU_FENCES);
	sleep_fences();
	sleep_timers_cancel(1);
	mutex_lock(&tgm_gpu.lock);
	switch_sleep_mark(SWITCH_STEP_GPU_IDLE_OFF);
	sleep_idle_off();
	switch_sleep_mark(SWITCH_STEP_GPU_NVKM);
	sleep_nvkm();
	switch_sleep_mark(SWITCH_STEP_GPU_POWER_DOWN);
	sleep_power_down();
	switch_sleep_mark(SWITCH_STEP_GPU_DOWN);
}

void tgm_wake(void)
{
	enum tgm_sleep_plan plan = sc7.plan;

	sc7.plan = TGM_SLEEP_NOTHING;
	tgm_trail("gpu wake: plan=%d stage=%d", (int)plan, tgm_gpu.stage);
	switch (plan) {
	case TGM_SLEEP_NOTHING:
		return;
	case TGM_SLEEP_POWER:
		tgm_journal("tegra-gm20b: wake: GPU left off (its bring-up stopped after stage %d)",
			    tgm_gpu.stage);
		return;
	case TGM_SLEEP_FULL:
		break;
	}
#if TGM_DEBUG_PROBES
	__atomic_store_n(&tgm_sc7_waking, 1, __ATOMIC_RELEASE);
#endif
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_POWER);
	wake_power_up();
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_M1);
	wake_m1();
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_CLOCK);
	wake_clock();
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_DEVICE);
	wake_device();
	tgm_recover_arm(tgm_gpu.device);
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_NVKM);
	wake_nvkm();
	/* before the gate opens: a job queued from then on is the hang rule's again */
	tgm_promise_resume();
	switch_sleep_mark(SWITCH_STEP_GPU_WAKE_FENCE);
	switch_idle_note_gpu_kick();
	wake_fence();
	tgm_clkgate_enable(tgm_gpu.device);
	wake_open();
	tgm_sc7_trail("gpu wake: post-open");
	switch_gpu_pack_sleep_end();
	switch_gpu_backing_resume();
	tgm_sched_resume();
	tgm_deadline_resume();
#if TGM_STATS
	tgm_stats_resume();
#endif
#if TGM_DEBUG_PROBES
	__atomic_store_n(&tgm_sc7_waking, 0, __ATOMIC_RELEASE);
#endif
}

/* Rail-gating (TegraGM20BRail.h), from TegraGM20B.cpp's rail worker: system sleep's sleep steps, its durable trail
 * left alone, then tgm_gpu.lock released with the GPU marked down and the gate left shut. 0 (down), or -EBUSY for a GPU
 * without an nvkm client (it stays as it is). */
int tgm_rail_down(void)
{
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;

	if (__atomic_load_n(&tgm_gpu.shutting_down, __ATOMIC_SEQ_CST))
		return -EBUSY;
	if (__atomic_load_n(&tgm_gpu.railed, __ATOMIC_SEQ_CST))
		return 0;
	if (tgm_sleep_plan(tgm_gpu.stage, tgm_gpu.device != NULL) != TGM_SLEEP_FULL)
		return -EBUSY;
	switch_gpu_pack_sleep_begin();
	sleep_gate();
	tgm_chan_ramfc_suspend();
	tgm_deadline_suspend();
#if TGM_STATS
	tgm_stats_suspend();
#endif
	sleep_fences();
	sleep_timers_cancel(0);
	mutex_lock(&tgm_gpu.lock);
	sleep_idle_off();
	sleep_nvkm();
	sleep_power_down();
	__atomic_store_n(&tgm_gpu.railed, 1, __ATOMIC_SEQ_CST);
	mutex_unlock(&tgm_gpu.lock);
	/* callers waiting at the gate now wake the GPU themselves (tgm_gate_enter) */
	mutex_lock(&tgm_gate_lock);
	nvxnu_wakeup(&tgm_sc7_gate.shut);
	mutex_unlock(&tgm_gate_lock);
	tgm_journal("tegra-gm20b: rail down in %llu us", us_since(start));
	return 0;
}

/* The caller holds tgm_gpu.lock and finds the GPU rail-gated: system sleep's wake steps under that lock, and the gate open.
 * Not wake_fence: its kernel channel's lock may be the caller's (tgm_present.lock around a channel creation), and the
 * caller's own work is the GPU's next test. `site` is the caller's return address, NULL for the display. */
void tgm_rail_up_locked(const void *site)
{
	u64 start = TGM_DEBUG_PROBES ? nvxnu_nanotime() : 0;
	const char *clock = NULL;

	if (__atomic_load_n(&tgm_gpu.shutting_down, __ATOMIC_SEQ_CST))
		return;
	tgm_rail_moving();
	wake_power_up();
	wake_m1();
	wake_clock();
	wake_device();
	tgm_recover_arm(tgm_gpu.device);
	/* Wake the frame core from C7 in parallel with nvkm bring-up, then refresh the WFI window before opening the
	 * gate for the post-wake fence. */
	switch_idle_note_gpu_kick();
	wake_nvkm();
	tgm_clkgate_enable(tgm_gpu.device);
	clock = wake_open_locked();
	tgm_promise_resume();
	switch_idle_note_gpu_kick();
	/* The gate opens before railed clears: a closer acts only once it has seen the GPU up (tgm_rail_down, the worker's
	 * tgm_railed(), SwitchSuspend's tgm_rail_sc7_hold), so its close can never land before this open and be undone. */
	gate_open();
	switch_gpu_pack_sleep_end();
	switch_gpu_backing_resume();
	__atomic_store_n(&tgm_gpu.railed, 0, __ATOMIC_SEQ_CST);
	tgm_deadline_resume();
#if TGM_STATS
	tgm_stats_resume();
#endif
	if (TGM_DEBUG_PROBES) {
		if (site) {
			if (!tgm_rail_ups.demand++)
				tgm_rail_ups.first_site = site;
		} else {
			tgm_rail_ups.display++;
		}
	}

	/* the first site as an offset from tgm_stage: KASLR-free, resolved against the kernel's symbols */
	tgm_journal(
		"tegra-gm20b: rail up in %llu us, idle clock %s (rail: %u up (display %u, "
		"demand %u by "
		"tgm_stage%+ld); %llu KiB zeroed on the CPU while down)",
		us_since(start), clock, tgm_rail_ups.display + tgm_rail_ups.demand,
		tgm_rail_ups.display, tgm_rail_ups.demand,
		tgm_rail_ups.first_site
			? (long)((unsigned long)tgm_rail_ups.first_site - (unsigned long)tgm_stage)
			: 0L,
		(unsigned long long)(__atomic_load_n(&tgm_rail_ups.cpu_zeroed, __ATOMIC_RELAXED) >>
				     10));
	tgm_rail_moved(site != NULL);
}

/* The rail worker, for the display coming on: the GPU up if it is rail-gated, on this thread. */
void tgm_rail_up(void)
{
	mutex_lock(&tgm_gpu.lock);
	if (tgm_gpu.railed && !tgm_gpu.shutting_down)
		tgm_rail_up_locked(NULL);
	mutex_unlock(&tgm_gpu.lock);
}

int tgm_railed(void)
{
	return __atomic_load_n(&tgm_gpu.railed, __ATOMIC_SEQ_CST);
}

/* System sleep with the GPU rail-gated, on SwitchSuspend's one thread: tgm_gpu.lock held from its suspend to its resume, as
 * tgm_sleep holds it, so no caller wakes the GPU in between; whoever needs it after the resume wakes it then. 1 when
 * held (the GPU was down), 0 when the caller must take system sleep's own path (tgm_sleep). */
int tgm_rail_sc7_hold(void)
{
	mutex_lock(&tgm_gpu.lock);
	if (tgm_gpu.railed) {
		tgm_promise_quiesce();
		switch_gpu_backing_suspend();
		return 1;
	}
	mutex_unlock(&tgm_gpu.lock);
	return 0;
}

void tgm_rail_sc7_release(void)
{
	tgm_promise_unquiesce();
	switch_gpu_backing_resume();
	mutex_unlock(&tgm_gpu.lock);
}

void tegra_gm20b_shutdown(void)
{
	enum tgm_sleep_plan plan;
	int was_railed = 0;
	u32 i;

	if (__atomic_exchange_n(&tgm_gpu.shutting_down, 1, __ATOMIC_SEQ_CST))
		return;
	tgm_rail_shutdown_begin();
	switch_gpu_compiler_shutdown();
	switch_gpu_pack_shutdown();
	plan = tgm_sleep_plan(tgm_gpu.stage, tgm_gpu.device != NULL);
	if (plan == TGM_SLEEP_NOTHING)
		return;
	for (;;) {
		if (plan == TGM_SLEEP_FULL && !READ_ONCE(tgm_gpu.railed)) {
			sleep_gate();
			tgm_chan_ramfc_suspend();
			tgm_deadline_suspend();
#if TGM_STATS
			tgm_stats_suspend();
#endif
			sleep_fences();
		}
		sleep_timers_cancel(1);
		mutex_lock(&tgm_gpu.lock);
		was_railed = READ_ONCE(tgm_gpu.railed);
		if (plan == TGM_SLEEP_FULL && !was_railed && !tgm_gate_is_shut(&tgm_sc7_gate)) {
			mutex_unlock(&tgm_gpu.lock);
			continue;
		}
		break;
	}
	if (plan == TGM_SLEEP_POWER) {
		if (!was_railed) {
			sleep_power_down();
			__atomic_store_n(&tgm_gpu.railed, 1, __ATOMIC_SEQ_CST);
		}
	} else if (!was_railed) {
		sleep_idle_off();
		sleep_nvkm();
		sleep_power_down();
		__atomic_store_n(&tgm_gpu.railed, 1, __ATOMIC_SEQ_CST);
	} else {
		nvxnu_irq_suspend();
		tgm_recover_suspend();
		sleep_idle_workers_cancel();
	}
	/* Keep tgm_gpu.lock held through power-off so no tgm_gpu_lock() caller wakes or touches BAR0. */
	for (i = 0; i < TGM_WAITERS; i++)
		nvxnu_wword_wake(&tgm_waiter_words[i], 0);
	nvxnu_wake();
}

/* Lock-free O(1) gate for background VM offload (page scrubber, batch compressor):
 * checks stage, rail/SC7 state, driver re-entrancy (gate_inside == 0 avoids deadlock if a
 * GPU path triggers VM allocation), recovery, present, and any active 3D/compositor channel. */
int tgm_gpu_awake_idle_for_bg(void)
{
	if (READ_ONCE(tgm_gpu.stage) < 3)
		return 0;
	if (__atomic_load_n(&tgm_gpu.shutting_down, __ATOMIC_ACQUIRE))
		return 0;
	if (__atomic_load_n(&tgm_gpu.railed, __ATOMIC_ACQUIRE))
		return 0;
	if (tgm_gate_is_shut(&tgm_sc7_gate) || tgm_gate_inside(&tgm_sc7_gate) != 0)
		return 0;
	if (tegra_gm20b_bringup_busy())
		return 0;
	if (!tgm_display_is_on())
		return 0;
	if (tgm_recover_busy())
		return 0;
	if (__atomic_load_n(&tgm_present.pending, __ATOMIC_ACQUIRE) != 0)
		return 0;
	if (switch_gpu_busy_among(&tgm_busy, tgm_busy.live))
		return 0;
	return 1;
}
