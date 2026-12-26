/* SPDX-License-Identifier: MIT */
#pragma once
#include "SwitchGpuClock.h"
#include "SwitchGpuPowerPolicy.h"

static struct switch_gpu_power_policy_state tgm_power_policy = {0, 100u, 0, 0, 1u, 0};

/* Under tgm_idle.clk: a divider change that did not take, which is a defect of ours to find from the line, not a state
 * to wait out. The run rate goes back (the divider, else nouveau's full reprogram of the rate); the idle clock stays in
 * use, so the next idle period drops by the normal path. A run rate that could not be put back leaves the divider
 * marked low, so the next raise tries again. */
static void idle_fail(const char *what, u32 pl)
{
	int back = pl_switch(tgm_idle.run_pl);
	if (back)
		back = clk_prog_khz(tgm_gpu.device, tgm_idle.run_khz);
	__atomic_store_n(&tgm_idle.low, back ? 1 : 0, __ATOMIC_RELEASE);
	nvxnu_log("tegra-gm20b: idle clock: %s to PL %u did not take (GPCPLL_CFG %08x COEFF %08x "
		  "SEL_VCO %x "
		  "GPC2CLK_OUT %08x); %d kHz now (%d)\n",
		  what, pl, nvkm_rd32(tgm_gpu.device, GPCPLL_CFG_R),
		  nvkm_rd32(tgm_gpu.device, GPCPLL_COEFF_R), nvkm_rd32(tgm_gpu.device, SEL_VCO_R),
		  nvkm_rd32(tgm_gpu.device, GPC2CLK_OUT_R),
		  nvkm_clk_read(tgm_gpu.device->clk, nv_clk_src_gpc), back);
}

static u32 clock_ceiling_rate(u32 requested)
{
	u32 best = 0, rate = 0, i = 0;
	u32 limit =
		requested && requested < tgm_idle.maximum_khz ? requested : tgm_idle.maximum_khz;
	for (i = 0; (rate = tegra_gm20b_dvfs_khz(i)); ++i)
		if (rate <= limit && rate >= tgm_idle.idle_khz && rate > best &&
		    !(tgm_idle.vco_khz % (2 * rate)) && tgm_idle.vco_khz / (2 * rate) <= 31)
			best = rate;
	return best;
}

static u32 clock_policy_effective_khz(void)
{
	return switch_gpu_power_policy_effective_khz(
		tgm_idle.maximum_khz, tgm_idle.idle_khz,
		__atomic_load_n(&tgm_power_policy.policy_max_khz, __ATOMIC_ACQUIRE),
		__atomic_load_n(&tgm_power_policy.cltm_pct, __ATOMIC_ACQUIRE),
		__atomic_load_n(&tgm_power_policy.user_ceiling_khz, __ATOMIC_ACQUIRE));
}

static int clock_ceiling_apply_locked(u32 requested_khz, uint32_t *applied_khz)
{
	u32 rate = 0, pl = 0, target_pl = 0;
	int result = 0;

	*applied_khz = tgm_idle.run_khz;
	rate = clock_ceiling_rate(requested_khz);
	if (!READ_ONCE(tgm_idle.clock_available) || !READ_ONCE(tgm_idle.on)) {
		result = -EIO;
	} else if (!rate) {
		result = -ERANGE;
	} else {
		pl = tgm_idle.vco_khz / (2 * rate);
		if (pl == tgm_idle.run_pl && rate == tgm_idle.run_khz &&
		    requested_khz == tgm_idle.requested_khz) {
			*applied_khz = rate;
			return 0;
		}
		target_pl = READ_ONCE(tgm_idle.low) ? tgm_idle.idle_pl : pl;
		if ((nvkm_rd32(tgm_gpu.device, GPCPLL_COEFF_R) & 0xffff) != tgm_idle.vco_coeff) {
			result = -EIO;
			*applied_khz = (u32)nvkm_clk_read(tgm_gpu.device->clk, nv_clk_src_gpc);
			nvxnu_log(
				"tegra-gm20b: GPU ceiling change refused: the GPCPLL is not on the "
				"idle clock's VCO; current %u kHz\n",
				*applied_khz);
		} else if (pl_switch(target_pl)) {
			idle_fail("ceiling", target_pl);
			result = -EIO;
			*applied_khz = (u32)nvkm_clk_read(tgm_gpu.device->clk, nv_clk_src_gpc);
		} else {
			tgm_idle.run_pl = pl;
			tgm_idle.run_khz = rate;
			WRITE_ONCE(tgm_idle.requested_khz, requested_khz);
			*applied_khz = rate;
		}
	}
	return result;
}

