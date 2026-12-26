// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_GPU_PAGE_SCRUBBER_PAGE_BYTES 4096u
#define SWITCH_GPU_PAGE_SCRUBBER_MIN_PAGES 32u
#define SWITCH_GPU_PAGE_SCRUBBER_MAX_BATCH 256u

static inline uint32_t switch_gpu_page_scrubber_next_chunk(uint32_t remaining)
{
	if (remaining < SWITCH_GPU_PAGE_SCRUBBER_MIN_PAGES)
		return 0;
	if (remaining <= SWITCH_GPU_PAGE_SCRUBBER_MAX_BATCH)
		return remaining;
	if (remaining - SWITCH_GPU_PAGE_SCRUBBER_MAX_BATCH < SWITCH_GPU_PAGE_SCRUBBER_MIN_PAGES)
		return remaining / 2u;
	return SWITCH_GPU_PAGE_SCRUBBER_MAX_BATCH;
}

static inline int switch_gpu_page_scrubber_validate_pages(const uint64_t *phys_pages,
							  uint32_t count)
{
	if (!phys_pages || !count)
		return -22;
	for (uint32_t i = 0; i < count; ++i) {
		const uint64_t pa = phys_pages[i];
		if (!pa || (pa & (SWITCH_GPU_PAGE_SCRUBBER_PAGE_BYTES - 1u)) != 0)
			return -22;
	}
	return 0;
}

int switch_gpu_zero_pages_batch(const uint64_t *phys_pages, uint32_t count);
int switch_vm_zero_pages_batch(const uint64_t *phys_pages, uint32_t count);

#ifdef __cplusplus
}
#endif
