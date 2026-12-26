// SPDX-License-Identifier: MIT
// The coherency unit's hooks into surface records and the tiled scratch, which switch_gpu_program_pages_test's program
// grains never reach: records as gm20b_record_model.h models them, no scratch handed out.
#include <cstdint>
#include "drivers/TegraGM20B/TegraGM20BTiled.h"
#define GM20B_RECORD_MODEL_IMPL 1
#include "gm20b_record_model.h"

struct tgm_scratch *tgm_scratch_reclaim(struct tgm_scratch *, uint64_t, int *intact)
{
	*intact = 0;
	return nullptr;
}

uint64_t tgm_scratch_handout(const struct tgm_scratch *)
{
	return 0;
}

extern "C" int switch_gpu_smmu_ready(void)
{
	return 0;
}
