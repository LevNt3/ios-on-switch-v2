// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ir_buf_free(struct ir_buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void ir_emit(struct lift_ctx *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        return;
    }
    size_t req = c->body.len + (size_t)need + 1;
    if (req > c->body.cap) {
        size_t ncap = c->body.cap ? c->body.cap * 2 : 16384;
        while (ncap < req) {
            ncap *= 2;
        }
        char *nd = realloc(c->body.data, ncap);
        if (!nd) {
            c->failed = true;
            return;
        }
        c->body.data = nd;
        c->body.cap = ncap;
    }
    va_start(ap, fmt);
    vsnprintf(c->body.data + c->body.len, (size_t)need + 1, fmt, ap);
    va_end(ap);
    c->body.len += (size_t)need;
}

uint32_t ir_tmp(struct lift_ctx *c)
{
    return ++c->next_tmp;
}

void ir_use_intr(struct lift_ctx *c, enum lift_intr id)
{
    c->intr_mask |= 1ull << (uint32_t)id;
}

void ir_fail(struct lift_ctx *c, uint32_t idx, uint32_t w, const char *msg)
{
    if (!c->failed) {
        c->failed = true;
        snprintf(c->err, sizeof(c->err), "%s @ 0x%llx [+0x%x] word 0x%08x: %s", c->spec->name,
                 (unsigned long long)(c->spec->va + 4ull * idx), idx * 4u, w, msg);
    }
}

void ir_reset_block_state(struct lift_ctx *c)
{
    memset(c->adrp_valid, 0, sizeof(c->adrp_valid));
    memset(c->sp_ptr_tmp, 0, sizeof(c->sp_ptr_tmp));
    memset(c->wide_f32, 0, sizeof(c->wide_f32));
    memset(c->wide_v4f32, 0, sizeof(c->wide_v4f32));
    memset(c->wide_v8f32, 0, sizeof(c->wide_v8f32));
    c->flag_src = FLAG_SRC_NONE;
    c->flag_fp_zero_h = false;
}

void ir_inv_gpr(struct lift_ctx *c, uint32_t r)
{
    if (r < 31) {
        c->adrp_valid[r] = false;
        c->sp_ptr_tmp[r] = 0;
    }
}

void ir_inv_vreg(struct lift_ctx *c, uint32_t r)
{
    if (r < 32) {
        c->wide_f32[r] = 0;
        c->wide_v4f32[r] = 0;
        c->wide_v8f32[r] = 0;
    }
}

uint32_t ir_rd_x(struct lift_ctx *c, uint32_t r)
{
    uint32_t t = ir_tmp(c);
    if (r == 31) {
        ir_emit(c, "  %%t%u = add i64 0, 0\n", t);
        return t;
    }
    c->gpr_mask |= 1u << r;
    ir_emit(c, "  %%t%u = load i64, ptr %%x%u, align 8\n", t, r);
    return t;
}

uint32_t ir_rd_w(struct lift_ctx *c, uint32_t r)
{
    uint32_t t = ir_tmp(c);
    if (r == 31) {
        ir_emit(c, "  %%t%u = add i32 0, 0\n", t);
        return t;
    }
    uint32_t x = ir_rd_x(c, r);
    ir_emit(c, "  %%t%u = trunc i64 %%t%u to i32\n", t, x);
    return t;
}

uint32_t ir_rd_xsp(struct lift_ctx *c, uint32_t r)
{
    if (r == 31) {
        c->uses_sp = true;
        uint32_t t = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i64, ptr %%sp_off, align 8\n", t);
        return t;
    }
    return ir_rd_x(c, r);
}

uint32_t ir_rd_wsp(struct lift_ctx *c, uint32_t r)
{
    uint32_t x = ir_rd_xsp(c, r);
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = trunc i64 %%t%u to i32\n", t, x);
    return t;
}

