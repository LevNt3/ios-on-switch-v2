// SPDX-License-Identifier: MIT
// TegraGM20BRecord.h's record of a surface's memory, modelled: the entry deferred on it, the surface ID a lock names it
// by, and whether the surface reads unwritten (its seed, its creation)
#pragma once
#include <cstdint>
#include "drivers/TegraGM20B/TegraGM20BRecord.h"

struct tgm_record {
	tgm_coh *deferred = nullptr;
	uint32_t id = 0;
};

extern bool gSurfaceUnwritten;

#ifdef GM20B_RECORD_MODEL_IMPL
bool gSurfaceUnwritten = true;

extern "C" {
void tgm_record_park(tgm_record *record, tgm_coh *c)
{
	record->deferred = c;
}

tgm_coh *tgm_record_take(tgm_record *record)
{
	tgm_coh *c = record->deferred;
	record->deferred = nullptr;
	return c;
}

int tgm_record_is_surface(const tgm_record *record, uint32_t id)
{
	return static_cast<int>(record->id == id);
}

int tgm_surface_unwritten(void *)
{
	return static_cast<int>(gSurfaceUnwritten);
}
}
#endif
