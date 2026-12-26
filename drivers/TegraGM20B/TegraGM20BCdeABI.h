/* SPDX-License-Identifier: MIT */
/* Per-surface ZBC metadata trailer for SubmitJob (TegraGM20BJobABI.h), kept out of
 * TegraGM20BABI.h and TegraGM20BJobABI.h so //gpu:stack_key does not move. */
#ifndef TEGRA_GM20B_CDE_ABI_H
#define TEGRA_GM20B_CDE_ABI_H
#include <stdint.h>

enum {
	/* GetInfo.flags: SubmitJob accepts TegraGM20BJobHasZbc */
	TegraGM20BInfoJobZbc = 1u << 23,
	/* TegraGM20BAbiJob.flags: TegraGM20BAbiJobZbcHeader + entries follow the job's other trailers */
	TegraGM20BJobHasZbc = 1u << 11,
	TegraGM20BMaxJobZbc = 16u,
	TegraGM20BZbcStateNone = 0u,
	TegraGM20BZbcStateSingle = 1u,
	TegraGM20BZbcStateMulti = 2u,
	TegraGM20BZbcEntryMerge = 0u,
	TegraGM20BZbcEntryReset = 1u,
};

struct TegraGM20BAbiJobZbcHeader {
	uint32_t count;
	uint32_t reserved;
};

struct TegraGM20BAbiJobZbcEntry {
	uint64_t handle;
	uint32_t color;
	uint8_t state;
	uint8_t flags;
	uint8_t reserved[2];
};

#ifdef __cplusplus
static_assert(sizeof(TegraGM20BAbiJobZbcHeader) == 8, "TegraGM20BAbiJobZbcHeader layout");
static_assert(sizeof(TegraGM20BAbiJobZbcEntry) == 16, "TegraGM20BAbiJobZbcEntry layout");
#else
_Static_assert(sizeof(struct TegraGM20BAbiJobZbcHeader) == 8, "TegraGM20BAbiJobZbcHeader layout");
_Static_assert(sizeof(struct TegraGM20BAbiJobZbcEntry) == 16, "TegraGM20BAbiJobZbcEntry layout");
#endif

#endif
