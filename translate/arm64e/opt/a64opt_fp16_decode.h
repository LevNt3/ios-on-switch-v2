// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64OPT_FP16_DECODE_H
#define A64OPT_FP16_DECODE_H

#include <stdbool.h>
#include <stdint.h>

enum fp16_mode {
    FP16_MODE_NONE = 0,
    FP16_MODE_1H,
    FP16_MODE_4H,
    FP16_MODE_8H,
};

enum fp16_op_kind {
    OP_UNSUPPORTED = 0,
    OP_THREE_SAME,
    OP_TWO_MISC,
    OP_BY_ELEM,
    OP_DUP_ELEM,
    OP_LDR_VEC,
    OP_STR_VEC,
    OP_LDP_VEC,
    OP_STP_VEC,
    OP_MOV_VEC,
    OP_ZERO_VEC,
    OP_SCALAR_2SRC,
    OP_SCALAR_3SRC,
    OP_SCALAR_1SRC,
    OP_SCALAR_CMP,
    OP_SCALAR_FCCMP,
    OP_SCALAR_FCSEL,
    OP_SCALAR_FMOV_IMM,
    OP_SCALAR_INT_TO_H,
    OP_SCALAR_H_TO_INT,
    OP_SCALAR_CVT_FROM_H,
    OP_SCALAR_CVT_TO_H,
    OP_LDR_H,
    OP_STR_H,
    OP_ZERO_SCALAR,
};

struct fp16_decoded {
    enum fp16_op_kind kind;
    enum fp16_mode mode;
    uint32_t d, d2, n, m, a;
    uint32_t elem_idx;
    uint32_t s4_word;
    bool reads_d;
    bool cmp_zero;
};

struct a64opt_blk;
struct a64opt_ir;

bool a64opt_decode_fp16_loop_op(uint32_t w, struct fp16_decoded *out);
bool a64opt_fp16_mode_compat(enum fp16_mode loop_mode, const struct fp16_decoded *dec);
bool a64opt_fp16_push_widen(struct a64opt_blk *b, enum fp16_mode mode, uint32_t reg, const uint32_t hi_reg[32]);
bool a64opt_fp16_push_narrow(struct a64opt_blk *b, enum fp16_mode mode, uint32_t dst, uint32_t src,
                             const uint32_t hi_reg[32]);
bool a64opt_fp16_emit_lifted(struct a64opt_blk *nb, const struct a64opt_ir *ir, const struct fp16_decoded *dec,
                             enum fp16_mode mode, uint32_t promoted, const uint32_t hi_reg[32], uint32_t vtmp,
                             uint32_t vtmp2);

#endif /* A64OPT_FP16_DECODE_H */
