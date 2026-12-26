// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS 24u

struct switch_gpu_vm_compress_qmd_args {
	uint32_t count;
	uint32_t program_offset;
	uint64_t root_va;
	uint64_t set0_va;
	uint64_t params_va;
};

int switch_gpu_vm_compress_fill_qmd(const struct switch_gpu_vm_compress_qmd_args *args,
				    uint32_t qmd[64]);

uint32_t switch_gpu_vm_compress_emit_push(uint32_t *words, uint32_t max_words,
					  uint64_t shader_heap_va, uint64_t qmd_va, int init_ctx);

#ifdef __cplusplus
}
#endif
