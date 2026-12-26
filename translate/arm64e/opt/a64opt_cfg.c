// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_internal.h"

#include <stdlib.h>
#include <string.h>

static bool always_code(void *ctx, uint64_t va)
{
    (void)ctx;
    (void)va;
    return true;
}

bool a64opt_blk_push(struct a64opt_blk *b, const struct a64opt_ir *ir)
{
    if (b->ninsns >= A64OPT_MAX_IR_PER_BLK) {
        return false;
    }
    if (b->ninsns == b->cap) {
        uint32_t nc = b->cap ? b->cap * 2u : 16u;
        struct a64opt_ir *ni = realloc(b->insns, nc * sizeof(*ni));
        if (!ni) {
            return false;
        }
        b->insns = ni;
        b->cap = nc;
    }
    b->insns[b->ninsns++] = *ir;
    return true;
}

int32_t a64opt_func_add_blk(struct a64opt_func *fn)
{
    if (fn->nblks >= A64OPT_MAX_BLOCKS) {
        return -1;
    }
    if (fn->nblks == fn->cap_blks) {
        uint32_t nc = fn->cap_blks ? fn->cap_blks * 2u : 32u;
        struct a64opt_blk *nb = realloc(fn->blks, nc * sizeof(*nb));
        if (!nb) {
            return -1;
        }
        fn->blks = nb;
        fn->cap_blks = nc;
    }
    int32_t id = (int32_t)fn->nblks++;
    memset(&fn->blks[id], 0, sizeof(fn->blks[id]));
    fn->blks[id].succ[0] = -1;
    fn->blks[id].succ[1] = -1;
    return id;
}

void a64opt_func_free(struct a64opt_func *fn)
{
    if (!fn) {
        return;
    }
    for (uint32_t i = 0; i < fn->nblks; i++) {
        free(fn->blks[i].insns);
    }
    free(fn->blks);
    fn->blks = NULL;
    fn->nblks = 0;
    fn->cap_blks = 0;
}

#define decode_branch  a64opt_decode_branch
#define is_ldr_literal a64opt_is_ldr_literal
#define is_adr_or_adrp a64opt_is_adr_or_adrp

enum a64opt_rc a64opt_build_cfg(const struct a64opt_fn_in *in, struct a64opt_func *fn)
{
    memset(fn, 0, sizeof(*fn));
    fn->in = in;
    if (!in || !in->words || in->nwords == 0 || in->nwords > A64OPT_MAX_ORIG_WORDS) {
        return A64OPT_REJECT_UNSAFE;
    }
    fn->stats.orig_words = in->nwords;
    {
        uint32_t e = 0;
        if (e < in->nwords && (in->words[e] & 0xFFFFFF3Fu) == 0xD503241Fu) {
            e++;
        }
        if (e < in->nwords && (in->words[e] == 0xD503237Fu || in->words[e] == 0xD503233Fu)) {
            fn->has_pac_lr = true;
        }
        for (uint32_t i = 0; !fn->has_pac_lr && i < in->nwords; i++) {
            uint32_t w = in->words[i];
            if (w == 0xD50323FFu || w == 0xD50323BFu || w == 0xD65F0BFFu || w == 0xD65F0FFFu) {
                fn->has_pac_lr = true;
            }
        }
    }

    const uint32_t n = in->nwords;
    const uint64_t lo = in->orig_va;
    const uint64_t hi = lo + 4ull * n;

    uint8_t *dead_chk = calloc(n, 1);
    uint8_t *is_leader = calloc(n + 1, 1);
    uint8_t *int_target = calloc(n, 1);
    int32_t *idx_to_blk = malloc(n * sizeof(*idx_to_blk));
    uint32_t *scratch = malloc(n * sizeof(*scratch));
    if (!dead_chk || !is_leader || !int_target || !idx_to_blk || !scratch) {
        free(dead_chk);
        free(is_leader);
        free(int_target);
        free(idx_to_blk);
        free(scratch);
        return A64OPT_ERR_OOM;
    }

    /* Pre-scan internal branch targets so we never delete an entered interior word of a dead check. */
    for (uint32_t i = 0; i < n; i++) {
        uint8_t bt = 0;
        uint64_t tgt = 0;
        bool uncond = false;
        if (decode_branch(in->words[i], lo + 4ull * i, &bt, &tgt, &uncond) && bt != BR_BL && tgt >= lo && tgt < hi) {
            uint32_t ti = (uint32_t)((tgt - lo) / 4u);
            int_target[ti] = 1;
        }
    }

