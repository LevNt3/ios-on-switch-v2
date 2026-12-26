// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_internal.h"

#include <stdlib.h>
#include <string.h>

static bool encode_branch(uint32_t orig_w, uint8_t br_type, uint64_t from_va, uint64_t to_va, uint32_t *out_w)
{
    int64_t diff = (int64_t)(to_va - from_va);
    if ((diff & 3) != 0) {
        return false;
    }
    int64_t imm = diff >> 2;
    switch (br_type) {
    case BR_B:
    case BR_BL:
        if (imm < -(1ll << 25) || imm >= (1ll << 25)) {
            return false;
        }
        *out_w = (br_type == BR_BL ? 0x94000000u : 0x14000000u) | ((uint32_t)imm & 0x03FFFFFFu);
        return true;
    case BR_BCOND:
    case BR_CBZ:
        if (imm < -(1ll << 18) || imm >= (1ll << 18)) {
            return false;
        }
        *out_w = (orig_w & ~0x00FFFFE0u) | (((uint32_t)imm & 0x7FFFFu) << 5);
        return true;
    case BR_TBZ:
        if (imm < -(1ll << 13) || imm >= (1ll << 13)) {
            return false;
        }
        *out_w = (orig_w & ~0x0007FFE0u) | (((uint32_t)imm & 0x3FFFu) << 5);
        return true;
    default:
        return false;
    }
}

static bool encode_adr(uint32_t orig_w, uint64_t from_va, uint64_t to_va, uint32_t *out_w)
{
    int64_t diff = (int64_t)(to_va - from_va);
    if (diff < -(1ll << 20) || diff >= (1ll << 20)) {
        return false;
    }
    uint32_t imm = (uint32_t)diff & 0x1FFFFFu;
    *out_w = (orig_w & ~0x60FFFFE0u) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
    return true;
}

static bool encode_adrp(uint32_t orig_w, uint64_t from_va, uint64_t to_page_va, uint32_t *out_w)
{
    int64_t diff = (int64_t)((to_page_va & ~0xFFFull) - (from_va & ~0xFFFull));
    int64_t pages = diff >> 12;
    if (pages < -(1ll << 20) || pages >= (1ll << 20)) {
        return false;
    }
    uint32_t imm = (uint32_t)pages & 0x1FFFFFu;
    *out_w = (orig_w & ~0x60FFFFE0u) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
    return true;
}

static bool encode_ldr_lit(uint32_t orig_w, uint64_t from_va, uint64_t to_va, uint32_t *out_w)
{
    int64_t diff = (int64_t)(to_va - from_va);
    if ((diff & 3) != 0) {
        return false;
    }
    int64_t imm = diff >> 2;
    if (imm < -(1ll << 18) || imm >= (1ll << 18)) {
        return false;
    }
    *out_w = (orig_w & ~0x00FFFFE0u) | (((uint32_t)imm & 0x7FFFFu) << 5);
    return true;
}

/*
 * Expand any stub-class instruction inline as straight-line fall-through ARMv8.0 code (zero stub jump):
 * prefers spill-free a64x_inline_lse / a64x_inline_tiny, and falls back to a64x_stub_v with its trailing
 * return branch stripped and any internal early-exit branches retargeted to fall-through.
 */
