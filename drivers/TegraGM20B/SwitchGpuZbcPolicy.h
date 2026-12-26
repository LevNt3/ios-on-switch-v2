/* SPDX-License-Identifier: MIT */
#ifndef SWITCH_GPU_ZBC_POLICY_H
#define SWITCH_GPU_ZBC_POLICY_H

/* Keep up to `comp_reserve` empty slots ready for critical (compositor) clears by reclaiming an unowned
 * non-reserved slot first; only consume those remaining empty slots when no reclaimable slot exists, so
 * allocations never return -ENOSPC while hardware ZBC slots are still empty. */
static inline int switch_gpu_zbc_pick_slot(int free_idx, int free_cnt, int reclaim_idx,
					   int critical, int comp_reserve, int *evicting)
{
	*evicting = 0;
	if (free_idx >= 0 && (critical || free_cnt > comp_reserve))
		return free_idx;
	if (reclaim_idx >= 0) {
		*evicting = 1;
		return reclaim_idx;
	}
	if (free_idx >= 0)
		return free_idx;
	return -1;
}

#endif
