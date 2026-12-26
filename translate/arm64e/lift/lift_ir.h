// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64LIFT_IR_H
#define SWITCH_A64LIFT_IR_H

#include "lift_spec.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum lift_intr {
    INTR_FMA_F32 = 0,
    INTR_FMA_F64,
    INTR_FMA_V2F32,
    INTR_FMA_V4F32,
    INTR_FMA_V2F64,
    INTR_MAXNUM_F32,
    INTR_MINNUM_F32,
    INTR_MAXNUM_F64,
    INTR_MINNUM_F64,
    INTR_MAXNUM_V2F32,
    INTR_MINNUM_V2F32,
    INTR_MAXNUM_V4F32,
    INTR_MINNUM_V4F32,
    INTR_MAXIMUM_F32,
    INTR_MINIMUM_F32,
    INTR_MAXIMUM_F64,
    INTR_MINIMUM_F64,
    INTR_MAXIMUM_V2F32,
    INTR_MINIMUM_V2F32,
    INTR_MAXIMUM_V4F32,
    INTR_MINIMUM_V4F32,
    INTR_SQRT_F32,
    INTR_SQRT_F64,
    INTR_SQRT_V2F32,
    INTR_SQRT_V4F32,
    INTR_FABS_F32,
    INTR_FABS_F64,
    INTR_FABS_V2F32,
    INTR_FABS_V4F32,
    INTR_FPTOSI_SAT_I32_F32,
    INTR_FPTOSI_SAT_I32_F64,
    INTR_FPTOSI_SAT_I64_F32,
    INTR_FPTOSI_SAT_I64_F64,
    INTR_FPTOUI_SAT_I32_F32,
    INTR_FPTOUI_SAT_I32_F64,
    INTR_FPTOUI_SAT_I64_F32,
    INTR_FPTOUI_SAT_I64_F64,
    INTR_FPTOSI_SAT_V2I32_V2F32,
    INTR_FPTOSI_SAT_V4I32_V4F32,
    INTR_FPTOUI_SAT_V4I32_V4F32,
    INTR_UADD_OV_I32,
    INTR_UADD_OV_I64,
    INTR_SADD_OV_I32,
    INTR_SADD_OV_I64,
    INTR_SSUB_OV_I32,
    INTR_SSUB_OV_I64,
    INTR_REDUCE_UMAX_V4I16,
    INTR_REDUCE_UMAX_V8I16,
    INTR_REDUCE_UMAX_V8I8,
    INTR_REDUCE_UMAX_V16I8,
    INTR_REDUCE_UMAX_V4I32,
    INTR_REDUCE_ADD_V4I16,
    INTR_REDUCE_ADD_V8I16,
    INTR_FRSQRTE_V2F32,
    INTR_FRSQRTS_V2F32,
    INTR_FRSQRTE_V4F32,
    INTR_FRSQRTS_V4F32,
    INTR_FCVTXN_V2F32,
    INTR_TRAP,
    INTR_COUNT,
};

struct ir_buf {
    char *data;
    size_t len;
    size_t cap;
};

enum lift_flag_src {
    FLAG_SRC_NONE = 0,
    FLAG_SRC_INT_SUB,
    FLAG_SRC_INT_ADD_IMM,
    FLAG_SRC_FP_CMP,
};

struct lift_ctx {
    const struct a64lift_spec *spec;
    struct ir_buf body;
    uint32_t next_tmp;
    uint32_t gpr_mask;
    uint32_t gpr_written_mask;
    uint32_t vreg_mask;
    bool uses_sp;
    bool uses_flags;
    uint64_t intr_mask;
    uint64_t adrp_page[31];
    bool adrp_valid[31];
    uint32_t sp_ptr_tmp[31];
    int8_t const_ptr_arg[31];
    uint32_t wide_f32[32];
    uint32_t wide_v4f32[32];
    uint32_t wide_v8f32[32];
    enum lift_flag_src flag_src;
    bool flag_is64;
    bool flag_fp_zero_h;
    uint32_t flag_a;
    uint32_t flag_b;
    int64_t flag_neg_imm;
    uint32_t flag_h16;
    const char *flag_fty;
    uint8_t is_leader[A64LIFT_MAX_WORDS];
    bool block_terminated;
    bool failed;
    char err[256];
};