void ir_wr_x(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    if (r == 31) {
        return;
    }
    ir_inv_gpr(c, r);
    c->gpr_mask |= 1u << r;
    c->gpr_written_mask |= 1u << r;
    ir_emit(c, "  store i64 %%t%u, ptr %%x%u, align 8\n", tmp, r);
}

void ir_wr_w(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    if (r == 31) {
        return;
    }
    uint32_t z = ir_tmp(c);
    ir_emit(c, "  %%t%u = zext i32 %%t%u to i64\n", z, tmp);
    ir_wr_x(c, r, z);
}

const struct a64lift_rodata *ir_find_rodata(const struct lift_ctx *c, uint64_t va, uint32_t size, uint32_t *off_out,
                                            uint32_t *idx_out)
{
    for (uint32_t i = 0; i < c->spec->nrodata; i++) {
        const struct a64lift_rodata *ro = &c->spec->rodata[i];
        if (va >= ro->va && va + size <= ro->va + ro->size) {
            if (off_out) {
                *off_out = (uint32_t)(va - ro->va);
            }
            if (idx_out) {
                *idx_out = i;
            }
            return ro;
        }
    }
    return NULL;
}

static uint32_t ir_add_off(struct lift_ctx *c, uint32_t cur, int64_t imm_off, uint32_t dyn_off_tmp, bool has_dyn)
{
    if (imm_off != 0) {
        uint32_t a = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 %%t%u, %lld\n", a, cur, (long long)imm_off);
        cur = a;
    }
    if (has_dyn) {
        uint32_t a = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 %%t%u, %%t%u\n", a, cur, dyn_off_tmp);
        cur = a;
    }
    return cur;
}

static uint32_t ir_gep_ptr(struct lift_ctx *c, const char *base_ref, int64_t imm_off, uint32_t dyn_off_tmp,
                           bool has_dyn)
{
    uint32_t p = ir_tmp(c);
    if (has_dyn) {
        uint32_t off = dyn_off_tmp;
        if (imm_off != 0) {
            off = ir_tmp(c);
            ir_emit(c, "  %%t%u = add i64 %%t%u, %lld\n", off, dyn_off_tmp, (long long)imm_off);
        }
        ir_emit(c, "  %%t%u = getelementptr i8, ptr %s, i64 %%t%u\n", p, base_ref, off);
    } else {
        ir_emit(c, "  %%t%u = getelementptr i8, ptr %s, i64 %lld\n", p, base_ref, (long long)imm_off);
    }
    return p;
}

uint32_t ir_addr(struct lift_ctx *c, uint32_t rn, int64_t imm_off, uint32_t dyn_off_tmp, bool has_dyn)
{
    if (rn == 31) {
        c->uses_sp = true;
        uint32_t cur = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i64, ptr %%sp_off, align 8\n", cur);
        cur = ir_add_off(c, cur, imm_off, dyn_off_tmp, has_dyn);
        uint32_t p = ir_tmp(c);
        ir_emit(c, "  %%t%u = getelementptr i8, ptr %%stack, i64 %%t%u\n", p, cur);
        return p;
    }

    if (rn < 31 && c->sp_ptr_tmp[rn] != 0) {
        if (!has_dyn && imm_off == 0) {
            return c->sp_ptr_tmp[rn];
        }
        char ref[32];
        snprintf(ref, sizeof(ref), "%%t%u", c->sp_ptr_tmp[rn]);
        return ir_gep_ptr(c, ref, imm_off, dyn_off_tmp, has_dyn);
    }

    if (rn < 31 && c->const_ptr_arg[rn] >= 0) {
        char ref[32];
        snprintf(ref, sizeof(ref), "%%arg_%d", c->const_ptr_arg[rn]);
        return ir_gep_ptr(c, ref, imm_off, dyn_off_tmp, has_dyn);
    }

    if (!has_dyn && c->adrp_valid[rn]) {
        uint64_t tva = (uint64_t)((int64_t)c->adrp_page[rn] + imm_off);
        uint32_t ro_off = 0, ro_idx = 0;
        if (ir_find_rodata(c, tva, 1, &ro_off, &ro_idx)) {
            uint32_t p = ir_tmp(c);
            ir_emit(c, "  %%t%u = getelementptr i8, ptr @rodata_%u, i64 %u\n", p, ro_idx, ro_off);
            return p;
        }
    }

    uint32_t cur = ir_add_off(c, ir_rd_x(c, rn), imm_off, dyn_off_tmp, has_dyn);
    uint32_t p = ir_tmp(c);
    ir_emit(c, "  %%t%u = inttoptr i64 %%t%u to ptr\n", p, cur);
    return p;
}

