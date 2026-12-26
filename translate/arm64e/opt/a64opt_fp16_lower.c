// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_fp16_decode.h"
#include "a64opt_internal.h"

#include <string.h>

static uint32_t enc_fcvtl(bool hi, uint32_t d, uint32_t n)
{
    return 0x0E217800u | ((uint32_t)hi << 30) | (n << 5) | d;
}

static uint32_t enc_fcvtn(bool hi, uint32_t d, uint32_t n)
{
    return 0x0E216800u | ((uint32_t)hi << 30) | (n << 5) | d;
}

static uint32_t enc_fcvt_s_h(uint32_t d, uint32_t n)
{
    return 0x1EE24000u | (n << 5) | d;
}

static uint32_t enc_fcvt_h_s(uint32_t d, uint32_t n)
{
    return 0x1E23C000u | (n << 5) | d;
}

static uint32_t enc_fmov_s(uint32_t d, uint32_t n)
{
    return 0x1E204000u | (n << 5) | d;
}

static uint32_t enc_fmov_s_zero(uint32_t d)
{
    return 0x1E2703E0u | d;
}

static uint32_t enc_mov_16b(uint32_t d, uint32_t n)
{
    return 0x4EA01C00u | (n << 16) | (n << 5) | d;
}

static uint32_t enc_movi_4s_zero(uint32_t d)
{
    return 0x4F000400u | d;
}

static uint32_t enc_dup_4s(uint32_t d, uint32_t n, uint32_t lane)
{
    return 0x4E040400u | ((lane & 3u) << 19) | (n << 5) | d;
}

static uint32_t patch_v3(uint32_t base, uint32_t d, uint32_t n, uint32_t m)
{
    return (base & ~0x001F03FFu) | (m << 16) | (n << 5) | d;
}

static uint32_t patch_v2(uint32_t base, uint32_t d, uint32_t n)
{
    return (base & ~0x3FFu) | (n << 5) | d;
}

static struct a64opt_ir make_synth_raw(uint32_t w)
{
    struct a64opt_ir ir;
    memset(&ir, 0, sizeof(ir));
    ir.word = w;
    ir.orig_idx = UINT32_MAX;
    ir.kind = IR_RAW;
    ir.flags = IR_FLAG_FP16_LIFTED;
    ir.target_blk = -1;
    return ir;
}

bool a64opt_fp16_mode_compat(enum fp16_mode loop_mode, const struct fp16_decoded *dec)
{
    if (dec->mode == loop_mode) {
        return true;
    }
    return loop_mode == FP16_MODE_1H && (dec->kind == OP_MOV_VEC || dec->kind == OP_ZERO_VEC);
}

bool a64opt_fp16_push_widen(struct a64opt_blk *b, enum fp16_mode mode, uint32_t reg, const uint32_t hi_reg[32])
{
    if (mode == FP16_MODE_1H) {
        struct a64opt_ir w = make_synth_raw(enc_fcvt_s_h(reg, reg));
        return a64opt_blk_push(b, &w);
    }
    if (mode == FP16_MODE_8H) {
        struct a64opt_ir hi_w = make_synth_raw(enc_fcvtl(true, hi_reg[reg], reg));
        if (!a64opt_blk_push(b, &hi_w)) {
            return false;
        }
    }
    struct a64opt_ir lo_w = make_synth_raw(enc_fcvtl(false, reg, reg));
    return a64opt_blk_push(b, &lo_w);
}

bool a64opt_fp16_push_narrow(struct a64opt_blk *b, enum fp16_mode mode, uint32_t dst, uint32_t src,
                             const uint32_t hi_reg[32])
{
    if (mode == FP16_MODE_1H) {
        struct a64opt_ir n = make_synth_raw(enc_fcvt_h_s(dst, src));
        return a64opt_blk_push(b, &n);
    }
    struct a64opt_ir lo_n = make_synth_raw(enc_fcvtn(false, dst, src));
    if (!a64opt_blk_push(b, &lo_n)) {
        return false;
    }
    if (mode == FP16_MODE_8H) {
        struct a64opt_ir hi_n = make_synth_raw(enc_fcvtn(true, dst, hi_reg[src]));
        if (!a64opt_blk_push(b, &hi_n)) {
            return false;
        }
    }
    return true;
}

