// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_internal.h"

void a64opt_compute_reach_and_cold(struct a64opt_func *fn)
{
    for (uint32_t i = 0; i < fn->nblks; i++) {
        fn->blks[i].reachable = false;
        fn->blks[i].is_cold = false;
    }
    if (fn->nblks == 0) {
        return;
    }
    uint32_t stack[A64OPT_MAX_BLOCKS];
    uint32_t sp = 0;
    fn->blks[0].reachable = true;
    stack[sp++] = 0;
    while (sp > 0) {
        uint32_t bi = stack[--sp];
        for (int s = 0; s < 2; s++) {
            int32_t nxt = fn->blks[bi].succ[s];
            if (nxt >= 0 && !fn->blks[nxt].reachable) {
                fn->blks[nxt].reachable = true;
                stack[sp++] = (uint32_t)nxt;
            }
        }
    }

    for (uint32_t i = 1; i < fn->nblks; i++) {
        struct a64opt_blk *b = &fn->blks[i];
        if (!b->reachable) {
            continue;
        }
        for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
            if (b->insns[k].kind != IR_DELETED) {
                if (a64opt_is_brk(b->insns[k].word)) {
                    b->is_cold = true;
                }
                break;
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 1; i < fn->nblks; i++) {
            struct a64opt_blk *b = &fn->blks[i];
            if (!b->reachable || b->is_cold || b->ends_term) {
                continue;
            }
            bool has_succ = false;
            bool all_cold = true;
            for (int s = 0; s < 2; s++) {
                if (b->succ[s] >= 0) {
                    has_succ = true;
                    if (!fn->blks[b->succ[s]].is_cold) {
                        all_cold = false;
                    }
                }
            }
            if (has_succ && all_cold) {
                b->is_cold = true;
                changed = true;
            }
        }
    }
}

static void ir_reg_use_def(const struct a64opt_ir *ir, uint32_t *gr, uint32_t *gw, uint32_t *vr, uint32_t *vw)
{
    if (ir->kind == IR_DELETED) {
        *gr = 0;
        *gw = 0;
        *vr = 0;
        *vw = 0;
        return;
    }
    uint32_t w = ir->word;
    if ((ir->kind == IR_BRANCH_EXT && ir->br_type == BR_BL) || a64opt_is_call(w)) {
        if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
            uint32_t rn = (w >> 5) & 31u;
            uint32_t rn_bit = rn < 31u ? (1u << rn) : 0u;
            uint32_t clob = (1u << 16) | (1u << 17) | (1u << 30);
            *gr = (0x7FFFFFFFu & ~clob) | rn_bit;
            *gw = clob & ~rn_bit;
        } else if ((w & 0xFC000000u) == 0x94000000u) {
            *gr = 0x7FFFFFFFu & ~(1u << 30);
            *gw = 1u << 30;
        } else {
            *gr = 0x7FFFFFFFu;
            *gw = 0;
        }
        *vr = 0xFFFFFFFFu;
        *vw = 0;
        return;
    }
    if (a64opt_is_ret(w)) {
        *gr = 1u << 30;
        *gw = 0;
        *vr = 0;
        *vw = 0;
        return;
    }
    if (a64opt_is_brk(w) || w == 0xD503201Fu) {
        *gr = 0;
        *gw = 0;
        *vr = 0;
        *vw = 0;
        return;
    }
    if (ir->kind == IR_BRANCH_INT || (ir->kind == IR_BRANCH_EXT && ir->br_type == BR_B)) {
        *gw = 0;
        *vr = 0;
        *vw = 0;
        if (ir->br_type == BR_CBZ || ir->br_type == BR_TBZ) {
            uint32_t rt = w & 31u;
            *gr = rt < 31u ? (1u << rt) : 0;
        } else {
            *gr = 0;
        }
        return;
    }
    if (!a64x_regs(w, gr, gw)) {
        *gr = 0x7FFFFFFFu;
        *gw = 0;
    }
    if (!a64x_vregs_public(w, vr, vw)) {
        *vr = 0xFFFFFFFFu;
        *vw = 0;
    }
    if (a64x_classify(w) == A64X_JSCVT) {
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        *gr = 0;
        *gw = rd < 31u ? (1u << rd) : 0;
        *vr = 1u << rn;
        *vw = 0;
    }
}

static void block_exit_live(const struct a64opt_func *fn, const struct a64opt_blk *b, uint32_t *g_out, uint32_t *v_out)
{
    const struct a64opt_ir *last = NULL;
    for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
        if (b->insns[k].kind != IR_DELETED) {
            last = &b->insns[k];
            break;
        }
    }
    if (last && a64opt_is_ret(last->word)) {
        /*
         * Plain RET without a PAC-LR frame may be an LLVM MachineOutliner function returning
         * live values in x9..x17; preserve_most/preserve_all may use PAC-LR and still preserve
         * x9..x15. Only x16/x17 (IP0/IP1) are guaranteed dead on an authenticated-LR return.
         */
        *g_out = fn->has_pac_lr ? 0x3FFCFFFFu : 0x3FFFFFFFu;
        *v_out = 0x0000FFFFu;
        return;
    }
    if (last && last->kind == IR_BRANCH_EXT && last->br_type == BR_B) {
        *g_out = 0x7FFFFFFFu;
        *v_out = 0xFFFFFFFFu;
        return;
    }
    *g_out = 0x7FFFFFFFu;
    *v_out = 0xFFFFFFFFu;
}

void a64opt_compute_liveness(struct a64opt_func *fn)
{
    for (uint32_t i = 0; i < fn->nblks; i++) {
        fn->blks[i].gpr_live_in = 0;
        fn->blks[i].gpr_live_out = 0;
        fn->blks[i].vreg_live_in = 0;
        fn->blks[i].vreg_live_out = 0;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int32_t bi = (int32_t)fn->nblks - 1; bi >= 0; bi--) {
            struct a64opt_blk *b = &fn->blks[bi];
            if (!b->reachable) {
                continue;
            }
            uint32_t gl = 0, vl = 0;
            if (b->ends_term) {
                block_exit_live(fn, b, &gl, &vl);
            } else {
                for (int s = 0; s < 2; s++) {
                    if (b->succ[s] >= 0) {
                        gl |= fn->blks[b->succ[s]].gpr_live_in;
                        vl |= fn->blks[b->succ[s]].vreg_live_in;
                    }
                }
            }
            b->gpr_live_out = gl;
            b->vreg_live_out = vl;

            for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
                struct a64opt_ir *ir = &b->insns[k];
                ir->gpr_dead = (~gl) & 0x7FFFFFFFu & ~((1u << 18) | (1u << 29));
                ir->vreg_dead = ~vl;
                uint32_t gr = 0, gw = 0, vr = 0, vw = 0;
                ir_reg_use_def(ir, &gr, &gw, &vr, &vw);
                gl = (gl & ~gw) | gr;
                vl = (vl & ~vw) | vr;
            }
            if (gl != b->gpr_live_in || vl != b->vreg_live_in) {
                b->gpr_live_in = gl;
                b->vreg_live_in = vl;
                changed = true;
            }
        }
    }
}
