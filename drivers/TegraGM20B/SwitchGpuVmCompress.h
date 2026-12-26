// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "SwitchGpuVmCompressEmit.h"
#include "SwitchGpuVmCompressShader.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_GPU_VM_COMPRESS_MIN_PAGES 32u
#define SWITCH_GPU_VM_COMPRESS_MAX_BATCH 256u
#define SWITCH_GPU_VM_COMPRESS_PAGE_4K 4096u
#define SWITCH_GPU_VM_COMPRESS_PAGE_16K 16384u
#define SWITCH_GPU_VM_COMPRESS_MZV_MAGIC 17185u

// Single 4 KiB write-combined control page mapped GPU-volatile for one batch dispatch.
struct switch_gpu_vm_compress_control {
	uint32_t qmd[64];   // 0x000: QMDV01_07 (256-byte aligned for SEND_PCAS_A)
	uint32_t set0[64];  // 0x100: descriptor set 0 (src, dst, out_sizes, params)
	uint32_t params
		[64];  // 0x200: SwitchWkdmParams {count, page_words, limit, pad, hash_packed[32]}
	uint32_t out_sizes[256];  // 0x300: per-page compressed sizes written by GPU
	uint32_t reserved[64];    // 0x700
	uint32_t root[512];       // 0x800: 2 KiB root descriptor table (set0 addr+size at +0x38)
};

#ifdef __cplusplus
static_assert(sizeof(struct switch_gpu_vm_compress_control) == 4096u, "control page is 4 KiB");
#else
_Static_assert(sizeof(struct switch_gpu_vm_compress_control) == 4096u, "control page is 4 KiB");
#endif

static inline uint32_t switch_gpu_vm_compress_next_chunk(uint32_t remaining, uint32_t max_batch)
{
	if (remaining < SWITCH_GPU_VM_COMPRESS_MIN_PAGES)
		return 0;
	if (remaining <= max_batch)
		return remaining;
	if (remaining - max_batch < SWITCH_GPU_VM_COMPRESS_MIN_PAGES)
		return remaining / 2u;
	return max_batch;
}

static inline int
switch_gpu_vm_compress_prepare_control(struct switch_gpu_vm_compress_control *ctrl,
				       uint64_t ctrl_va, uint64_t src_va, uint64_t dst_va,
				       uint32_t count, uint32_t page_bytes, uint32_t limit)
{
	if (!ctrl || !count || count > SWITCH_GPU_VM_COMPRESS_MAX_BATCH ||
	    (page_bytes != SWITCH_GPU_VM_COMPRESS_PAGE_4K &&
	     page_bytes != SWITCH_GPU_VM_COMPRESS_PAGE_16K))
		return -22;

	const uint64_t set0_va = ctrl_va + 0x100ULL;
	const uint64_t params_va = ctrl_va + 0x200ULL;
	const uint64_t out_va = ctrl_va + 0x300ULL;
	const uint64_t root_va = ctrl_va + 0x800ULL;
	const uint32_t data_bytes = count * page_bytes;
	const uint32_t out_bytes = (count * 4u + 15u) & ~15u;

	for (uint32_t i = 0; i < 64u; ++i) {
		ctrl->set0[i] = 0;
		ctrl->params[i] = 0;
	}
	for (uint32_t i = 0; i < count; ++i)
		ctrl->out_sizes[i] = page_bytes;
	for (uint32_t i = 0; i < 512u; ++i)
		ctrl->root[i] = 0;

	ctrl->root[SWITCH_GPU_VM_COMP_ROOT_SET0_OFF / 4u + 0u] = (uint32_t)set0_va;
	ctrl->root[SWITCH_GPU_VM_COMP_ROOT_SET0_OFF / 4u + 1u] = (uint32_t)(set0_va >> 32);
	ctrl->root[SWITCH_GPU_VM_COMP_ROOT_SET0_OFF / 4u + 2u] = SWITCH_GPU_VM_COMP_SET0_BYTES;

	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_SRC_OFF / 4u + 0u] = (uint32_t)src_va;
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_SRC_OFF / 4u + 1u] = (uint32_t)(src_va >> 32);
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_SRC_OFF / 4u + 2u] = data_bytes;

	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_DST_OFF / 4u + 0u] = (uint32_t)dst_va;
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_DST_OFF / 4u + 1u] = (uint32_t)(dst_va >> 32);
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_DST_OFF / 4u + 2u] = data_bytes;

	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_OUT_OFF / 4u + 0u] = (uint32_t)out_va;
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_OUT_OFF / 4u + 1u] = (uint32_t)(out_va >> 32);
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_OUT_OFF / 4u + 2u] = out_bytes;

	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_PARAM_OFF / 4u + 0u] = (uint32_t)params_va;
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_PARAM_OFF / 4u + 1u] = (uint32_t)(params_va >> 32);
	ctrl->set0[SWITCH_GPU_VM_COMP_SET0_PARAM_OFF / 4u + 2u] = SWITCH_GPU_VM_COMP_PARAMS_BYTES;

	ctrl->params[0] = count;
	ctrl->params[1] = page_bytes >> 2;
	ctrl->params[2] = limit;
	ctrl->params[3] = 0;
	for (uint32_t i = 0; i < 32u; ++i)
		ctrl->params[4u + i] = kSwitchGpuVmCompressHashPacked[i];

	struct switch_gpu_vm_compress_qmd_args qmd_args = {count, 0, root_va, set0_va, params_va};
	return switch_gpu_vm_compress_fill_qmd(&qmd_args, ctrl->qmd);
}