uint32_t ir_rd_v16b(struct lift_ctx *c, uint32_t r)
{
    c->vreg_mask |= 1u << r;
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = load <16 x i8>, ptr %%v%u, align 16\n", t, r);
    return t;
}

uint32_t ir_rd_v8b(struct lift_ctx *c, uint32_t r)
{
    uint32_t v = ir_rd_v16b(c, r);
    uint32_t t = ir_tmp(c);
    ir_emit(c,
            "  %%t%u = shufflevector <16 x i8> %%t%u, <16 x i8> poison, "
            "<8 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>\n",
            t, v);
    return t;
}

uint32_t ir_rd_v_as(struct lift_ctx *c, uint32_t r, bool is128, const char *ty)
{
    uint32_t raw = is128 ? ir_rd_v16b(c, r) : ir_rd_v8b(c, r);
    if ((is128 && !strcmp(ty, "<16 x i8>")) || (!is128 && !strcmp(ty, "<8 x i8>"))) {
        return raw;
    }
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = bitcast %s %%t%u to %s\n", t, is128 ? "<16 x i8>" : "<8 x i8>", raw, ty);
    return t;
}

uint32_t ir_rd_h_i16(struct lift_ctx *c, uint32_t r)
{
    uint32_t v = ir_rd_v_as(c, r, true, "<8 x i16>");
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = extractelement <8 x i16> %%t%u, i32 0\n", t, v);
    return t;
}

uint32_t ir_rd_h_f32(struct lift_ctx *c, uint32_t r)
{
    if (c->spec->fp16_widen && c->wide_f32[r] != 0) {
        return c->wide_f32[r];
    }
    uint32_t h16 = ir_rd_h_i16(c, r);
    uint32_t h = ir_tmp(c);
    uint32_t f = ir_tmp(c);
    ir_emit(c, "  %%t%u = bitcast i16 %%t%u to half\n", h, h16);
    ir_emit(c, "  %%t%u = fpext half %%t%u to float\n", f, h);
    return f;
}

uint32_t ir_rd_v4h_v4f32(struct lift_ctx *c, uint32_t r)
{
    if (c->spec->fp16_widen && c->wide_v4f32[r] != 0) {
        return c->wide_v4f32[r];
    }
    uint32_t vh = ir_rd_v_as(c, r, false, "<4 x half>");
    uint32_t vf = ir_tmp(c);
    ir_emit(c, "  %%t%u = fpext <4 x half> %%t%u to <4 x float>\n", vf, vh);
    return vf;
}

uint32_t ir_rd_v8h_v8f32(struct lift_ctx *c, uint32_t r)
{
    if (c->spec->fp16_widen && c->wide_v8f32[r] != 0) {
        return c->wide_v8f32[r];
    }
    uint32_t vh = ir_rd_v_as(c, r, true, "<8 x half>");
    uint32_t vf = ir_tmp(c);
    ir_emit(c, "  %%t%u = fpext <8 x half> %%t%u to <8 x float>\n", vf, vh);
    return vf;
}

uint32_t ir_rd_s(struct lift_ctx *c, uint32_t r)
{
    uint32_t v = ir_rd_v_as(c, r, true, "<4 x float>");
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = extractelement <4 x float> %%t%u, i32 0\n", t, v);
    return t;
}

uint32_t ir_rd_d(struct lift_ctx *c, uint32_t r)
{
    uint32_t v = ir_rd_v_as(c, r, true, "<2 x double>");
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = extractelement <2 x double> %%t%u, i32 0\n", t, v);
    return t;
}

