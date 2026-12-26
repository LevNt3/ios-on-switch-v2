// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <inttypes.h>
#include <string.h>

static uint64_t rep32(uint32_t v)
{
    return ((uint64_t)v << 32) | v;
}

static uint64_t rep16(uint16_t v)
{
    return (uint64_t)v * 0x0001000100010001ull;
}

static bool lift_simd_mod_imm(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x9FF80C00u) != 0x0F000400u) {
        return false;
    }
    bool is128 = ((w >> 30) & 1u) != 0;
    uint32_t op = (w >> 29) & 1u;
    uint32_t cmode = (w >> 12) & 0xFu;
    uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
    uint32_t rd = w & 31u;

    uint64_t val64 = 0;
    bool is_orr = false;
    bool is_bic = false;

    if ((cmode & 8u) == 0) {
        uint32_t v32 = imm8 << (((cmode >> 1) & 3u) * 8u);
        if (cmode & 1u) {
            is_orr = (op == 0);
            is_bic = (op == 1);
        } else if (op == 1) {
            v32 = ~v32;
        }
        val64 = rep32(v32);
    } else if (cmode <= 11u) {
        uint16_t v16 = (uint16_t)(imm8 << ((cmode & 2u) ? 8u : 0u));
        if (cmode & 1u) {
            is_orr = (op == 0);
            is_bic = (op == 1);
        } else if (op == 1) {
            v16 = (uint16_t)~v16;
        }
        val64 = rep16(v16);
    } else if (op == 0) {
        if (cmode == 12 || cmode == 13) {
            val64 = rep32((cmode == 12) ? ((imm8 << 8) | 0xFFu) : ((imm8 << 16) | 0xFFFFu));
        } else if (cmode == 14) {
            val64 = (uint64_t)imm8 * 0x0101010101010101ull;
        } else {
            val64 = rep32(ir_decode_fp8_to_f32(imm8));
        }
    } else if (cmode == 14) {
        for (unsigned b = 0; b < 8; b++) {
            if ((imm8 >> b) & 1u) {
                val64 |= 0xFFull << (b * 8u);
            }
        }
    } else if (cmode == 15 && is128) {
        val64 = ir_decode_fp8_to_f64(imm8);
    } else {
        return false;
    }

    const char *ty = is128 ? "<2 x i64>" : "i64";
    uint32_t s = ir_tmp(c);
    ir_emit(c, "  %%t%u = add i64 0, %" PRIu64 "\n", s, val64);
    uint32_t v = s;
    if (is128) {
        uint32_t v0 = ir_tmp(c);
        v = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertelement <2 x i64> zeroinitializer, i64 %%t%u, i32 0\n", v0, s);
        ir_emit(c, "  %%t%u = insertelement <2 x i64> %%t%u, i64 %%t%u, i32 1\n", v, v0, s);
    }
    if (is_orr || is_bic) {
        uint32_t old = ir_rd_v_as(c, rd, is128, ty);
        if (is_bic) {
            uint32_t inv = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor %s %%t%u, %s\n", inv, ty, v, is128 ? "<i64 -1, i64 -1>" : "-1");
            v = inv;
        }
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, is_orr ? "or" : "and", ty, old, v);
        v = res;
    }
    ir_wr_v_from(c, rd, is128, ty, v);
    return true;
}

static uint32_t rd_wide_f32_lane(struct lift_ctx *c, uint32_t rn, uint32_t lane)
{
    if (lane == 0 && c->wide_f32[rn]) {
        return c->wide_f32[rn];
    }
    uint32_t sw = ir_rd_v4h_v4f32(c, rn), sf = ir_tmp(c);
    ir_emit(c, "  %%t%u = extractelement <4 x float> %%t%u, i32 %u\n", sf, sw, lane);
    return sf;
}

static uint32_t rd_gpr_elem(struct lift_ctx *c, uint32_t rn, unsigned tz, const char *ety)
{
    if (tz == 3) {
        return ir_rd_x(c, rn);
    }
    uint32_t g = ir_rd_w(c, rn);
    if (tz == 2) {
        return g;
    }
    uint32_t elem = ir_tmp(c);
    ir_emit(c, "  %%t%u = trunc i32 %%t%u to %s\n", elem, g, ety);
    return elem;
}

static void wr_splat_elem(struct lift_ctx *c, uint32_t rd, bool is128, unsigned tz, const char *ety, const char *vty128,
                          const char *vty64, uint32_t elem)
{
    uint32_t lanes = (is128 ? 16u : 8u) >> tz;
    if (lanes == 1) {
        ir_wr_v_from(c, rd, false, "i64", elem);
        return;
    }
    const char *dty = is128 ? vty128 : vty64;
    ir_wr_v_from(c, rd, is128, dty, ir_splat_elem(c, dty, ety, lanes, elem));
}

