// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

static bool lift_branch(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    if (w == 0xD65F03C0u || w == 0xD65F0BFFu || w == 0xD65F0FFFu) {
        ir_emit_ret(c);
        return true;
    }
    if ((w & 0xFFE0001Fu) == 0xD4200000u) {
        ir_use_intr(c, INTR_TRAP);
        ir_emit(c, "  call void @llvm.trap()\n  unreachable\n");
        c->block_terminated = true;
        return true;
    }
    if ((w & 0xFC000000u) == 0x14000000u) {
        int64_t off = ir_sext64(w & 0x3FFFFFFu, 26);
        int64_t tgt = (int64_t)idx + off;
        if (tgt < 0 || (uint64_t)tgt >= c->spec->nwords) {
            ir_fail(c, idx, w, "external branch target");
            return true;
        }
        ir_emit(c, "  br label %%bb_%u\n", (uint32_t)tgt);
        c->block_terminated = true;
        return true;
    }
    if ((w & 0xFF000010u) == 0x54000000u) {
        int64_t off = ir_sext64((w >> 5) & 0x7FFFFu, 19);
        int64_t tgt = (int64_t)idx + off;
        if (tgt < 0 || (uint64_t)tgt >= c->spec->nwords || idx + 1 >= c->spec->nwords) {
            ir_fail(c, idx, w, "b.cond target out of bounds");
            return true;
        }
        uint32_t cc = ir_eval_cond(c, w & 0xFu);
        ir_emit(c, "  br i1 %%t%u, label %%bb_%u, label %%bb_%u\n", cc, (uint32_t)tgt, idx + 1);
        c->block_terminated = true;
        return true;
    }
    if ((w & 0x7E000000u) == 0x34000000u) {
        bool is64 = (w >> 31) != 0;
        bool is_nz = ((w >> 24) & 1u) != 0;
        uint32_t rt = w & 31u;
        int64_t off = ir_sext64((w >> 5) & 0x7FFFFu, 19);
        int64_t tgt = (int64_t)idx + off;
        if (tgt < 0 || (uint64_t)tgt >= c->spec->nwords || idx + 1 >= c->spec->nwords) {
            ir_fail(c, idx, w, "cbz target out of bounds");
            return true;
        }
        uint32_t v = is64 ? ir_rd_x(c, rt) : ir_rd_w(c, rt);
        uint32_t cmp = ir_tmp(c);
        ir_emit(c, "  %%t%u = icmp %s %s %%t%u, 0\n", cmp, is_nz ? "ne" : "eq", is64 ? "i64" : "i32", v);
        ir_emit(c, "  br i1 %%t%u, label %%bb_%u, label %%bb_%u\n", cmp, (uint32_t)tgt, idx + 1);
        c->block_terminated = true;
        return true;
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        bool is_nz = ((w >> 24) & 1u) != 0;
        uint32_t bit = (((w >> 31) & 1u) << 5) | ((w >> 19) & 0x1Fu);
        uint32_t rt = w & 31u;
        int64_t off = ir_sext64((w >> 5) & 0x3FFFu, 14);
        int64_t tgt = (int64_t)idx + off;
        if (tgt < 0 || (uint64_t)tgt >= c->spec->nwords || idx + 1 >= c->spec->nwords) {
            ir_fail(c, idx, w, "tbz target out of bounds");
            return true;
        }
        uint32_t v = ir_rd_x(c, rt);
        uint32_t m = ir_tmp(c), cmp = ir_tmp(c);
        ir_emit(c, "  %%t%u = and i64 %%t%u, %llu\n", m, v, (unsigned long long)(1ull << bit));
        ir_emit(c, "  %%t%u = icmp %s i64 %%t%u, 0\n", cmp, is_nz ? "ne" : "eq", m);
        ir_emit(c, "  br i1 %%t%u, label %%bb_%u, label %%bb_%u\n", cmp, (uint32_t)tgt, idx + 1);
        c->block_terminated = true;
        return true;
    }
    return false;
}

