// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// IEEE-754 binary16 <-> binary32 conversion using only ARMv8.0 / scalar instructions (zero ARMv8.2 FP16 ops).
float switch_amx_f16_to_f32(uint16_t h);
uint16_t switch_amx_f32_to_f16(float f);

void switch_amx_neon_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                           const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                           uint32_t flags);

void switch_amx_neon_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                           const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc, const uint16_t *bias,
                           uint32_t flags);

void switch_amx_neon_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                  const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                  const float *bias, uint32_t flags);

bool switch_amx_cpu_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                  uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                  uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                  uint32_t flags, uint32_t bg_pixel);

#ifdef __cplusplus
}
#endif
