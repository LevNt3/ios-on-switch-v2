/* SPDX-License-Identifier: MIT */
#ifndef SWITCH_GPU_POWER_POLICY_H
#define SWITCH_GPU_POWER_POLICY_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct switch_gpu_power_policy_state {
	uint32_t policy_max_khz;
	uint32_t cltm_pct;
	uint32_t user_ceiling_khz;
	int32_t gpu_temp_c;
	uint32_t boost_allowed;
	uint32_t pending;
};

static inline void switch_gpu_power_policy_init(struct switch_gpu_power_policy_state *s)
{
	s->policy_max_khz = 0;
	s->cltm_pct = 100u;
	s->user_ceiling_khz = 0;
	s->gpu_temp_c = 0;
	s->boost_allowed = 1u;
	s->pending = 0;
}

static inline uint32_t switch_gpu_power_policy_clamp_pct(unsigned int percent)
{
	return percent > 100u ? 100u : (uint32_t)percent;
}

/* Effective requested GPU ceiling in kHz (0 = uncapped at max_khz), combining thermal budget,
 * CLTM percentage, and any explicit user ceiling while never dropping below min_khz. */
static inline uint32_t switch_gpu_power_policy_effective_khz(uint32_t max_khz, uint32_t min_khz,
							     uint32_t policy_max_khz,
							     uint32_t cltm_pct,
							     uint32_t user_ceiling_khz)
{
	uint32_t limit = max_khz;

	if (!max_khz)
		return 0;
	if (policy_max_khz && policy_max_khz < limit)
		limit = policy_max_khz;
	if (cltm_pct < 100u) {
		uint32_t cltm_khz = (uint32_t)(((uint64_t)max_khz * cltm_pct) / 100u);
		if (cltm_khz < min_khz)
			cltm_khz = min_khz;
		if (cltm_khz < limit)
			limit = cltm_khz;
	}
	if (user_ceiling_khz && user_ceiling_khz < limit)
		limit = user_ceiling_khz;
	if (limit < min_khz)
		limit = min_khz;
	return limit >= max_khz ? 0u : limit;
}

#ifdef __cplusplus
}
#endif
#endif