static void clock_policy_sync_locked(void)
{
	const u32 effective = clock_policy_effective_khz();
	const u32 rate = clock_ceiling_rate(effective);

	if (rate) {
		tgm_idle.run_pl = tgm_idle.vco_khz / (2 * rate);
		tgm_idle.run_khz = rate;
		WRITE_ONCE(tgm_idle.requested_khz, effective);
	}
	__atomic_store_n(&tgm_power_policy.pending, 0u, __ATOMIC_RELEASE);
}

static void clock_policy_apply(void)
{
	enum tgm_gate_entry entry = TGM_GATE_IN;
	uint32_t applied = 0;

	if (!tgm_idle.clk || !READ_ONCE(tgm_idle.clock_available)) {
		__atomic_store_n(&tgm_power_policy.pending, 1u, __ATOMIC_RELEASE);
		return;
	}
	if (clock_policy_effective_khz() == READ_ONCE(tgm_idle.requested_khz) &&
	    !__atomic_load_n(&tgm_power_policy.pending, __ATOMIC_ACQUIRE))
		return;
	entry = gate_try_enter();
	if (entry != TGM_GATE_IN) {
		if (entry == TGM_GATE_SHUT_WAKE)
			gate_wake_closer();
		__atomic_store_n(&tgm_power_policy.pending, 1u, __ATOMIC_RELEASE);
		return;
	}
	nvxnu_mutex_lock(tgm_idle.clk);
	if (!READ_ONCE(tgm_idle.on) || READ_ONCE(tgm_gpu.railed)) {
		__atomic_store_n(&tgm_power_policy.pending, 1u, __ATOMIC_RELEASE);
	} else if (!clock_ceiling_apply_locked(clock_policy_effective_khz(), &applied)) {
		__atomic_store_n(&tgm_power_policy.pending, 0u, __ATOMIC_RELEASE);
	}
	nvxnu_mutex_unlock(tgm_idle.clk);
	gate_leave();
}

int switch_gpu_clock_get(struct switch_gpu_clock_state *state)
{
	if (!state)
		return -EINVAL;
	*state = (struct switch_gpu_clock_state){0, 0, 0, 0};
	if (!tgm_idle.clk)
		return -ENODEV;
	nvxnu_mutex_lock(tgm_idle.clk);
	state->maximum_khz = tgm_idle.maximum_khz;
	state->minimum_khz = tgm_idle.idle_khz;
	state->ceiling_khz = tgm_idle.run_khz;
	state->requested_khz = tgm_idle.requested_khz;
	nvxnu_mutex_unlock(tgm_idle.clk);
	return READ_ONCE(tgm_idle.clock_available) ? 0 : -EIO;
}

int switch_gpu_clock_ceiling(uint32_t requested_khz, uint32_t *applied_khz)
{
	int result = 0;

	if (!applied_khz)
		return -EINVAL;
	*applied_khz = 0;
	if (!tgm_idle.clk || !READ_ONCE(tgm_idle.clock_available))
		return -ENODEV;
	tgm_gate_enter();
	nvxnu_mutex_lock(tgm_idle.clk);
	*applied_khz = tgm_idle.run_khz;
	if (!READ_ONCE(tgm_idle.clock_available) || !READ_ONCE(tgm_idle.on)) {
		result = -EIO;
	} else if (!clock_ceiling_rate(requested_khz)) {
		result = -ERANGE;
	} else {
		const u32 effective = switch_gpu_power_policy_effective_khz(
			tgm_idle.maximum_khz, tgm_idle.idle_khz,
			__atomic_load_n(&tgm_power_policy.policy_max_khz, __ATOMIC_ACQUIRE),
			__atomic_load_n(&tgm_power_policy.cltm_pct, __ATOMIC_ACQUIRE),
			requested_khz);
		result = clock_ceiling_apply_locked(effective, applied_khz);
		if (!result) {
			__atomic_store_n(&tgm_power_policy.user_ceiling_khz, requested_khz,
					 __ATOMIC_RELEASE);
			__atomic_store_n(&tgm_power_policy.pending, 0u, __ATOMIC_RELEASE);
		}
	}
	nvxnu_mutex_unlock(tgm_idle.clk);
	gate_leave();
	return result;
}

void switch_gpu_power_policy(uint32_t max_khz, int boost_allowed, int gpu_temp_c)
{
	__atomic_store_n(&tgm_power_policy.policy_max_khz, max_khz, __ATOMIC_RELEASE);
	__atomic_store_n(&tgm_power_policy.boost_allowed, boost_allowed ? 1u : 0u,
			 __ATOMIC_RELEASE);
	__atomic_store_n(&tgm_power_policy.gpu_temp_c, gpu_temp_c, __ATOMIC_RELEASE);
	clock_policy_apply();
}

