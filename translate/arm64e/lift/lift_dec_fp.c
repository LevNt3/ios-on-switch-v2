// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <inttypes.h>
#include <string.h>

static uint32_t rd_fp_compute(struct lift_ctx *c, uint32_t ftype, uint32_t r)
{
    if (ftype == 3) {
        return ir_rd_h_f32(c, r);
    }
    if (ftype == 0) {
        return ir_rd_s(c, r);
    }
    return ir_rd_d(c, r);
}

static void wr_fp_compute(struct lift_ctx *c, uint32_t ftype, uint32_t r, uint32_t val)
{
    if (ftype == 3) {
        ir_wr_h_from_f32(c, r, val);
    } else if (ftype == 0) {
        ir_wr_s(c, r, val);
    } else {
        ir_wr_d(c, r, val);
    }
}

static bool lift_fp_imm(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xFF201FE0u) != 0x1E201000u) {
        return false;
    }
    uint32_t ftype = (w >> 22) & 3u;
    uint32_t imm8 = (w >> 13) & 0xFFu;
    uint32_t rd = w & 31u;
    if (ftype == 3) {
        uint16_t bits = ir_decode_fp8_to_f16(imm8);
        uint32_t t = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i16 0, %u\n", t, (unsigned)bits);
        ir_wr_h_i16(c, rd, t);
        return true;
    }
    if (ftype == 0) {
        uint32_t bits = ir_decode_fp8_to_f32(imm8);
        uint32_t bi = ir_tmp(c), bf = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i32 0, %u\n", bi, bits);
        ir_emit(c, "  %%t%u = bitcast i32 %%t%u to float\n", bf, bi);
        ir_wr_s(c, rd, bf);
        return true;
    }
    if (ftype == 1) {
        uint64_t bits = ir_decode_fp8_to_f64(imm8);
        uint32_t bi = ir_tmp(c), bd = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 0, %" PRIu64 "\n", bi, bits);
        ir_emit(c, "  %%t%u = bitcast i64 %%t%u to double\n", bd, bi);
        ir_wr_d(c, rd, bd);
        return true;
    }
    return false;
}

static bool lift_fp_int_conv(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0x7F20FC00u) != 0x1E200000u) {
        return false;
    }
    bool is64 = (w >> 31) != 0;
    uint32_t ftype = (w >> 22) & 3u;
    uint32_t rmode = (w >> 19) & 3u;
    uint32_t opc = (w >> 16) & 7u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rd = w & 31u;

    if (rmode == 0 && opc == 6) {
        if (ftype == 3) {
            uint32_t h16 = ir_rd_h_i16(c, rn), z = ir_tmp(c);
            ir_emit(c, "  %%t%u = zext i16 %%t%u to %s\n", z, h16, is64 ? "i64" : "i32");
            ir_wr_gpr(c, is64, rd, z);
            return true;
        }
        if ((ftype == 0 && !is64) || (ftype == 1 && is64)) {
            const char *vty = is64 ? "<2 x i64>" : "<4 x i32>";
            uint32_t v = ir_rd_v_as(c, rn, true, vty), bi = ir_tmp(c);
            ir_emit(c, "  %%t%u = extractelement %s %%t%u, i32 0\n", bi, vty, v);
            ir_wr_gpr(c, is64, rd, bi);
            return true;
        }
        return false;
    }
    if (rmode == 0 && opc == 7) {
        if (ftype == 3) {
            uint32_t g = ir_rd_gpr(c, is64, rn), tr = ir_tmp(c);
            ir_emit(c, "  %%t%u = trunc %s %%t%u to i16\n", tr, is64 ? "i64" : "i32", g);
            ir_wr_h_i16(c, rd, tr);
            return true;
        }
        if ((ftype == 0 && !is64) || (ftype == 1 && is64)) {
            uint32_t g = ir_rd_gpr(c, is64, rn), bf = ir_tmp(c);
            ir_emit(c, "  %%t%u = bitcast %s %%t%u to %s\n", bf, is64 ? "i64" : "i32", g, is64 ? "double" : "float");
            wr_fp_compute(c, ftype, rd, bf);
            return true;
        }
        return false;
    }
    if (rmode == 0 && (opc == 2 || opc == 3)) {
        if (ftype == 2) {
            return false;
        }
        uint32_t g = ir_rd_gpr(c, is64, rn), cv = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u to %s\n", cv, (opc == 2) ? "sitofp" : "uitofp", is64 ? "i64" : "i32", g,
                (ftype == 1) ? "double" : "float");
        wr_fp_compute(c, ftype, rd, cv);
        return true;
    }
    if (rmode == 3 && (opc == 0 || opc == 1)) {
        if (ftype == 2) {
            return false;
        }
        bool is_d = (ftype == 1);

        static const enum lift_intr kSatId[2][2][2] = {
            {{INTR_FPTOSI_SAT_I32_F32, INTR_FPTOSI_SAT_I32_F64}, {INTR_FPTOSI_SAT_I64_F32, INTR_FPTOSI_SAT_I64_F64}},
            {{INTR_FPTOUI_SAT_I32_F32, INTR_FPTOUI_SAT_I32_F64}, {INTR_FPTOUI_SAT_I64_F32, INTR_FPTOUI_SAT_I64_F64}},
        };

        ir_use_intr(c, kSatId[opc][is64][is_d]);
        uint32_t fv = rd_fp_compute(c, ftype, rn), r = ir_tmp(c);
        const char *ity = is64 ? "i64" : "i32";
        ir_emit(c, "  %%t%u = call %s @llvm.%s.sat.%s.%s(%s %%t%u)\n", r, ity, opc ? "fptoui" : "fptosi", ity,
                is_d ? "f64" : "f32", is_d ? "double" : "float", fv);
        ir_wr_gpr(c, is64, rd, r);
        return true;
    }
    return false;
}