uint32_t ir_rd_b(struct lift_ctx *c, uint32_t r)
{
    uint32_t v = ir_rd_v16b(c, r);
    uint32_t t = ir_tmp(c);
    ir_emit(c, "  %%t%u = extractelement <16 x i8> %%t%u, i32 0\n", t, v);
    return t;
}

void ir_wr_v16b(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    ir_inv_vreg(c, r);
    c->vreg_mask |= 1u << r;
    ir_emit(c, "  store <16 x i8> %%t%u, ptr %%v%u, align 16\n", tmp, r);
}

void ir_wr_v8b(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    uint32_t ext = ir_tmp(c);
    ir_emit(c,
            "  %%t%u = shufflevector <8 x i8> %%t%u, <8 x i8> zeroinitializer, "
            "<16 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, "
            "i32 8, i32 9, i32 10, i32 11, i32 12, i32 13, i32 14, i32 15>\n",
            ext, tmp);
    ir_wr_v16b(c, r, ext);
}

void ir_wr_v_from(struct lift_ctx *c, uint32_t r, bool is128, const char *ty, uint32_t tmp)
{
    const char *raw_ty = is128 ? "<16 x i8>" : "<8 x i8>";
    if (strcmp(ty, raw_ty) != 0) {
        uint32_t bc = ir_tmp(c);
        ir_emit(c, "  %%t%u = bitcast %s %%t%u to %s\n", bc, ty, tmp, raw_ty);
        tmp = bc;
    }
    if (is128) {
        ir_wr_v16b(c, r, tmp);
    } else {
        ir_wr_v8b(c, r, tmp);
    }
}

void ir_wr_h_i16(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    uint32_t z = ir_tmp(c), ins = ir_tmp(c);
    ir_emit(c, "  %%t%u = zext i16 %%t%u to i32\n", z, tmp);
    ir_emit(c, "  %%t%u = insertelement <4 x i32> zeroinitializer, i32 %%t%u, i32 0\n", ins, z);
    ir_wr_v_from(c, r, true, "<4 x i32>", ins);
}

void ir_wr_h_from_f32(struct lift_ctx *c, uint32_t r, uint32_t f32_tmp)
{
    uint32_t h = ir_tmp(c), h16 = ir_tmp(c);
    ir_emit(c, "  %%t%u = fptrunc float %%t%u to half\n", h, f32_tmp);
    ir_emit(c, "  %%t%u = bitcast half %%t%u to i16\n", h16, h);
    ir_wr_h_i16(c, r, h16);
    if (c->spec->fp16_widen) {
        c->wide_f32[r] = f32_tmp;
    }
}

void ir_wr_h_from_f64(struct lift_ctx *c, uint32_t r, uint32_t f64_tmp)
{
    uint32_t h = ir_tmp(c), h16 = ir_tmp(c);
    ir_emit(c, "  %%t%u = fptrunc double %%t%u to half\n", h, f64_tmp);
    ir_emit(c, "  %%t%u = bitcast half %%t%u to i16\n", h16, h);
    ir_wr_h_i16(c, r, h16);
}

void ir_wr_v4h_from_v4f32(struct lift_ctx *c, uint32_t r, uint32_t v4f32_tmp)
{
    uint32_t vh = ir_tmp(c);
    ir_emit(c, "  %%t%u = fptrunc <4 x float> %%t%u to <4 x half>\n", vh, v4f32_tmp);
    ir_wr_v_from(c, r, false, "<4 x half>", vh);
    if (c->spec->fp16_widen) {
        c->wide_v4f32[r] = v4f32_tmp;
    }
}

void ir_wr_v8h_from_v8f32(struct lift_ctx *c, uint32_t r, uint32_t v8f32_tmp)
{
    uint32_t vh = ir_tmp(c);
    ir_emit(c, "  %%t%u = fptrunc <8 x float> %%t%u to <8 x half>\n", vh, v8f32_tmp);
    ir_wr_v_from(c, r, true, "<8 x half>", vh);
    if (c->spec->fp16_widen) {
        c->wide_v8f32[r] = v8f32_tmp;
    }
}

