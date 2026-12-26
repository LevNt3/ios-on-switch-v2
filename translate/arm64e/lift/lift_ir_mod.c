// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static const char *const kIntrDecls[INTR_COUNT] = {
    [INTR_FMA_F32] = "declare float @llvm.fma.f32(float, float, float)",
    [INTR_FMA_F64] = "declare double @llvm.fma.f64(double, double, double)",
    [INTR_FMA_V2F32] = "declare <2 x float> @llvm.fma.v2f32(<2 x float>, <2 x float>, <2 x float>)",
    [INTR_FMA_V4F32] = "declare <4 x float> @llvm.fma.v4f32(<4 x float>, <4 x float>, <4 x float>)",
    [INTR_FMA_V2F64] = "declare <2 x double> @llvm.fma.v2f64(<2 x double>, <2 x double>, <2 x double>)",
    [INTR_MAXNUM_F32] = "declare float @llvm.maxnum.f32(float, float)",
    [INTR_MINNUM_F32] = "declare float @llvm.minnum.f32(float, float)",
    [INTR_MAXNUM_F64] = "declare double @llvm.maxnum.f64(double, double)",
    [INTR_MINNUM_F64] = "declare double @llvm.minnum.f64(double, double)",
    [INTR_MAXNUM_V2F32] = "declare <2 x float> @llvm.maxnum.v2f32(<2 x float>, <2 x float>)",
    [INTR_MINNUM_V2F32] = "declare <2 x float> @llvm.minnum.v2f32(<2 x float>, <2 x float>)",
    [INTR_MAXNUM_V4F32] = "declare <4 x float> @llvm.maxnum.v4f32(<4 x float>, <4 x float>)",
    [INTR_MINNUM_V4F32] = "declare <4 x float> @llvm.minnum.v4f32(<4 x float>, <4 x float>)",
    [INTR_MAXIMUM_F32] = "declare float @llvm.maximum.f32(float, float)",
    [INTR_MINIMUM_F32] = "declare float @llvm.minimum.f32(float, float)",
    [INTR_MAXIMUM_F64] = "declare double @llvm.maximum.f64(double, double)",
    [INTR_MINIMUM_F64] = "declare double @llvm.minimum.f64(double, double)",
    [INTR_MAXIMUM_V2F32] = "declare <2 x float> @llvm.maximum.v2f32(<2 x float>, <2 x float>)",
    [INTR_MINIMUM_V2F32] = "declare <2 x float> @llvm.minimum.v2f32(<2 x float>, <2 x float>)",
    [INTR_MAXIMUM_V4F32] = "declare <4 x float> @llvm.maximum.v4f32(<4 x float>, <4 x float>)",
    [INTR_MINIMUM_V4F32] = "declare <4 x float> @llvm.minimum.v4f32(<4 x float>, <4 x float>)",
    [INTR_SQRT_F32] = "declare float @llvm.sqrt.f32(float)",
    [INTR_SQRT_F64] = "declare double @llvm.sqrt.f64(double)",
    [INTR_SQRT_V2F32] = "declare <2 x float> @llvm.sqrt.v2f32(<2 x float>)",
    [INTR_SQRT_V4F32] = "declare <4 x float> @llvm.sqrt.v4f32(<4 x float>)",
    [INTR_FABS_F32] = "declare float @llvm.fabs.f32(float)",
    [INTR_FABS_F64] = "declare double @llvm.fabs.f64(double)",
    [INTR_FABS_V2F32] = "declare <2 x float> @llvm.fabs.v2f32(<2 x float>)",
    [INTR_FABS_V4F32] = "declare <4 x float> @llvm.fabs.v4f32(<4 x float>)",
    [INTR_FPTOSI_SAT_I32_F32] = "declare i32 @llvm.fptosi.sat.i32.f32(float)",
    [INTR_FPTOSI_SAT_I32_F64] = "declare i32 @llvm.fptosi.sat.i32.f64(double)",
    [INTR_FPTOSI_SAT_I64_F32] = "declare i64 @llvm.fptosi.sat.i64.f32(float)",
    [INTR_FPTOSI_SAT_I64_F64] = "declare i64 @llvm.fptosi.sat.i64.f64(double)",
    [INTR_FPTOUI_SAT_I32_F32] = "declare i32 @llvm.fptoui.sat.i32.f32(float)",
    [INTR_FPTOUI_SAT_I32_F64] = "declare i32 @llvm.fptoui.sat.i32.f64(double)",
    [INTR_FPTOUI_SAT_I64_F32] = "declare i64 @llvm.fptoui.sat.i64.f32(float)",
    [INTR_FPTOUI_SAT_I64_F64] = "declare i64 @llvm.fptoui.sat.i64.f64(double)",
    [INTR_FPTOSI_SAT_V2I32_V2F32] = "declare <2 x i32> @llvm.fptosi.sat.v2i32.v2f32(<2 x float>)",
    [INTR_FPTOSI_SAT_V4I32_V4F32] = "declare <4 x i32> @llvm.fptosi.sat.v4i32.v4f32(<4 x float>)",
    [INTR_FPTOUI_SAT_V4I32_V4F32] = "declare <4 x i32> @llvm.fptoui.sat.v4i32.v4f32(<4 x float>)",
    [INTR_UADD_OV_I32] = "declare {i32, i1} @llvm.uadd.with.overflow.i32(i32, i32)",
    [INTR_UADD_OV_I64] = "declare {i64, i1} @llvm.uadd.with.overflow.i64(i64, i64)",
    [INTR_SADD_OV_I32] = "declare {i32, i1} @llvm.sadd.with.overflow.i32(i32, i32)",
    [INTR_SADD_OV_I64] = "declare {i64, i1} @llvm.sadd.with.overflow.i64(i64, i64)",
    [INTR_SSUB_OV_I32] = "declare {i32, i1} @llvm.ssub.with.overflow.i32(i32, i32)",
    [INTR_SSUB_OV_I64] = "declare {i64, i1} @llvm.ssub.with.overflow.i64(i64, i64)",
    [INTR_REDUCE_UMAX_V4I16] = "declare i16 @llvm.vector.reduce.umax.v4i16(<4 x i16>)",
    [INTR_REDUCE_UMAX_V8I16] = "declare i16 @llvm.vector.reduce.umax.v8i16(<8 x i16>)",
    [INTR_REDUCE_UMAX_V8I8] = "declare i8 @llvm.vector.reduce.umax.v8i8(<8 x i8>)",
    [INTR_REDUCE_UMAX_V16I8] = "declare i8 @llvm.vector.reduce.umax.v16i8(<16 x i8>)",
    [INTR_REDUCE_UMAX_V4I32] = "declare i32 @llvm.vector.reduce.umax.v4i32(<4 x i32>)",
    [INTR_REDUCE_ADD_V4I16] = "declare i16 @llvm.vector.reduce.add.v4i16(<4 x i16>)",
    [INTR_REDUCE_ADD_V8I16] = "declare i16 @llvm.vector.reduce.add.v8i16(<8 x i16>)",
    [INTR_FRSQRTE_V2F32] = "declare <2 x float> @llvm.aarch64.neon.frsqrte.v2f32(<2 x float>)",
    [INTR_FRSQRTS_V2F32] = "declare <2 x float> @llvm.aarch64.neon.frsqrts.v2f32(<2 x float>, <2 x float>)",
    [INTR_FRSQRTE_V4F32] = "declare <4 x float> @llvm.aarch64.neon.frsqrte.v4f32(<4 x float>)",
    [INTR_FRSQRTS_V4F32] = "declare <4 x float> @llvm.aarch64.neon.frsqrts.v4f32(<4 x float>, <4 x float>)",
    [INTR_FCVTXN_V2F32] = "declare <2 x float> @llvm.aarch64.neon.fcvtxn.v2f32.v2f64(<2 x double>)",
    [INTR_TRAP] = "declare void @llvm.trap()",
};
_Static_assert(INTR_COUNT <= 64, "lift_intr exceeds uint64_t intr_mask");

