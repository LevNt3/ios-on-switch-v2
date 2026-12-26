// SPDX-License-Identifier: GPL-2.0-only
#include "lift_ir.h"

#include "translate/arm64e/a64x/a64x.h"

#include <string.h>

static uint64_t ror_elem(uint64_t v, unsigned rot, unsigned esize)
{
    uint64_t mask = (esize == 64) ? ~0ull : ((1ull << esize) - 1ull);
    v &= mask;
    rot %= esize;
    if (rot == 0) {
        return v;
    }
    return ((v >> rot) | (v << (esize - rot))) & mask;
}

static bool decode_bitmasks(uint32_t N, uint32_t imms, uint32_t immr, bool is64, uint64_t *wmask_out,
                            uint64_t *tmask_out)
{
    uint32_t comb = (N << 6) | (~imms & 0x3Fu);
    if (comb == 0) {
        return false;
    }
    unsigned len = 31u - (unsigned)__builtin_clz(comb);
    if (len < 1u || (len == 6u && !is64)) {
        return false;
    }
    unsigned esize = 1u << len;
    uint32_t levels = esize - 1u;
    uint32_t s = imms & levels;
    uint32_t r = immr & levels;
    uint32_t diff = (s - r) & levels;
    uint64_t welem = (s == 63u) ? ~0ull : ((1ull << (s + 1u)) - 1ull);
    uint64_t telem = (diff == 63u) ? ~0ull : ((1ull << (diff + 1u)) - 1ull);
    uint64_t w = ror_elem(welem, r, esize);
    uint64_t wmask = 0, tmask = 0;
    unsigned total = is64 ? 64u : 32u;
    for (unsigned pos = 0; pos < total; pos += esize) {
        wmask |= w << pos;
        tmask |= telem << pos;
    }
    *wmask_out = wmask;
    *tmask_out = tmask;
    return true;
}

static const char *const kShiftOp[3] = {"shl", "lshr", "ashr"};

static uint32_t apply_shift(struct lift_ctx *c, bool is64, uint32_t val, uint32_t shift_type, uint32_t amt)
{
    if (amt == 0) {
        return val;
    }
    const char *ty = is64 ? "i64" : "i32";
    unsigned bits = is64 ? 64u : 32u;
    uint32_t out = ir_tmp(c);
    if (shift_type < 3u) {
        ir_emit(c, "  %%t%u = %s %s %%t%u, %u\n", out, kShiftOp[shift_type], ty, val, amt);
    } else {
        uint32_t lo = ir_tmp(c), hi = ir_tmp(c);
        ir_emit(c, "  %%t%u = lshr %s %%t%u, %u\n", lo, ty, val, amt);
        ir_emit(c, "  %%t%u = shl %s %%t%u, %u\n", hi, ty, val, bits - amt);
        ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", out, ty, lo, hi);
    }
    return out;
}

