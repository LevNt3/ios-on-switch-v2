// SPDX-License-Identifier: MIT
#include "SwitchGpuPageScrubber.h"

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <cerrno>
#endif

#include "SwitchGpuCachedZero.h"
#include "TegraGM20BGpu.h"

namespace
{
volatile int gScrubActive;

struct ActiveGuard {
	bool owned;

	ActiveGuard() : owned(__atomic_exchange_n(&gScrubActive, 1, __ATOMIC_ACQ_REL) == 0)
	{
	}

	~ActiveGuard()
	{
		if (owned)
			__atomic_store_n(&gScrubActive, 0, __ATOMIC_RELEASE);
	}

	ActiveGuard(const ActiveGuard &) = delete;
	ActiveGuard &operator=(const ActiveGuard &) = delete;
};
}  // namespace

extern "C" int switch_gpu_zero_pages_batch(const uint64_t *phys_pages, uint32_t count)
{
	if (!phys_pages)
		return -EINVAL;
	if (count < SWITCH_GPU_PAGE_SCRUBBER_MIN_PAGES)
		return -EBUSY;
	if (switch_gpu_page_scrubber_validate_pages(phys_pages, count) != 0)
		return -EINVAL;
	if (!tgm_gpu_awake_idle_for_bg())
		return -EBUSY;
	ActiveGuard guard;
	if (!guard.owned)
		return -EBUSY;

	uint32_t done = 0;
	while (done < count) {
		if (done > 0 && !tgm_gpu_awake_idle_for_bg())
			return -EBUSY;
		const uint32_t chunk = switch_gpu_page_scrubber_next_chunk(count - done);
		if (!chunk)
			return -EBUSY;
		const int err = switch_gpu_cached_zero_phys(phys_pages + done, chunk);
		if (err != 0)
			return err;
		done += chunk;
	}
	return 0;
}

extern "C" int switch_vm_zero_pages_batch(const uint64_t *phys_pages, uint32_t count)
{
	return switch_gpu_zero_pages_batch(phys_pages, count);
}
