// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <string.h>

static uint32_t emit_vec_fp_op(struct lift_ctx *c, const char *vty, const char *sfx, const char *ity, uint32_t lanes,
                               uint32_t a, uint32_t b, uint32_t d, uint32_t u, uint32_t bit_a, uint32_t op3)
{
    uint32_t r = ir_tmp(c);
    bool is_v2s = !strcmp(sfx, "v2f32");
    bool is_v4s = !strcmp(sfx, "v4f32");
    bool is_v2d = !strcmp(sfx, "v2f64");

    if (u == 0 && bit_a == 0) {
        if (op3 == 0) {
            ir_use_intr(c, is_v2s ? INTR_MAXNUM_V2F32 : INTR_MAXNUM_V4F32);
            ir_emit(c, "  %%t%u = call %s @llvm.maxnum.%s(%s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a, vty, b);
        } else if (op3 == 1) {
            ir_use_intr(c, is_v2s ? INTR_FMA_V2F32 : (is_v2d ? INTR_FMA_V2F64 : INTR_FMA_V4F32));
            ir_emit(c, "  %%t%u = call %s @llvm.fma.%s(%s %%t%u, %s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a, vty, b,
                    vty, d);
        } else if (op3 == 2) {
            ir_emit(c, "  %%t%u = fadd %s %%t%u, %%t%u\n", r, vty, a, b);
        } else if (op3 == 4) {
            uint32_t cmp = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp oeq %s %%t%u, %%t%u\n", cmp, vty, a, b);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
        } else if (op3 == 6) {
            ir_use_intr(c, is_v2s ? INTR_MAXIMUM_V2F32 : INTR_MAXIMUM_V4F32);
            ir_emit(c, "  %%t%u = call %s @llvm.maximum.%s(%s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a, vty, b);
        } else {
            return 0;
        }
        return r;
    }
    if (u == 0 && bit_a == 1) {
        if (op3 == 0) {
            ir_use_intr(c, is_v2s ? INTR_MINNUM_V2F32 : INTR_MINNUM_V4F32);
            ir_emit(c, "  %%t%u = call %s @llvm.minnum.%s(%s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a, vty, b);
        } else if (op3 == 1) {
            uint32_t na = ir_tmp(c);
            ir_use_intr(c, is_v2s ? INTR_FMA_V2F32 : (is_v2d ? INTR_FMA_V2F64 : INTR_FMA_V4F32));
            ir_emit(c, "  %%t%u = fneg %s %%t%u\n", na, vty, a);
            ir_emit(c, "  %%t%u = call %s @llvm.fma.%s(%s %%t%u, %s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, na, vty, b,
                    vty, d);
        } else if (op3 == 2) {
            ir_emit(c, "  %%t%u = fsub %s %%t%u, %%t%u\n", r, vty, a, b);
        } else if (op3 == 6) {
            ir_use_intr(c, is_v2s ? INTR_MINIMUM_V2F32 : INTR_MINIMUM_V4F32);
            ir_emit(c, "  %%t%u = call %s @llvm.minimum.%s(%s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a, vty, b);
        } else if (op3 == 7 && (is_v2s || is_v4s)) {
            ir_use_intr(c, is_v2s ? INTR_FRSQRTS_V2F32 : INTR_FRSQRTS_V4F32);
            ir_emit(c, "  %%t%u = call %s @llvm.aarch64.neon.frsqrts.%s(%s %%t%u, %s %%t%u)\n", r, vty, sfx, vty, a,
                    vty, b);
        } else {
            return 0;
        }
        return r;
    }
    if (u == 1 && bit_a == 0) {
        if (op3 == 2) {
            uint32_t ev = ir_tmp(c), od = ir_tmp(c);
            ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s %%t%u, <%u x i32> <", ev, vty, a, vty, b, lanes);
            for (uint32_t i = 0; i < lanes; i++) {
                ir_emit(c, "%si32 %u", i ? ", " : "", i * 2u);
            }
            ir_emit(c, ">\n");
            ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s %%t%u, <%u x i32> <", od, vty, a, vty, b, lanes);
            for (uint32_t i = 0; i < lanes; i++) {
                ir_emit(c, "%si32 %u", i ? ", " : "", i * 2u + 1u);
            }
            ir_emit(c, ">\n");
            ir_emit(c, "  %%t%u = fadd %s %%t%u, %%t%u\n", r, vty, ev, od);
        } else if (op3 == 3) {
            ir_emit(c, "  %%t%u = fmul %s %%t%u, %%t%u\n", r, vty, a, b);
        } else if (op3 == 4) {
            uint32_t cmp = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp oge %s %%t%u, %%t%u\n", cmp, vty, a, b);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
        } else if (op3 == 7) {
            ir_emit(c, "  %%t%u = fdiv %s %%t%u, %%t%u\n", r, vty, a, b);
        } else {
            return 0;
        }
        return r;
    }
    if (op3 == 2) {
        uint32_t sub = ir_tmp(c);
        ir_use_intr(c, is_v2s ? INTR_FABS_V2F32 : INTR_FABS_V4F32);
        ir_emit(c, "  %%t%u = fsub %s %%t%u, %%t%u\n", sub, vty, a, b);
        ir_emit(c, "  %%t%u = call %s @llvm.fabs.%s(%s %%t%u)\n", r, vty, sfx, vty, sub);
        return r;
    }
    if (op3 == 4) {
        uint32_t cmp = ir_tmp(c);
        ir_emit(c, "  %%t%u = fcmp ogt %s %%t%u, %%t%u\n", cmp, vty, a, b);
        ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
        return r;
    }
    return 0;
}

static uint32_t emit_v4h_3same(struct lift_ctx *c, uint32_t a, uint32_t b, uint32_t d, uint32_t u, uint32_t bit_a,
                               uint32_t op3)
{
    if (u == 0 && op3 == 1 && !c->spec->fp16_widen) {
        return ir_emit_v4f16_fma_exact(c, a, b, d, bit_a != 0);
    }
    return emit_vec_fp_op(c, "<4 x float>", "v4f32", "<4 x i16>", 4, a, b, d, u, bit_a, op3);
}

static uint32_t emit_v4f32_idx_op(struct lift_ctx *c, uint32_t a, uint32_t splat, uint32_t acc, bool is_mul,
                                  bool is_mls)
{
    if (is_mul) {
        uint32_t r = ir_tmp(c);
        ir_emit(c, "  %%t%u = fmul <4 x float> %%t%u, %%t%u\n", r, a, splat);
        return r;
    }
    if (!c->spec->fp16_widen) {
        return ir_emit_v4f16_fma_exact(c, a, splat, acc, is_mls);
    }
    ir_use_intr(c, INTR_FMA_V4F32);
    if (is_mls) {
        uint32_t na = ir_tmp(c);
        ir_emit(c, "  %%t%u = fneg <4 x float> %%t%u\n", na, a);
        a = na;
    }
    uint32_t r = ir_tmp(c);
    ir_emit(c, "  %%t%u = call <4 x float> @llvm.fma.v4f32(<4 x float> %%t%u, <4 x float> %%t%u, <4 x float> %%t%u)\n",
            r, a, splat, acc);
    return r;
}

static bool lift_simd_3same_fp(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x9F60C400u) == 0x0E400400u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t u = (w >> 29) & 1u;
        uint32_t bit_a = (w >> 23) & 1u;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t op3 = (w >> 11) & 7u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        bool is_cmp = (op3 == 4 && (u || !bit_a));
        bool need_d = (u == 0 && op3 == 1);
        if (!is128) {
            uint32_t a = ir_rd_v4h_v4f32(c, rn), b = ir_rd_v4h_v4f32(c, rm);
            uint32_t d = need_d ? ir_rd_v4h_v4f32(c, rd) : 0;
            uint32_t r = emit_v4h_3same(c, a, b, d, u, bit_a, op3);
            if (!r) {
                return false;
            }
            if (is_cmp) {
                ir_wr_v_from(c, rd, false, "<4 x i16>", r);
            } else {
                ir_wr_v4h_from_v4f32(c, rd, r);
            }
            return true;
        }
        uint32_t a_lo, a_hi, b_lo, b_hi, d_lo = 0, d_hi = 0;
        ir_split_v8f32(c, ir_rd_v8h_v8f32(c, rn), &a_lo, &a_hi);
        ir_split_v8f32(c, ir_rd_v8h_v8f32(c, rm), &b_lo, &b_hi);
        if (need_d) {
            ir_split_v8f32(c, ir_rd_v8h_v8f32(c, rd), &d_lo, &d_hi);
        }
        uint32_t r_lo = emit_v4h_3same(c, a_lo, b_lo, d_lo, u, bit_a, op3);
        uint32_t r_hi = emit_v4h_3same(c, a_hi, b_hi, d_hi, u, bit_a, op3);
        if (!r_lo || !r_hi) {
            return false;
        }
        uint32_t comb = ir_tmp(c);
        const char *cty = is_cmp ? "<4 x i16>" : "<4 x float>";
        ir_emit(c,
                "  %%t%u = shufflevector %s %%t%u, %s %%t%u, "
                "<8 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>\n",
                comb, cty, r_lo, cty, r_hi);
        if (is_cmp) {
            ir_wr_v_from(c, rd, true, "<8 x i16>", comb);
        } else {
            ir_wr_v8h_from_v8f32(c, rd, comb);
        }
        return true;
    }

    if ((w & 0x9F20C400u) == 0x0E20C400u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t u = (w >> 29) & 1u;
        uint32_t bit_a = (w >> 23) & 1u;
        bool is_d = ((w >> 22) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t op3 = (w >> 11) & 7u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (is_d && !is128) {
            return false;
        }
        const char *vty = is_d ? "<2 x double>" : (is128 ? "<4 x float>" : "<2 x float>");
        const char *sfx = is_d ? "v2f64" : (is128 ? "v4f32" : "v2f32");
        const char *ity = is_d ? "<2 x i64>" : (is128 ? "<4 x i32>" : "<2 x i32>");
        uint32_t lanes = is_d ? 2u : (is128 ? 4u : 2u);
        bool is_cmp = (op3 == 4 && (u || !bit_a));
        uint32_t a = ir_rd_v_as(c, rn, is128, vty);
        uint32_t b = ir_rd_v_as(c, rm, is128, vty);
        uint32_t d = (u == 0 && op3 == 1) ? ir_rd_v_as(c, rd, is128, vty) : 0;
        uint32_t r = emit_vec_fp_op(c, vty, sfx, ity, lanes, a, b, d, u, bit_a, op3);
        if (!r) {
            return false;
        }
        ir_wr_v_from(c, rd, is128, is_cmp ? ity : vty, r);
        return true;
    }

    return false;
}

static bool lift_simd_indexed_fp(struct lift_ctx *c, uint32_t w)
{
    bool is_vec = (w & 0x9F000400u) == 0x0F000000u;
    bool is_sca = (w & 0xDF000400u) == 0x5F000000u;
    if (!is_vec && !is_sca) {
        return false;
    }
    bool is128 = ((w >> 30) & 1u) != 0;
    uint32_t u = (w >> 29) & 1u;
    uint32_t sz = (w >> 22) & 3u;
    uint32_t opc = (w >> 12) & 0xFu;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rd = w & 31u;
    if (u != 0 || (opc != 1 && opc != 5 && opc != 9)) {
        return false;
    }
    bool is_mul = (opc == 9);
    bool is_mls = (opc == 5);

    if (sz == 0) {
        uint32_t rm = (w >> 16) & 0xFu;
        uint32_t idx = (((w >> 11) & 1u) << 2) | (((w >> 21) & 1u) << 1) | ((w >> 20) & 1u);
        if (is_sca) {
            uint32_t an = ir_rd_h_f32(c, rn);
            uint32_t bm_vec = (idx < 4) ? ir_rd_v4h_v4f32(c, rm) : ir_rd_v8h_v8f32(c, rm);
            uint32_t bm = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = extractelement <%u x float> %%t%u, i32 %u\n", bm, (idx < 4) ? 4u : 8u, bm_vec, idx);
            if (is_mul) {
                ir_emit(c, "  %%t%u = fmul float %%t%u, %%t%u\n", r, an, bm);
                ir_wr_h_from_f32(c, rd, r);
            } else if (!c->spec->fp16_widen) {
                ir_use_intr(c, INTR_FMA_F64);
                uint32_t acc = ir_rd_h_f32(c, rd);
                uint32_t dan = ir_tmp(c), dbm = ir_tmp(c), dac = ir_tmp(c);
                ir_emit(c, "  %%t%u = fpext float %%t%u to double\n", dan, an);
                ir_emit(c, "  %%t%u = fpext float %%t%u to double\n", dbm, bm);
                ir_emit(c, "  %%t%u = fpext float %%t%u to double\n", dac, acc);
                if (is_mls) {
                    uint32_t na = ir_tmp(c);
                    ir_emit(c, "  %%t%u = fneg double %%t%u\n", na, dan);
                    dan = na;
                }
                ir_emit(c, "  %%t%u = call double @llvm.fma.f64(double %%t%u, double %%t%u, double %%t%u)\n", r, dan,
                        dbm, dac);
                ir_wr_h_from_f64(c, rd, r);
            } else {
                ir_use_intr(c, INTR_FMA_F32);
                uint32_t acc = ir_rd_h_f32(c, rd);
                if (is_mls) {
                    uint32_t na = ir_tmp(c);
                    ir_emit(c, "  %%t%u = fneg float %%t%u\n", na, an);
                    an = na;
                }
                ir_emit(c, "  %%t%u = call float @llvm.fma.f32(float %%t%u, float %%t%u, float %%t%u)\n", r, an, bm,
                        acc);
                ir_wr_h_from_f32(c, rd, r);
            }
            return true;
        }
        /* Widen Vm before shuffling so LLVM emits native Cortex-A57 fmul.4s/fmla.4s by-element. */
        uint32_t splat;
        if (c->spec->fp16_widen && idx == 0 && c->wide_f32[rm]) {
            splat = ir_splat_elem(c, "<4 x float>", "float", 4, c->wide_f32[rm]);
        } else {
            uint32_t bm_vec = (idx < 4) ? ir_rd_v4h_v4f32(c, rm) : ir_rd_v8h_v8f32(c, rm);
            const char *mty = (idx < 4) ? "<4 x float>" : "<8 x float>";
            splat = ir_tmp(c);
            ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <4 x i32> <i32 %u, i32 %u, i32 %u, i32 %u>\n",
                    splat, mty, bm_vec, mty, idx, idx, idx, idx);
        }
        if (!is128) {
            uint32_t an = ir_rd_v4h_v4f32(c, rn);
            uint32_t acc = is_mul ? 0 : ir_rd_v4h_v4f32(c, rd);
            ir_wr_v4h_from_v4f32(c, rd, emit_v4f32_idx_op(c, an, splat, acc, is_mul, is_mls));
            return true;
        }
        uint32_t a_lo, a_hi, c_lo = 0, c_hi = 0;
        ir_split_v8f32(c, ir_rd_v8h_v8f32(c, rn), &a_lo, &a_hi);
        if (!is_mul) {
            ir_split_v8f32(c, ir_rd_v8h_v8f32(c, rd), &c_lo, &c_hi);
        }
        uint32_t r_lo = emit_v4f32_idx_op(c, a_lo, splat, c_lo, is_mul, is_mls);
        uint32_t r_hi = emit_v4f32_idx_op(c, a_hi, splat, c_hi, is_mul, is_mls);
        uint32_t comb = ir_tmp(c);
        ir_emit(c,
                "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> %%t%u, "
                "<8 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>\n",
                comb, r_lo, r_hi);
        ir_wr_v8h_from_v8f32(c, rd, comb);
        return true;
    }

    if (sz == 2) {
        uint32_t rm = (w >> 16) & 31u;
        uint32_t idx = (((w >> 11) & 1u) << 1) | ((w >> 21) & 1u);
        uint32_t vm = ir_rd_v_as(c, rm, true, "<4 x float>");
        if (is_sca) {
            uint32_t an = ir_rd_s(c, rn), bm = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = extractelement <4 x float> %%t%u, i32 %u\n", bm, vm, idx);
            if (is_mul) {
                ir_emit(c, "  %%t%u = fmul float %%t%u, %%t%u\n", r, an, bm);
            } else {
                ir_use_intr(c, INTR_FMA_F32);
                uint32_t acc = ir_rd_s(c, rd);
                if (is_mls) {
                    uint32_t na = ir_tmp(c);
                    ir_emit(c, "  %%t%u = fneg float %%t%u\n", na, an);
                    an = na;
                }
                ir_emit(c, "  %%t%u = call float @llvm.fma.f32(float %%t%u, float %%t%u, float %%t%u)\n", r, an, bm,
                        acc);
            }
            ir_wr_s(c, rd, r);
            return true;
        }
        const char *vty = is128 ? "<4 x float>" : "<2 x float>";
        uint32_t an = ir_rd_v_as(c, rn, is128, vty);
        uint32_t splat = ir_tmp(c);
        if (is128) {
            ir_emit(c,
                    "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <4 x i32> <i32 %u, i32 %u, i32 %u, "
                    "i32 %u>\n",
                    splat, vm, idx, idx, idx, idx);
        } else {
            ir_emit(c, "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <2 x i32> <i32 %u, i32 %u>\n",
                    splat, vm, idx, idx);
        }
        uint32_t r = ir_tmp(c);
        if (is_mul) {
            ir_emit(c, "  %%t%u = fmul %s %%t%u, %%t%u\n", r, vty, an, splat);
        } else {
            ir_use_intr(c, is128 ? INTR_FMA_V4F32 : INTR_FMA_V2F32);
            uint32_t acc = ir_rd_v_as(c, rd, is128, vty);
            if (is_mls) {
                uint32_t na = ir_tmp(c);
                ir_emit(c, "  %%t%u = fneg %s %%t%u\n", na, vty, an);
                an = na;
            }
            ir_emit(c, "  %%t%u = call %s @llvm.fma.%s(%s %%t%u, %s %%t%u, %s %%t%u)\n", r, vty,
                    is128 ? "v4f32" : "v2f32", vty, an, vty, splat, vty, acc);
        }
        ir_wr_v_from(c, rd, is128, vty, r);
        return true;
    }

    return false;
}

bool lift_decode_simd_fp(struct lift_ctx *c, uint32_t w)
{
    return lift_simd_3same_fp(c, w) || lift_simd_indexed_fp(c, w) || lift_decode_simd_fp_misc(c, w);
}
