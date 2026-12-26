// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_internal.h"

#include <stdlib.h>
#include <string.h>

#define A64OPT_TINY_CALLEE_MAX_KEPT   8u
#define A64OPT_TINY_CALLEE_MAX_SCAN   16u
#define A64OPT_TINY_INLINE_MAX_PER_FN 16u

static bool always_code_cb(void *ctx, uint64_t va)
{
    (void)ctx;
    (void)va;
    return true;
}

static bool callee_touches_sp(uint32_t w)
{
    uint32_t op0 = (w >> 25) & 0xFu;
    /* ADD/SUB immediate: Rn is SP; Rd is SP when S=0. */
    if ((w & 0x1F800000u) == 0x11000000u) {
        bool s = ((w >> 29) & 1u) != 0;
        return ((w >> 5) & 31u) == 31u || (!s && (w & 31u) == 31u);
    }
    /* Logical immediate: Rd is SP when opc != 3 (not ANDS). */
    if ((w & 0x1F800000u) == 0x12000000u) {
        uint32_t opc = (w >> 29) & 3u;
        return opc != 3u && (w & 31u) == 31u;
    }
    /* ADD/SUB extended register: Rn is SP; Rd is SP when S=0. */
    if ((w & 0x1F200000u) == 0x0B200000u) {
        bool s = ((w >> 29) & 1u) != 0;
        return ((w >> 5) & 31u) == 31u || (!s && (w & 31u) == 31u);
    }
    /* Loads/stores (op0 x1x0) except literal loads: Rn == 31 is SP. */
    if ((op0 & 5u) == 4u && (w & 0x3B000000u) != 0x18000000u) {
        return ((w >> 5) & 31u) == 31u;
    }
    return false;
}

static bool decode_cond_br(uint32_t w, uint64_t pc, uint8_t *bt, uint64_t *tgt)
{
    bool uncond = false;
    if (!a64opt_decode_branch(w, pc, bt, tgt, &uncond) || uncond || *bt == BR_BL)
        return false;
    if (*bt == BR_BCOND && (w & 0xFu) == 0xFu)
        return false;
    return true;
}

static bool is_any_branch(uint32_t w)
{
    uint8_t bt;
    uint64_t tgt;
    return a64opt_decode_branch(w, 0, &bt, &tgt, NULL);
}

#define is_adr_or_adrp_w a64opt_is_adr_or_adrp
#define is_ldr_lit_w     a64opt_is_ldr_literal

