// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

void ir_store_nzcv(struct lift_ctx *c, uint32_t nf, uint32_t zf, uint32_t cf, uint32_t vf)
{
    ir_emit(c, "  store i1 %%t%u, ptr %%nf\n  store i1 %%t%u, ptr %%zf\n", nf, zf);
    ir_emit(c, "  store i1 %%t%u, ptr %%cf\n  store i1 %%t%u, ptr %%vf\n", cf, vf);
}

void ir_set_flags_sub(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint32_t res)
{
    c->uses_flags = true;
    c->flag_src = FLAG_SRC_INT_SUB;
    c->flag_is64 = is64;
    c->flag_fp_zero_h = false;
    c->flag_a = a;
    c->flag_b = b;
    const char *ty = is64 ? "i64" : "i32";
    ir_use_intr(c, is64 ? INTR_SSUB_OV_I64 : INTR_SSUB_OV_I32);
    uint32_t nf = ir_tmp(c), zf = ir_tmp(c), cf = ir_tmp(c), ov = ir_tmp(c), vf = ir_tmp(c);
    ir_emit(c, "  %%t%u = icmp slt %s %%t%u, 0\n", nf, ty, res);
    ir_emit(c, "  %%t%u = icmp eq %s %%t%u, 0\n", zf, ty, res);
    ir_emit(c, "  %%t%u = icmp uge %s %%t%u, %%t%u\n", cf, ty, a, b);
    ir_emit(c, "  %%t%u = call {%s, i1} @llvm.ssub.with.overflow.%s(%s %%t%u, %s %%t%u)\n", ov, ty, ty, ty, a, ty, b);
    ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", vf, ty, ov);
    ir_store_nzcv(c, nf, zf, cf, vf);
}

void ir_set_flags_add(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint32_t res)
{
    c->uses_flags = true;
    c->flag_src = FLAG_SRC_NONE;
    c->flag_fp_zero_h = false;
    const char *ty = is64 ? "i64" : "i32";
    ir_use_intr(c, is64 ? INTR_UADD_OV_I64 : INTR_UADD_OV_I32);
    ir_use_intr(c, is64 ? INTR_SADD_OV_I64 : INTR_SADD_OV_I32);
    uint32_t nf = ir_tmp(c), zf = ir_tmp(c), uov = ir_tmp(c), cf = ir_tmp(c), sov = ir_tmp(c), vf = ir_tmp(c);
    ir_emit(c, "  %%t%u = icmp slt %s %%t%u, 0\n", nf, ty, res);
    ir_emit(c, "  %%t%u = icmp eq %s %%t%u, 0\n", zf, ty, res);
    ir_emit(c, "  %%t%u = call {%s, i1} @llvm.uadd.with.overflow.%s(%s %%t%u, %s %%t%u)\n", uov, ty, ty, ty, a, ty, b);
    ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", cf, ty, uov);
    ir_emit(c, "  %%t%u = call {%s, i1} @llvm.sadd.with.overflow.%s(%s %%t%u, %s %%t%u)\n", sov, ty, ty, ty, a, ty, b);
    ir_emit(c, "  %%t%u = extractvalue {%s, i1} %%t%u, 1\n", vf, ty, sov);
    ir_store_nzcv(c, nf, zf, cf, vf);
}

void ir_set_flags_add_imm(struct lift_ctx *c, bool is64, uint32_t a, uint32_t b, uint64_t imm, uint32_t res)
{
    ir_set_flags_add(c, is64, a, b, res);
    if (imm < (is64 ? 0x8000000000000000ull : 0x80000000ull)) {
        c->flag_src = FLAG_SRC_INT_ADD_IMM;
        c->flag_is64 = is64;
        c->flag_a = a;
        c->flag_neg_imm = -(int64_t)imm;
    }
}