static int expand_stub_inline(uint32_t w, uint32_t gpr_dead, uint32_t vreg_dead, uint32_t out[A64X_STUB_MAX])
{
    int n = a64x_inline_lse(w, gpr_dead, out, A64X_STUB_MAX);
    if (n > 0) {
        return n;
    }
    n = a64x_inline_tiny(w, gpr_dead, vreg_dead, out, A64X_STUB_MAX);
    if (n > 0) {
        return n;
    }

    const uint64_t fake_site = 0x100000ull;
    const uint64_t fake_stub = 0x200000ull;
    const uint64_t fake_ret = fake_site + 4ull;

    n = a64x_stub_v(w, fake_site, fake_stub, gpr_dead, vreg_dead, false, out, A64X_STUB_MAX);
    if (n <= 1 || n > A64X_STUB_MAX) {
        return -1;
    }

    /* Final word must be an unconditional B to fake_ret; drop it so execution falls straight through. */
    uint32_t last = out[n - 1];
    if ((last & 0xFC000000u) != 0x14000000u) {
        return -1;
    }
    uint64_t last_pc = fake_stub + 4ull * (uint64_t)(n - 1);
    uint64_t last_tgt = last_pc + (uint64_t)(a64opt_sext(last & 0x3FFFFFFu, 26) * 4);
    if (last_tgt != fake_ret) {
        return -1;
    }

    uint32_t inline_n = (uint32_t)(n - 1);
    uint64_t end_pc = fake_stub + 4ull * inline_n;

    /* Retarget any earlier internal branch targeting fake_ret to end_pc (fall-through). */
    for (uint32_t i = 0; i < inline_n; i++) {
        uint32_t sw = out[i];
        uint64_t pc = fake_stub + 4ull * i;
        uint8_t bt = BR_NONE;
        uint64_t tgt = 0;
        if ((sw & 0xFC000000u) == 0x14000000u) {
            bt = BR_B;
            tgt = pc + (uint64_t)(a64opt_sext(sw & 0x3FFFFFFu, 26) * 4);
        } else if ((sw & 0xFF000010u) == 0x54000000u) {
            bt = BR_BCOND;
            tgt = pc + (uint64_t)(a64opt_sext((sw >> 5) & 0x7FFFFu, 19) * 4);
        } else if ((sw & 0x7E000000u) == 0x34000000u) {
            bt = BR_CBZ;
            tgt = pc + (uint64_t)(a64opt_sext((sw >> 5) & 0x7FFFFu, 19) * 4);
        } else if ((sw & 0x7E000000u) == 0x36000000u) {
            bt = BR_TBZ;
            tgt = pc + (uint64_t)(a64opt_sext((sw >> 5) & 0x3FFFu, 14) * 4);
        }
        if (bt != BR_NONE && tgt == fake_ret) {
            if (!encode_branch(sw, bt, pc, end_pc, &out[i])) {
                return -1;
            }
        }
    }
    return (int)inline_n;
}

static bool blk_ends_with_uncond_int_branch(const struct a64opt_blk *b, uint32_t *idx_out)
{
    for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
        if (b->insns[k].kind == IR_DELETED) {
            continue;
        }
        const struct a64opt_ir *ir = &b->insns[k];
        if (ir->kind == IR_BRANCH_INT &&
            (ir->br_type == BR_B || (ir->br_type == BR_BCOND && (ir->word & 0xFu) == 0xEu))) {
            *idx_out = (uint32_t)k;
            return true;
        }
        return false;
    }
    return false;
}

static bool is_frame_or_sp_insn(uint32_t w)
{
    /* ADD/SUB (immediate, 64-bit, non-flag): writes SP (Rd==31) or sets FP from SP (Rd==29, Rn==31). */
    if ((w & 0xBF000000u) == 0x91000000u) {
        uint32_t rd = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        return rd == 31u || (rd == 29u && rn == 31u);
    }
    /* ADD/SUB (extended register, 64-bit, non-flag): writes SP. */
    if ((w & 0xBFE00000u) == 0x8B200000u) {
        return (w & 31u) == 31u;
    }
    /* Pre/post-indexed LDR/STR on SP. */
    if ((w & 0x3B200400u) == 0x38000400u) {
        return ((w >> 5) & 31u) == 31u;
    }
    /* STP/LDP/STNP/LDNP on SP or FP saving/restoring callee-saved GPRs (x19..x30) or FPRs (d8..d15). */
    if ((w & 0x3A000000u) == 0x28000000u) {
        uint32_t rn = (w >> 5) & 31u;
        if (rn != 31u && rn != 29u) {
            return false;
        }
        bool wb = (((w >> 23) & 3u) == 1u || ((w >> 23) & 3u) == 3u);
        if (rn == 31u && wb) {
            return true;
        }
        uint32_t opc = (w >> 30) & 3u;
        bool is_fp = ((w >> 26) & 1u) != 0;
        uint32_t rt = w & 31u;
        uint32_t rt2 = (w >> 10) & 31u;
        if (!is_fp && opc == 2u && ((rt >= 19u && rt <= 30u) || (rt2 >= 19u && rt2 <= 30u))) {
            return true;
        }
        if (is_fp && opc == 1u && ((rt >= 8u && rt <= 15u) || (rt2 >= 8u && rt2 <= 15u))) {
            return true;
        }
    }
    return false;
}

static bool verify_frame_preserved(const struct a64opt_func *fn)
{
    for (uint32_t bi = 0; bi < fn->nblks; bi++) {
        const struct a64opt_blk *b = &fn->blks[bi];
        if (!b->reachable) {
            continue;
        }
        for (uint32_t k = 0; k < b->ninsns; k++) {
            const struct a64opt_ir *ir = &b->insns[k];
            if (ir->orig_idx == UINT32_MAX || ir->orig_idx >= fn->in->nwords) {
                continue;
            }
            uint32_t orig_w = fn->in->words[ir->orig_idx];
            if (!is_frame_or_sp_insn(orig_w)) {
                continue;
            }
            if (ir->kind == IR_DELETED || ir->word != orig_w) {
                return false;
            }
        }
    }
    return true;
}