static void emit_wb(struct lift_ctx *c, uint32_t rn, int64_t off)
{
    if (rn == 31) {
        c->uses_sp = true;
        uint32_t cur = ir_tmp(c), nxt = ir_tmp(c);
        ir_emit(c, "  %%t%u = load i64, ptr %%sp_off, align 8\n", cur);
        ir_emit(c, "  %%t%u = add i64 %%t%u, %lld\n", nxt, cur, (long long)off);
        ir_emit(c, "  store i64 %%t%u, ptr %%sp_off, align 8\n", nxt);
    } else {
        uint32_t cur = ir_rd_x(c, rn), nxt = ir_tmp(c);
        ir_emit(c, "  %%t%u = add i64 %%t%u, %lld\n", nxt, cur, (long long)off);
        ir_wr_x(c, rn, nxt);
    }
}

static void emit_vec_ldst(struct lift_ctx *c, uint32_t scale, bool is_load, uint32_t rt, uint32_t ptr)
{
    static const char *const kTy[5] = {"i8", "i16", "float", "<8 x i8>", "<16 x i8>"};
    if (is_load) {
        uint32_t v = ir_tmp(c);
        ir_emit(c, "  %%t%u = load %s, ptr %%t%u, align 1\n", v, kTy[scale], ptr);
        if (scale == 0) {
            ir_wr_b(c, rt, v);
        } else if (scale == 1) {
            ir_wr_h_i16(c, rt, v);
        } else if (scale == 2) {
            ir_wr_s(c, rt, v);
        } else if (scale == 3) {
            ir_wr_v8b(c, rt, v);
        } else {
            ir_wr_v16b(c, rt, v);
        }
    } else {
        uint32_t v = (scale == 0)   ? ir_rd_b(c, rt)
                     : (scale == 1) ? ir_rd_h_i16(c, rt)
                     : (scale == 2) ? ir_rd_s(c, rt)
                     : (scale == 3) ? ir_rd_v8b(c, rt)
                                    : ir_rd_v16b(c, rt);
        ir_emit(c, "  store %s %%t%u, ptr %%t%u, align 1\n", kTy[scale], v, ptr);
    }
}

static bool lift_ldst_single(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    bool is_uimm = (w & 0x3B000000u) == 0x39000000u;
    bool is_unsc = (w & 0x3B200C00u) == 0x38000000u;
    bool is_post = (w & 0x3B200C00u) == 0x38000400u;
    bool is_pre = (w & 0x3B200C00u) == 0x38000C00u;
    bool is_regoff = (w & 0x3B200C00u) == 0x38200800u;
    if (!is_uimm && !is_unsc && !is_post && !is_pre && !is_regoff) {
        return false;
    }

    uint32_t size = (w >> 30) & 3u;
    bool is_vec = ((w >> 26) & 1u) != 0;
    uint32_t opc = (w >> 22) & 3u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rt = w & 31u;
    uint32_t scale = size;
    if (is_vec && size == 0 && (opc & 2u)) {
        scale = 4u;
    }
    bool is_load = is_vec ? ((opc & 1u) != 0) : (opc != 0);

    int64_t off = 0;
    uint32_t dyn_tmp = 0;
    bool has_dyn = false;
    if (is_uimm) {
        off = (int64_t)(((w >> 10) & 0xFFFu) << scale);
    } else if (is_unsc || is_pre || is_post) {
        off = ir_sext64((w >> 12) & 0x1FFu, 9);
    } else {
        uint32_t rm = (w >> 16) & 31u;
        uint32_t opt = (w >> 13) & 7u;
        uint32_t sbit = (w >> 12) & 1u;
        dyn_tmp = ir_apply_extend(c, true, rm, opt, sbit ? scale : 0u);
        has_dyn = true;
    }

    uint32_t ptr = ir_addr(c, rn, is_post ? 0 : off, dyn_tmp, has_dyn);

    if (is_vec) {
        emit_vec_ldst(c, scale, is_load, rt, ptr);
    } else {
        static const char *const kIntTy[4] = {"i8", "i16", "i32", "i64"};
        const char *mty = kIntTy[size];
        if (is_load) {
            uint32_t v = ir_tmp(c);
            ir_emit(c, "  %%t%u = load %s, ptr %%t%u, align 1\n", v, mty, ptr);
            if (opc == 1) {
                if (size >= 2) {
                    ir_wr_gpr(c, size == 3, rt, v);
                } else {
                    uint32_t z = ir_tmp(c);
                    ir_emit(c, "  %%t%u = zext %s %%t%u to i32\n", z, mty, v);
                    ir_wr_w(c, rt, z);
                }
            } else {
                bool to64 = (opc == 2);
                uint32_t s = ir_tmp(c);
                ir_emit(c, "  %%t%u = sext %s %%t%u to %s\n", s, mty, v, to64 ? "i64" : "i32");
                ir_wr_gpr(c, to64, rt, s);
            }
        } else {
            uint32_t v = ir_rd_gpr(c, size == 3, rt);
            if (size < 2) {
                uint32_t tr = ir_tmp(c);
                ir_emit(c, "  %%t%u = trunc i32 %%t%u to %s\n", tr, v, mty);
                v = tr;
            }
            ir_emit(c, "  store %s %%t%u, ptr %%t%u, align 1\n", mty, v, ptr);
        }
    }

    if (is_pre || is_post) {
        emit_wb(c, rn, off);
    }
    (void)idx;
    return true;
}