void switch_gpu_cltm_ceiling_pct(unsigned int percent)
{
	__atomic_store_n(&tgm_power_policy.cltm_pct, switch_gpu_power_policy_clamp_pct(percent),
			 __ATOMIC_RELEASE);
	clock_policy_apply();
}

#if DEVELOPMENT || DEBUG
int switch_gpu_dvfs_snapshot(struct switch_gpu_dvfs_snapshot *out)
{
	u32 opps = 0, rate = 0, i = 0;

	if (!out)
		return 0;
	memset(out, 0, sizeof(*out));
	if (tgm_gpu.stage < 2)
		return 0;
	out->cur_uv = tegra_gm20b_rail_max_uv();
	out->gpu_temp_c = __atomic_load_n(&tgm_power_policy.gpu_temp_c, __ATOMIC_RELAXED);
	out->boost_allowed =
		__atomic_load_n(&tgm_power_policy.boost_allowed, __ATOMIC_RELAXED) != 0;
	out->railed = READ_ONCE(tgm_gpu.railed) != 0;
	out->on = READ_ONCE(tgm_idle.on) != 0;
	out->low = READ_ONCE(tgm_idle.low) != 0;
	if (tgm_idle.clk && READ_ONCE(tgm_idle.clock_available)) {
		const u32 run_khz = READ_ONCE(tgm_idle.run_khz);
		const u32 idle_khz = READ_ONCE(tgm_idle.idle_khz);
		const u32 vco_khz = tgm_idle.vco_khz;
		const u32 max_khz = tgm_idle.maximum_khz;

		for (i = 0; (rate = tegra_gm20b_dvfs_khz(i)); ++i)
			if (rate <= max_khz && rate >= idle_khz && vco_khz &&
			    !(vco_khz % (2 * rate)) && vco_khz / (2 * rate) <= 31)
				++opps;
		out->cap_khz = run_khz;
		out->active_khz = out->railed ? 0u : (out->low ? idle_khz : run_khz);
		out->opps = opps ? opps : 1u;
	} else {
		out->cap_khz = (u32)BOOT_KHZ;
		out->active_khz = out->railed ? 0u : (u32)BOOT_KHZ;
		out->opps = 1u;
	}
	return 1;
}
#endif

int tgm_clock_ceiling_restore(void)
{
	int result = 0;
	if (!tgm_idle.clk || !READ_ONCE(tgm_idle.clock_available))
		return 0;
	nvxnu_mutex_lock(tgm_idle.clk);
	clock_policy_sync_locked();
	if ((nvkm_rd32(tgm_gpu.device, GPCPLL_COEFF_R) & 0xffff) != tgm_idle.vco_coeff ||
	    pl_switch(tgm_idle.run_pl))
		result = -EIO;
	nvxnu_mutex_unlock(tgm_idle.clk);
	return result;
}

int tgm_clock_policy_ceiling_khz(void)
{
	if (!tgm_idle.clk || !READ_ONCE(tgm_idle.clock_available))
		return 0;
	return (int)READ_ONCE(tgm_idle.run_khz);
}

/* At a wake (gpu_power.c, tgm_gpu.lock held): the idle clock back in use. A GPCPLL that came back off the run rate (another
 * PL, or another VCO than the idle clock's) is put back on it first, as idle_fail does; one that cannot be leaves the
 * divider marked low, so the first raise tries again. The text is the wake line's. */
const char *tgm_idle_wake(void)
{
	const char *clock = "on";
	nvxnu_mutex_lock(tgm_idle.clk);
	clock_policy_sync_locked();
	const u32 coeff = nvkm_rd32(tgm_gpu.device, GPCPLL_COEFF_R);
	if ((coeff & 0xffff) != tgm_idle.vco_coeff || ((coeff >> 16) & 0x3f) != tgm_idle.run_pl) {
		int back =
			(coeff & 0xffff) == tgm_idle.vco_coeff ? pl_switch(tgm_idle.run_pl) : -EIO;
		if (back)
			back = clk_prog_khz(tgm_gpu.device, tgm_idle.run_khz);
		__atomic_store_n(&tgm_idle.low, back ? 1 : 0, __ATOMIC_RELEASE);
		clock = back ? "on, its run rate not put back (the first raise tries again)"
			     : "on, its run rate put back";
		nvxnu_log(
			"tegra-gm20b: wake: GPCPLL COEFF %08x is not the idle clock's run rate (PL "
			"%u, VCO %04x): %s\n",
			coeff, tgm_idle.run_pl, tgm_idle.vco_coeff, clock);
	}
	tgm_idle.log_start = nvxnu_nanotime();
	__atomic_store_n(&tgm_idle.last_busy, tgm_idle.log_start, __ATOMIC_RELAXED);
	WRITE_ONCE(tgm_idle.on, 1);
	nvxnu_mutex_unlock(tgm_idle.clk);
	return clock;
}