    /* Recognize whole-function dead PAC failure checks cleanly before block splitting. */
    memcpy(scratch, in->words, n * sizeof(*scratch));
    struct a64x_code_map cm = {NULL, always_code, 0, NULL};
    for (uint32_t off = 0; off < n; off += 1024u) {
        uint32_t chunk = (n - off < 1024u) ? (n - off) : 1024u;
        a64x_dead_checks(in->words + off, scratch + off, chunk, lo + 4ull * off, &cm, NULL, NULL);
    }
    for (uint32_t i = 0; i < n;) {
        if (scratch[i] != in->words[i] && (scratch[i] == 0x14000004u || scratch[i] == 0x14000006u)) {
            uint32_t clen = (scratch[i] == 0x14000004u) ? 4u : 6u;
            bool interior_entered = false;
            for (uint32_t j = 1; j < clen && i + j < n; j++) {
                if (int_target[i + j]) {
                    interior_entered = true;
                    break;
                }
            }
            if (!interior_entered && i + clen <= n) {
                for (uint32_t j = 0; j < clen; j++) {
                    dead_chk[i + j] = 1;
                }
                fn->stats.dead_checks_deleted++;
                i += clen;
                continue;
            }
        }
        i++;
    }

    /* Safety scan and basic-block leader discovery. */
    is_leader[0] = 1;
    enum a64opt_rc rc = A64OPT_OK;
    for (uint32_t i = 0; i < n; i++) {
        if (dead_chk[i]) {
            continue;
        }
        uint32_t w = in->words[i];
        uint64_t pc = lo + 4ull * i;

        if (w == 0 || a64x_unallocated(w)) {
            rc = A64OPT_REJECT_UNSAFE;
            break;
        }
        if (a64opt_is_br_indirect(w)) {
            rc = A64OPT_REJECT_UNSAFE;
            break;
        }
        if (!in->allow_calls && a64opt_is_call(w)) {
            rc = A64OPT_REJECT_UNSAFE;
            break;
        }
        enum a64x_class cls = a64x_classify(w);
        if (cls != A64X_OK && !a64x_class_is_baseline(cls) && cls != A64X_SB) {
            rc = A64OPT_REJECT_UNSAFE;
            break;
        }

        uint64_t tgt = 0;
        bool is_adrp = false;
        if (is_adr_or_adrp(w, pc, &is_adrp, &tgt)) {
            if (!is_adrp && tgt >= lo && tgt < hi) {
                rc = A64OPT_REJECT_UNSAFE;
                break;
            }
        } else if (is_ldr_literal(w, pc, &tgt)) {
            if (tgt >= lo && tgt < hi) {
                rc = A64OPT_REJECT_UNSAFE;
                break;
            }
        }

        uint8_t bt = 0;
        bool uncond = false;
        if (decode_branch(w, pc, &bt, &tgt, &uncond)) {
            if (bt == BR_BL) {
                if (tgt > lo && tgt < hi) {
                    rc = A64OPT_REJECT_UNSAFE;
                    break;
                }
            } else {
                if (tgt >= lo && tgt < hi) {
                    is_leader[(tgt - lo) / 4u] = 1;
                } else if (!uncond) {
                    rc = A64OPT_REJECT_UNSAFE;
                    break;
                }
                if (i + 1 < n) {
                    is_leader[i + 1] = 1;
                }
            }
        } else if (a64opt_is_ret(w) || a64opt_is_brk(w)) {
            if (i + 1 < n) {
                is_leader[i + 1] = 1;
            }
        }
    }

    if (rc != A64OPT_OK) {
        goto cleanup;
    }

    for (uint32_t i = 0; i < n; i++) {
        idx_to_blk[i] = -1;
    }

    /* Partition instructions into basic blocks. */
    int32_t cur_blk = -1;
    for (uint32_t i = 0; i < n; i++) {
        if (is_leader[i]) {
            cur_blk = a64opt_func_add_blk(fn);
            if (cur_blk < 0) {
                rc = fn->nblks >= A64OPT_MAX_BLOCKS ? A64OPT_REJECT_UNSAFE : A64OPT_ERR_OOM;
                goto cleanup;
            }
        }
        idx_to_blk[i] = cur_blk;
    }