static bool lift_ldp_stp(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    if ((w & 0x3A000000u) != 0x28000000u) {
        return false;
    }
    uint32_t mode = (w >> 23) & 3u;
    bool is_vec = ((w >> 26) & 1u) != 0;
    uint32_t opc = (w >> 30) & 3u;
    bool is_load = ((w >> 22) & 1u) != 0;
    uint32_t rt = w & 31u;
    uint32_t rn = (w >> 5) & 31u;
    uint32_t rt2 = (w >> 10) & 31u;
    int64_t imm7 = ir_sext64((w >> 15) & 0x7Fu, 7);

    uint32_t elem_bytes = is_vec ? (4u << opc) : ((opc & 2u) ? 8u : 4u);
    int64_t byte_off = imm7 * (int64_t)elem_bytes;
    int64_t base_off = (mode == 1) ? 0 : byte_off;

    uint32_t p1 = ir_addr(c, rn, base_off, 0, false);
    uint32_t p2 = ir_addr(c, rn, base_off + (int64_t)elem_bytes, 0, false);

    if (mode == 1 || mode == 3) {
        emit_wb(c, rn, byte_off);
    }

    if (is_vec) {
        uint32_t scale = (opc == 0) ? 2u : (opc == 1) ? 3u : 4u;
        emit_vec_ldst(c, scale, is_load, rt, p1);
        emit_vec_ldst(c, scale, is_load, rt2, p2);
    } else {
        bool is64 = (opc == 2);
        bool is_sw = (opc == 1);
        const char *mty = is64 ? "i64" : "i32";
        if (is_load) {
            uint32_t v1 = ir_tmp(c), v2 = ir_tmp(c);
            ir_emit(c, "  %%t%u = load %s, ptr %%t%u, align 1\n", v1, mty, p1);
            ir_emit(c, "  %%t%u = load %s, ptr %%t%u, align 1\n", v2, mty, p2);
            if (is_sw) {
                uint32_t s1 = ir_tmp(c), s2 = ir_tmp(c);
                ir_emit(c, "  %%t%u = sext i32 %%t%u to i64\n", s1, v1);
                ir_emit(c, "  %%t%u = sext i32 %%t%u to i64\n", s2, v2);
                ir_wr_x(c, rt, s1);
                ir_wr_x(c, rt2, s2);
            } else {
                ir_wr_gpr(c, is64, rt, v1);
                ir_wr_gpr(c, is64, rt2, v2);
            }
        } else {
            uint32_t v1 = ir_rd_gpr(c, is64, rt), v2 = ir_rd_gpr(c, is64, rt2);
            ir_emit(c, "  store %s %%t%u, ptr %%t%u, align 1\n", mty, v1, p1);
            ir_emit(c, "  store %s %%t%u, ptr %%t%u, align 1\n", mty, v2, p2);
        }
    }
    (void)idx;
    return true;
}

bool lift_decode_branch_mem(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    return lift_branch(c, idx, w) || lift_ldst_single(c, idx, w) || lift_ldp_stp(c, idx, w);
}
