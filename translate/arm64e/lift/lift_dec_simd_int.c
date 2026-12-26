// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <string.h>

static const char *const kV128[4] = {"<16 x i8>", "<8 x i16>", "<4 x i32>", "<2 x i64>"};
static const char *const kV64[4] = {"<8 x i8>", "<4 x i16>", "<2 x i32>", ""};
static const char *const kEty[4] = {"i8", "i16", "i32", "i64"};

static uint32_t emit_shuffle_stride(struct lift_ctx *c, const char *ty, uint32_t a, uint32_t b, uint32_t n,
                                    uint32_t start, uint32_t stride)
{
    uint32_t r = ir_tmp(c);
    if (b) {
        ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s %%t%u, <%u x i32> <", r, ty, a, ty, b, n);
    } else {
        ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <%u x i32> <", r, ty, a, ty, n);
    }
    for (uint32_t i = 0; i < n; i++) {
        ir_emit(c, "%si32 %u", i ? ", " : "", start + i * stride);
    }
    ir_emit(c, ">\n");
    return r;
}

static uint32_t emit_splat_u32(struct lift_ctx *c, const char *ty, const char *ety, uint32_t n, uint32_t imm)
{
    uint32_t ins = ir_tmp(c), splat = ir_tmp(c);
    ir_emit(c, "  %%t%u = insertelement %s poison, %s %u, i32 0\n", ins, ty, ety, imm);
    ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <%u x i32> zeroinitializer\n", splat, ty, ins, ty, n);
    return splat;
}

