// SPDX-License-Identifier: GPL-2.0-only
#include "a64opt_internal.h"

/*
 * Check whether instruction w is a pure, non-flag-setting GPR setup instruction (typical of arm64e PAC
 * discriminator materialization: MOVZ/MOVN/MOVK, non-flag ADD/SUB imm, ORR/AND/EOR/MOV reg, ADR, ADRP)
 * writing a single destination GPR Rd (excluding SP/FP/LR).
 */
static bool is_pure_gpr_def(uint32_t w, uint32_t *rd_out, uint32_t *reads_out)
{
    uint32_t rd = w & 31u;
    if (rd >= 29u) {
        return false; /* never delete writes to FP (x29), LR (x30), or SP/XZR (31) */
    }
    /* MOVK (32/64-bit): partial write to Rd; a64x_regs leaves gw=0 so handle before the full-def check. */
    if ((w & 0x7F800000u) == 0x72800000u) {
        *rd_out = rd;
        *reads_out = 1u << rd;
        return true;
    }

    uint32_t gr = 0, gw = 0;
    if (!a64x_regs(w, &gr, &gw) || gw != (1u << rd)) {
        return false;
    }

    /* MOVZ / MOVN / MOVK (32/64-bit) */
    if ((w & 0x1F800000u) == 0x12800000u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* ADD / SUB immediate, non-flag-setting (S=0: bit 29 == 0) */
    if ((w & 0x3F000000u) == 0x11000000u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* Logical immediate (AND/ORR/EOR, non-flag: opc != 3) */
    if ((w & 0x1F800000u) == 0x12000000u && ((w >> 29) & 3u) != 3u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* Logical shifted register (AND/BIC/ORR/ORN/EOR/EON, non-flag: opc != 3; covers MOV Xd, Xm) */
    if ((w & 0x1F000000u) == 0x0A000000u && ((w >> 29) & 3u) != 3u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* ADD / SUB shifted register, non-flag-setting (S=0: bit 29 == 0) */
    if ((w & 0x3F200000u) == 0x0B000000u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* BFM / UBFM / SBFM (LSL/LSR/ASR/UXT/SXT/BFI) */
    if ((w & 0x1F800000u) == 0x13000000u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    /* ADR / ADRP */
    if ((w & 0x1F000000u) == 0x10000000u) {
        *rd_out = rd;
        *reads_out = gr;
        return true;
    }
    return false;
}

static uint32_t pac_dropped_operands(uint32_t w, enum a64x_class c)
{
    uint32_t mask = 0;
    if (c == A64X_PAC_DP) {
        /* PACIA/AUTIA Xd, Xn: Xd is the pointer itself; only Xn (when bit 13 == 0) is a dropped discriminator. */
        uint32_t rn = (w >> 5) & 31u;
        if (!(w & (1u << 13)) && rn < 31u) {
            mask |= 1u << rn;
        }
    } else if (c == A64X_PAC_BLR || c == A64X_PAC_BR) {
        /* BLRAA/BLRAB/BRAA/BRAB Xn, Xm (bit 24 == 1 has modifier Xm in bits [4:0]). */
        if (w & (1u << 24)) {
            uint32_t rm = w & 31u;
            if (rm < 31u) {
                mask |= 1u << rm;
            }
        }
    } else if (a64x_is_pac_hint(w)) {
        /* PACIA1716 / AUTIA1716 / PACIB1716 / AUTIB1716 sign X17 using X16 as modifier. */
        uint32_t op = w & 0xFE0u;
        if (op == 0x100u || op == 0x140u || op == 0x180u || op == 0x1C0u) {
            mask |= 1u << 16;
        }
    }
    return mask;
}

void a64opt_run_pac_and_dce(struct a64opt_func *fn)
{
    /* Pass 1: Delete all PAC/BTI NOPs and apply all 1:1 ARMv8.0 rewrites. */
    for (uint32_t bi = 0; bi < fn->nblks; bi++) {
        struct a64opt_blk *b = &fn->blks[bi];
        if (!b->reachable) {
            continue;
        }
        for (uint32_t k = 0; k < b->ninsns; k++) {
            struct a64opt_ir *ir = &b->insns[k];
            if (ir->kind == IR_DELETED) {
                continue;
            }
            uint32_t w = ir->word;
            enum a64x_class c = a64x_classify(w);

            if (a64x_is_pac_nop(w) || (w & 0xFFFFFF3Fu) == 0xD503241Fu) {
                /* PAC/AUT/XPAC register or HINT form, or BTI (0xD503241F | targets<<6). */
                fn->pac_dropped_regs |= pac_dropped_operands(w, c);
                ir->kind = IR_DELETED;
                fn->stats.pac_nops_deleted++;
                continue;
            }

            uint32_t one = 0;
            if (c != A64X_OK && a64x_rewrite1(w, &one)) {
                fn->pac_dropped_regs |= pac_dropped_operands(w, c);
                ir->word = one;
                if (ir->kind == IR_STUB_SITE) {
                    ir->kind = IR_RAW;
                }
                fn->stats.rewrite1_count++;
            }
        }
    }

    a64opt_compute_liveness(fn);

    /* Pass 2: Backward DCE of pure discriminator setup feeding only deleted/simplified PAC instructions. */
    if (!fn->pac_dropped_regs) {
        return;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t bi = 0; bi < fn->nblks; bi++) {
            struct a64opt_blk *b = &fn->blks[bi];
            if (!b->reachable) {
                continue;
            }
            for (int32_t k = (int32_t)b->ninsns - 1; k >= 0; k--) {
                struct a64opt_ir *ir = &b->insns[k];
                if (ir->kind != IR_RAW && ir->kind != IR_ADR_EXT && ir->kind != IR_ADRP_EXT) {
                    continue;
                }
                uint32_t rd = 0, reads = 0;
                if (!is_pure_gpr_def(ir->word, &rd, &reads)) {
                    continue;
                }
                if (!(fn->pac_dropped_regs & (1u << rd))) {
                    continue;
                }
                if (!(ir->gpr_dead & (1u << rd))) {
                    continue;
                }
                ir->kind = IR_DELETED;
                fn->pac_dropped_regs |= reads;
                fn->stats.pac_disc_deleted++;
                changed = true;
            }
        }
        if (changed) {
            a64opt_compute_liveness(fn);
        }
    }
}