uint32_t ir_emit_v4f16_fma_exact(struct lift_ctx *c, uint32_t a, uint32_t b, uint32_t acc, bool is_sub)
{
    ir_use_intr(c, INTR_FMA_V2F64);
    ir_use_intr(c, INTR_FCVTXN_V2F32);
    uint32_t s[2];
    for (uint32_t h = 0; h < 2; h++) {
        uint32_t l0 = h * 2u, l1 = l0 + 1u;
        uint32_t ah = ir_tmp(c), bh = ir_tmp(c), ch = ir_tmp(c);
        uint32_t da = ir_tmp(c), db = ir_tmp(c), dc = ir_tmp(c);
        ir_emit(c, "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <2 x i32> <i32 %u, i32 %u>\n", ah, a,
                l0, l1);
        ir_emit(c, "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <2 x i32> <i32 %u, i32 %u>\n", bh, b,
                l0, l1);
        ir_emit(c, "  %%t%u = shufflevector <4 x float> %%t%u, <4 x float> poison, <2 x i32> <i32 %u, i32 %u>\n", ch,
                acc, l0, l1);
        ir_emit(c, "  %%t%u = fpext <2 x float> %%t%u to <2 x double>\n", da, ah);
        ir_emit(c, "  %%t%u = fpext <2 x float> %%t%u to <2 x double>\n", db, bh);
        ir_emit(c, "  %%t%u = fpext <2 x float> %%t%u to <2 x double>\n", dc, ch);
        if (is_sub) {
            uint32_t na = ir_tmp(c);
            ir_emit(c, "  %%t%u = fneg <2 x double> %%t%u\n", na, da);
            da = na;
        }
        uint32_t r = ir_tmp(c);
        s[h] = ir_tmp(c);
        ir_emit(c,
                "  %%t%u = call <2 x double> @llvm.fma.v2f64(<2 x double> %%t%u, <2 x double> %%t%u, <2 x double> "
                "%%t%u)\n",
                r, da, db, dc);
        ir_emit(c, "  %%t%u = call <2 x float> @llvm.aarch64.neon.fcvtxn.v2f32.v2f64(<2 x double> %%t%u)\n", s[h], r);
    }
    uint32_t out = ir_tmp(c);
    ir_emit(c, "  %%t%u = shufflevector <2 x float> %%t%u, <2 x float> %%t%u, <4 x i32> <i32 0, i32 1, i32 2, i32 3>\n",
            out, s[0], s[1]);
    return out;
}

void ir_set_flags_logic(struct lift_ctx *c, bool is64, uint32_t res)
{
    c->uses_flags = true;
    c->flag_src = FLAG_SRC_NONE;
    c->flag_fp_zero_h = false;
    const char *ty = is64 ? "i64" : "i32";
    uint32_t nf = ir_tmp(c), zf = ir_tmp(c);
    ir_emit(c, "  %%t%u = icmp slt %s %%t%u, 0\n", nf, ty, res);
    ir_emit(c, "  %%t%u = icmp eq %s %%t%u, 0\n", zf, ty, res);
    ir_emit(c, "  store i1 %%t%u, ptr %%nf\n  store i1 %%t%u, ptr %%zf\n", nf, zf);
    ir_emit(c, "  store i1 false, ptr %%cf\n  store i1 false, ptr %%vf\n");
}

void ir_set_flags_fcmp(struct lift_ctx *c, const char *fty, uint32_t a, uint32_t b)
{
    c->uses_flags = true;
    c->flag_src = FLAG_SRC_FP_CMP;
    c->flag_fp_zero_h = false;
    c->flag_a = a;
    c->flag_b = b;
    c->flag_fty = fty;
    uint32_t nf = ir_tmp(c), zf = ir_tmp(c), cf = ir_tmp(c), vf = ir_tmp(c);
    ir_emit(c, "  %%t%u = fcmp olt %s %%t%u, %%t%u\n", nf, fty, a, b);
    ir_emit(c, "  %%t%u = fcmp oeq %s %%t%u, %%t%u\n", zf, fty, a, b);
    ir_emit(c, "  %%t%u = fcmp uge %s %%t%u, %%t%u\n", cf, fty, a, b);
    ir_emit(c, "  %%t%u = fcmp uno %s %%t%u, %%t%u\n", vf, fty, a, b);
    ir_store_nzcv(c, nf, zf, cf, vf);
}