bool a64opt_fp16_emit_lifted(struct a64opt_blk *nb, const struct a64opt_ir *ir, const struct fp16_decoded *dec,
                             enum fp16_mode mode, uint32_t promoted, const uint32_t hi_reg[32], uint32_t vtmp,
                             uint32_t vtmp2)
{
    switch (dec->kind) {
    case OP_SCALAR_2SRC:
    case OP_SCALAR_3SRC:
    case OP_SCALAR_1SRC:
    case OP_SCALAR_CMP:
    case OP_SCALAR_FCCMP:
    case OP_SCALAR_FCSEL:
    case OP_SCALAR_FMOV_IMM:
    case OP_SCALAR_INT_TO_H:
    case OP_SCALAR_H_TO_INT:
    case OP_SCALAR_CVT_FROM_H:
    case OP_SCALAR_CVT_TO_H:
    case OP_ZERO_SCALAR: {
        struct a64opt_ir s = make_synth_raw(dec->s4_word);
        return a64opt_blk_push(nb, &s);
    }
    case OP_LDR_H:
        return a64opt_blk_push(nb, ir) && a64opt_fp16_push_widen(nb, FP16_MODE_1H, dec->d, hi_reg);
    case OP_STR_H: {
        if (!a64opt_fp16_push_narrow(nb, FP16_MODE_1H, vtmp, dec->d, hi_reg)) {
            return false;
        }
        struct a64opt_ir st = *ir;
        st.word = (st.word & ~31u) | vtmp;
        st.flags |= IR_FLAG_FP16_LIFTED;
        return a64opt_blk_push(nb, &st);
    }
    case OP_THREE_SAME: {
        struct a64opt_ir lo = make_synth_raw(patch_v3(dec->s4_word, dec->d, dec->n, dec->m));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi =
                make_synth_raw(patch_v3(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n], hi_reg[dec->m]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_TWO_MISC: {
        struct a64opt_ir lo = make_synth_raw(patch_v2(dec->s4_word, dec->d, dec->n));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(patch_v2(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_BY_ELEM: {
        uint32_t src_v = (dec->elem_idx < 4u) ? dec->m : hi_reg[dec->m];
        struct a64opt_ir dup = make_synth_raw(enc_dup_4s(vtmp, src_v, dec->elem_idx & 3u));
        struct a64opt_ir lo = make_synth_raw(patch_v3(dec->s4_word, dec->d, dec->n, vtmp));
        if (!a64opt_blk_push(nb, &dup) || !a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(patch_v3(dec->s4_word, hi_reg[dec->d], hi_reg[dec->n], vtmp));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_DUP_ELEM: {
        uint32_t src_v = (dec->elem_idx < 4u) ? dec->n : hi_reg[dec->n];
        struct a64opt_ir lo = make_synth_raw(enc_dup_4s(dec->d, src_v, dec->elem_idx & 3u));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_mov_16b(hi_reg[dec->d], dec->d));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_LDR_VEC:
        return a64opt_blk_push(nb, ir) && a64opt_fp16_push_widen(nb, mode, dec->d, hi_reg);
    case OP_STR_VEC: {
        if (!a64opt_fp16_push_narrow(nb, mode, vtmp, dec->d, hi_reg)) {
            return false;
        }
        struct a64opt_ir st = *ir;
        st.word = (st.word & ~31u) | vtmp;
        st.flags |= IR_FLAG_FP16_LIFTED;
        return a64opt_blk_push(nb, &st);
    }
    case OP_LDP_VEC:
        if (!a64opt_blk_push(nb, ir)) {
            return false;
        }
        if ((promoted & (1u << dec->d)) && !a64opt_fp16_push_widen(nb, mode, dec->d, hi_reg)) {
            return false;
        }
        if ((promoted & (1u << dec->d2)) && !a64opt_fp16_push_widen(nb, mode, dec->d2, hi_reg)) {
            return false;
        }
        return true;
    case OP_STP_VEC: {
        bool p1 = (promoted & (1u << dec->d)) != 0;
        bool p2 = (promoted & (1u << dec->d2)) != 0;
        uint32_t r1 = dec->d;
        uint32_t r2 = dec->d2;
        if (p1) {
            if (!a64opt_fp16_push_narrow(nb, mode, vtmp, dec->d, hi_reg)) {
                return false;
            }
            r1 = vtmp;
        }
        if (p2) {
            if (p1 && dec->d2 == dec->d) {
                r2 = vtmp;
            } else {
                uint32_t dst = p1 ? vtmp2 : vtmp;
                if (!a64opt_fp16_push_narrow(nb, mode, dst, dec->d2, hi_reg)) {
                    return false;
                }
                r2 = dst;
            }
        }
        struct a64opt_ir st = *ir;
        st.word = (st.word & ~(31u | (31u << 10))) | r1 | (r2 << 10);
        st.flags |= IR_FLAG_FP16_LIFTED;
        return a64opt_blk_push(nb, &st);
    }
    case OP_MOV_VEC: {
        if (mode == FP16_MODE_1H) {
            struct a64opt_ir s = make_synth_raw(enc_fmov_s(dec->d, dec->n));
            return a64opt_blk_push(nb, &s);
        }
        struct a64opt_ir lo = make_synth_raw(enc_mov_16b(dec->d, dec->n));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_mov_16b(hi_reg[dec->d], hi_reg[dec->n]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    case OP_ZERO_VEC: {
        if (mode == FP16_MODE_1H) {
            struct a64opt_ir s = make_synth_raw(enc_fmov_s_zero(dec->d));
            return a64opt_blk_push(nb, &s);
        }
        struct a64opt_ir lo = make_synth_raw(enc_movi_4s_zero(dec->d));
        if (!a64opt_blk_push(nb, &lo)) {
            return false;
        }
        if (mode == FP16_MODE_8H) {
            struct a64opt_ir hi = make_synth_raw(enc_movi_4s_zero(hi_reg[dec->d]));
            if (!a64opt_blk_push(nb, &hi)) {
                return false;
            }
        }
        return true;
    }
    default:
        return false;
    }
}