bool lift_decode_int(struct lift_ctx *c, uint32_t idx, uint32_t w)
{
    if (lift_decode_branch_mem(c, idx, w)) {
        return true;
    }

    if ((w & 0x9F000000u) == 0x90000000u) {
        uint32_t rd = w & 31u;
        uint64_t immlo = (w >> 29) & 3u;
        uint64_t immhi = (w >> 5) & 0x7FFFFu;
        int64_t pages = ir_sext64((immhi << 2) | immlo, 21);
        uint64_t pc = c->spec->va + 4ull * idx;
        uint64_t page = (pc & ~0xFFFull) + (uint64_t)(pages << 12);
        if (rd < 31) {
            c->adrp_page[rd] = page;
            c->adrp_valid[rd] = true;
            c->sp_ptr_tmp[rd] = 0;
            uint32_t z = ir_tmp(c);
            ir_emit(c, "  %%t%u = add i64 0, %llu\n", z, (unsigned long long)page);
            c->gpr_mask |= 1u << rd;
            c->gpr_written_mask |= 1u << rd;
            ir_emit(c, "  store i64 %%t%u, ptr %%x%u, align 8\n", z, rd);
        }
        return true;
    }

    if ((w & 0x1F800000u) == 0x11000000u) {
        bool is64 = (w >> 31) != 0;
        bool is_sub = ((w >> 30) & 1u) != 0;
        bool set_fl = ((w >> 29) & 1u) != 0;
        uint32_t sh = (w >> 22) & 1u;
        uint64_t imm = (uint64_t)((w >> 10) & 0xFFFu) << (sh ? 12u : 0u);
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;

        if (is64 && !is_sub && !set_fl && rn < 31 && c->adrp_valid[rn]) {
            uint64_t tva = c->adrp_page[rn] + imm;
            uint32_t ro_off = 0, ro_idx = 0;
            if (ir_find_rodata(c, tva, 1, &ro_off, &ro_idx)) {
                uint32_t p = ir_tmp(c), pi = ir_tmp(c);
                ir_emit(c, "  %%t%u = getelementptr i8, ptr @rodata_%u, i64 %u\n", p, ro_idx, ro_off);
                ir_emit(c, "  %%t%u = ptrtoint ptr %%t%u to i64\n", pi, p);
                ir_wr_x(c, rd, pi);
                return true;
            }
        }

        if (is64 && !is_sub && !set_fl && rn == 31 && rd != 31) {
            c->uses_sp = true;
            uint32_t cur = ir_tmp(c), off = cur;
            ir_emit(c, "  %%t%u = load i64, ptr %%sp_off, align 8\n", cur);
            if (imm != 0) {
                off = ir_tmp(c);
                ir_emit(c, "  %%t%u = add i64 %%t%u, %llu\n", off, cur, (unsigned long long)imm);
            }
            uint32_t p = ir_tmp(c), pi = ir_tmp(c);
            ir_emit(c, "  %%t%u = getelementptr i8, ptr %%stack, i64 %%t%u\n", p, off);
            ir_emit(c, "  %%t%u = ptrtoint ptr %%t%u to i64\n", pi, p);
            ir_wr_x(c, rd, pi);
            c->sp_ptr_tmp[rd] = p;
            return true;
        }

        const char *ty = is64 ? "i64" : "i32";
        uint32_t a = ir_rd_gprsp(c, is64, rn);
        uint32_t b = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = add %s 0, %llu\n", b, ty, (unsigned long long)imm);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, is_sub ? "sub" : "add", ty, a, b);
        if (set_fl) {
            if (is_sub) {
                ir_set_flags_sub(c, is64, a, b, res);
            } else {
                ir_set_flags_add_imm(c, is64, a, b, imm, res);
            }
            ir_wr_gpr(c, is64, rd, res);
        } else if (rd == 31) {
            c->uses_sp = true;
            if (!is64) {
                uint32_t z = ir_tmp(c);
                ir_emit(c, "  %%t%u = zext i32 %%t%u to i64\n", z, res);
                res = z;
            }
            ir_emit(c, "  store i64 %%t%u, ptr %%sp_off, align 8\n", res);
        } else {
            ir_wr_gpr(c, is64, rd, res);
        }
        return true;
    }

    if ((w & 0x1F000000u) == 0x0B000000u && (((w >> 21) & 1u) == 0 || ((w >> 22) & 3u) == 0)) {
        bool is64 = (w >> 31) != 0;
        bool is_sub = ((w >> 30) & 1u) != 0;
        bool set_fl = ((w >> 29) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t a, b;
        if (((w >> 21) & 1u) == 0) {
            a = ir_rd_gpr(c, is64, rn);
            b = apply_shift(c, is64, ir_rd_gpr(c, is64, rm), (w >> 22) & 3u, (w >> 10) & 0x3Fu);
        } else {
            a = ir_rd_gprsp(c, is64, rn);
            b = ir_apply_extend(c, is64, rm, (w >> 13) & 7u, (w >> 10) & 7u);
        }
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, is_sub ? "sub" : "add", ty, a, b);
        if (set_fl) {
            if (is_sub) {
                ir_set_flags_sub(c, is64, a, b, res);
            } else {
                ir_set_flags_add(c, is64, a, b, res);
            }
        }
        ir_wr_gpr(c, is64, rd, res);
        return true;
    }

    if ((w & 0x1F800000u) == 0x12000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint64_t wmask = 0, tmask = 0;
        if (!decode_bitmasks((w >> 22) & 1u, (w >> 10) & 0x3Fu, (w >> 16) & 0x3Fu, is64, &wmask, &tmask)) {
            ir_fail(c, idx, w, "bad logical immediate");
            return true;
        }
        const char *ty = is64 ? "i64" : "i32";
        const char *op = (opc == 0 || opc == 3) ? "and" : (opc == 1) ? "or" : "xor";
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %llu\n", res, op, ty, a,
                (unsigned long long)(is64 ? wmask : (wmask & 0xFFFFFFFFull)));
        if (opc == 3) {
            ir_set_flags_logic(c, is64, res);
        }
        ir_wr_gpr(c, is64, w & 31u, res);
        return true;
    }

    if ((w & 0x1F000000u) == 0x0A000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        const char *ty = is64 ? "i64" : "i32";
        const char *op = (opc == 0 || opc == 3) ? "and" : (opc == 1) ? "or" : "xor";
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u);
        uint32_t b = apply_shift(c, is64, ir_rd_gpr(c, is64, (w >> 16) & 31u), (w >> 22) & 3u, (w >> 10) & 0x3Fu);
        if ((w >> 21) & 1u) {
            uint32_t nb = ir_tmp(c);
            ir_emit(c, "  %%t%u = xor %s %%t%u, -1\n", nb, ty, b);
            b = nb;
        }
        uint32_t res = ir_tmp(c);
        ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, op, ty, a, b);
        if (opc == 3) {
            ir_set_flags_logic(c, is64, res);
        }
        ir_wr_gpr(c, is64, w & 31u, res);
        return true;
    }

    if ((w & 0x1F800000u) == 0x12800000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint32_t pos = ((w >> 21) & 3u) * 16u;
        uint64_t imm16 = (w >> 5) & 0xFFFFu;
        uint32_t rd = w & 31u;
        const char *ty = is64 ? "i64" : "i32";
        uint64_t mask = is64 ? ~0ull : 0xFFFFFFFFull;
        uint32_t res = ir_tmp(c);
        if (opc == 0 || opc == 2) {
            uint64_t v = (opc == 0) ? ~(imm16 << pos) : (imm16 << pos);
            ir_emit(c, "  %%t%u = add %s 0, %llu\n", res, ty, (unsigned long long)(v & mask));
        } else if (opc == 3) {
            uint32_t old = ir_rd_gpr(c, is64, rd), m = ir_tmp(c);
            ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", m, ty, old, (unsigned long long)(~(0xFFFFull << pos) & mask));
            ir_emit(c, "  %%t%u = or %s %%t%u, %llu\n", res, ty, m, (unsigned long long)(imm16 << pos));
        } else {
            return false;
        }
        ir_wr_gpr(c, is64, rd, res);
        return true;
    }

    if ((w & 0x1F800000u) == 0x13000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint32_t immr = (w >> 16) & 0x3Fu;
        uint32_t imms = (w >> 10) & 0x3Fu;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rd = w & 31u;
        uint64_t wmask = 0, tmask = 0;
        if (opc == 3 || !decode_bitmasks((w >> 22) & 1u, imms, immr, is64, &wmask, &tmask)) {
            return false;
        }
        const char *ty = is64 ? "i64" : "i32";
        uint64_t all = is64 ? ~0ull : 0xFFFFFFFFull;
        wmask &= all;
        tmask &= all;
        uint32_t src = ir_rd_gpr(c, is64, rn);
        uint32_t rot = apply_shift(c, is64, src, 3u, immr);
        uint32_t res;
        if (opc == 1) {
            uint32_t dst = ir_rd_gpr(c, is64, rd);
            uint32_t bot = ir_tmp(c), d1 = ir_tmp(c), r1 = ir_tmp(c);
            ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", d1, ty, dst, (unsigned long long)((~wmask) & all));
            ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", r1, ty, rot, (unsigned long long)wmask);
            ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", bot, ty, d1, r1);
            uint32_t b1 = ir_tmp(c), d2 = ir_tmp(c);
            res = ir_tmp(c);
            ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", b1, ty, bot, (unsigned long long)tmask);
            ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", d2, ty, dst, (unsigned long long)((~tmask) & all));
            ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", res, ty, b1, d2);
        } else {
            uint32_t width = is64 ? 64u : 32u;
            if (imms >= immr && imms < width) {
                uint32_t lsh = width - 1u - imms;
                uint32_t rsh = lsh + immr;
                uint32_t cur = src;
                if (lsh != 0) {
                    uint32_t s = ir_tmp(c);
                    ir_emit(c, "  %%t%u = shl %s %%t%u, %u\n", s, ty, cur, lsh);
                    cur = s;
                }
                if (rsh != 0) {
                    uint32_t s = ir_tmp(c);
                    ir_emit(c, "  %%t%u = %s %s %%t%u, %u\n", s, (opc == 0) ? "ashr" : "lshr", ty, cur, rsh);
                    cur = s;
                }
                res = cur;
            } else {
                uint32_t bot = ir_tmp(c);
                ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", bot, ty, rot, (unsigned long long)(wmask & tmask));
                res = bot;
                if (opc == 0) {
                    uint32_t sbit = ir_tmp(c), sb1 = ir_tmp(c), top = ir_tmp(c), tm = ir_tmp(c);
                    res = ir_tmp(c);
                    ir_emit(c, "  %%t%u = lshr %s %%t%u, %u\n", sbit, ty, src, imms);
                    ir_emit(c, "  %%t%u = trunc %s %%t%u to i1\n", sb1, ty, sbit);
                    ir_emit(c, "  %%t%u = sext i1 %%t%u to %s\n", top, sb1, ty);
                    ir_emit(c, "  %%t%u = and %s %%t%u, %llu\n", tm, ty, top, (unsigned long long)((~tmask) & all));
                    ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", res, ty, bot, tm);
                }
            }
        }
        ir_wr_gpr(c, is64, rd, res);
        return true;
    }

    if ((w & 0x7FE0FC00u) == 0x1AC02000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t op2 = (w >> 10) & 3u;
        const char *ty = is64 ? "i64" : "i32";
        uint32_t a = ir_rd_gpr(c, is64, (w >> 5) & 31u);
        uint32_t b = ir_rd_gpr(c, is64, (w >> 16) & 31u);
        uint32_t amt = ir_tmp(c), res = ir_tmp(c);
        ir_emit(c, "  %%t%u = and %s %%t%u, %u\n", amt, ty, b, is64 ? 63u : 31u);
        if (op2 < 3u) {
            ir_emit(c, "  %%t%u = %s %s %%t%u, %%t%u\n", res, kShiftOp[op2], ty, a, amt);
        } else {
            uint32_t neg = ir_tmp(c), r2 = ir_tmp(c), lo = ir_tmp(c), hi = ir_tmp(c);
            ir_emit(c, "  %%t%u = sub %s 0, %%t%u\n", neg, ty, amt);
            ir_emit(c, "  %%t%u = and %s %%t%u, %u\n", r2, ty, neg, is64 ? 63u : 31u);
            ir_emit(c, "  %%t%u = lshr %s %%t%u, %%t%u\n", lo, ty, a, amt);
            ir_emit(c, "  %%t%u = shl %s %%t%u, %%t%u\n", hi, ty, a, r2);
            ir_emit(c, "  %%t%u = or %s %%t%u, %%t%u\n", res, ty, lo, hi);
        }
        ir_wr_gpr(c, is64, w & 31u, res);
        return true;
    }

    return lift_decode_int_cond(c, w);
}
