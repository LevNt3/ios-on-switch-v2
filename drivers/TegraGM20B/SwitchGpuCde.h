// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct switch_gpu_backing;
struct switch_gpu_backing_token;

#ifdef __cplusplus
extern "C" {
#endif

int switch_gpu_cde_on(void);
void switch_gpu_cde_suspend(void);
void switch_gpu_cde_forget_backing(struct switch_gpu_backing *backing);
int switch_gpu_cde_outstanding(const void *display);
bool switch_gpu_cde_needs_convert(struct switch_gpu_backing *backing, uint32_t copy_cde_flags);
int switch_gpu_cde_present(void *display, struct switch_gpu_backing *backing, uint32_t width,
			   uint32_t height, uint32_t block_height_log2, uint32_t copy_cde_flags,
			   void (*done)(void *, int), void *arg,
			   const struct switch_gpu_backing_token *dependencies,
			   uint32_t dependency_count);
uint64_t switch_gpu_cde_apply_zbc(struct switch_gpu_backing *backing, uint8_t state, uint8_t flags,
				  uint32_t color);
void switch_gpu_cde_store_zbc(struct switch_gpu_backing *backing, uint64_t value);
bool switch_gpu_cde_mark_untracked_write(struct switch_gpu_backing *backing, uint64_t *prev);

#ifdef __cplusplus
}
#endif