uint32_t ir_eval_cond(struct lift_ctx *c, uint32_t cond)
{
    if (c->flag_src == FLAG_SRC_INT_SUB) {
        static const char *const kIntPred[14] = {
            "eq", "ne", "uge", "ult", NULL, NULL, NULL, NULL, "ugt", "ule", "sge", "slt", "sgt", "sle",
        };
        if (cond < 14 && kIntPred[cond]) {
            uint32_t r = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp %s %s %%t%u, %%t%u\n", r, kIntPred[cond], c->flag_is64 ? "i64" : "i32",
                    c->flag_a, c->flag_b);
            return r;
        }
    } else if (c->flag_src == FLAG_SRC_INT_ADD_IMM) {
        static const char *const kAddPred[14] = {
            "eq", "ne", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, "sge", "slt", "sgt", "sle",
        };
        if (cond < 14 && kAddPred[cond]) {
            uint32_t r = ir_tmp(c);
            ir_emit(c, "  %%t%u = icmp %s %s %%t%u, %lld\n", r, kAddPred[cond], c->flag_is64 ? "i64" : "i32", c->flag_a,
                    (long long)c->flag_neg_imm);
            return r;
        }
    } else if (c->flag_src == FLAG_SRC_FP_CMP) {
        if (c->flag_fp_zero_h && (cond == 0 || cond == 1)) {
            uint32_t ab = ir_tmp(c), r = ir_tmp(c);
            ir_emit(c, "  %%t%u = and i16 %%t%u, 32767\n", ab, c->flag_h16);
            ir_emit(c, "  %%t%u = icmp %s i16 %%t%u, 0\n", r, (cond == 0) ? "eq" : "ne", ab);
            return r;
        }
        static const char *const kFpPred[14] = {
            "oeq", "une", "uge", "olt", "olt", "uge", "uno", "ord", "ugt", "ole", "oge", "ult", "ogt", "ule",
        };
        if (cond < 14) {
            uint32_t r = ir_tmp(c);
            ir_emit(c, "  %%t%u = fcmp %s %s %%t%u, %%t%u\n", r, kFpPred[cond], c->flag_fty, c->flag_a, c->flag_b);
            return r;
        }
    }
    c->uses_flags = true;
    uint32_t base = cond & 0xEu;
    uint32_t res = 0;
    switch (base) {
    case 0:
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%zf\n", res);
        break;
    case 2:
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%cf\n", res);
        break;
    case 4:
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%nf\n", res);
        break;
    case 6:
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%vf\n", res);
        break;
    case 8: {
        uint32_t cf = ir_tmp(c), zf = ir_tmp(c), nz = ir_tmp(c);
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%cf\n", cf);
        ir_emit(c, "  %%t%u = load i1, ptr %%zf\n", zf);
        ir_emit(c, "  %%t%u = xor i1 %%t%u, true\n", nz, zf);
        ir_emit(c, "  %%t%u = and i1 %%t%u, %%t%u\n", res, cf, nz);
        break;
    }
    case 10: {
        uint32_t nf = ir_tmp(c), vf = ir_tmp(c);
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%nf\n", nf);
        ir_emit(c, "  %%t%u = load i1, ptr %%vf\n", vf);
        ir_emit(c, "  %%t%u = icmp eq i1 %%t%u, %%t%u\n", res, nf, vf);
        break;
    }
    case 12: {
        uint32_t nf = ir_tmp(c), vf = ir_tmp(c), zf = ir_tmp(c), eq = ir_tmp(c), nz = ir_tmp(c);
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i1, ptr %%nf\n", nf);
        ir_emit(c, "  %%t%u = load i1, ptr %%vf\n", vf);
        ir_emit(c, "  %%t%u = load i1, ptr %%zf\n", zf);
        ir_emit(c, "  %%t%u = icmp eq i1 %%t%u, %%t%u\n", eq, nf, vf);
        ir_emit(c, "  %%t%u = xor i1 %%t%u, true\n", nz, zf);
        ir_emit(c, "  %%t%u = and i1 %%t%u, %%t%u\n", res, eq, nz);
        break;
    }
    default:
        res = ir_tmp(c);
        ir_emit(c, "  %%t%u = or i1 true, false\n", res);
        return res;
    }
    if ((cond & 1u) != 0) {
        uint32_t inv = ir_tmp(c);
        ir_emit(c, "  %%t%u = xor i1 %%t%u, true\n", inv, res);
        return inv;
    }
    return res;
}