void ir_buf_free(struct ir_buf *b);
void ir_emit(struct lift_ctx *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
uint32_t ir_tmp(struct lift_ctx *c);
void ir_use_intr(struct lift_ctx *c, enum lift_intr id);
void ir_fail(struct lift_ctx *c, uint32_t idx, uint32_t w, const char *msg);
void ir_reset_block_state(struct lift_ctx *c);
void ir_inv_gpr(struct lift_ctx *c, uint32_t r);
void ir_inv_vreg(struct lift_ctx *c, uint32_t r);

uint32_t ir_rd_x(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_w(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_xsp(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_wsp(struct lift_ctx *c, uint32_t r);
void ir_wr_x(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_w(struct lift_ctx *c, uint32_t r, uint32_t tmp);

static inline uint32_t ir_rd_gpr(struct lift_ctx *c, bool is64, uint32_t r)
{
    return is64 ? ir_rd_x(c, r) : ir_rd_w(c, r);
}

static inline uint32_t ir_rd_gprsp(struct lift_ctx *c, bool is64, uint32_t r)
{
    return is64 ? ir_rd_xsp(c, r) : ir_rd_wsp(c, r);
}

static inline void ir_wr_gpr(struct lift_ctx *c, bool is64, uint32_t r, uint32_t tmp)
{
    if (is64) {
        ir_wr_x(c, r, tmp);
    } else {
        ir_wr_w(c, r, tmp);
    }
}

uint32_t ir_addr(struct lift_ctx *c, uint32_t rn, int64_t imm_off, uint32_t dyn_off_tmp, bool has_dyn);
uint32_t ir_apply_extend(struct lift_ctx *c, bool is64, uint32_t rm, uint32_t opt, uint32_t shift);
const struct a64lift_rodata *ir_find_rodata(const struct lift_ctx *c, uint64_t va, uint32_t size, uint32_t *off_out,
                                            uint32_t *idx_out);

static inline int64_t ir_sext64(uint64_t v, unsigned bits)
{
    uint64_t m = 1ull << (bits - 1);
    return (int64_t)((v ^ m) - m);
}

static inline uint64_t ir_decode_fp8(uint32_t imm8, unsigned exp_bits, unsigned frac_bits)
{
    uint64_t sign = (imm8 >> 7) & 1u;
    uint64_t b = (imm8 >> 6) & 1u;
    uint64_t cd = (imm8 >> 4) & 3u;
    uint64_t efgh = imm8 & 0xFu;
    uint64_t rep = b ? (((1ull << (exp_bits - 3u)) - 1ull) << 2) : 0ull;
    uint64_t exp = ((b ^ 1ull) << (exp_bits - 1u)) | rep | cd;
    return (sign << (exp_bits + frac_bits)) | (exp << frac_bits) | (efgh << (frac_bits - 4u));
}

static inline uint16_t ir_decode_fp8_to_f16(uint32_t imm8)
{
    return (uint16_t)ir_decode_fp8(imm8, 5, 10);
}

static inline uint32_t ir_decode_fp8_to_f32(uint32_t imm8)
{
    return (uint32_t)ir_decode_fp8(imm8, 8, 23);
}

static inline uint64_t ir_decode_fp8_to_f64(uint32_t imm8)
{
    return ir_decode_fp8(imm8, 11, 52);
}

uint32_t ir_rd_v16b(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_v8b(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_v_as(struct lift_ctx *c, uint32_t r, bool is128, const char *ty);
uint32_t ir_rd_h_i16(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_h_f32(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_v4h_v4f32(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_v8h_v8f32(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_s(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_d(struct lift_ctx *c, uint32_t r);
uint32_t ir_rd_b(struct lift_ctx *c, uint32_t r);

void ir_wr_v16b(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_v8b(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_v_from(struct lift_ctx *c, uint32_t r, bool is128, const char *ty, uint32_t tmp);
void ir_wr_h_i16(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_h_from_f32(struct lift_ctx *c, uint32_t r, uint32_t f32_tmp);
void ir_wr_h_from_f64(struct lift_ctx *c, uint32_t r, uint32_t f64_tmp);
void ir_wr_v4h_from_v4f32(struct lift_ctx *c, uint32_t r, uint32_t v4f32_tmp);
void ir_wr_v8h_from_v8f32(struct lift_ctx *c, uint32_t r, uint32_t v8f32_tmp);
void ir_wr_s(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_d(struct lift_ctx *c, uint32_t r, uint32_t tmp);
void ir_wr_b(struct lift_ctx *c, uint32_t r, uint32_t tmp);
uint32_t ir_splat_elem(struct lift_ctx *c, const char *vty, const char *ety, uint32_t lanes, uint32_t elem);
void ir_split_v8f32(struct lift_ctx *c, uint32_t v, uint32_t *lo, uint32_t *hi);
void ir_store_nzcv(struct lift_ctx *c, uint32_t nf, uint32_t zf, uint32_t cf, uint32_t vf);

void ir_set_flags_sub(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint32_t res);
void ir_set_flags_add(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint32_t res);
void ir_set_flags_add_imm(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint64_t imm, uint32_t res);
void ir_set_flags_logic(struct lift_ctx *c, bool is64, uint32_t res);
void ir_set_flags_fcmp(struct lift_ctx *c, const char *fty, uint32_t a, uint32_t b);
uint32_t ir_emit_v4f16_fma_exact(struct lift_ctx *c, uint32_t a, uint32_t b, uint32_t acc, bool is_sub);
uint32_t ir_eval_cond(struct lift_ctx *c, uint32_t cond);
void ir_emit_ret(struct lift_ctx *c);
void ir_write_module(const struct lift_ctx *c, FILE *out);

bool lift_decode_branch_mem(struct lift_ctx *c, uint32_t idx, uint32_t w);
bool lift_decode_int_cond(struct lift_ctx *c, uint32_t w);
bool lift_decode_int(struct lift_ctx *c, uint32_t idx, uint32_t w);
bool lift_decode_fp(struct lift_ctx *c, uint32_t idx, uint32_t w);
bool lift_decode_simd_int(struct lift_ctx *c, uint32_t w);
bool lift_decode_simd_fp(struct lift_ctx *c, uint32_t w);
bool lift_decode_simd_fp_misc(struct lift_ctx *c, uint32_t w);
bool lift_decode_simd(struct lift_ctx *c, uint32_t idx, uint32_t w);

#endif /* SWITCH_A64LIFT_IR_H */
