// SPDX-License-Identifier: MIT
#include <stdint.h>
#include "drivers/TegraGM20B/SwitchGpuPathStats.h"
#include "drivers/TegraGM20B/SwitchGpuBacking.h"
#define GM20B_RECORD_MODEL_IMPL 1
#include "gm20b_record_model.h"
uint64_t gBackingContent;
int gBackingScanned;
int gSmmuReady = 1;

extern "C" void switch_gpu_backing_describe(switch_gpu_backing *, switch_gpu_backing_info *info)
{
	*info = {};
	info->content_generation = gBackingContent;
}

extern "C" switch_gpu_backing *switch_gpu_backing_find_pa(uint64_t)
{
	return nullptr;
}

extern "C" void switch_gpu_backing_release(switch_gpu_backing *)
{
}

extern "C" void switch_gpu_backing_retain(switch_gpu_backing *)
{
}

extern "C" int switch_gpu_backing_scanned(const switch_gpu_backing *)
{
	return gBackingScanned;
}

extern "C" int switch_gpu_smmu_ready(void)
{
	return gSmmuReady;
}

#if SWITCH_GPU_PATH_STATS
extern "C" void switch_gpu_path_taken(enum switch_gpu_path, uint32_t)
{
}
#endif
