// SPDX-License-Identifier: MIT
// The push of one plane copy (TegraGM20BCopy.h) on the kernel's copy channel: the GPU writers' acquires, a host1x syncpoint
// wait, the copy (rows to rows, a block-linear surface's texels to rows, or rows into one's texels), a syncpoint increment.
#pragma once
#include <stdint.h>
#include "TegraGM20BCopy.h"
#include "TegraGM20BRelayout.h"
#include "TegraGM20BSyncpt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TGM_COPY_DWORDS                                                                  \
	(TGM_RELAYOUT_MAX_WAITS * TGM_RELAYOUT_ACQUIRE_DWORDS + TGM_SYNCPT_WAIT_DWORDS + \
	 TGM_COPY_RECT_DWORDS + TGM_SYNCPT_INCR_DWORDS + 2 * TGM_COPY_PREDICATE_DWORDS)
#define TGM_FILL_DWORDS                                                                  \
	(TGM_RELAYOUT_MAX_WAITS * TGM_RELAYOUT_ACQUIRE_DWORDS + TGM_SYNCPT_WAIT_DWORDS + \
	 TGM_FILL_BYTES_DWORDS + TGM_SYNCPT_INCR_DWORDS)

struct tgm_copy_job {
	uint64_t src_va, dst_va; /* each plane's first byte */
	uint32_t src_pitch, dst_pitch, row_bytes, rows;
	const struct tgm_layout *src_tiled, *dst_tiled;
	uint32_t wait_syncpt, wait_threshold, incr_syncpt; /* TEGRA_GM20B_CE_NO_SYNCPT: none */
	uint64_t
		predicate_va; /* the copy runs only while the 64-bit word here is not zero; 0: always */
};

struct tgm_fill_job {
	uint64_t dst_va;
	uint32_t dst_pitch, row_bytes, rows;
	const struct tgm_layout *dst_tiled;
	uint32_t value;
	uint32_t byte_fill;
	uint32_t wait_syncpt, wait_threshold, incr_syncpt;
};

/* At most TGM_COPY_DWORDS words; `nwaits` at most TGM_RELAYOUT_MAX_WAITS */
static inline uint32_t tgm_copy_push(uint32_t *w, const struct tgm_copy_job *j,
				     const struct tgm_relayout_wait *waits, uint32_t nwaits)
{
	uint32_t i = 0;
	for (uint32_t k = 0; k < nwaits && k < TGM_RELAYOUT_MAX_WAITS; k++)
		i += tgm_relayout_acquire(w + i, &waits[k]);
	if (j->wait_syncpt != TEGRA_GM20B_CE_NO_SYNCPT)
		i += tgm_syncpt_wait(w + i, j->wait_syncpt, j->wait_threshold);
	if (j->predicate_va)
		i += tgm_copy_predicate(w + i, j->predicate_va);
	if (j->src_tiled && j->dst_tiled) {
		i += tgm_copy_tiled(w + i, j->src_tiled, j->src_va, j->dst_tiled, j->dst_va);
	} else if (j->src_tiled) {
		i += tgm_relayout_copy(w + i, j->src_tiled, j->src_va, 1, j->dst_va, 0,
				       j->dst_pitch);
	} else if (j->dst_tiled) {
		i += tgm_relayout_copy(w + i, j->dst_tiled, j->src_va, 0, j->dst_va, 1,
				       j->src_pitch);
	} else {
		i += tgm_copy_rows(w + i, j->src_va, j->src_pitch, j->dst_va, j->dst_pitch,
				   j->row_bytes, j->rows);
	}
	if (j->predicate_va)
		i += tgm_copy_predicate(w + i, 0);
	if (j->incr_syncpt != TEGRA_GM20B_CE_NO_SYNCPT)
		i += tgm_syncpt_incr(w + i, j->incr_syncpt);
	return i;
}

static inline uint32_t tgm_fill_push(uint32_t *w, const struct tgm_fill_job *j,
				     const struct tgm_relayout_wait *waits, uint32_t nwaits)
{
	uint32_t i = 0;
	for (uint32_t k = 0; k < nwaits && k < TGM_RELAYOUT_MAX_WAITS; k++)
		i += tgm_relayout_acquire(w + i, &waits[k]);
	if (j->wait_syncpt != TEGRA_GM20B_CE_NO_SYNCPT)
		i += tgm_syncpt_wait(w + i, j->wait_syncpt, j->wait_threshold);
	uint32_t pushed = 0;
	if (j->dst_tiled) {
		const uint32_t pattern = j->byte_fill ? (j->value & 0xffu) * 0x01010101u : j->value;
		pushed = tgm_fill_tiled(w + i, j->dst_tiled, j->dst_va, pattern);
	} else if (j->rows == 1 || j->dst_pitch == j->row_bytes) {
		const uint64_t total = (uint64_t)j->row_bytes * j->rows;
		pushed = j->byte_fill ? tgm_fill_bytes(w + i, j->dst_va, total, (uint8_t)j->value)
				      : tgm_fill_words(w + i, j->dst_va, total, j->value);
	} else {
		pushed = tgm_fill_rows(w + i, j->dst_va, j->dst_pitch, j->row_bytes, j->rows,
				       j->value, j->byte_fill != 0);
	}
	if (!pushed)
		return 0;
	i += pushed;
	if (j->incr_syncpt != TEGRA_GM20B_CE_NO_SYNCPT)
		i += tgm_syncpt_incr(w + i, j->incr_syncpt);
	return i;
}

#ifdef __cplusplus
}
#endif
