// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_fp16_decode.h"
#include "a64opt_internal.h"

#include <stdlib.h>
#include <string.h>

#define DOM_WORDS ((A64OPT_MAX_BLOCKS + 63u) / 64u)

static bool pick_free_vreg(uint32_t *avail, uint32_t *out_reg)
{
    uint32_t order_masks[3] = {0xFFFF0000u, 0x000000FFu, 0x0000FF00u};
    for (int pass = 0; pass < 3; pass++) {
        uint32_t m = *avail & order_masks[pass];
        if (m) {
            uint32_t r = (uint32_t)__builtin_ctz(m);
            *avail &= ~(1u << r);
            *out_reg = r;
            return true;
        }
    }
    return false;
}

static bool insn_vreg_touch(uint32_t w, uint32_t *vr, uint32_t *vw)
{
    if (!a64x_vregs_public(w, vr, vw)) {
        return false;
    }
    /* Scalar FCMP/FCMPE Rn, #0.0 has Rm=0; clear the conservative v0 bit from a64x_vregs_public. */
    if ((w & 0xFF20FC07u) == 0x1E202000u && ((w >> 3) & 1u) != 0 && ((w >> 16) & 31u) == 0) {
        *vr = 1u << ((w >> 5) & 31u);
        *vw = 0;
    }
    return true;
}

struct nat_loop {
    uint32_t hdr;
    uint32_t size;
};

static int cmp_nat_loop_desc(const void *a, const void *b)
{
    const struct nat_loop *x = a, *y = b;
    if (x->size != y->size) {
        return x->size > y->size ? -1 : 1;
    }
    return x->hdr < y->hdr ? -1 : x->hdr > y->hdr;
}

static bool dom_has(const uint64_t *dom, uint32_t b, uint32_t d)
{
    return (dom[(size_t)b * DOM_WORDS + (d >> 6)] & (1ull << (d & 63u))) != 0;
}

static uint64_t *compute_dominators(const struct a64opt_func *fn)
{
    uint32_t nb = fn->nblks;
    uint32_t dw = (nb + 63u) / 64u;
    uint64_t *dom = calloc((size_t)nb * DOM_WORDS, sizeof(uint64_t));
    if (!dom) {
        return NULL;
    }
    uint64_t all_reach[DOM_WORDS];
    memset(all_reach, 0, sizeof(all_reach));
    for (uint32_t i = 0; i < nb; i++) {
        if (fn->blks[i].reachable) {
            all_reach[i >> 6] |= 1ull << (i & 63u);
        }
    }
    dom[0] = 1ull;
    for (uint32_t i = 1; i < nb; i++) {
        if (fn->blks[i].reachable) {
            memcpy(&dom[(size_t)i * DOM_WORDS], all_reach, dw * sizeof(uint64_t));
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 1; b < nb; b++) {
            if (!fn->blks[b].reachable) {
                continue;
            }
            uint64_t next[DOM_WORDS];
            bool first = true;
            for (uint32_t p = 0; p < nb; p++) {
                if (!fn->blks[p].reachable) {
                    continue;
                }
                if (fn->blks[p].succ[0] != (int32_t)b && fn->blks[p].succ[1] != (int32_t)b) {
                    continue;
                }
                if (first) {
                    memcpy(next, &dom[(size_t)p * DOM_WORDS], dw * sizeof(uint64_t));
                    first = false;
                } else {
                    for (uint32_t w = 0; w < dw; w++) {
                        next[w] &= dom[(size_t)p * DOM_WORDS + w];
                    }
                }
            }
            if (first) {
                continue;
            }
            next[b >> 6] |= 1ull << (b & 63u);
            if (memcmp(next, &dom[(size_t)b * DOM_WORDS], dw * sizeof(uint64_t)) != 0) {
                memcpy(&dom[(size_t)b * DOM_WORDS], next, dw * sizeof(uint64_t));
                changed = true;
            }
        }
    }
    return dom;
}

