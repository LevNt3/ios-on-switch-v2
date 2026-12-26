// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_AMX_DYLIB_PATH "/usr/lib/Switch/libSwitchAMX.dylib"

// Minimum compute volume thresholds for GPU dispatch; smaller calls bypass to CPU/NEON or stock Accelerate.
#define SWITCH_AMX_GEMM_GPU_THRESHOLD 262144ull
#define SWITCH_AMX_BLUR_GPU_THRESHOLD 524288ull

// CBLAS constants matching Accelerate's cblas.h / cblas_new.h.
#define SWITCH_CBLAS_ROW_MAJOR  101
#define SWITCH_CBLAS_COL_MAJOR  102
#define SWITCH_CBLAS_NO_TRANS   111
#define SWITCH_CBLAS_TRANS      112
#define SWITCH_CBLAS_CONJ_TRANS 113

// vImage flags matching vImage_Types.h.
#define SWITCH_VIMAGE_LEAVE_ALPHA     1u
#define SWITCH_VIMAGE_COPY_IN_PLACE   2u
#define SWITCH_VIMAGE_BG_FILL         4u
#define SWITCH_VIMAGE_EDGE_EXTEND     8u
#define SWITCH_VIMAGE_DO_NOT_TILE     16u
#define SWITCH_VIMAGE_HIGH_QUALITY    32u
#define SWITCH_VIMAGE_TRUNCATE_KERNEL 64u
#define SWITCH_VIMAGE_GET_TEMP_SIZE   128u

// BNNS constants matching bnns_constants.h.
#define SWITCH_BNNS_DTYPE_FLOAT16           0x10010u
#define SWITCH_BNNS_DTYPE_FLOAT32           0x10020u
#define SWITCH_BNNS_LAYOUT_VECTOR           0x10000u
#define SWITCH_BNNS_LAYOUT_ROW_MAJOR        0x20000u
#define SWITCH_BNNS_LAYOUT_COL_MAJOR        0x20001u
#define SWITCH_BNNS_LAYOUT_2D_LAST_MAJOR    0x28000u
#define SWITCH_BNNS_LAYOUT_2D_FIRST_MAJOR   0x28001u
#define SWITCH_BNNS_LAYOUT_3D_LAST_MAJOR    0x38000u
#define SWITCH_BNNS_LAYOUT_3D_FIRST_MAJOR   0x38001u
#define SWITCH_BNNS_ACT_IDENTITY            0u
#define SWITCH_BNNS_ACT_RELU                1u
#define SWITCH_BNNS_ACT_SIGMOID             3u
#define SWITCH_BNNS_ACT_TANH                4u
#define SWITCH_BNNS_ACT_HARD_SWISH          30u
#define SWITCH_BNNS_ACT_SILU                31u
#define SWITCH_BNNS_ACT_RELU6               32u
#define SWITCH_BNNS_ACT_GELU_APPROX_SIGMOID 35u

// Mirror of Accelerate's vImage_Buffer layout (arm64 / LP64).
struct SwitchVImageBuffer {
    void *data;
    unsigned long height;
    unsigned long width;
    size_t rowBytes;
};

// Mirror of Accelerate's BNNSNDArrayDescriptor layout (0xB0 bytes on arm64 / LP64).
struct SwitchBnnsNDArray {
    uint32_t flags;
    uint32_t layout;
    size_t size[8];
    size_t stride[8];
    void *data;
    uint32_t data_type;
    uint32_t pad0;
    void *table_data;
    uint32_t table_data_type;
    float data_scale;
    float data_bias;
    uint32_t pad1;
};

struct SwitchBnnsActivation {
    uint32_t function;
    float alpha;
    float beta;
    int32_t iscale;
    int32_t ioffset;
    int32_t ishift;
    const int32_t *iscale_per_channel;
    const int32_t *ioffset_per_channel;
    const int32_t *ishift_per_channel;
};

// Mirror of Accelerate's BNNSLayerParametersFullyConnected layout (0x2F0 bytes on arm64 / LP64).
struct SwitchBnnsFCParams {
    struct SwitchBnnsNDArray i_desc;
    struct SwitchBnnsNDArray w_desc;
    struct SwitchBnnsNDArray o_desc;
    struct SwitchBnnsNDArray bias;
    struct SwitchBnnsActivation activation;
};

// Mirror of libBNNS.dylib (24B119) internal GEMM matrix layout descriptor (0x18 bytes).
struct SwitchBnnsInternalMatrixLayout {
    uint32_t data_type;
    uint32_t pad0;
    uint64_t stride_bytes;
    uint32_t elem_or_align;
    uint8_t is_linear;
    uint8_t pad1[3];
};

