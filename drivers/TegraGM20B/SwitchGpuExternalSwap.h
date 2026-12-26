/* SPDX-License-Identifier: MIT */
/* The external screen's last accepted swap (SwitchExternalScreen's validateSwap), beside the internal display's
 * (native_display_last_swap_ns): the idle clock drops only once both have been quiet (idle_drop,
 * tegra_gm20b_idle_tick). Part of gpu_clock.c, included once there. */
#pragma once

static u64 external_swap_ns; /* 0: none */

static u64 tgm_external_last_swap_ns(void)
{
	return __atomic_load_n(&external_swap_ns, __ATOMIC_RELAXED);
}

void tegra_gm20b_external_swap(void)
{
	__atomic_store_n(&external_swap_ns, nvxnu_nanotime(), __ATOMIC_RELAXED);
}