static bool lift_fp_1src(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xFF207C00u) != 0x1E204000u) {
        return false;
    }
    uint32_t ftype = (w >> 22) & 3u;
    uint32_t opc = (w >> 15) & 0x3Fu;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rd = w & 31u;
    if (ftype == 2) {
        return false;
    }

    if (opc == 0) {
        if (ftype == 3) {
            ir_wr_h_i16(c, rd, ir_rd_h_i16(c, rn));
        } else if (ftype == 0) {
            ir_wr_s(c, rd, ir_rd_s(c, rn));
        } else {
            ir_wr_d(c, rd, ir_rd_d(c, rn));
        }
        return true;
    }
    if (opc == 1) {
        if (ftype == 3) {
            uint32_t h16 = ir_rd_h_i16(c, rn), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = and i16 %%t%u, 32767\n", r, h16);
            ir_wr_h_i16(c, rd, r);
        } else {
            bool is_d = (ftype == 1);
            ir_use_intr(c, is_d ? INTR_FABS_F64 : INTR_FABS_F32);
            uint32_t a = is_d ? ir_rd_d(c, rn) : ir_rd_s(c, rn), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = call %s @llvm.fabs.%s(%s %%t%u)\n", r, is_d ? "double" : "float",
                    is_d ? "f64" : "f32", is_d ? "double" : "float", a);
            if (is_d) {
                ir_wr_d(c, rd, r);
            } else {
                ir_wr_s(c, rd, r);
            }
        }
        return true;
    }
    if (opc == 2) {
        if (ftype == 3) {
            uint32_t h16 = ir_rd_h_i16(c, rn), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor i16 %%t%u, -32768\n", r, h16);
            ir_wr_h_i16(c, rd, r);
        } else {
            bool is_d = (ftype == 1);
            uint32_t a = is_d ? ir_rd_d(c, rn) : ir_rd_s(c, rn), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = fneg %s %%t%u\n", r, is_d ? "double" : "float", a);
            if (is_d) {
                ir_wr_d(c, rd, r);
            } else {
                ir_wr_s(c, rd, r);
            }
        }
        return true;
    }
    if (opc == 3) {
        bool is_d = (ftype == 1);
        ir_use_intr(c, is_d ? INTR_SQRT_F64 : INTR_SQRT_F32);
        uint32_t a = rd_fp_compute(c, ftype, rn), r = ir_tmp(c);
        ir_emit(c, "  %%t%u = call %s @llvm.sqrt.%s(%s %%t%u)\n", r, is_d ? "double" : "float", is_d ? "f64" : "f32",
                is_d ? "double" : "float", a);
        wr_fp_compute(c, ftype, rd, r);
        return true;
    }
    if (opc == 4 || opc == 5 || opc == 7) {
        uint32_t dst_ft = (opc == 4) ? 0u : (opc == 5) ? 1u : 3u;
        if (dst_ft == ftype) {
            return false;
        }
        if (ftype == 3 && dst_ft == 0) {
            ir_wr_s(c, rd, ir_rd_h_f32(c, rn));
        } else if (ftype == 3 && dst_ft == 1) {
            uint32_t f = ir_rd_h_f32(c, rn), d = ir_tmp(c);
            ir_emit(c, "  %%t%u = fpext float %%t%u to double\n", d, f);
            ir_wr_d(c, rd, d);
        } else if (ftype == 0 && dst_ft == 3) {
            ir_wr_h_from_f32(c, rd, ir_rd_s(c, rn));
        } else if (ftype == 0 && dst_ft == 1) {
            uint32_t s = ir_rd_s(c, rn), d = ir_tmp(c);
            ir_emit(c, "  %%t%u = fpext float %%t%u to double\n", d, s);
            ir_wr_d(c, rd, d);
        } else if (ftype == 1 && dst_ft == 0) {
            uint32_t d = ir_rd_d(c, rn), s = ir_tmp(c);
            ir_emit(c, "  %%t%u = fptrunc double %%t%u to float\n", s, d);
            ir_wr_s(c, rd, s);
        } else if (ftype == 1 && dst_ft == 3) {
            ir_wr_h_from_f64(c, rd, ir_rd_d(c, rn));
        }
        return true;
    }
    return false;
}