enum a64opt_rc a64opt_emit(struct a64opt_func *fn, struct a64opt_fn_out *out)
{
    memset(out, 0, sizeof(*out));

    if (fn->in->allow_calls && !verify_frame_preserved(fn)) {
        return A64OPT_REJECT_UNSAFE;
    }

    /* Build emission order: hot reachable blocks first, then cold reachable blocks at tail. */
    uint32_t order[A64OPT_MAX_BLOCKS];
    uint32_t norder = 0;
    if (fn->in->enable_cold_split) {
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (fn->blks[bi].reachable && !fn->blks[bi].is_cold) {
                order[norder++] = bi;
            }
        }
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (fn->blks[bi].reachable && fn->blks[bi].is_cold) {
                order[norder++] = bi;
                fn->stats.cold_blocks_sunk++;
            }
        }
    } else {
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            if (fn->blks[bi].reachable) {
                order[norder++] = bi;
            }
        }
    }

    if (norder == 0 || order[0] != 0) {
        return A64OPT_REJECT_UNSAFE;
    }

    /* Pass 1: compute exact word count and out_off of every ordered block. */
    uint32_t total_words = 0;
    for (uint32_t oi = 0; oi < norder; oi++) {
        struct a64opt_blk *b = &fn->blks[order[oi]];
        int32_t next_blk = (oi + 1 < norder) ? (int32_t)order[oi + 1] : -1;
        uint32_t uncond_idx = UINT32_MAX;
        bool has_uncond = blk_ends_with_uncond_int_branch(b, &uncond_idx);

        b->out_off = total_words;
        uint32_t bw = 0;
        for (uint32_t k = 0; k < b->ninsns; k++) {
            const struct a64opt_ir *ir = &b->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            if (has_uncond && k == uncond_idx && ir->target_blk == next_blk) {
                /* Drop redundant unconditional branch to immediately following block. */
                continue;
            }
            if (ir->kind == IR_STUB_SITE) {
                uint32_t tmp[A64X_STUB_MAX];
                int n = expand_stub_inline(ir->word, ir->gpr_dead, ir->vreg_dead, tmp);
                if (n <= 0) {
                    return A64OPT_REJECT_UNSAFE;
                }
                bw += (uint32_t)n;
            } else {
                bw++;
            }
        }
        /* Insert explicit B succ[0] when fallthrough block is not placed immediately next. */
        if (!b->ends_term && !has_uncond) {
            if (b->succ[0] < 0) {
                return A64OPT_REJECT_UNSAFE;
            }
            if (b->succ[0] != next_blk) {
                bw++;
            }
        }
        b->out_nwords = bw;
        total_words += bw;
    }

    if (total_words == 0) {
        return A64OPT_REJECT_UNSAFE;
    }

    uint32_t *buf = malloc((size_t)total_words * sizeof(uint32_t));
    if (!buf) {
        return A64OPT_ERR_OOM;
    }

    /* Pass 2: emit instructions and relocate all PC-relative references to clone_va. */
    uint32_t pos = 0;
    for (uint32_t oi = 0; oi < norder; oi++) {
        struct a64opt_blk *b = &fn->blks[order[oi]];
        int32_t next_blk = (oi + 1 < norder) ? (int32_t)order[oi + 1] : -1;
        uint32_t uncond_idx = UINT32_MAX;
        bool has_uncond = blk_ends_with_uncond_int_branch(b, &uncond_idx);

        for (uint32_t k = 0; k < b->ninsns; k++) {
            const struct a64opt_ir *ir = &b->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            if (has_uncond && k == uncond_idx && ir->target_blk == next_blk) {
                continue;
            }
            uint64_t cur_va = fn->in->clone_va + 4ull * pos;
            uint32_t ew = ir->word;

            switch (ir->kind) {
            case IR_RAW:
                buf[pos++] = ew;
                break;
            case IR_BRANCH_INT: {
                uint64_t tgt_va = fn->in->clone_va + 4ull * fn->blks[ir->target_blk].out_off;
                if (!encode_branch(ew, ir->br_type, cur_va, tgt_va, &ew)) {
                    free(buf);
                    return A64OPT_REJECT_RELOC;
                }
                buf[pos++] = ew;
                break;
            }
            case IR_BRANCH_EXT: {
                uint64_t tgt_va = ir->target_va;
                if (ir->br_type == BR_BL && tgt_va == fn->in->orig_va) {
                    tgt_va = fn->in->clone_va; /* direct self-recursion stays in optimized clone */
                }
                if (!encode_branch(ew, ir->br_type, cur_va, tgt_va, &ew)) {
                    free(buf);
                    return A64OPT_REJECT_RELOC;
                }
                buf[pos++] = ew;
                break;
            }
            case IR_ADR_EXT:
                if (!encode_adr(ew, cur_va, ir->target_va, &ew)) {
                    free(buf);
                    return A64OPT_REJECT_RELOC;
                }
                buf[pos++] = ew;
                break;
            case IR_ADRP_EXT:
                if (!encode_adrp(ew, cur_va, ir->target_va, &ew)) {
                    free(buf);
                    return A64OPT_REJECT_RELOC;
                }
                buf[pos++] = ew;
                break;
            case IR_LDR_LIT_EXT:
                if (!encode_ldr_lit(ew, cur_va, ir->target_va, &ew)) {
                    free(buf);
                    return A64OPT_REJECT_RELOC;
                }
                buf[pos++] = ew;
                break;
            case IR_STUB_SITE: {
                uint32_t tmp[A64X_STUB_MAX];
                int n = expand_stub_inline(ew, ir->gpr_dead, ir->vreg_dead, tmp);
                if (n <= 0) {
                    free(buf);
                    return A64OPT_REJECT_UNSAFE;
                }
                for (int j = 0; j < n; j++) {
                    buf[pos++] = tmp[j];
                }
                fn->stats.inlined_sites++;
                break;
            }
            default:
                free(buf);
                return A64OPT_REJECT_UNSAFE;
            }
        }

        if (!b->ends_term && !has_uncond && b->succ[0] >= 0 && b->succ[0] != next_blk) {
            uint64_t cur_va = fn->in->clone_va + 4ull * pos;
            uint64_t tgt_va = fn->in->clone_va + 4ull * fn->blks[b->succ[0]].out_off;
            uint32_t br = 0;
            if (!encode_branch(0x14000000u, BR_B, cur_va, tgt_va, &br)) {
                free(buf);
                return A64OPT_REJECT_RELOC;
            }
            buf[pos++] = br;
        }
    }

    if (pos != total_words) {
        free(buf);
        return A64OPT_REJECT_UNSAFE;
    }

    /* Final soundness gate: every emitted instruction must be strictly ARMv8.0 Cortex-A57 safe. */
    for (uint32_t i = 0; i < pos; i++) {
        if (a64x_class_is_baseline(a64x_classify(buf[i]))) {
            free(buf);
            return A64OPT_REJECT_UNSAFE;
        }
    }

    fn->stats.opt_words = pos;
    out->words = buf;
    out->nwords = pos;
    out->stats = fn->stats;
    return A64OPT_OK;
}

