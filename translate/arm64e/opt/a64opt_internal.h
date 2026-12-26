// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64OPT_INTERNAL_H
#define A64OPT_INTERNAL_H

#include "a64opt.h"
#include "../a64x/a64x.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define A64OPT_MAX_ORIG_WORDS 4096u
#define A64OPT_MAX_BLOCKS     1024u
#define A64OPT_MAX_IR_PER_BLK 2048u

enum a64opt_ir_kind {
    IR_RAW = 0,
    IR_DELETED,
    IR_BRANCH_INT,
    IR_BRANCH_EXT,
    IR_ADR_EXT,
    IR_ADRP_EXT,
    IR_LDR_LIT_EXT,
    IR_STUB_SITE,
};

enum a64opt_br_type {
    BR_NONE = 0,
    BR_B,
    BR_BL,
    BR_BCOND,
    BR_CBZ,
    BR_TBZ,
};

#define IR_FLAG_FP16_LIFTED (1u << 0)

struct a64opt_ir {
    uint32_t word;
    uint32_t orig_idx; /* UINT32_MAX for synthesized instructions */
    uint8_t kind;
    uint8_t br_type;
    uint8_t flags;
    uint8_t pad;
    int32_t target_blk; /* valid for IR_BRANCH_INT */
    uint64_t target_va; /* valid for external branches, ADR, ADRP, LDR literal */
    uint32_t gpr_dead;
    uint32_t vreg_dead;
};

struct a64opt_blk {
    struct a64opt_ir *insns;
    uint32_t ninsns;
    uint32_t cap;
    int32_t succ[2]; /* succ[0] = fallthrough or uncond target, succ[1] = cond taken */
    uint32_t gpr_live_in;
    uint32_t gpr_live_out;
    uint32_t vreg_live_in;
    uint32_t vreg_live_out;
    bool reachable;
    bool is_cold;
    bool ends_term; /* ends with RET, external B, or BRK */
    uint32_t out_off;
    uint32_t out_nwords;
};

struct a64opt_func {
    const struct a64opt_fn_in *in;
    struct a64opt_blk *blks;
    uint32_t nblks;
    uint32_t cap_blks;
    uint32_t pac_dropped_regs; /* GPR bitmask of operands dropped by PAC/AUT simplification */
    bool has_pac_lr;
    struct a64opt_stats stats;
};

static inline int64_t a64opt_sext(uint64_t v, unsigned bits)
{
    return (int64_t)(v << (64u - bits)) >> (64u - bits);
}

static inline bool a64opt_is_ret(uint32_t w)
{
    return w == 0xD65F03C0u || w == 0xD65F0BFFu || w == 0xD65F0FFFu;
}

static inline bool a64opt_is_brk(uint32_t w)
{
    return (w & 0xFFE0001Fu) == 0xD4200000u;
}

static inline bool a64opt_is_br_indirect(uint32_t w)
{
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) {
        return true; /* BR Xn */
    }
    enum a64x_class c = a64x_classify(w);
    return c == A64X_PAC_BR;
}

static inline bool a64opt_is_call(uint32_t w)
{
    if ((w & 0xFC000000u) == 0x94000000u) {
        return true; /* BL */
    }
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
        return true; /* BLR Xn */
    }
    return a64x_classify(w) == A64X_PAC_BLR;
}

static inline bool a64opt_is_stub_site(uint32_t w)
{
    return a64x_needs_stub(a64x_classify(w), w);
}

static inline bool a64opt_decode_branch(uint32_t w, uint64_t pc, uint8_t *br_type, uint64_t *target, bool *uncond)
{
    if ((w & 0x7C000000u) == 0x14000000u) {
        bool is_bl = (w >> 31) != 0;
        *br_type = is_bl ? BR_BL : BR_B;
        *target = pc + (uint64_t)(a64opt_sext(w & 0x3FFFFFFu, 26) * 4);
        if (uncond)
            *uncond = !is_bl;
        return true;
    }
    if ((w & 0xFF000010u) == 0x54000000u) {
        *br_type = BR_BCOND;
        *target = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
        if (uncond)
            *uncond = (w & 0xFu) == 0xEu;
        return true;
    }
    if ((w & 0x7E000000u) == 0x34000000u) {
        *br_type = BR_CBZ;
        *target = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
        if (uncond)
            *uncond = false;
        return true;
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        *br_type = BR_TBZ;
        *target = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x3FFFu, 14) * 4);
        if (uncond)
            *uncond = false;
        return true;
    }
    return false;
}

static inline bool a64opt_is_ldr_literal(uint32_t w, uint64_t pc, uint64_t *target)
{
    if ((w & 0x3B000000u) != 0x18000000u)
        return false;
    *target = pc + (uint64_t)(a64opt_sext((w >> 5) & 0x7FFFFu, 19) * 4);
    return true;
}

static inline bool a64opt_is_adr_or_adrp(uint32_t w, uint64_t pc, bool *is_adrp, uint64_t *target)
{
    if ((w & 0x1F000000u) != 0x10000000u)
        return false;
    int64_t imm21 = a64opt_sext((((uint64_t)(w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u), 21);
    *is_adrp = (w >> 31) != 0;
    *target = *is_adrp ? ((pc & ~0xFFFull) + (uint64_t)(imm21 * 4096)) : (pc + (uint64_t)imm21);
    return true;
}

bool a64opt_blk_push(struct a64opt_blk *b, const struct a64opt_ir *ir);
int32_t a64opt_func_add_blk(struct a64opt_func *fn);
void a64opt_func_free(struct a64opt_func *fn);

/* CFG construction & whole-function liveness (a64opt_cfg.c) */
enum a64opt_rc a64opt_build_cfg(const struct a64opt_fn_in *in, struct a64opt_func *fn);
void a64opt_compute_reach_and_cold(struct a64opt_func *fn);
void a64opt_compute_liveness(struct a64opt_func *fn);

/* PAC deletion + backward discriminator DCE (a64opt_dce.c) */
void a64opt_run_pac_and_dce(struct a64opt_func *fn);

/* Tiny leaf callee inlining (a64opt_inline.c) */
bool a64opt_inline_tiny_callees(struct a64opt_func *fn);

/* Whole-loop FP16 -> FP32 lifter (a64opt_fp16_loop.c) */
bool a64opt_lift_fp16_loops(struct a64opt_func *fn);

/* Zero-branch inline expansion, hot/cold ordering, and relocation (a64opt_emit.c) */
enum a64opt_rc a64opt_emit(struct a64opt_func *fn, struct a64opt_fn_out *out);

#endif /* A64OPT_INTERNAL_H */