// Host-testable scalar mirror of switch_wkdm_compress_batch (same 2-pass zero-scratch wire format).
static inline uint32_t switch_gpu_vm_compress_page_reference(const uint32_t *in_page,
							     uint32_t *out_page,
							     uint32_t page_words, uint32_t limit)
{
	uint32_t dict[16] = {0};
	const uint32_t tag_words = page_words >> 4;
	const uint32_t page_bytes = page_words << 2;
	const uint32_t lim = limit < page_bytes - 4u ? limit : page_bytes - 4u;
	const uint32_t first = in_page[0];
	int all_same = 1;
	uint32_t non_zero = 0;
	uint32_t n_miss = 0;
	uint32_t n_qp = 0;
	uint32_t n_low = 0;
	const uint32_t miss_base = 3u + tag_words;
	const uint32_t lim_words = lim >> 2;
	int wk_ok = lim_words >= miss_base;
	const uint32_t max_miss = wk_ok ? (lim_words - miss_base) : 0u;

	for (uint32_t g = 0; g < tag_words; ++g) {
		uint32_t packed_tag = 0;
		const uint32_t g_base = g << 4;
		for (uint32_t j = 0; j < 16u; ++j) {
			const uint32_t x = in_page[g_base + j];
			if (x != first)
				all_same = 0;
			uint32_t tag = 0;
			if (x != 0u) {
				++non_zero;
				const uint32_t k = (x >> 10) & 0xffu;
				const uint32_t idx = (kSwitchGpuVmCompressHashPacked[k >> 3] >>
						      ((k & 7u) << 2)) &
						     15u;
				const uint32_t dw = dict[idx];
				if (x == dw) {
					tag = 3u;
					++n_qp;
				} else if (((x ^ dw) >> 10) == 0u) {
					tag = 1u;
					++n_qp;
					++n_low;
					dict[idx] = x;
				} else {
					tag = 2u;
					if (wk_ok && n_miss < max_miss)
						out_page[miss_base + n_miss] = x;
					else
						wk_ok = 0;
					++n_miss;
					dict[idx] = x;
				}
			}
			packed_tag |= tag << (((j & 3u) << 3) + ((j >> 2) << 1));
		}
		if (wk_ok)
			out_page[3u + g] = packed_tag;
		if (!all_same && !wk_ok && (4u + 6u * non_zero > lim))
			return page_bytes;
	}

	if (all_same)
		return 0u;

	const uint32_t qpos_start = miss_base + n_miss;
	const uint32_t qpos_words = (n_qp + 7u) >> 3;
	const uint32_t low_start = qpos_start + qpos_words;
	const uint32_t low_words = (uint32_t)(((uint64_t)(n_low + 2u) * 0xaaaaaaabULL) >> 33);
	const uint32_t low_end = low_start + low_words;
	const uint32_t wk_bytes = low_end << 2;
	const int wk_fits = wk_ok && (wk_bytes <= lim);
	const uint32_t mzv_bytes = 4u + 6u * non_zero;

	if (non_zero > 0u && mzv_bytes <= lim && (!wk_fits || mzv_bytes < wk_bytes)) {
		out_page[0] = SWITCH_GPU_VM_COMPRESS_MZV_MAGIC;
		uint32_t w_idx = 1u;
		uint32_t phase = 0u;
		uint32_t prev_off = 0u;
		for (uint32_t i = 0; i < page_words; ++i) {
			const uint32_t x = in_page[i];
			if (x == 0u)
				continue;
			const uint32_t off = i << 2;
			if (phase == 0u) {
				out_page[w_idx++] = x;
				prev_off = off;
				phase = 1u;
			} else {
				out_page[w_idx++] = prev_off | ((x & 0xffffu) << 16);
				out_page[w_idx++] = (x >> 16) | (off << 16);
				phase = 0u;
			}
		}
		if (phase != 0u)
			out_page[w_idx] = prev_off;
		return mzv_bytes;
	}

	if (!wk_fits)
		return page_bytes;

	out_page[0] = qpos_start;
	out_page[1] = low_start;
	out_page[2] = low_end;

	if (n_qp > 0u) {
		for (uint32_t d = 0; d < 16u; ++d)
			dict[d] = 0u;
		uint32_t qp_word = 0, qp_cnt = 0, qp_out = qpos_start;
		uint32_t lo_word = 0, lo_cnt = 0, lo_out = low_start;
		for (uint32_t i = 0; i < page_words; ++i) {
			const uint32_t x = in_page[i];
			if (x == 0u)
				continue;
			const uint32_t k = (x >> 10) & 0xffu;
			const uint32_t idx =
				(kSwitchGpuVmCompressHashPacked[k >> 3] >> ((k & 7u) << 2)) & 15u;
			const uint32_t dw = dict[idx];
			if (x == dw) {
				qp_word |= idx << (((qp_cnt & 3u) << 3) + (qp_cnt & 4u));
				if (++qp_cnt == 8u) {
					out_page[qp_out++] = qp_word;
					qp_word = 0;
					qp_cnt = 0;
				}
			} else if (((x ^ dw) >> 10) == 0u) {
				qp_word |= idx << (((qp_cnt & 3u) << 3) + (qp_cnt & 4u));
				if (++qp_cnt == 8u) {
					out_page[qp_out++] = qp_word;
					qp_word = 0;
					qp_cnt = 0;
				}
				lo_word |= (x & 0x3ffu) << (lo_cnt * 10u);
				if (++lo_cnt == 3u) {
					out_page[lo_out++] = lo_word;
					lo_word = 0;
					lo_cnt = 0;
				}
				dict[idx] = x;
			} else {
				dict[idx] = x;
			}
		}
		if (qp_cnt != 0u)
			out_page[qp_out] = qp_word;
		if (lo_cnt != 0u)
			out_page[lo_out] = lo_word;
	}
	return wk_bytes;
}

int switch_gpu_vm_compress_batch(const uint64_t *src_pas, uint8_t *dst_bufs, uint32_t *out_sizes,
				 uint32_t count, uint32_t limit);
int switch_gpu_vm_compress_batch_pages(const uint64_t *src_pas, uint8_t *dst_bufs,
				       uint32_t *out_sizes, uint32_t count, uint32_t page_bytes,
				       uint32_t limit);
void switch_gpu_vm_compress_suspend(void);

#ifdef __cplusplus
}
#endif
