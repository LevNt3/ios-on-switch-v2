// SPDX-License-Identifier: MIT
// The kernel the backing registry and the GM20B timeline engine call, for tests that run them together with no device:
// no surface, retirement on demand, event waits the test settles, and the fence words' holds counted.
#pragma once
#include <atomic>
#include <IOKit/IOUserClient.h>
#include "drivers/TegraGM20B/SwitchGpuBackingInternal.h"
#include "drivers/TegraGM20B/SwitchGpuTimelineInternal.h"

#define SWITCH_BACKING_STUB_SURFACE_PREPARE_ENODEV 1
#include "drivers/TegraGM20B/test/switch_gpu_backing_stubs.h"

struct switch_gpu_event_waits {
	std::atomic<int> result{0};
};

// A CPU wait for a job (tgm_writer_wait) goes here when a test's GPU completes jobs; it returns at once otherwise.
inline void (*writerWait)(uint32_t queue, uint32_t value);

extern "C" {
void switch_gpu_event_waits_retain(switch_gpu_event_waits *)
{
}

void switch_gpu_event_waits_release(switch_gpu_event_waits **batch)
{
	*batch = nullptr;
}

int switch_gpu_event_waits_cached_status(const switch_gpu_event_waits *batch)
{
	return batch->result.load();
}

int switch_gpu_event_waits_wait(switch_gpu_event_waits *batch, uint64_t)
{
	return batch->result.load();
}

int switch_gpu_bridge_wait_external(const switch_gpu_backing_token *)
{
	return 1;
}

inline std::atomic<int> fenceHolds;

void switch_gpu_fence_hold(const volatile uint32_t *)
{
	++fenceHolds;
}

void switch_gpu_fence_put(const volatile uint32_t *)
{
	--fenceHolds;
}

void tgm_writer_wait(uint32_t queue, uint32_t value)
{
	if (writerWait)
		writerWait(queue, value);
}
}
