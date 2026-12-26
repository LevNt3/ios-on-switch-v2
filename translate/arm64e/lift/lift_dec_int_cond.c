// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

bool lift_decode_int_cond(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x7FE0F800u) == 0x1AC00800u) {
        bool is64 = (w >> 31) != 0;
        bool is_s = ((w >> 10) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t a = ir_rd_gpr(c, is64, rn), b = ir_rd_gpr(c, is64, rm);
        uint32_t is_z = ir_tmp(c), safe_b = ir_tmp(c), q = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = icmp eq %s %%t%u, 0\n", is_z, ty, b);
        if (is_s) {
            const char *smin = is64 ? "-9223372036854775808" : "-2147483648";
            uint32_t is_min = ir_tmp(c), is_m1 = ir_tmp(c), ov = ir_tmp(c), bad = ir_tmp(c);
            uint32_t z_or_q = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp eq %s %%t%u, %s\n", is_min, ty, a, smin);
            ir_emit(c, "  %%t%u = icmp eq %s %%t%u, -1\n", is_m1, ty, b);
            ir_emit(c, "  %%t%u = and i1 %%t%u, %%t%u\n", ov, is_min, is_m1);
            ir_emit(c, "  %%t%u = or i1 %%t%u, %%t%u\n", bad, is_z, ov);
            ir_emit(c, "  %%t%u = select i1 %%t%u, %s 1, %s %%t%u\n", safe_b, bad, ty, ty, b);
            ir_emit(c, "  %%t%u = sdiv %s %%t%u, %%t%u\n", q, ty, a, safe_b);
            ir_emit(c, "  %%t%u = select i1 %%t%u, %s 0, %s %%t%u\n", z_or_q, is_z, ty, ty, q);
            ir_emit(c, "  %%t%u = select i1 %%t%u, %s %s, %s %%t%u\n", res, ov, ty, smin, ty, z_or_q);
        } else {
            ir_emit(c, "  %%t%u = select i1 %%t%u, %s 1, %s %%t%u\n", safe_b, is_z, ty, ty, b);
            ir_emit(c, "  %%t%u = udiv %s %%t%u, %%t%u\n", q, ty, a, safe_b);
            ir_emit(c, "  %%t%u = select i1 %%t%u, %s 0, %s %%t%u\n", res, is_z, ty, ty, q);
        }
        ir_wr_gpr(c, is64, rd, res);
        return true;
    }

    if ((w & 0xFF600000u) == 0x9B200000u) {
        bool is_u = ((w >> 23) & 1u) != 0;
        bool is_sub = ((w >> 15) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t ra = (w >> 10) & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        const char *ext = is_u ? "zext" : "sext";
        uint32_t a = ir_rd_w(c, rn), b = ir_rd_w(c, rm), acc = ir_rd_x(c, ra);
        uint32_t ax = ir_tmp(c), bx = ir_tmp(c), p = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s i32 %%t%u to i64\n", ax, ext, a);
        ir_emit(c, "  %%t%u = %s i32 %%t%u to i64\n", bx, ext, b);
        ir_emit(c, "  %%t%u = mul i64 %%t%u, %%t%u\n", p, ax, bx);
        ir_emit(c, "  %%t%u = %s i64 %%t%u, %%t%u\n", res, is_sub ? "sub" : "add", acc, p);
        ir_wr_x(c, rd, res);
        return true;
    }

    if ((w & 0x7FE00000u) == 0x1B000000u) {
        bool is64 = (w >> 31) != 0;
        bool is_sub = ((w >> 15) & 1u) != 0;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u);
        uint32_t b = ir_rd_gpr(c, is64, (w >> 16) & 31u);
        uint32_t acc = ir_rd_gpr(c, is64, (w >> 10) & 31u);
        uint32_t p = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = mul %s %%t%u, %%t%u\n", p, ty, a, b);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, is_sub ? "sub" : "add", ty, acc, p);
        ir_wr_gpr(c, is64, w & 31u, res);
        return true;
    }

    if ((w & 0x1FE00800u) == 0x1A800000u) {
        bool is64 = (w >> 31) != 0;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t cc = ir_eval_cond(c, (w >> 12) & 0xFu);
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u);
        uint32_t b = ir_rd_gpr(c, is64, (w >> 16) & 31u);
        if ((w >> 30) & 1u) {
            uint32_t nb = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor %s %%t%u, -1\n", nb, ty, b);
            b = nb;
        }
        if ((w >> 10) & 1u) {
            uint32_t ib = ir_tmp(c);
            ir_emit(c, "  %%t%u = add %s %%t%u, 1\n", ib, ty, b);
            b = ib;
        }
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = select i1 %%t%u, %s %%t%u, %s %%t%u\n", res, cc, ty, a, ty, b);
        ir_wr_gpr(c, is64, w & 31u, res);
        return true;
    }

    if ((w & 0x3FE00410u) == 0x3A400000u) {
        bool is64 = (w >> 31) != 0;
        bool is_sub = ((w >> 30) & 1u) != 0;
        bool is_imm = ((w >> 11) & 1u) != 0;
        uint32_t nzcv = w & 0xFu;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t cc = ir_eval_cond(c, (w >> 12) & 0xFu);
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u);
        uint32_t b;
        if (is_imm) {
            b = ir_tmp(c);
            ir_emit(c, "  %%t%u = add %s 0, %u\n", b, ty, (w >> 16) & 0x1Fu);
        } else {
            b = ir_rd_gpr(c, is64, (w >> 16) & 31u);
        }
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, is_sub ? "sub" : "add", ty, a, b);
        uint32_t nf0 = ir_tmp(c), zf0 = ir_tmp(c), cf0 = ir_tmp(c), vf0 = ir_tmp(c);
        ir_emit(c, "  %%t%u = icmp slt %s %%t%u, 0\n", nf0, ty, res);
        ir_emit(c, "  %%t%u = icmp eq %s %%t%u, 0\n", zf0, ty, res);
        if (is_sub) {
            ir_use_intr(c, is64 ? INTR_SSUB_OV_I64 : INTR_SSUB_OV_I32);
            uint32_t ov = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp uge %s %%t%u, %%t%u\n", cf0, ty, a, b);
            ir_emit(c, "  %%t%u = call {%s, i1} @llvm.ssub.with.overflow.%s(%s %%t%u, %s %%t%u)\n", ov, ty, ty, ty, a,
                    ty, b);
            ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", vf0, ty, ov);
        } else {
            ir_use_intr(c, is64 ? INTR_UADD_OV_I64 : INTR_UADD_OV_I32);
            ir_use_intr(c, is64 ? INTR_SADD_OV_I64 : INTR_SADD_OV_I32);
            uint32_t uov = ir_tmp(c), sov = ir_tmp(c);
            ir_emit(c, "  %%t%u = call {%s, i1} @llvm.uadd.with.overflow.%s(%s %%t%u, %s %%t%u)\n", uov, ty, ty, ty, a,
                    ty, b);
            ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", cf0, ty, uov);
            ir_emit(c, "  %%t%u = call {%s, i1} @llvm.sadd.with.overflow.%s(%s %%t%u, %s %%t%u)\n", sov, ty, ty, ty, a,
                    ty, b);
            ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", vf0, ty, sov);
        }
        uint32_t nf = ir_tmp(c), zf = ir_tmp(c), cf = ir_tmp(c), vf = ir_tmp(c);
        ir_emit(c, "  %%t%u = select i1 %%t%u, i1 %%t%u, i1 %s\n", nf, cc, nf0, (nzcv & 8u) ? "true" : "false");
        ir_emit(c, "  %%t%u = select i1 %%t%u, i1 %%t%u, i1 %s\n", zf, cc, zf0, (nzcv & 4u) ? "true" : "false");
        ir_emit(c, "  %%t%u = select i1 %%t%u, i1 %%t%u, i1 %s\n", cf, cc, cf0, (nzcv & 2u) ? "true" : "false");
        ir_emit(c, "  %%t%u = select i1 %%t%u, i1 %%t%u, i1 %s\n", vf, cc, vf0, (nzcv & 1u) ? "true" : "false");
        ir_store_nzcv(c, nf, zf, cf, vf);
        c->flag_src = FLAG_SRC_NONE;
        c->flag_fp_zero_h = false;
        return true;
    }

    return false;
}