static const char *llvm_ty_str(enum a64lift_ty ty)
{
    switch (ty) {
    case LIFT_TY_VOID:
        return "void";
    case LIFT_TY_PTR:
    case LIFT_TY_SRET:
        return "ptr";
    case LIFT_TY_I32:
        return "i32";
    case LIFT_TY_I64:
        return "i64";
    case LIFT_TY_F16:
        return "half";
    case LIFT_TY_F32:
        return "float";
    case LIFT_TY_F64:
        return "double";
    case LIFT_TY_V4H:
        return "<4 x half>";
    case LIFT_TY_V8H:
        return "<8 x half>";
    case LIFT_TY_V2S:
        return "<2 x float>";
    case LIFT_TY_V4S:
        return "<4 x float>";
    case LIFT_TY_HFA4H:
        return "[4 x half]";
    case LIFT_TY_HFA4F:
        return "[4 x float]";
    case LIFT_TY_I128PAIR:
        return "{ i64, i64 }";
    }
    return "void";
}

void ir_emit_ret(struct lift_ctx *c)
{
    switch (c->spec->ret_ty) {
    case LIFT_TY_VOID:
        ir_emit(c, "  ret void\n");
        break;
    case LIFT_TY_I32: {
        uint32_t v = ir_rd_w(c, 0);
        ir_emit(c, "  ret i32 %%t%u\n", v);
        break;
    }
    case LIFT_TY_I64: {
        uint32_t v = ir_rd_x(c, 0);
        ir_emit(c, "  ret i64 %%t%u\n", v);
        break;
    }
    case LIFT_TY_I128PAIR: {
        uint32_t v0 = ir_rd_x(c, 0), v1 = ir_rd_x(c, 1);
        uint32_t p0 = ir_tmp(c), p1 = ir_tmp(c);
        ir_emit(c, "  %%t%u = insertvalue { i64, i64 } poison, i64 %%t%u, 0\n", p0, v0);
        ir_emit(c, "  %%t%u = insertvalue { i64, i64 } %%t%u, i64 %%t%u, 1\n", p1, p0, v1);
        ir_emit(c, "  ret { i64, i64 } %%t%u\n", p1);
        break;
    }
    case LIFT_TY_PTR: {
        uint32_t v = ir_rd_x(c, 0);
        uint32_t p = ir_tmp(c);
        ir_emit(c, "  %%t%u = inttoptr i64 %%t%u to ptr\n", p, v);
        ir_emit(c, "  ret ptr %%t%u\n", p);
        break;
    }
    case LIFT_TY_F16: {
        uint32_t h16 = ir_rd_h_i16(c, 0);
        uint32_t h = ir_tmp(c);
        ir_emit(c, "  %%t%u = bitcast i16 %%t%u to half\n", h, h16);
        ir_emit(c, "  ret half %%t%u\n", h);
        break;
    }
    case LIFT_TY_F32: {
        uint32_t v = ir_rd_s(c, 0);
        ir_emit(c, "  ret float %%t%u\n", v);
        break;
    }
    case LIFT_TY_F64: {
        uint32_t v = ir_rd_d(c, 0);
        ir_emit(c, "  ret double %%t%u\n", v);
        break;
    }
    case LIFT_TY_V4H: {
        uint32_t v = ir_rd_v_as(c, 0, false, "<4 x half>");
        ir_emit(c, "  ret <4 x half> %%t%u\n", v);
        break;
    }
    case LIFT_TY_HFA4F: {
        uint32_t acc = 0;
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t s = ir_rd_s(c, k), nxt = ir_tmp(c);
            if (k == 0) {
                ir_emit(c, "  %%t%u = insertvalue [4 x float] poison, float %%t%u, 0\n", nxt, s);
            } else {
                ir_emit(c, "  %%t%u = insertvalue [4 x float] %%t%u, float %%t%u, %u\n", nxt, acc, s, k);
            }
            acc = nxt;
        }
        ir_emit(c, "  ret [4 x float] %%t%u\n", acc);
        break;
    }
    default:
        ir_emit(c, "  ret void\n");
        break;
    }
    c->block_terminated = true;
}

