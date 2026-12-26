// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Metal compute dispatch entrypoints (row-major matrices; return true on successful GPU completion).
bool switch_amx_metal_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                            const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                            uint32_t flags);

bool switch_amx_metal_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                            const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc,
                            const uint16_t *bias, uint32_t flags);

bool switch_amx_metal_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                   const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                   const float *bias, uint32_t flags);

bool switch_amx_metal_sgemm_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A,
                                    uint32_t lda, uint32_t strideA, const float *B, uint32_t ldb, uint32_t strideB,
                                    float beta, float *C, uint32_t ldc, uint32_t strideC, const float *bias,
                                    uint32_t flags);

bool switch_amx_metal_hgemm_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A,
                                    uint32_t lda, uint32_t strideA, const uint16_t *B, uint32_t ldb, uint32_t strideB,
                                    float beta, uint16_t *C, uint32_t ldc, uint32_t strideC, const uint16_t *bias,
                                    uint32_t flags);

bool switch_amx_metal_hgemm_f32out_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha,
                                           const uint16_t *A, uint32_t lda, uint32_t strideA, const uint16_t *B,
                                           uint32_t ldb, uint32_t strideB, float beta, float *C, uint32_t ldc,
                                           uint32_t strideC, const float *bias, uint32_t flags);

bool switch_amx_metal_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                    uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                    uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                    uint32_t flags, uint32_t bg_pixel);

void switch_amx_metal_record_cpu_fallback(void);

#ifdef __cplusplus
}
#endif