static bool lift_fp_cmp_csel(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xFF20FC07u) == 0x1E202000u) {
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t rn = (w >> 5) & 31u;
        bool with_zero = ((w >> 3) & 1u) != 0;
        if (ftype == 2) {
            return false;
        }
        const char *fty = (ftype == 1) ? "double" : "float";
        if (ftype == 3 && with_zero && !c->spec->fp16_widen) {
            c->uses_flags = true;
            uint32_t h16 = ir_rd_h_i16(c, rn);
            uint32_t abs16 = ir_tmp(c), zf = ir_tmp(c);
            ir_emit(c, "  %%t%u = and i16 %%t%u, 32767\n", abs16, h16);
            ir_emit(c, "  %%t%u = icmp eq i16 %%t%u, 0\n", zf, abs16);
            uint32_t f = ir_rd_h_f32(c, rn), fz = ir_tmp(c);
            ir_emit(c, "  %%t%u = fadd float 0.0, 0.0\n", fz);
            uint32_t nf = ir_tmp(c), cf = ir_tmp(c), vf = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp olt float %%t%u, %%t%u\n", nf, f, fz);
            ir_emit(c, "  %%t%u = fcmp uge float %%t%u, %%t%u\n", cf, f, fz);
            ir_emit(c, "  %%t%u = fcmp uno float %%t%u, %%t%u\n", vf, f, fz);
            ir_emit(c, "  store i1 %%t%u, ptr %%nf\n  store i1 %%t%u, ptr %%zf\n", nf, zf);
            ir_emit(c, "  store i1 %%t%u, ptr %%cf\n  store i1 %%t%u, ptr %%vf\n", cf, vf);
            c->flag_src = FLAG_SRC_FP_CMP;
            c->flag_fp_zero_h = true;
            c->flag_h16 = h16;
            c->flag_a = f;
            c->flag_b = fz;
            c->flag_fty = "float";
            return true;
        }
        uint32_t a = rd_fp_compute(c, ftype, rn);
        uint32_t b;
        if (with_zero) {
            b = ir_tmp(c);
            ir_emit(c, "  %%t%u = fadd %s 0.0, 0.0\n", b, fty);
        } else {
            b = rd_fp_compute(c, ftype, rm);
        }
        ir_set_flags_fcmp(c, fty, a, b);
        return true;
    }

    if ((w & 0xFF200C00u) == 0x1E200C00u) {
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t cond = (w >> 12) & 0xFu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (ftype == 2) {
            return false;
        }
        uint32_t cc = ir_eval_cond(c, cond);
        if (ftype == 3) {
            if (c->spec->fp16_widen && (c->wide_f32[rn] || c->wide_f32[rm])) {
                uint32_t a = ir_rd_h_f32(c, rn), b = ir_rd_h_f32(c, rm), r = ir_tmp(c);
                ir_emit(c, "  %%t%u = select i1 %%t%u, float %%t%u, float %%t%u\n", r, cc, a, b);
                ir_wr_h_from_f32(c, rd, r);
            } else {
                uint32_t a16 = ir_rd_h_i16(c, rn), b16 = ir_rd_h_i16(c, rm);
                uint32_t ah = ir_tmp(c), bh = ir_tmp(c), rh = ir_tmp(c), r16 = ir_tmp(c);
                ir_emit(c, "  %%t%u = bitcast i16 %%t%u to half\n", ah, a16);
                ir_emit(c, "  %%t%u = bitcast i16 %%t%u to half\n", bh, b16);
                ir_emit(c, "  %%t%u = select i1 %%t%u, half %%t%u, half %%t%u\n", rh, cc, ah, bh);
                ir_emit(c, "  %%t%u = bitcast half %%t%u to i16\n", r16, rh);
                ir_wr_h_i16(c, rd, r16);
            }
        } else if (ftype == 0) {
            uint32_t a = ir_rd_s(c, rn), b = ir_rd_s(c, rm), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = select i1 %%t%u, float %%t%u, float %%t%u\n", r, cc, a, b);
            ir_wr_s(c, rd, r);
        } else {
            uint32_t a = ir_rd_v8b(c, rn), b = ir_rd_v8b(c, rm), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = select i1 %%t%u, <8 x i8> %%t%u, <8 x i8> %%t%u\n", r, cc, a, b);
            ir_wr_v8b(c, rd, r);
        }
        return true;
    }
    return false;
}