static uint32_t collect_loop_body(const struct a64opt_func *fn, const uint64_t *dom, uint32_t h_id,
                                  uint8_t in_loop[A64OPT_MAX_BLOCKS])
{
    memset(in_loop, 0, A64OPT_MAX_BLOCKS);
    uint32_t stack[A64OPT_MAX_BLOCKS];
    uint32_t sp = 0;
    uint32_t count = 0;

    for (uint32_t b = 0; b < fn->nblks; b++) {
        if (!fn->blks[b].reachable) {
            continue;
        }
        if ((fn->blks[b].succ[0] == (int32_t)h_id || fn->blks[b].succ[1] == (int32_t)h_id) && dom_has(dom, b, h_id)) {
            if (!in_loop[h_id]) {
                in_loop[h_id] = 1;
                count++;
            }
            if (!in_loop[b]) {
                in_loop[b] = 1;
                count++;
                stack[sp++] = b;
            }
        }
    }
    while (sp > 0) {
        uint32_t cur = stack[--sp];
        for (uint32_t p = 0; p < fn->nblks; p++) {
            if (!fn->blks[p].reachable || in_loop[p]) {
                continue;
            }
            if (fn->blks[p].succ[0] == (int32_t)cur || fn->blks[p].succ[1] == (int32_t)cur) {
                in_loop[p] = 1;
                count++;
                stack[sp++] = p;
            }
        }
    }
    return count;
}