static uint64_t abs_diff64(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

struct tiny_callee {
    struct a64opt_ir insns[A64OPT_TINY_CALLEE_MAX_KEPT];
    uint32_t ninsns;
    uint32_t early_rets;
};

static bool analyze_tiny_callee(const struct a64opt_func *fn, uint64_t callee_va, struct tiny_callee *out)
{
    memset(out, 0, sizeof(*out));
    if (!fn->in->lookup_callee || callee_va == fn->in->orig_va || (callee_va & 3u) != 0) {
        return false;
    }

    uint32_t max_w = 0;
    const uint32_t *cw = fn->in->lookup_callee(fn->in->lookup_ctx, callee_va, &max_w);
    if (!cw || max_w == 0) {
        return false;
    }

    uint32_t scan = max_w < A64OPT_TINY_CALLEE_MAX_SCAN ? max_w : A64OPT_TINY_CALLEE_MAX_SCAN;
    uint32_t ret_idx = UINT32_MAX;
    for (uint32_t i = 0; i < scan; i++) {
        if (a64opt_is_ret(cw[i])) {
            ret_idx = i;
            break;
        }
    }
    if (ret_idx == UINT32_MAX) {
        return false;
    }

    uint32_t n = ret_idx + 1u;
    uint64_t callee_end = callee_va + 4ull * n;

    /* Identify stripped dead PAC checks inside [0, ret_idx), ensuring no branch enters their interior. */
    uint8_t br_tgt[A64OPT_TINY_CALLEE_MAX_SCAN];
    uint8_t stripped[A64OPT_TINY_CALLEE_MAX_SCAN];
    uint32_t scratch[A64OPT_TINY_CALLEE_MAX_SCAN];
    memset(br_tgt, 0, sizeof(br_tgt));
    memset(stripped, 0, sizeof(stripped));
    memcpy(scratch, cw, n * sizeof(uint32_t));

    for (uint32_t i = 0; i < ret_idx; i++) {
        uint8_t bt = 0;
        uint64_t tgt = 0;
        if (decode_cond_br(cw[i], callee_va + 4ull * i, &bt, &tgt) && tgt >= callee_va && tgt < callee_end) {
            br_tgt[(tgt - callee_va) / 4u] = 1;
        }
    }

    struct a64x_code_map cm = {NULL, always_code_cb, 0, NULL};
    a64x_dead_checks(cw, scratch, n, callee_va, &cm, NULL, NULL);
    for (uint32_t i = 0; i < ret_idx;) {
        if (scratch[i] != cw[i] && (scratch[i] == 0x14000004u || scratch[i] == 0x14000006u)) {
            uint32_t clen = (scratch[i] == 0x14000004u) ? 4u : 6u;
            bool entered = false;
            for (uint32_t j = 1; j < clen && i + j < ret_idx; j++) {
                if (br_tgt[i + j]) {
                    entered = true;
                    break;
                }
            }
            if (!entered && i + clen <= ret_idx) {
                for (uint32_t j = 0; j < clen; j++) {
                    stripped[i + j] = 1;
                }
                i += clen;
                continue;
            }
        }
        if (a64x_is_pac_nop(cw[i]) || (cw[i] & 0xFFFFFF3Fu) == 0xD503241Fu || cw[i] == 0xD503201Fu) {
            stripped[i] = 1;
        }
        i++;
    }

    /* Earliest index whose remaining words before ret_idx are all stripped (valid early-return target). */
    uint32_t first_tail_ret = ret_idx;
    while (first_tail_ret > 0 && stripped[first_tail_ret - 1]) {
        first_tail_ret--;
    }

    for (uint32_t i = 0; i < ret_idx; i++) {
        if (stripped[i]) {
            continue;
        }
        if (out->ninsns >= A64OPT_TINY_CALLEE_MAX_KEPT) {
            return false;
        }
        uint32_t w = cw[i];
        uint64_t pc = callee_va + 4ull * i;

        if (w == 0 || a64x_unallocated(w) || a64opt_is_brk(w) || a64opt_is_call(w) || a64opt_is_br_indirect(w) ||
            a64opt_is_ret(w)) {
            return false;
        }

        struct a64opt_ir ir;
        memset(&ir, 0, sizeof(ir));
        ir.orig_idx = UINT32_MAX;
        ir.target_blk = -1;

        if (is_any_branch(w)) {
            uint8_t bt = 0;
            uint64_t tgt = 0;
            if (!decode_cond_br(w, pc, &bt, &tgt)) {
                return false;
            }
            if (tgt < callee_va + 4ull * first_tail_ret || tgt > callee_va + 4ull * ret_idx) {
                return false;
            }
            if ((bt == BR_CBZ || bt == BR_TBZ) && (w & 31u) == 30u) {
                return false;
            }
            ir.word = w;
            ir.kind = IR_BRANCH_INT;
            ir.br_type = bt;
            out->early_rets++;
            out->insns[out->ninsns++] = ir;
            continue;
        }

        enum a64x_class cls = a64x_classify(w);
        if (cls != A64X_OK) {
            uint32_t one = 0;
            if (!a64x_rewrite1(w, &one) || a64x_classify(one) != A64X_OK) {
                return false;
            }
            w = one;
        }

        if (callee_touches_sp(w)) {
            return false;
        }

        uint32_t gr = 0, gw = 0, vr = 0, vw = 0;
        if (!a64x_regs(w, &gr, &gw) || !a64x_vregs_public(w, &vr, &vw)) {
            return false;
        }
        if (((gr | gw) & (1u << 30)) != 0 || (gw & ((1u << 18) | (1u << 29))) != 0) {
            return false;
        }

        bool is_adrp = false;
        uint64_t tgt = 0;
        if (is_adr_or_adrp_w(w, pc, &is_adrp, &tgt)) {
            if (is_adrp) {
                if (abs_diff64(tgt, fn->in->clone_va) >= (7ull << 29)) {
                    return false;
                }
                ir.kind = IR_ADRP_EXT;
                ir.target_va = tgt;
            } else {
                if ((tgt >= callee_va && tgt < callee_end) || abs_diff64(tgt, fn->in->clone_va) >= (1ull << 19)) {
                    return false;
                }
                ir.kind = IR_ADR_EXT;
                ir.target_va = tgt;
            }
        } else if (is_ldr_lit_w(w, pc, &tgt)) {
            if ((tgt >= callee_va && tgt < callee_end) || abs_diff64(tgt, fn->in->clone_va) >= (1ull << 19)) {
                return false;
            }
            ir.kind = IR_LDR_LIT_EXT;
            ir.target_va = tgt;
        } else {
            ir.kind = IR_RAW;
        }
        ir.word = w;
        out->insns[out->ninsns++] = ir;
    }

    return true;
}

static bool splice_straight_callee(struct a64opt_blk *b, uint32_t bl_idx, const struct tiny_callee *tc)
{
    uint32_t new_n = b->ninsns - 1u + tc->ninsns;
    if (new_n > A64OPT_MAX_IR_PER_BLK) {
        return false;
    }
    struct a64opt_ir *ni = malloc((size_t)(new_n ? new_n : 1u) * sizeof(*ni));
    if (!ni) {
        return false;
    }
    uint32_t pos = 0;
    if (bl_idx > 0) {
        memcpy(ni, b->insns, bl_idx * sizeof(*ni));
        pos += bl_idx;
    }
    if (tc->ninsns > 0) {
        memcpy(ni + pos, tc->insns, tc->ninsns * sizeof(*ni));
        pos += tc->ninsns;
    }
    uint32_t tail = b->ninsns - bl_idx - 1u;
    if (tail > 0) {
        memcpy(ni + pos, b->insns + bl_idx + 1u, tail * sizeof(*ni));
        pos += tail;
    }
    free(b->insns);
    b->insns = ni;
    b->ninsns = pos;
    b->cap = new_n ? new_n : 1u;
    return true;
}

static bool splice_branching_callee(struct a64opt_func *fn, uint32_t bi, uint32_t bl_idx, const struct tiny_callee *tc)
{
    uint32_t need_blks = 1u + tc->early_rets;
    if (fn->nblks + need_blks >= A64OPT_MAX_BLOCKS) {
        return false;
    }

    int32_t post_id = a64opt_func_add_blk(fn);
    if (post_id < 0) {
        return false;
    }
    int32_t sub_ids[A64OPT_TINY_CALLEE_MAX_KEPT];
    for (uint32_t s = 0; s < tc->early_rets; s++) {
        sub_ids[s] = a64opt_func_add_blk(fn);
        if (sub_ids[s] < 0) {
            return false;
        }
    }

    /* Re-fetch b after a64opt_func_add_blk reallocations. */
    struct a64opt_blk *b = &fn->blks[bi];
    struct a64opt_blk *post = &fn->blks[post_id];
    post->succ[0] = b->succ[0];
    post->succ[1] = b->succ[1];
    post->ends_term = b->ends_term;
    post->reachable = b->reachable;
    post->is_cold = b->is_cold;

    for (uint32_t j = bl_idx + 1u; j < b->ninsns; j++) {
        if (!a64opt_blk_push(post, &b->insns[j])) {
            return false;
        }
    }

    /* Truncate b before the BL instruction. */
    b->ninsns = bl_idx;
    b->ends_term = false;

    uint32_t cur_id = bi;
    uint32_t sub_idx = 0;
    for (uint32_t i = 0; i < tc->ninsns; i++) {
        struct a64opt_ir ir = tc->insns[i];
        struct a64opt_blk *cb = &fn->blks[cur_id];
        if (ir.kind == IR_BRANCH_INT) {
            ir.target_blk = post_id;
            if (!a64opt_blk_push(cb, &ir)) {
                return false;
            }
            int32_t nxt = sub_ids[sub_idx++];
            cb->succ[0] = nxt;
            cb->succ[1] = post_id;
            cb->ends_term = false;
            cb->reachable = true;
            cur_id = (uint32_t)nxt;
            fn->blks[cur_id].reachable = true;
        } else {
            if (!a64opt_blk_push(cb, &ir)) {
                return false;
            }
        }
    }
    fn->blks[cur_id].succ[0] = post_id;
    fn->blks[cur_id].succ[1] = -1;
    fn->blks[cur_id].ends_term = false;
    fn->blks[cur_id].reachable = true;
    return true;
}

bool a64opt_inline_tiny_callees(struct a64opt_func *fn)
{
    if (!fn->in->enable_tiny_inline || !fn->in->lookup_callee) {
        return false;
    }

    bool changed = false;
    uint32_t inlined = 0;
    for (uint32_t bi = 0; bi < fn->nblks && inlined < A64OPT_TINY_INLINE_MAX_PER_FN; bi++) {
        if (!fn->blks[bi].reachable || fn->blks[bi].is_cold) {
            continue;
        }
        for (uint32_t k = 0; k < fn->blks[bi].ninsns && inlined < A64OPT_TINY_INLINE_MAX_PER_FN;) {
            struct a64opt_ir *ir = &fn->blks[bi].insns[k];
            if (ir->kind != IR_BRANCH_EXT || ir->br_type != BR_BL || !(ir->gpr_dead & (1u << 30))) {
                k++;
                continue;
            }
            struct tiny_callee tc;
            if (!analyze_tiny_callee(fn, ir->target_va, &tc)) {
                k++;
                continue;
            }
            if (tc.early_rets == 0) {
                if (!splice_straight_callee(&fn->blks[bi], k, &tc)) {
                    k++;
                    continue;
                }
                fn->stats.callees_inlined++;
                inlined++;
                changed = true;
                k += tc.ninsns;
            } else {
                if (!splice_branching_callee(fn, bi, k, &tc)) {
                    k++;
                    continue;
                }
                fn->stats.callees_inlined++;
                inlined++;
                changed = true;
                /* Tail moved into post_blk (a higher block id), which the outer loop will visit. */
                break;
            }
        }
    }
    return changed;
}