enum a64opt_rc a64opt_optimize_fn(const struct a64opt_fn_in *in, struct a64opt_fn_out *out)
{
    memset(out, 0, sizeof(*out));
    struct a64opt_func fn;
    enum a64opt_rc rc = a64opt_build_cfg(in, &fn);
    if (rc != A64OPT_OK) {
        return rc;
    }

    a64opt_run_pac_and_dce(&fn);

    if (in->enable_tiny_inline && in->lookup_callee) {
        if (a64opt_inline_tiny_callees(&fn)) {
            a64opt_compute_reach_and_cold(&fn);
            a64opt_compute_liveness(&fn);
        }
    }

    if (in->enable_fp16_loop) {
        (void)a64opt_lift_fp16_loops(&fn);
    }

    /* Reject cloning if optimization made zero meaningful improvement. */
    bool benefited = fn.stats.pac_nops_deleted > 0 || fn.stats.dead_checks_deleted > 0 ||
                     fn.stats.pac_disc_deleted > 0 || fn.stats.fp16_loops_lifted > 0 || fn.stats.callees_inlined > 0;
    if (!benefited) {
        for (uint32_t bi = 0; bi < fn.nblks && !benefited; bi++) {
            if (!fn.blks[bi].reachable) {
                continue;
            }
            for (uint32_t k = 0; k < fn.blks[bi].ninsns; k++) {
                if (fn.blks[bi].insns[k].kind == IR_STUB_SITE) {
                    benefited = true;
                    break;
                }
            }
        }
    }
    if (!benefited && !in->allow_layout_only) {
        a64opt_func_free(&fn);
        return A64OPT_REJECT_NO_BENEFIT;
    }

    rc = a64opt_emit(&fn, out);
    a64opt_func_free(&fn);
    return rc;
}

void a64opt_fn_out_free(struct a64opt_fn_out *out)
{
    if (!out) {
        return;
    }
    free(out->words);
    out->words = NULL;
    out->nwords = 0;
}
