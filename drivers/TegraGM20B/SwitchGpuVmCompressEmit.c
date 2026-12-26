// SPDX-License-Identifier: MIT
#include "SwitchGpuVmCompressEmit.h"
#include <string.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#include "../../kits/SwitchGM20B/SwitchGM20BCompute.h"
#include "../../kits/SwitchGM20B/SwitchGM20BQmd.h"
#pragma clang diagnostic pop
#include "SwitchGpuVmCompressShader.h"
#include "nv_push.h"

static void push_b1c0_1(struct nv_push *p, uint32_t mthd, uint32_t val)
{
	__push_mthd_size(p, SUBC_NVB1C0, mthd, 0);
	nv_push_val(p, mthd, val);
}

static void push_b1c0_immd(struct nv_push *p, uint32_t mthd, uint32_t val)
{
	if ((val & ~0x1fffu) == 0u) {
		__push_immd(p, SUBC_NVB1C0, mthd, val);
	} else {
		push_b1c0_1(p, mthd, val);
	}
}

int switch_gpu_vm_compress_fill_qmd(const struct switch_gpu_vm_compress_qmd_args *args,
				    uint32_t qmd[64])
{
	struct switch_gm20b_qmd_info info;

	if (!args || !qmd || !args->count)
		return -22;
	memset(&info, 0, sizeof(info));
	info.num_gprs = SWITCH_GPU_VM_COMP_NUM_GPRS;
	info.num_barriers = 0;
	info.local_size[0] = SWITCH_GPU_VM_COMP_LOCAL_X;
	info.local_size[1] = 1;
	info.local_size[2] = 1;
	info.slm_size = 0;
	info.crs_size = 0;
	info.smem_size = SWITCH_GPU_VM_COMP_SMEM_BYTES;
	info.grid[0] = (args->count + SWITCH_GPU_VM_COMP_LOCAL_X - 1u) / SWITCH_GPU_VM_COMP_LOCAL_X;
	info.grid[1] = 1;
	info.grid[2] = 1;
	info.program = args->program_offset;
	info.cbuf_count = 3;
	info.cbuf_address[0] = args->root_va;
	info.cbuf_size[0] = SWITCH_GPU_VM_COMP_ROOT_BYTES;
	info.cbuf_address[1] = args->set0_va;
	info.cbuf_size[1] = SWITCH_GPU_VM_COMP_SET0_BYTES;
	info.cbuf_address[2] = args->params_va;
	info.cbuf_size[2] = SWITCH_GPU_VM_COMP_PARAMS_BYTES;
	return switch_gm20b_qmd_fill(&info, qmd) ? 0 : -22;
}

uint32_t switch_gpu_vm_compress_emit_push(uint32_t *words, uint32_t max_words,
					  uint64_t shader_heap_va, uint64_t qmd_va, int init_ctx)
{
	struct nv_push p;
	const uint32_t pre_inval =
		(init_ctx ? NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, INSTRUCTION, TRUE) : 0u) |
		NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, DATA, TRUE) |
		NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, CONSTANT, TRUE);
	const uint32_t post_flush = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, FLUSH_DATA, TRUE) |
				    NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, DATA, TRUE);
	const uint32_t pcas_b = NVDEF(NVB1C0, SEND_SIGNALING_PCAS_B, INVALIDATE, TRUE) |
				NVDEF(NVB1C0, SEND_SIGNALING_PCAS_B, SCHEDULE, TRUE);

	if (!words || max_words < SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS || (qmd_va & 0xffULL) != 0)
		return 0;
	nv_push_init(&p, words, max_words, SUBC_MASK_ALL);
	if (init_ctx) {
		__push_mthd_size(&p, SUBC_NVB1C0, NVB1C0_SET_PROGRAM_REGION_A, 0);
		nv_push_val(&p, NVB1C0_SET_PROGRAM_REGION_A, (uint32_t)(shader_heap_va >> 32));
		nv_push_val(&p, NVB1C0_SET_PROGRAM_REGION_B, (uint32_t)shader_heap_va);
		push_b1c0_1(&p, NVB1C0_SET_SHADER_LOCAL_MEMORY_WINDOW, 0xff000000u);
		push_b1c0_1(&p, NVB1C0_SET_SHADER_SHARED_MEMORY_WINDOW, 0xfe000000u);
	}
	push_b1c0_immd(&p, NVB1C0_INVALIDATE_SHADER_CACHES, pre_inval);
	push_b1c0_immd(&p, NVB1C0_INVALIDATE_SKED_CACHES, 0u);
	push_b1c0_1(&p, NVB1C0_SEND_PCAS_A, (uint32_t)(qmd_va >> 8));
	push_b1c0_immd(&p, NVB1C0_SEND_SIGNALING_PCAS_B, pcas_b);
	push_b1c0_immd(&p, NVB1C0_INVALIDATE_SHADER_CACHES, post_flush);
	return (uint32_t)nv_push_dw_count(&p);
}