// Stack argument frame at caller_sp for libBNNS.dylib (24B119) internal GEMM choke points
// (0x248c99140 row-major dispatcher and 0x248b71c40 column-major tier-0 kernel).
struct SwitchBnnsInternalGemmStackArgs {
    const void *A_ptr;
    size_t A_bytes;
    uint8_t A_is_packed;
    uint8_t pad0[7];
    const struct SwitchBnnsInternalMatrixLayout *B_layout;
    const void *B_ptr;
    size_t B_bytes;
    uint8_t B_is_packed;
    uint8_t pad1[3];
    uint32_t C_dtype;
    void *C_ptr;
    size_t C_bytes;
    size_t ldc;
    uint32_t bias_dtype;
    uint32_t pad2;
    const void *bias_ptr;
    size_t bias_bytes;
    uint32_t compute_flags;
    uint8_t single_threaded;
    uint8_t pad3[3];
    size_t *workspace_size_out;
    void *workspace_ptr;
    size_t workspace_bytes;
};

enum SwitchAmxGemmFlags {
    SWITCH_AMX_GEMM_TRANS_A = 1u,
    SWITCH_AMX_GEMM_TRANS_B = 2u,
    SWITCH_AMX_GEMM_HAS_BIAS = 4u,
    SWITCH_AMX_GEMM_RELU = 8u,
    SWITCH_AMX_GEMM_ACT_MASK = 0xF0u,
    SWITCH_AMX_GEMM_ACT_SIGMOID = 1u << 4,
    SWITCH_AMX_GEMM_ACT_TANH = 2u << 4,
    SWITCH_AMX_GEMM_ACT_SILU = 3u << 4,
    SWITCH_AMX_GEMM_ACT_RELU6 = 4u << 4,
    SWITCH_AMX_GEMM_ACT_HARD_SWISH = 5u << 4,
    SWITCH_AMX_GEMM_ACT_GELU_APPROX_SIGMOID = 6u << 4,
};

enum SwitchAmxBlurEdgeMode {
    SWITCH_AMX_EDGE_EXTEND = 0u,
    SWITCH_AMX_EDGE_BG_FILL = 1u,
    SWITCH_AMX_EDGE_TRUNCATE = 2u,
};

// Exported offload entrypoints invoked by DSC splices. Return 1 if handled, 0 to fall back to Apple's routine.
int switch_amx_cblas_sgemm(int order, int transA, int transB, int64_t M, int64_t N, int64_t K, float alpha,
                           const float *A, int64_t lda, const float *B, int64_t ldb, float beta, float *C, int64_t ldc);

int switch_amx_vdsp_mmul(const float *A, ptrdiff_t IA, const float *B, ptrdiff_t IB, float *C, ptrdiff_t IC, size_t M,
                         size_t N, size_t P);

int switch_amx_bnns_matmul(bool transA, bool transB, float alpha, const struct SwitchBnnsNDArray *inputA,
                           const struct SwitchBnnsNDArray *inputB, const struct SwitchBnnsNDArray *output,
                           void *workspace, const void *filter_params, int *ret_out);

int switch_amx_bnns_fc(const struct SwitchBnnsFCParams *layer_params, const void *filter_params, int *ret_out);

int switch_amx_bnns_internal_gemm_rm(uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                                     const struct SwitchBnnsInternalMatrixLayout *A_layout,
                                     const struct SwitchBnnsInternalGemmStackArgs *stack_args, int *ret_out);

int switch_amx_bnns_internal_gemm_cm(uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K, float alpha,
                                     float beta, const struct SwitchBnnsInternalMatrixLayout *A_layout,
                                     const struct SwitchBnnsInternalGemmStackArgs *stack_args, int *ret_out);

int switch_amx_vimage_box_argb8888(const struct SwitchVImageBuffer *src, const struct SwitchVImageBuffer *dest,
                                   void *tempBuffer, size_t offX, size_t offY, uint32_t kh, uint32_t kw,
                                   const uint8_t *bg, uint32_t flags, ptrdiff_t *err_out);

int switch_amx_vimage_tent_argb8888(const struct SwitchVImageBuffer *src, const struct SwitchVImageBuffer *dest,
                                    void *tempBuffer, size_t offX, size_t offY, uint32_t kh, uint32_t kw,
                                    const uint8_t *bg, uint32_t flags, ptrdiff_t *err_out);

// Backend control and counters (used by host tests to verify fallback, thresholds, and zero-copy paths).
struct SwitchAmxStats {
    uint64_t gpu_dispatches;
    uint64_t cpu_fallbacks;
    uint64_t zero_copy_binds;
    uint64_t staging_binds;
};

void switch_amx_set_gpu_disabled(bool disabled);
bool switch_amx_gpu_available(void);
void switch_amx_trim_pool(void);
void switch_amx_get_stats(struct SwitchAmxStats *out);
void switch_amx_reset_stats(void);

#ifdef __cplusplus
}
#endif