bool lift_decode_simd_int(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xBFE08400u) == 0x2E000000u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t imm4 = (w >> 11) & 0xFu;
        if (!is128 && imm4 >= 8u) {
            return false;
        }
        const char *ty = is128 ? "<16 x i8>" : "<8 x i8>";
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty);
        uint32_t b = ir_rd_v_as(c, (w >> 16) & 31u, is128, ty);
        uint32_t res = emit_shuffle_stride(c, ty, a, b, is128 ? 16u : 8u, imm4, 1u);
        ir_wr_v_from(c, w & 31u, is128, ty, res);
        return true;
    }

    if ((w & 0xBF208C00u) == 0x0E000800u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t sz = (w >> 22) & 3u;
        uint32_t opc = (w >> 12) & 7u;
        if (opc == 0 || opc == 4 || (sz == 3 && !is128)) {
            return false;
        }
        const char *ty = is128 ? kV128[sz] : kV64[sz];
        uint32_t n = (is128 ? 16u : 8u) >> sz;
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty);
        uint32_t b = ir_rd_v_as(c, (w >> 16) & 31u, is128, ty);
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s %%t%u, <%u x i32> <", res, ty, a, ty, b, n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t lane = (opc == 1)   ? (i * 2u)
                            : (opc == 5) ? (i * 2u + 1u)
                            : (opc == 3) ? ((i & 1u) ? (n + i / 2u) : (i / 2u))
                            : (opc == 7) ? ((i & 1u) ? (n + n / 2u + i / 2u) : (n / 2u + i / 2u))
                            : (opc == 2) ? ((i & 1u) ? (n + (i & ~1u)) : i)
                                         : ((i & 1u) ? (n + i) : (i + 1u));
            ir_emit(c, "%si32 %u", i ? ", " : "", lane);
        }
        ir_emit(c, ">\n");
        ir_wr_v_from(c, w & 31u, is128, ty, res);
        return true;
    }

    if ((w & 0x9F20FC00u) == 0x0E201C00u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t u = (w >> 29) & 1u;
        uint32_t sz = (w >> 22) & 3u;
        uint32_t rd = w & 31u;
        const char *ty = is128 ? "<2 x i64>" : "i64";
        const char *all1 = is128 ? "<i64 -1, i64 -1>" : "-1";
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty);
        uint32_t b = ir_rd_v_as(c, (w >> 16) & 31u, is128, ty);
        uint32_t res = ir_tmp(c);
        if (u == 0) {
            if (sz & 1u) {
                uint32_t nb = ir_tmp(c);
                ir_emit(c, "  %%t%u = xor %s %%t%u, %s\n", nb, ty, b, all1);
                b = nb;
            }
            ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, (sz & 2u) ? "or" : "and", ty, a, b);
        } else if (sz == 0) {
            ir_emit(c, "  %%t%u = xor %s %%t%u, %%t%u\n", res, ty, a, b);
        } else {
            uint32_t d = ir_rd_v_as(c, rd, is128, ty);
            uint32_t sel = (sz == 1) ? d : b;
            uint32_t t_v = (sz == 3) ? d : a;
            uint32_t f_v = (sz == 1) ? b : (sz == 2) ? d : a;
            uint32_t nsel = ir_tmp(c), p1 = ir_tmp(c), p2 = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor %s %%t%u, %s\n", nsel, ty, sel, all1);
            ir_emit(c, "  %%t%u = and %s %%t%u, %%t%u\n", p1, ty, sel, t_v);
            ir_emit(c, "  %%t%u = and %s %%t%u, %%t%u\n", p2, ty, nsel, f_v);
            ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", res, ty, p1, p2);
        }
        ir_wr_v_from(c, rd, is128, ty, res);
        return true;
    }

    if ((w & 0x9F80FC00u) == 0x0F00A400u) {
        bool hi = ((w >> 30) & 1u) != 0;
        bool is_u = ((w >> 29) & 1u) != 0;
        uint32_t immh = (w >> 19) & 0xFu;
        uint32_t immb = (w >> 16) & 7u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        uint32_t esz = 0, sh = 0;
        if (immh == 1) {
            esz = 0;
            sh = immb;
        } else if ((immh & 0xEu) == 2) {
            esz = 1;
            sh = ((immh & 1u) << 3) | immb;
        } else if ((immh & 0xCu) == 4) {
            esz = 2;
            sh = ((immh & 3u) << 3) | immb;
        } else {
            return false;
        }
        uint32_t n = 8u >> esz;
        uint32_t v = hi ? emit_shuffle_stride(c, kV128[esz], ir_rd_v_as(c, rn, true, kV128[esz]), 0, n, n, 1u)
                        : ir_rd_v_as(c, rn, false, kV64[esz]);
        uint32_t ext = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u to %s\n", ext, is_u ? "zext" : "sext", kV64[esz], v, kV128[esz + 1]);
        if (sh != 0) {
            uint32_t s = ir_tmp(c);
            ir_emit(c, "  %%t%u = shl %s %%t%u, <", s, kV128[esz + 1], ext);
            for (uint32_t i = 0; i < n; i++) {
                ir_emit(c, "%s%s %u", i ? ", " : "", kEty[esz + 1], sh);
            }
            ir_emit(c, ">\n");
            ext = s;
        }
        ir_wr_v_from(c, rd, true, kV128[esz + 1], ext);
        return true;
    }

    if ((w & 0xBF3FFC00u) == 0x0E31B800u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        if (((w >> 22) & 3u) != 1) {
            return false;
        }
        ir_use_intr(c, is128 ? INTR_REDUCE_ADD_V8I16 : INTR_REDUCE_ADD_V4I16);
        const char *ty = is128 ? kV128[1] : kV64[1];
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty), r = ir_tmp(c);
        ir_emit(c, "  %%t%u = call i16 @llvm.vector.reduce.add.%s(%s %%t%u)\n", r, is128 ? "v8i16" : "v4i16", ty, a);
        ir_wr_h_i16(c, w & 31u, r);
        return true;
    }

    if ((w & 0xBF3EFC00u) == 0x2E30A800u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t sz = (w >> 22) & 3u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (sz > 2 || (sz == 2 && !is128)) {
            return false;
        }

        static const enum lift_intr kUmaxId[3][2] = {
            {INTR_REDUCE_UMAX_V8I8, INTR_REDUCE_UMAX_V16I8},
            {INTR_REDUCE_UMAX_V4I16, INTR_REDUCE_UMAX_V8I16},
            {INTR_REDUCE_UMAX_V4I32, INTR_REDUCE_UMAX_V4I32},
        };

        static const char *const kUmaxSfx[3][2] = {
            {"v8i8", "v16i8"},
            {"v4i16", "v8i16"},
            {"v4i32", "v4i32"},
        };
        const char *ty = is128 ? kV128[sz] : kV64[sz];
        ir_use_intr(c, kUmaxId[sz][is128]);
        uint32_t a = ir_rd_v_as(c, rn, is128, ty), r = ir_tmp(c);
        ir_emit(c, "  %%t%u = call %s @llvm.vector.reduce.umax.%s(%s %%t%u)\n", r, kEty[sz], kUmaxSfx[sz][is128], ty,
                a);
        if (sz == 0) {
            ir_wr_b(c, rd, r);
        } else if (sz == 1) {
            ir_wr_h_i16(c, rd, r);
        } else {
            uint32_t bf = ir_tmp(c);
            ir_emit(c, "  %%t%u = bitcast i32 %%t%u to float\n", bf, r);
            ir_wr_s(c, rd, bf);
        }
        return true;
    }

    if ((w & 0xBF20FC00u) == 0x2E208C00u || (w & 0xBF20FC00u) == 0x2E20A400u) {
        bool is_umaxp = (w & 0xBF20FC00u) == 0x2E20A400u;
        bool is128 = ((w >> 30) & 1u) != 0;
        uint32_t sz = (w >> 22) & 3u;
        if (sz == 3 && !is128) {
            return false;
        }
        const char *ty = is128 ? kV128[sz] : kV64[sz];
        uint32_t n = (is128 ? 16u : 8u) >> sz;
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty);
        uint32_t b = ir_rd_v_as(c, (w >> 16) & 31u, is128, ty);
        uint32_t r = ir_tmp(c);
        if (!is_umaxp) {
            uint32_t cmp = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp eq %s %%t%u, %%t%u\n", cmp, ty, a, b);
            ir_emit(c, "  %%t%u = sext <%u x i1> %%t%u to %s\n", r, n, cmp, ty);
        } else {
            uint32_t ev = emit_shuffle_stride(c, ty, a, b, n, 0u, 2u);
            uint32_t od = emit_shuffle_stride(c, ty, a, b, n, 1u, 2u);
            uint32_t cmp = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp ugt %s %%t%u, %%t%u\n", cmp, ty, ev, od);
            ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s %%t%u, %s %%t%u\n", r, n, cmp, ty, ev, ty, od);
        }
        ir_wr_v_from(c, w & 31u, is128, ty, r);
        return true;
    }

    if ((w & 0x9F20FC00u) == 0x0E204400u) {
        bool is128 = ((w >> 30) & 1u) != 0;
        bool is_u = ((w >> 29) & 1u) != 0;
        uint32_t sz = (w >> 22) & 3u;
        if (sz == 3 && !is128) {
            return false;
        }
        const char *ty = is128 ? kV128[sz] : kV64[sz];
        const char *ety = kEty[sz];
        uint32_t n = (is128 ? 16u : 8u) >> sz;
        uint32_t bits = 8u << sz;
        uint32_t a = ir_rd_v_as(c, (w >> 5) & 31u, is128, ty);
        uint32_t b = ir_rd_v_as(c, (w >> 16) & 31u, is128, ty);
        uint32_t sh = b;
        if (sz > 0) {
            uint32_t tr = ir_tmp(c);
            sh = ir_tmp(c);
            ir_emit(c, "  %%t%u = trunc %s %%t%u to <%u x i8>\n", tr, ty, b, n);
            ir_emit(c, "  %%t%u = sext <%u x i8> %%t%u to %s\n", sh, n, tr, ty);
        }
        uint32_t is_neg = ir_tmp(c), neg_sh = ir_tmp(c);
        ir_emit(c, "  %%t%u = icmp slt %s %%t%u, zeroinitializer\n", is_neg, ty, sh);
        ir_emit(c, "  %%t%u = sub %s zeroinitializer, %%t%u\n", neg_sh, ty, sh);
        uint32_t limv = emit_splat_u32(c, ty, ety, n, bits);
        uint32_t l_oob = ir_tmp(c), r_oob = ir_tmp(c), l_amt = ir_tmp(c), r_amt = ir_tmp(c);
        ir_emit(c, "  %%t%u = icmp uge %s %%t%u, %%t%u\n", l_oob, ty, sh, limv);
        ir_emit(c, "  %%t%u = icmp uge %s %%t%u, %%t%u\n", r_oob, ty, neg_sh, limv);
        ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s zeroinitializer, %s %%t%u\n", l_amt, n, l_oob, ty, ty, sh);
        ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s zeroinitializer, %s %%t%u\n", r_amt, n, r_oob, ty, ty, neg_sh);
        uint32_t lv_raw = ir_tmp(c), lv = ir_tmp(c), rv_raw = ir_tmp(c), rv = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = shl %s %%t%u, %%t%u\n", lv_raw, ty, a, l_amt);
        ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s zeroinitializer, %s %%t%u\n", lv, n, l_oob, ty, ty, lv_raw);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", rv_raw, is_u ? "lshr" : "ashr", ty, a, r_amt);
        if (is_u) {
            ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s zeroinitializer, %s %%t%u\n", rv, n, r_oob, ty, ty,
                    rv_raw);
        } else {
            uint32_t m1v = emit_splat_u32(c, ty, ety, n, bits - 1u), sf = ir_tmp(c);
            ir_emit(c, "  %%t%u = ashr %s %%t%u, %%t%u\n", sf, ty, a, m1v);
            ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s %%t%u, %s %%t%u\n", rv, n, r_oob, ty, sf, ty, rv_raw);
        }
        ir_emit(c, "  %%t%u = select <%u x i1> %%t%u, %s %%t%u, %s %%t%u\n", res, n, is_neg, ty, rv, ty, lv);
        ir_wr_v_from(c, w & 31u, is128, ty, res);
        return true;
    }

    if ((w & 0xBFBF0000u) == 0x0D000000u) {
        bool q = ((w >> 30) & 1u) != 0;
        bool is_load = ((w >> 22) & 1u) != 0;
        uint32_t opc = (w >> 13) & 7u;
        uint32_t sbit = (w >> 12) & 1u;
        uint32_t sz = (w >> 10) & 3u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rt = w & 31u;
        uint32_t esz = 0, idx = 0;
        if (opc == 0) {
            esz = 0;
            idx = (q ? 8u : 0u) | (sbit << 2) | sz;
        } else if (opc == 2 && (sz & 1u) == 0) {
            esz = 1;
            idx = (q ? 4u : 0u) | (sbit << 1) | (sz >> 1);
        } else if (opc == 4 && sz == 0) {
            esz = 2;
            idx = (q ? 2u : 0u) | sbit;
        } else if (opc == 4 && sz == 1 && sbit == 0) {
            esz = 3;
            idx = q ? 1u : 0u;
        } else {
            return false;
        }
        uint32_t ptr = ir_addr(c, rn, 0, 0, false);
        if (is_load) {
            uint32_t val = ir_tmp(c), dst = ir_rd_v_as(c, rt, true, kV128[esz]), ins = ir_tmp(c);
            ir_emit(c, "  %%t%u = load %s, ptr %%t%u, align 1\n", val, kEty[esz], ptr);
            ir_emit(c, "  %%t%u = insertelement %s %%t%u, %s %%t%u, i32 %u\n", ins, kV128[esz], dst, kEty[esz], val,
                    idx);
            ir_wr_v_from(c, rt, true, kV128[esz], ins);
        } else {
            uint32_t src = ir_rd_v_as(c, rt, true, kV128[esz]), val = ir_tmp(c);
            ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", val, kV128[esz], src, idx);
            ir_emit(c, "  store %s %%t%u, ptr %%t%u, align 1\n", kEty[esz], val, ptr);
        }
        return true;
    }

    return false;
}
