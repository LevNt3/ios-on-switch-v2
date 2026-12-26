// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include "drivers/TegraGM20B/SwitchGpuBacking.h"

#ifndef SWITCH_BACKING_STUB_CUSTOM_SCHEDULE
inline bool gSwitchBackingRetirementScheduled = false;
#endif

extern "C" {
void switch_gpu_backing_retire(void);

#ifndef SWITCH_BACKING_STUB_NO_COH
struct tgm_coh;

tgm_coh *tgm_coh_find_pa(uint64_t)
{
	return nullptr;
}

void tgm_views_sweep(tgm_coh *)
{
}

void tgm_views_deferred_lock(uint32_t, uint32_t)
{
}

void tgm_coherency_put(tgm_coh *)
{
}

int tegra_gm20b_surface_tiled(uint64_t)
{
	return 0;
}
#endif

#ifndef SWITCH_BACKING_STUB_NO_SURFACE
int switch_gpu_surface_prepare(uint32_t id, void *, uint32_t, switch_gpu_backing **backing,
			       switch_gpu_cpu_lease **owned, void **descriptor)
{
	*owned = nullptr;
	*descriptor = nullptr;
#ifdef SWITCH_BACKING_STUB_SURFACE_PREPARE_ENODEV
	(void)id;
	*backing = nullptr;
	return -19;
#elif defined(SWITCH_BACKING_STUB_SURFACE_PREPARE_NULL)
	(void)id;
	*backing = nullptr;
	return 0;
#else
	*backing = switch_gpu_backing_find_surface(id);
	return 0;
#endif
}

void switch_gpu_surface_finish(void *)
{
}

uint32_t switch_gpu_surface_users(void *)
{
	return 0;
}
#endif

#ifndef SWITCH_BACKING_STUB_NO_DESCRIPTOR_HOLD
void switch_gpu_surface_descriptor_hold(void *, int)
{
}
#endif

int switch_gpu_backing_prepare_retirement(void)
{
	return 0;
}

#ifndef SWITCH_BACKING_STUB_CUSTOM_SCHEDULE
void switch_gpu_backing_schedule_retirement(void)
{
	gSwitchBackingRetirementScheduled = true;
}
#endif

#ifndef SWITCH_BACKING_STUB_CUSTOM_TIME
uint64_t switch_gpu_backing_time_ns(void)
{
	return 100;
}
#endif

#ifndef SWITCH_BACKING_STUB_CUSTOM_EXPIRY
void switch_gpu_backing_arm_expiry(uint64_t)
{
}
#endif

#ifndef SWITCH_BACKING_STUB_CUSTOM_CACHE
void switch_gpu_backing_cache(const uint64_t *, uint32_t, uint64_t, uint64_t, int)
{
}
#endif
}
