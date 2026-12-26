// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <string.h>

static uint32_t emit_v16_bitop(struct lift_ctx *c, const char *op, const char *ity, uint32_t lanes, uint32_t v,
                               const char *imm_str)
{
    uint32_t r = ir_tmp(c);
    ir_emit(c, "  %%t%u = %s %s %%t%u, <", r, op, ity, v);
    for (uint32_t i = 0; i < lanes; i++) {
        ir_emit(c, "%si16 %s", i ? ", " : "", imm_str);
    }
    ir_emit(c, ">\n");
    return r;
}

bool lift_decode_simd_fp_misc(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xDFBFFC00u) == 0x5E30D800u) {
        uint32_t u = (w >> 29) & 1u;
        bool is_d = ((w >> 22) & 1u) != 0;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (u == 0 && is_d) {
            return false;
        }
        const char *vty = (u == 0) ? "<4 x float>" : (is_d ? "<2 x double>" : "<2 x float>");
        const char *ety = (u && is_d) ? "double" : "float";
        uint32_t v = (u == 0) ? ir_rd_v4h_v4f32(c, rn) : ir_rd_v_as(c, rn, is_d, vty);
        uint32_t e0 = ir_tmp(c), e1 = ir_tmp(c), s = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 0\n", e0, vty, v);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 1\n", e1, vty, v);
        ir_emit(c, "  %%t%u = fadd %s %%t%u, %%t%u\n", s, ety, e0, e1);
        if (u == 0) {
            ir_wr_h_from_f32(c, rd, s);
        } else if (!is_d) {
            ir_wr_s(c, rd, s);
        } else {
            ir_wr_d(c, rd, s);
        }
        return true;
    }

    if ((w & 0xDF7E0C00u) == 0x5E780800u) {
        uint32_t u = (w >> 29) & 1u;
        uint32_t bit_a = (w >> 23) & 1u;
        uint32_t opc = (w >> 12) & 0x1Fu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (bit_a == 0 && opc == 29) {
            uint32_t h16 = ir_rd_h_i16(c, rn), f = ir_tmp(c);
            ir_emit(c, "  %%t%u = %s i16 %%t%u to float\n", f, u ? "uitofp" : "sitofp", h16);
            ir_wr_h_from_f32(c, rd, f);
            return true;
        }
        return false;
    }

    if ((w & 0x9FFE0C00u) == 0x0EF80800u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t u = (w >> 29) & 1u;
        uint32_t opc = (w >> 12) & 0x1Fu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        const char *ity = is128 ? "<8 x i16>" : "<4 x i16>";
        uint32_t lanes = is128 ? 8u : 4u;
        if (opc == 15) {
            if (c->spec->fp16_widen && !is128 && c->wide_v4f32[rn]) {
                uint32_t r = ir_tmp(c);
                if (u == 0) {
                    ir_use_intr(c, INTR_FABS_V4F32);
                    ir_emit(c, "  %%t%u = call <4 x float> @llvm.fabs.v4f32(<4 x float> %%t%u)\n", r,
                            c->wide_v4f32[rn]);
                } else {
                    ir_emit(c, "  %%t%u = fneg <4 x float> %%t%u\n", r, c->wide_v4f32[rn]);
                }
                ir_wr_v4h_from_v4f32(c, rd, r);
                return true;
            }
            uint32_t v = ir_rd_v_as(c, rn, is128, ity);
            uint32_t r = emit_v16_bitop(c, u ? "xor" : "and", ity, lanes, v, u ? "-32768" : "32767");
            ir_wr_v_from(c, rd, is128, ity, r);
            return true;
        }
        if (u == 0 && opc == 13 && !c->spec->fp16_widen) {
            uint32_t v = ir_rd_v_as(c, rn, is128, ity);
            uint32_t ab = emit_v16_bitop(c, "and", ity, lanes, v, "32767");
            uint32_t cmp = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp eq %s %%t%u, zeroinitializer\n", cmp, ity, ab);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
            ir_wr_v_from(c, rd, is128, ity, r);
            return true;
        }
        if (opc == 12 || opc == 13 || opc == 14) {
            const char *pred = (opc == 13) ? "oeq" : (opc == 12) ? (u ? "oge" : "ogt") : (u ? "ole" : "olt");
            uint32_t v = is128 ? ir_rd_v8h_v8f32(c, rn) : ir_rd_v4h_v4f32(c, rn);
            uint32_t cmp = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp %s <%u x float> %%t%u, zeroinitializer\n", cmp, pred, lanes, v);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
            ir_wr_v_from(c, rd, is128, ity, r);
            return true;
        }
        if (u == 1 && opc == 29 && !is128) {
            ir_use_intr(c, INTR_FRSQRTE_V4F32);
            uint32_t v = ir_rd_v4h_v4f32(c, rn), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = call <4 x float> @llvm.aarch64.neon.frsqrte.v4f32(<4 x float> %%t%u)\n", r, v);
            ir_wr_v4h_from_v4f32(c, rd, r);
            return true;
        }
        return false;
    }

    if ((w & 0x9F3E0C00u) == 0x0E200800u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t u = (w >> 29) & 1u;
        uint32_t sz = (w >> 22) & 3u;
        uint32_t opc = (w >> 12) & 0x1Fu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;

        if (u == 1 && sz == 0 && opc == 5) {
            const char *ty = is128 ? "<2 x i64>" : "i64";
            uint32_t v = ir_rd_v_as(c, rn, is128, ty), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor %s %%t%u, %s\n", r, ty, v, is128 ? "<i64 -1, i64 -1>" : "-1");
            ir_wr_v_from(c, rd, is128, ty, r);
            return true;
        }
        if (u == 0 && opc == 0 && sz == 2) {
            const char *ty = is128 ? "<4 x i32>" : "<2 x i32>";
            uint32_t v = ir_rd_v_as(c, rn, is128, ty), r = ir_tmp(c);
            if (is128) {
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x i32> %%t%u, <4 x i32> poison, <4 x i32> <i32 1, i32 0, i32 3, "
                        "i32 2>\n",
                        r, v);
            } else {
                ir_emit(c, "  %%t%u = shufflevector <2 x i32> %%t%u, <2 x i32> poison, <2 x i32> <i32 1, i32 0>\n", r,
                        v);
            }
            ir_wr_v_from(c, rd, is128, ty, r);
            return true;
        }
        if (u == 0 && sz == 0 && opc == 23) {
            uint32_t f;
            if (!is128) {
                f = ir_rd_v4h_v4f32(c, rn);
            } else {
                uint32_t full = ir_rd_v_as(c, rn, true, "<8 x half>");
                uint32_t hi = ir_tmp(c);
                f = ir_tmp(c);
                ir_emit(c,
                        "  %%t%u = shufflevector <8 x half> %%t%u, <8 x half> poison, <4 x i32> <i32 4, i32 5, i32 6, "
                        "i32 7>\n",
                        hi, full);
                ir_emit(c, "  %%t%u = fpext <4 x half> %%t%u to <4 x float>\n", f, hi);
            }
            ir_wr_v_from(c, rd, true, "<4 x float>", f);
            return true;
        }
        if (u == 0 && sz == 0 && opc == 22) {
            uint32_t vf = ir_rd_v_as(c, rn, true, "<4 x float>");
            if (!is128) {
                ir_wr_v4h_from_v4f32(c, rd, vf);
            } else {
                uint32_t vh = ir_tmp(c), prev = ir_rd_v_as(c, rd, false, "<4 x half>"), comb = ir_tmp(c);
                ir_emit(c, "  %%t%u = fptrunc <4 x float> %%t%u to <4 x half>\n", vh, vf);
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x half> %%t%u, <4 x half> %%t%u, "
                        "<8 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>\n",
                        comb, prev, vh);
                ir_wr_v_from(c, rd, true, "<8 x half>", comb);
            }
            return true;
        }
        if (sz == 2 && (opc == 12 || opc == 13 || opc == 14)) {
            const char *pred = (opc == 13) ? "oeq" : (opc == 12) ? (u ? "oge" : "ogt") : (u ? "ole" : "olt");
            const char *vty = is128 ? "<4 x float>" : "<2 x float>";
            const char *ity = is128 ? "<4 x i32>" : "<2 x i32>";
            uint32_t lanes = is128 ? 4u : 2u;
            uint32_t v = ir_rd_v_as(c, rn, is128, vty), cmp = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp %s %s %%t%u, zeroinitializer\n", cmp, pred, vty, v);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, lanes, cmp, ity);
            ir_wr_v_from(c, rd, is128, ity, r);
            return true;
        }
        if (sz == 2 && opc == 15) {
            const char *vty = is128 ? "<4 x float>" : "<2 x float>";
            uint32_t v = ir_rd_v_as(c, rn, is128, vty), r = ir_tmp(c);
            if (u == 0) {
                ir_use_intr(c, is128 ? INTR_FABS_V4F32 : INTR_FABS_V2F32);
                ir_emit(c, "  %%t%u = call %s @llvm.fabs.%s(%s %%t%u)\n", r, vty, is128 ? "v4f32" : "v2f32", vty, v);
            } else {
                ir_emit(c, "  %%t%u = fneg %s %%t%u\n", r, vty, v);
            }
            ir_wr_v_from(c, rd, is128, vty, r);
            return true;
        }
        if (sz == 2 && opc == 27) {
            const char *vty = is128 ? "<4 x float>" : "<2 x float>";
            const char *ity = is128 ? "<4 x i32>" : "<2 x i32>";
            enum lift_intr id =
                u ? INTR_FPTOUI_SAT_V4I32_V4F32 : (is128 ? INTR_FPTOSI_SAT_V4I32_V4F32 : INTR_FPTOSI_SAT_V2I32_V2F32);
            if (u && !is128) {
                return false;
            }
            ir_use_intr(c, id);
            uint32_t v = ir_rd_v_as(c, rn, is128, vty), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = call %s @llvm.%s.sat.%s.%s(%s %%t%u)\n", r, ity, u ? "fptoui" : "fptosi",
                    is128 ? "v4i32" : "v2i32", is128 ? "v4f32" : "v2f32", vty, v);
            ir_wr_v_from(c, rd, is128, ity, r);
            return true;
        }
        if (sz == 2 && u == 1 && opc == 29) {
            const char *vty = is128 ? "<4 x float>" : "<2 x float>";
            ir_use_intr(c, is128 ? INTR_FRSQRTE_V4F32 : INTR_FRSQRTE_V2F32);
            uint32_t v = ir_rd_v_as(c, rn, is128, vty), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = call %s @llvm.aarch64.neon.frsqrte.%s(%s %%t%u)\n", r, vty, is128 ? "v4f32" : "v2f32",
                    vty, v);
            ir_wr_v_from(c, rd, is128, vty, r);
            return true;
        }
    }

    return false;
}