    for (uint32_t i = 0; i < n; i++) {
        int32_t bid = idx_to_blk[i];
        struct a64opt_blk *b = &fn->blks[bid];
        uint32_t w = in->words[i];
        uint64_t pc = lo + 4ull * i;

        struct a64opt_ir ir;
        memset(&ir, 0, sizeof(ir));
        ir.word = w;
        ir.orig_idx = i;
        ir.target_blk = -1;

        if (dead_chk[i]) {
            /* Record GPR operands read by the deleted dead PAC check for backward discriminator DCE. */
            uint32_t rd = 0, wr = 0;
            if (a64x_regs(w, &rd, &wr)) {
                fn->pac_dropped_regs |= rd;
            }
            if (a64x_class_is_pac(a64x_classify(w))) {
                uint32_t rm = (w >> 16) & 31u;
                uint32_t rn = (w >> 5) & 31u;
                if (rn < 31u) {
                    fn->pac_dropped_regs |= (1u << rn);
                }
                if (rm < 31u) {
                    fn->pac_dropped_regs |= (1u << rm);
                }
            }
            ir.kind = IR_DELETED;
            if (!a64opt_blk_push(b, &ir)) {
                rc = b->ninsns >= A64OPT_MAX_IR_PER_BLK ? A64OPT_REJECT_UNSAFE : A64OPT_ERR_OOM;
                goto cleanup;
            }
            continue;
        }

        uint8_t bt = 0;
        uint64_t tgt = 0;
        bool uncond = false;
        bool is_adrp = false;
        if (decode_branch(w, pc, &bt, &tgt, &uncond)) {
            ir.br_type = bt;
            ir.target_va = tgt;
            if (bt == BR_BL) {
                ir.kind = IR_BRANCH_EXT;
            } else if (tgt >= lo && tgt < hi) {
                ir.kind = IR_BRANCH_INT;
                ir.target_blk = idx_to_blk[(tgt - lo) / 4u];
            } else {
                ir.kind = IR_BRANCH_EXT;
            }
        } else if (is_adr_or_adrp(w, pc, &is_adrp, &tgt)) {
            ir.kind = is_adrp ? IR_ADRP_EXT : IR_ADR_EXT;
            ir.target_va = tgt;
        } else if (is_ldr_literal(w, pc, &tgt)) {
            ir.kind = IR_LDR_LIT_EXT;
            ir.target_va = tgt;
        } else if (a64opt_is_stub_site(w)) {
            ir.kind = IR_STUB_SITE;
        } else {
            ir.kind = IR_RAW;
        }

        if (!a64opt_blk_push(b, &ir)) {
            rc = b->ninsns >= A64OPT_MAX_IR_PER_BLK ? A64OPT_REJECT_UNSAFE : A64OPT_ERR_OOM;
            goto cleanup;
        }
    }

    /* Wire block successors. */
    for (uint32_t bi = 0; bi < fn->nblks; bi++) {
        struct a64opt_blk *b = &fn->blks[bi];
        int32_t fall = (bi + 1 < fn->nblks) ? (int32_t)(bi + 1) : -1;
        const struct a64opt_ir *last = NULL;
        for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
            if (b->insns[k].kind != IR_DELETED) {
                last = &b->insns[k];
                break;
            }
        }
        if (!last) {
            if (fall < 0) {
                rc = A64OPT_REJECT_UNSAFE;
                goto cleanup;
            }
            b->succ[0] = fall;
            continue;
        }
        if (last->kind == IR_BRANCH_INT) {
            if (last->br_type == BR_B || (last->br_type == BR_BCOND && (last->word & 0xFu) == 0xEu)) {
                b->succ[0] = last->target_blk;
            } else {
                if (fall < 0) {
                    rc = A64OPT_REJECT_UNSAFE;
                    goto cleanup;
                }
                b->succ[0] = fall;
                b->succ[1] = last->target_blk;
            }
        } else if (last->kind == IR_BRANCH_EXT && last->br_type == BR_B) {
            b->ends_term = true;
        } else if (a64opt_is_ret(last->word) || a64opt_is_brk(last->word)) {
            b->ends_term = true;
        } else {
            if (fall < 0) {
                /* Function falls off the end without a terminator. */
                rc = A64OPT_REJECT_UNSAFE;
                goto cleanup;
            }
            b->succ[0] = fall;
        }
    }

    a64opt_compute_reach_and_cold(fn);

cleanup:
    free(dead_chk);
    free(is_leader);
    free(int_target);
    free(idx_to_blk);
    free(scratch);
    if (rc != A64OPT_OK) {
        a64opt_func_free(fn);
    }
    return rc;
}