static bool try_lift_natural_loop(struct a64opt_func *fn, uint32_t h_id, uint8_t in_loop[A64OPT_MAX_BLOCKS],
                                  uint32_t loop_size)
{
    uint32_t orig_nblks = fn->nblks;
    int32_t exits[A64OPT_MAX_BLOCKS];
    uint32_t nexits = 0;
    uint32_t loop_v_used = 0;
    uint32_t loop_v_live = 0;

    enum fp16_mode mode = FP16_MODE_NONE;
    uint32_t promoted = 0;
    uint32_t fp16_op_count = 0;
    bool need_vtmp = false;
    bool need_vtmp2 = false;

    for (uint32_t bi = 0; bi < orig_nblks; bi++) {
        if (!in_loop[bi]) {
            continue;
        }
        const struct a64opt_blk *b = &fn->blks[bi];
        if (!b->reachable || b->is_cold || b->ends_term) {
            return false;
        }
        loop_v_live |= b->vreg_live_in | b->vreg_live_out;
        for (int s = 0; s < 2; s++) {
            int32_t nxt = b->succ[s];
            if (nxt >= 0 && !in_loop[nxt]) {
                bool dup = false;
                for (uint32_t ei = 0; ei < nexits; ei++) {
                    if (exits[ei] == nxt) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    exits[nexits++] = nxt;
                }
            }
        }
        for (uint32_t k = 0; k < b->ninsns; k++) {
            const struct a64opt_ir *ir = &b->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            if ((ir->flags & IR_FLAG_FP16_LIFTED) != 0 || a64opt_is_call(ir->word)) {
                return false;
            }
            uint32_t vr = 0, vw = 0;
            if (!insn_vreg_touch(ir->word, &vr, &vw)) {
                return false;
            }
            loop_v_used |= vr | vw;

            if (ir->kind == IR_STUB_SITE && a64x_classify(ir->word) == A64X_FP16) {
                struct fp16_decoded dec;
                if (!a64opt_decode_fp16_loop_op(ir->word, &dec)) {
                    return false;
                }
                if (mode == FP16_MODE_NONE) {
                    mode = dec.mode;
                } else if (mode != dec.mode) {
                    return false;
                }
                switch (dec.kind) {
                case OP_THREE_SAME:
                case OP_BY_ELEM:
                    promoted |= (1u << dec.d) | (1u << dec.n) | (1u << dec.m);
                    if (dec.kind == OP_BY_ELEM) {
                        need_vtmp = true;
                    }
                    break;
                case OP_TWO_MISC:
                case OP_SCALAR_1SRC:
                    promoted |= (1u << dec.d) | (1u << dec.n);
                    break;
                case OP_SCALAR_2SRC:
                case OP_SCALAR_FCSEL:
                    promoted |= (1u << dec.d) | (1u << dec.n) | (1u << dec.m);
                    break;
                case OP_SCALAR_3SRC:
                    promoted |= (1u << dec.d) | (1u << dec.n) | (1u << dec.m) | (1u << dec.a);
                    break;
                case OP_SCALAR_CMP:
                    promoted |= (1u << dec.n) | (dec.cmp_zero ? 0u : (1u << dec.m));
                    break;
                case OP_SCALAR_FCCMP:
                    promoted |= (1u << dec.n) | (1u << dec.m);
                    break;
                case OP_SCALAR_FMOV_IMM:
                case OP_SCALAR_INT_TO_H:
                case OP_ZERO_SCALAR:
                    promoted |= 1u << dec.d;
                    break;
                case OP_SCALAR_H_TO_INT:
                    promoted |= 1u << dec.n;
                    break;
                default:
                    return false;
                }
                fp16_op_count++;
            }
        }
    }

    if (fp16_op_count == 0 || promoted == 0 || nexits == 0) {
        return false;
    }

    bool grew = true;
    while (grew) {
        grew = false;
        for (uint32_t bi = 0; bi < orig_nblks; bi++) {
            if (!in_loop[bi]) {
                continue;
            }
            const struct a64opt_blk *b = &fn->blks[bi];
            for (uint32_t k = 0; k < b->ninsns; k++) {
                const struct a64opt_ir *ir = &b->insns[k];
                if (ir->kind == IR_DELETED) {
                    continue;
                }
                struct fp16_decoded dec;
                if (a64opt_decode_fp16_loop_op(ir->word, &dec) && (dec.kind == OP_MOV_VEC || dec.kind == OP_DUP_ELEM)) {
                    uint32_t pair = (1u << dec.d) | (1u << dec.n);
                    if ((promoted & pair) && (promoted & pair) != pair) {
                        if (!a64opt_fp16_mode_compat(mode, &dec)) {
                            return false;
                        }
                        promoted |= pair;
                        grew = true;
                    }
                }
            }
        }
    }

    for (uint32_t bi = 0; bi < orig_nblks; bi++) {
        if (!in_loop[bi]) {
            continue;
        }
        const struct a64opt_blk *b = &fn->blks[bi];
        for (uint32_t k = 0; k < b->ninsns; k++) {
            const struct a64opt_ir *ir = &b->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            uint32_t vr = 0, vw = 0;
            insn_vreg_touch(ir->word, &vr, &vw);
            if (!((vr | vw) & promoted)) {
                continue;
            }
            struct fp16_decoded dec;
            if (!a64opt_decode_fp16_loop_op(ir->word, &dec) || !a64opt_fp16_mode_compat(mode, &dec)) {
                return false;
            }
            switch (dec.kind) {
            case OP_SCALAR_CVT_FROM_H:
                if (!(promoted & (1u << dec.n)) || (promoted & (1u << dec.d))) {
                    return false;
                }
                break;
            case OP_SCALAR_CVT_TO_H:
                if (!(promoted & (1u << dec.d)) || (promoted & (1u << dec.n))) {
                    return false;
                }
                break;
            case OP_STR_VEC:
            case OP_STR_H:
                need_vtmp = true;
                break;
            case OP_STP_VEC:
                need_vtmp = true;
                if ((promoted & (1u << dec.d)) && (promoted & (1u << dec.d2)) && dec.d != dec.d2) {
                    need_vtmp2 = true;
                }
                break;
            default:
                break;
            }
        }
    }

    uint32_t exits_v_live = 0;
    for (uint32_t ei = 0; ei < nexits; ei++) {
        exits_v_live |= fn->blks[exits[ei]].vreg_live_in;
    }

    /* Never allocate callee-saved v8..v15 as extra scratch registers. */
    uint32_t avail_v = ~(loop_v_used | loop_v_live | exits_v_live);
    avail_v &= ~0x0000FF00u;

    uint32_t vtmp = 0, vtmp2 = 0;
    if (need_vtmp && !pick_free_vreg(&avail_v, &vtmp)) {
        return false;
    }
    if (need_vtmp2 && !pick_free_vreg(&avail_v, &vtmp2)) {
        return false;
    }

    uint32_t hi_reg[32];
    memset(hi_reg, 0, sizeof(hi_reg));
    if (mode == FP16_MODE_8H) {
        for (uint32_t v = 0; v < 32; v++) {
            if ((promoted & (1u << v)) && !pick_free_vreg(&avail_v, &hi_reg[v])) {
                return false;
            }
        }
    }

    uint32_t need_widen = promoted & fn->blks[h_id].vreg_live_in;
    uint32_t exit_narrow[A64OPT_MAX_BLOCKS];
    uint32_t n_exit_tramps = 0;
    for (uint32_t ei = 0; ei < nexits; ei++) {
        exit_narrow[ei] = promoted & fn->blks[exits[ei]].vreg_live_in;
        if (exit_narrow[ei]) {
            n_exit_tramps++;
        }
    }

    uint32_t need_blks = (need_widen ? 1u : 0u) + n_exit_tramps;
    if (fn->nblks + need_blks >= A64OPT_MAX_BLOCKS) {
        return false;
    }

    int32_t pre_id = need_widen ? a64opt_func_add_blk(fn) : -1;
    if (need_widen && pre_id < 0) {
        return false;
    }
    int32_t ext_ids[A64OPT_MAX_BLOCKS];
    for (uint32_t ei = 0; ei < nexits; ei++) {
        if (exit_narrow[ei]) {
            ext_ids[ei] = a64opt_func_add_blk(fn);
            if (ext_ids[ei] < 0) {
                return false;
            }
        } else {
            ext_ids[ei] = -1;
        }
    }

    uint32_t hdr_id = h_id;
    if (pre_id >= 0 && h_id == 0) {
        struct a64opt_blk saved_h = fn->blks[0];
        fn->blks[pre_id] = saved_h;
        memset(&fn->blks[0], 0, sizeof(fn->blks[0]));
        fn->blks[0].succ[0] = pre_id;
        fn->blks[0].succ[1] = -1;
        fn->blks[0].reachable = true;
        hdr_id = (uint32_t)pre_id;
        pre_id = 0;
        in_loop[0] = 0;
        in_loop[hdr_id] = 1;
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (!in_loop[bi]) {
                continue;
            }
            struct a64opt_blk *b = &fn->blks[bi];
            for (int s = 0; s < 2; s++) {
                if (b->succ[s] == 0) {
                    b->succ[s] = (int32_t)hdr_id;
                }
            }
            for (uint32_t k = 0; k < b->ninsns; k++) {
                if (b->insns[k].kind == IR_BRANCH_INT && b->insns[k].target_blk == 0) {
                    b->insns[k].target_blk = (int32_t)hdr_id;
                }
            }
        }
    } else if (pre_id >= 0) {
        fn->blks[pre_id].succ[0] = (int32_t)hdr_id;
        fn->blks[pre_id].succ[1] = -1;
        fn->blks[pre_id].reachable = true;
        for (uint32_t bi = 0; bi < orig_nblks; bi++) {
            if (in_loop[bi]) {
                continue;
            }
            struct a64opt_blk *pb = &fn->blks[bi];
            for (int s = 0; s < 2; s++) {
                if (pb->succ[s] == (int32_t)hdr_id) {
                    pb->succ[s] = pre_id;
                }
            }
            for (uint32_t k = 0; k < pb->ninsns; k++) {
                if (pb->insns[k].kind == IR_BRANCH_INT && pb->insns[k].target_blk == (int32_t)hdr_id) {
                    pb->insns[k].target_blk = pre_id;
                }
            }
        }
    }

    if (pre_id >= 0) {
        for (uint32_t v = 0; v < 32; v++) {
            if ((need_widen & (1u << v)) && !a64opt_fp16_push_widen(&fn->blks[pre_id], mode, v, hi_reg)) {
                return false;
            }
        }
    }

    for (uint32_t ei = 0; ei < nexits; ei++) {
        int32_t tid = ext_ids[ei];
        if (tid < 0) {
            continue;
        }
        int32_t dst = exits[ei];
        fn->blks[tid].succ[0] = dst;
        fn->blks[tid].succ[1] = -1;
        fn->blks[tid].reachable = true;
        for (uint32_t v = 0; v < 32; v++) {
            if ((exit_narrow[ei] & (1u << v)) && !a64opt_fp16_push_narrow(&fn->blks[tid], mode, v, v, hi_reg)) {
                return false;
            }
        }
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (!in_loop[bi]) {
                continue;
            }
            struct a64opt_blk *b = &fn->blks[bi];
            for (int s = 0; s < 2; s++) {
                if (b->succ[s] == dst) {
                    b->succ[s] = tid;
                }
            }
            for (uint32_t k = 0; k < b->ninsns; k++) {
                if (b->insns[k].kind == IR_BRANCH_INT && b->insns[k].target_blk == dst) {
                    b->insns[k].target_blk = tid;
                }
            }
        }
    }

    for (uint32_t bi = 0; bi < fn->nblks; bi++) {
        if (!in_loop[bi]) {
            continue;
        }
        struct a64opt_blk *body = &fn->blks[bi];
        struct a64opt_blk nb;
        memset(&nb, 0, sizeof(nb));
        nb.succ[0] = body->succ[0];
        nb.succ[1] = body->succ[1];
        nb.reachable = body->reachable;
        nb.is_cold = body->is_cold;
        nb.ends_term = body->ends_term;

        for (uint32_t k = 0; k < body->ninsns; k++) {
            const struct a64opt_ir *ir = &body->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            uint32_t vr = 0, vw = 0;
            insn_vreg_touch(ir->word, &vr, &vw);
            if (!((vr | vw) & promoted)) {
                if (!a64opt_blk_push(&nb, ir)) {
                    free(nb.insns);
                    return false;
                }
                continue;
            }
            struct fp16_decoded dec;
            a64opt_decode_fp16_loop_op(ir->word, &dec);
            if (!a64opt_fp16_emit_lifted(&nb, ir, &dec, mode, promoted, hi_reg, vtmp, vtmp2)) {
                free(nb.insns);
                return false;
            }
        }
        free(body->insns);
        *body = nb;
    }

    fn->stats.fp16_loops_lifted++;
    fn->stats.fp16_loop_ops_lifted += fp16_op_count;
    if (mode == FP16_MODE_1H) {
        fn->stats.fp16_scalar_loops_lifted++;
    }
    if (loop_size > 1u) {
        fn->stats.fp16_multiblock_loops_lifted++;
    }
    return true;
}