static bool lift_fp_2src_3src(struct lift_ctx *c, uint32_t w)
{
    if ((w & 0xFF200C00u) == 0x1E200800u) {
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t opc = (w >> 12) & 0xFu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (ftype == 2 || opc > 8) {
            return false;
        }
        bool is_d = (ftype == 1);
        const char *fty = is_d ? "double" : "float";
        const char *sfx = is_d ? "f64" : "f32";
        uint32_t a = rd_fp_compute(c, ftype, rn);
        uint32_t b = rd_fp_compute(c, ftype, rm);
        uint32_t r = ir_tmp(c);
        if (opc <= 3) {
            static const char *const kBin[4] = {"fmul", "fdiv", "fadd", "fsub"};
            ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", r, kBin[opc], fty, a, b);
        } else if (opc <= 7) {
            static const char *const kIntr[4] = {"maximum", "minimum", "maxnum", "minnum"};

            static const enum lift_intr kId[4][2] = {
                {INTR_MAXIMUM_F32, INTR_MAXIMUM_F64},
                {INTR_MINIMUM_F32, INTR_MINIMUM_F64},
                {INTR_MAXNUM_F32, INTR_MAXNUM_F64},
                {INTR_MINNUM_F32, INTR_MINNUM_F64},
            };

            ir_use_intr(c, kId[opc - 4][is_d]);
            ir_emit(c, "  %%t%u = call %s @llvm.%s.%s(%s %%t%u, %s %%t%u)\n", r, fty, kIntr[opc - 4], sfx, fty, a, fty,
                    b);
        } else {
            uint32_t m = ir_tmp(c);
            ir_emit(c, "  %%t%u = fmul %s %%t%u, %%t%u\n", m, fty, a, b);
            ir_emit(c, "  %%t%u = fneg %s %%t%u\n", r, fty, m);
        }
        wr_fp_compute(c, ftype, rd, r);
        return true;
    }

    if ((w & 0xFF000000u) == 0x1F000000u) {
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t o1 = (w >> 21) & 1u;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t o0 = (w >> 15) & 1u;
        uint32_t ra = (w >> 10) & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        if (ftype == 2) {
            return false;
        }
        bool exact_h = (ftype == 3 && !c->spec->fp16_widen);
        bool is_d = (ftype == 1 || exact_h);
        const char *fty = is_d ? "double" : "float";
        ir_use_intr(c, is_d ? INTR_FMA_F64 : INTR_FMA_F32);
        uint32_t an, am, aa;
        if (exact_h) {
            uint32_t regs[3] = {rn, rm, ra}, out[3];
            for (int k = 0; k < 3; k++) {
                uint32_t h16 = ir_rd_h_i16(c, regs[k]), h = ir_tmp(c);
                out[k] = ir_tmp(c);
                ir_emit(c, "  %%t%u = bitcast i16 %%t%u to half\n", h, h16);
                ir_emit(c, "  %%t%u = fpext half %%t%u to double\n", out[k], h);
            }
            an = out[0];
            am = out[1];
            aa = out[2];
        } else {
            an = rd_fp_compute(c, ftype, rn);
            am = rd_fp_compute(c, ftype, rm);
            aa = rd_fp_compute(c, ftype, ra);
        }
        if (o1 ^ o0) {
            uint32_t neg = ir_tmp(c);
            ir_emit(c, "  %%t%u = fneg %s %%t%u\n", neg, fty, an);
            an = neg;
        }
        if (o1) {
            uint32_t neg = ir_tmp(c);
            ir_emit(c, "  %%t%u = fneg %s %%t%u\n", neg, fty, aa);
            aa = neg;
        }
        uint32_t r = ir_tmp(c);
        ir_emit(c, "  %%t%u = call %s @llvm.fma.%s(%s %%t%u, %s %%t%u, %s %%t%u)\n", r, fty, is_d ? "f64" : "f32", fty,
                an, fty, am, fty, aa);
        if (exact_h) {
            ir_wr_h_from_f64(c, rd, r);
        } else {
            wr_fp_compute(c, ftype, rd, r);
        }
        return true;
    }
    return false;
}

bool lift_decode_fp(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    (void)idx;
    return lift_fp_imm(c, w) || lift_fp_int_conv(c, w) || lift_fp_1src(c, w) || lift_fp_cmp_csel(c, w) ||
           lift_fp_2src_3src(c, w);
}