void ir_wr_s(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    uint32_t ins = ir_tmp(c);
    ir_emit(c, "  %%t%u = insertelement <4 x float> zeroinitializer, float %%t%u, i32 0\n", ins, tmp);
    ir_wr_v_from(c, r, true, "<4 x float>", ins);
}

void ir_wr_d(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    uint32_t ins = ir_tmp(c);
    ir_emit(c, "  %%t%u = insertelement <2 x double> zeroinitializer, double %%t%u, i32 0\n", ins, tmp);
    ir_wr_v_from(c, r, true, "<2 x double>", ins);
}

void ir_wr_b(struct lift_ctx *c, uint32_t r, uint32_t tmp)
{
    uint32_t ins = ir_tmp(c);
    ir_emit(c, "  %%t%u = insertelement <16 x i8> zeroinitializer, i8 %%t%u, i32 0\n", ins, tmp);
    ir_wr_v16b(c, r, ins);
}

uint32_t ir_splat_elem(struct lift_ctx *c, const char *vty, const char *ety, uint32_t lanes, uint32_t elem)
{
    uint32_t ins = ir_tmp(c), splat = ir_tmp(c);
    ir_emit(c, "  %%t%u = insertelement %s poison, %s %%t%u, i32 0\n", ins, vty, ety, elem);
    ir_emit(c, "  %%t%u = shufflevector %s %%t%u, %s poison, <%u x i32> zeroinitializer\n", splat, vty, ins, vty,
            lanes);
    return splat;
}

void ir_split_v8f32(struct lift_ctx *c, uint32_t v, uint32_t *lo, uint32_t *hi)
{
    *lo = ir_tmp(c);
    *hi = ir_tmp(c);
    ir_emit(c,
            "  %%t%u = shufflevector <8 x float> %%t%u, <8 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 3>\n",
            *lo, v);
    ir_emit(c,
            "  %%t%u = shufflevector <8 x float> %%t%u, <8 x float> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>\n",
            *hi, v);
}

uint32_t ir_apply_extend(struct lift_ctx *c, bool is64, uint32_t rm, uint32_t opt, uint32_t shift)
{
    const char *dty = is64 ? "i64" : "i32";
    uint32_t v = (opt == 3 || opt == 7) ? ir_rd_x(c, rm) : ir_rd_w(c, rm);
    if (!is64 && (opt == 3 || opt == 7)) {
        uint32_t tr = ir_tmp(c);
        ir_emit(c, "  %%t%u = trunc i64 %%t%u to i32\n", tr, v);
        v = tr;
    }
    bool is_signed = (opt & 4u) != 0;
    uint32_t kind = opt & 3u;
    if (kind == 0) {
        uint32_t b = ir_tmp(c), e = ir_tmp(c);
        ir_emit(c, "  %%t%u = trunc i32 %%t%u to i8\n", b, v);
        ir_emit(c, "  %%t%u = %s i8 %%t%u to %s\n", e, is_signed ? "sext" : "zext", b, dty);
        v = e;
    } else if (kind == 1) {
        uint32_t h = ir_tmp(c), e = ir_tmp(c);
        ir_emit(c, "  %%t%u = trunc i32 %%t%u to i16\n", h, v);
        ir_emit(c, "  %%t%u = %s i16 %%t%u to %s\n", e, is_signed ? "sext" : "zext", h, dty);
        v = e;
    } else if (kind == 2 && is64) {
        uint32_t e = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s i32 %%t%u to i64\n", e, is_signed ? "sext" : "zext", v);
        v = e;
    }
    if (shift != 0) {
        uint32_t s = ir_tmp(c);
        ir_emit(c, "  %%t%u = shl %s %%t%u, %u\n", s, dty, v, shift);
        v = s;
    }
    return v;
}