bool a64opt_lift_fp16_loops(struct a64opt_func *fn)
{
    bool lifted_any = false;
    for (;;) {
        uint64_t *dom = compute_dominators(fn);
        if (!dom) {
            break;
        }
        struct nat_loop loops[A64OPT_MAX_BLOCKS];
        uint32_t nloops = 0;
        uint8_t in_loop[A64OPT_MAX_BLOCKS];

        for (uint32_t h = 0; h < fn->nblks; h++) {
            if (!fn->blks[h].reachable || fn->blks[h].is_cold) {
                continue;
            }
            uint32_t sz = collect_loop_body(fn, dom, h, in_loop);
            if (sz > 0) {
                loops[nloops++] = (struct nat_loop){h, sz};
            }
        }
        if (nloops > 1) {
            qsort(loops, nloops, sizeof(loops[0]), cmp_nat_loop_desc);
        }

        bool lifted_one = false;
        for (uint32_t li = 0; li < nloops; li++) {
            uint32_t hdr = loops[li].hdr;
            uint32_t sz = collect_loop_body(fn, dom, hdr, in_loop);
            if (sz > 0 && try_lift_natural_loop(fn, hdr, in_loop, sz)) {
                lifted_one = true;
                lifted_any = true;
                break;
            }
            if (sz > 1u && (fn->blks[hdr].succ[0] == (int32_t)hdr || fn->blks[hdr].succ[1] == (int32_t)hdr)) {
                memset(in_loop, 0, A64OPT_MAX_BLOCKS);
                in_loop[hdr] = 1;
                if (try_lift_natural_loop(fn, hdr, in_loop, 1u)) {
                    lifted_one = true;
                    lifted_any = true;
                    break;
                }
            }
        }
        free(dom);
        if (!lifted_one) {
            break;
        }
        a64opt_compute_reach_and_cold(fn);
        a64opt_compute_liveness(fn);
    }
    return lifted_any;
}