static bool lift_simd_copy(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x8FE08400u) != 0x0E000400u) {
        return false;
    }
    bool is_scalar = ((w >> 28) & 1u) != 0;
    bool is128 = ((w >> 30) & 1u) != 0;
    uint32_t op = (w >> 29) & 1u;
    uint32_t imm5 = (w >> 16) & 0x1Fu;
    uint32_t imm4 = (w >> 11) & 0xFu;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rd = w & 31u;
    if (imm5 == 0) {
        return false;
    }
    unsigned tz = (unsigned)__builtin_ctz(imm5);
    if (tz > 3u) {
        return false;
    }
    uint32_t idx = imm5 >> (tz + 1u);
    static const char *const kEty[4] = {"i8", "i16", "i32", "i64"};
    static const char *const kVty128[4] = {"<16 x i8>", "<8 x i16>", "<4 x i32>", "<2 x i64>"};
    static const char *const kVty64[4] = {"<8 x i8>", "<4 x i16>", "<2 x i32>", "i64"};
    const char *ety = kEty[tz];
    const char *vty128 = kVty128[tz];

    if (is_scalar) {
        if (!is128 || op != 0 || imm4 != 0) {
            return false;
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128);
        uint32_t elem = ir_tmp(c), ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        ir_emit(c, "  %%t%u = insertelement %s zeroinitializer, %s %%t%u, i32 0\n", ins, vty128, ety, elem);
        ir_wr_v_from(c, rd, true, vty128, ins);
        return true;
    }

    if (op == 1 && is128) {
        uint32_t src_idx = imm4 >> tz;
        uint32_t new_w4 = 0;
        if (c->spec->fp16_widen && tz == 1 && idx < 4 && src_idx < 4 &&
            (c->wide_f32[rn] || c->wide_v4f32[rn] || c->wide_f32[rd] || c->wide_v4f32[rd])) {
            uint32_t dw = c->wide_v4f32[rd];
            if (!dw) {
                if (c->wide_f32[rd]) {
                    dw = ir_tmp(c);
                    ir_emit(c, "  %%t%u = insertelement <4 x float> zeroinitializer, float %%t%u, i32 0\n", dw,
                            c->wide_f32[rd]);
                } else {
                    dw = ir_rd_v4h_v4f32(c, rd);
                }
            }
            uint32_t sf = rd_wide_f32_lane(c, rn, src_idx);
            new_w4 = ir_tmp(c);
            ir_emit(c, "  %%t%u = insertelement <4 x float> %%t%u, float %%t%u, i32 %u\n", new_w4, dw, sf, idx);
        } else if (c->spec->fp16_widen && tz == 2 && idx < 2 && src_idx < 2 && c->wide_v4f32[rd]) {
            uint32_t dw = c->wide_v4f32[rd], sw = ir_rd_v4h_v4f32(c, rn);
            new_w4 = ir_tmp(c);
            uint32_t s0 = src_idx * 2u;
            if (idx == 1) {
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> %%t%u, "
                        "<4 x i32> <i32 0, i32 1, i32 %u, i32 %u>\n",
                        new_w4, dw, sw, 4u + s0, 5u + s0);
            } else {
                ir_emit(c,
                        "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> %%t%u, "
                        "<4 x i32> <i32 %u, i32 %u, i32 6, i32 7>\n",
                        new_w4, sw, dw, s0, s0 + 1u);
            }
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128), dst = ir_rd_v_as(c, rd, true, vty128);
        uint32_t elem = ir_tmp(c), ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, src_idx);
        ir_emit(c, "  %%t%u = insertelement %s %%t%u, %s %%t%u, i32 %u\n", ins, vty128, dst, ety, elem, idx);
        ir_wr_v_from(c, rd, true, vty128, ins);
        if (new_w4) {
            c->wide_v4f32[rd] = new_w4;
        }
        return true;
    }

    if (op == 0 && imm4 == 0) {
        uint32_t new_w4 = 0;
        if (c->spec->fp16_widen && !is128 && tz == 1 && idx < 4 && (c->wide_f32[rn] || c->wide_v4f32[rn])) {
            new_w4 = ir_splat_elem(c, "<4 x float>", "float", 4, rd_wide_f32_lane(c, rn, idx));
        }
        uint32_t src = ir_rd_v_as(c, rn, true, vty128), elem = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        wr_splat_elem(c, rd, is128, tz, ety, vty128, kVty64[tz], elem);
        if (new_w4) {
            c->wide_v4f32[rd] = new_w4;
        }
        return true;
    }

    if (op == 0 && imm4 == 1) {
        wr_splat_elem(c, rd, is128, tz, ety, vty128, kVty64[tz], rd_gpr_elem(c, rn, tz, ety));
        return true;
    }

    if (op == 0 && imm4 == 3 && is128) {
        uint32_t elem = rd_gpr_elem(c, rn, tz, ety);
        uint32_t dst = ir_rd_v_as(c, rd, true, vty128), ins = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertelement %s %%t%u, %s %%t%u, i32 %u\n", ins, vty128, dst, ety, elem, idx);
        ir_wr_v_from(c, rd, true, vty128, ins);
        return true;
    }

    if (op == 0 && (imm4 == 5 || imm4 == 7)) {
        uint32_t src = ir_rd_v_as(c, rn, true, vty128), elem = ir_tmp(c);
        ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 %u\n", elem, vty128, src, idx);
        if (imm4 == 7) {
            if ((is128 && tz == 3) || tz == 2) {
                ir_wr_gpr(c, is128 && tz == 3, rd, elem);
            } else {
                uint32_t z = ir_tmp(c);
                ir_emit(c, "  %%t%u = zext %s %%t%u to i32\n", z, ety, elem);
                ir_wr_w(c, rd, z);
            }
        } else {
            uint32_t s = ir_tmp(c);
            ir_emit(c, "  %%t%u = sext %s %%t%u to %s\n", s, ety, elem, is128 ? "i64" : "i32");
            ir_wr_gpr(c, is128, rd, s);
        }
        return true;
    }

    return false;
}

bool lift_decode_simd(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    (void)idx;
    return lift_simd_mod_imm(c, w) || lift_simd_copy(c, w) || lift_decode_simd_int(c, w) || lift_decode_simd_fp(c, w);
}