void ir_write_module(const struct lift_ctx *c, FILE *out)
{
    const struct a64lift_spec *sp = c->spec;
    fprintf(out, "target datalayout = \"e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32\"\n");
    fprintf(out, "target triple = \"arm64-apple-ios17.0\"\n\n");

    for (uint32_t i = 0; i < sp->nrodata; i++) {
        const struct a64lift_rodata *ro = &sp->rodata[i];
        fprintf(out, "@rodata_%u = private unnamed_addr constant [%u x i8] c\"", i, ro->size);
        for (uint32_t b = 0; b < ro->size; b++) {
            fprintf(out, "\\%02X", ro->bytes[b]);
        }
        fprintf(out, "\", align %u\n", ro->align ? ro->align : 8u);
    }
    if (sp->nrodata > 0) {
        fprintf(out, "\n");
    }

    for (uint32_t i = 0; i < INTR_COUNT; i++) {
        if (c->intr_mask & (1ull << i)) {
            fprintf(out, "%s\n", kIntrDecls[i]);
        }
    }
    fprintf(out, "\ndefine %s @%s(", llvm_ty_str(sp->ret_ty), sp->name);
    for (uint32_t i = 0; i < sp->nparams; i++) {
        const struct a64lift_param *p = &sp->params[i];
        if (i > 0) {
            fprintf(out, ", ");
        }
        if (p->ty == LIFT_TY_SRET) {
            fprintf(out, "ptr sret([%u x i8]) %%arg_%u", p->sret_bytes, i);
        } else {
            fprintf(out, "%s %%arg_%u", llvm_ty_str(p->ty), i);
        }
    }
    fprintf(out, ") local_unnamed_addr #0 {\nentry:\n");

    bool has_stack_param = false;
    uint32_t max_sp_arg = 0;
    for (uint32_t i = 0; i < sp->nparams; i++) {
        if (sp->params[i].is_stack) {
            has_stack_param = true;
            uint32_t end_off = sp->params[i].stack_off + 16u;
            if (end_off > max_sp_arg) {
                max_sp_arg = end_off;
            }
        }
    }
    uint32_t sb = sp->stack_bytes ? sp->stack_bytes : 256u;
    if (c->uses_sp || has_stack_param) {
        fprintf(out, "  %%stack = alloca [%u x i8], align 16\n", sb + max_sp_arg);
        fprintf(out, "  %%sp_off = alloca i64, align 8\n");
        fprintf(out, "  store i64 %u, ptr %%sp_off, align 8\n", sb);
    }
    if (c->uses_flags) {
        fprintf(out, "  %%nf = alloca i1, align 1\n  %%zf = alloca i1, align 1\n");
        fprintf(out, "  %%cf = alloca i1, align 1\n  %%vf = alloca i1, align 1\n");
        fprintf(out, "  store i1 false, ptr %%nf\n  store i1 false, ptr %%zf\n");
        fprintf(out, "  store i1 false, ptr %%cf\n  store i1 false, ptr %%vf\n");
    }

    uint32_t gmask = c->gpr_mask;
    uint32_t vmask = c->vreg_mask;
    for (uint32_t i = 0; i < sp->nparams; i++) {
        const struct a64lift_param *p = &sp->params[i];
        if (p->is_stack) {
            continue;
        }
        if (p->ty == LIFT_TY_PTR || p->ty == LIFT_TY_SRET || p->ty == LIFT_TY_I32 || p->ty == LIFT_TY_I64) {
            gmask |= 1u << p->reg;
        } else if (p->ty == LIFT_TY_HFA4H || p->ty == LIFT_TY_HFA4F) {
            for (uint32_t k = 0; k < 4; k++) {
                vmask |= 1u << (p->reg + k);
            }
        } else {
            vmask |= 1u << p->reg;
        }
    }
    for (uint32_t r = 0; r < 31; r++) {
        if (gmask & (1u << r)) {
            fprintf(out, "  %%x%u = alloca i64, align 8\n", r);
            fprintf(out, "  store i64 0, ptr %%x%u, align 8\n", r);
        }
    }
    for (uint32_t r = 0; r < 32; r++) {
        if (vmask & (1u << r)) {
            fprintf(out, "  %%v%u = alloca <16 x i8>, align 16\n", r);
            fprintf(out, "  store <16 x i8> zeroinitializer, ptr %%v%u, align 16\n", r);
        }
    }

    for (uint32_t i = 0; i < sp->nparams; i++) {
        const struct a64lift_param *p = &sp->params[i];
        if (p->is_stack) {
            uint32_t off = sb + p->stack_off;
            if (p->ty == LIFT_TY_HFA4H || p->ty == LIFT_TY_HFA4F) {
                bool is_h = (p->ty == LIFT_TY_HFA4H);
                const char *ety = is_h ? "half" : "float";
                uint32_t esz = is_h ? 2u : 4u;
                for (uint32_t k = 0; k < 4; k++) {
                    fprintf(out, "  %%sp_e%u_%u = extractvalue [4 x %s] %%arg_%u, %u\n", i, k, ety, i, k);
                    fprintf(out, "  %%sp_p%u_%u = getelementptr i8, ptr %%stack, i64 %u\n", i, k, off + esz * k);
                    fprintf(out, "  store %s %%sp_e%u_%u, ptr %%sp_p%u_%u, align 1\n", ety, i, k, i, k);
                }
            } else {
                fprintf(out, "  %%sp_p%u = getelementptr i8, ptr %%stack, i64 %u\n", i, off);
                fprintf(out, "  store %s %%arg_%u, ptr %%sp_p%u, align 1\n", llvm_ty_str(p->ty), i, i);
            }
            continue;
        }
        switch (p->ty) {
        case LIFT_TY_HFA4H:
        case LIFT_TY_HFA4F: {
            bool is_h = (p->ty == LIFT_TY_HFA4H);
            const char *ety = is_h ? "half" : "float";
            const char *vty = is_h ? "<8 x half>" : "<4 x float>";
            for (uint32_t k = 0; k < 4; k++) {
                fprintf(out, "  %%init_e%u_%u = extractvalue [4 x %s] %%arg_%u, %u\n", i, k, ety, i, k);
                fprintf(out, "  %%init_v%u_%u = insertelement %s zeroinitializer, %s %%init_e%u_%u, i32 0\n", i, k, vty,
                        ety, i, k);
                fprintf(out, "  %%init_b%u_%u = bitcast %s %%init_v%u_%u to <16 x i8>\n", i, k, vty, i, k);
                fprintf(out, "  store <16 x i8> %%init_b%u_%u, ptr %%v%u, align 16\n", i, k, p->reg + k);
            }
            break;
        }
        case LIFT_TY_PTR:
        case LIFT_TY_SRET:
            fprintf(out, "  %%init_%u = ptrtoint ptr %%arg_%u to i64\n", i, i);
            fprintf(out, "  store i64 %%init_%u, ptr %%x%u, align 8\n", i, p->reg);
            break;
        case LIFT_TY_I32:
            fprintf(out, "  %%init_%u = zext i32 %%arg_%u to i64\n", i, i);
            fprintf(out, "  store i64 %%init_%u, ptr %%x%u, align 8\n", i, p->reg);
            break;
        case LIFT_TY_I64:
            fprintf(out, "  store i64 %%arg_%u, ptr %%x%u, align 8\n", i, p->reg);
            break;
        case LIFT_TY_F16:
        case LIFT_TY_F32:
        case LIFT_TY_F64: {
            const char *ety = llvm_ty_str(p->ty);
            const char *vty = (p->ty == LIFT_TY_F16)   ? "<8 x half>"
                              : (p->ty == LIFT_TY_F32) ? "<4 x float>"
                                                       : "<2 x double>";
            fprintf(out, "  %%init_v%u = insertelement %s zeroinitializer, %s %%arg_%u, i32 0\n", i, vty, ety, i);
            fprintf(out, "  %%init_b%u = bitcast %s %%init_v%u to <16 x i8>\n", i, vty, i);
            fprintf(out, "  store <16 x i8> %%init_b%u, ptr %%v%u, align 16\n", i, p->reg);
            break;
        }
        case LIFT_TY_V4H:
        case LIFT_TY_V2S:
            fprintf(out, "  %%init_b8_%u = bitcast %s %%arg_%u to <8 x i8>\n", i, llvm_ty_str(p->ty), i);
            fprintf(out,
                    "  %%init_b%u = shufflevector <8 x i8> %%init_b8_%u, <8 x i8> zeroinitializer, "
                    "<16 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, "
                    "i32 8, i32 9, i32 10, i32 11, i32 12, i32 13, i32 14, i32 15>\n",
                    i, i);
            fprintf(out, "  store <16 x i8> %%init_b%u, ptr %%v%u, align 16\n", i, p->reg);
            break;
        case LIFT_TY_V8H:
        case LIFT_TY_V4S:
            fprintf(out, "  %%init_b%u = bitcast %s %%arg_%u to <16 x i8>\n", i, llvm_ty_str(p->ty), i);
            fprintf(out, "  store <16 x i8> %%init_b%u, ptr %%v%u, align 16\n", i, p->reg);
            break;
        default:
            break;
        }
    }

    fprintf(out, "  br label %%bb_0\n\n");
    if (c->body.len) {
        fwrite(c->body.data, 1, c->body.len, out);
    }
    fprintf(out, "}\n\nattributes #0 = { nounwind \"frame-pointer\"=\"none\" \"no-builtins\" }\n");
}
