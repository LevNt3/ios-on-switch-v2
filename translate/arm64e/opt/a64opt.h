// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64OPT_H
#define A64OPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum a64opt_rc {
    A64OPT_OK = 0,
    A64OPT_REJECT_UNSAFE,
    A64OPT_REJECT_RELOC,
    A64OPT_REJECT_NO_BENEFIT,
    A64OPT_ERR_OOM,
};

typedef const uint32_t *(*a64opt_callee_fn)(void *ctx, uint64_t callee_va, uint32_t *max_words_out);

struct a64opt_fn_in {
    const uint32_t *words;
    uint32_t nwords;
    uint64_t orig_va;
    uint64_t clone_va;
    bool allow_calls;        /* permit non-leaf BL/BLR clones (requires libunwind clone-map splice) */
    bool enable_fp16_loop;   /* promote clean FP16 inner loops to native ARMv8.0 FP32 */
    bool enable_cold_split;  /* sink cold BRK/trap blocks to function tail */
    bool enable_tiny_inline; /* inline tiny leaf callees (<= 8 pure ARMv8.0 insns) at direct BL sites */
    bool allow_layout_only;  /* allow cloning for BOLT hot-arena locality even without instruction rewrites */
    a64opt_callee_fn lookup_callee;
    void *lookup_ctx;
};

struct a64opt_stats {
    uint32_t orig_words;
    uint32_t opt_words;
    uint32_t pac_nops_deleted;
    uint32_t dead_checks_deleted;
    uint32_t pac_disc_deleted;
    uint32_t rewrite1_count;
    uint32_t inlined_sites;
    uint32_t callees_inlined;
    uint32_t fp16_loops_lifted;
    uint32_t fp16_loop_ops_lifted;
    uint32_t fp16_scalar_loops_lifted;
    uint32_t fp16_multiblock_loops_lifted;
    uint32_t cold_blocks_sunk;
};

struct a64opt_fn_out {
    uint32_t *words;
    uint32_t nwords;
    struct a64opt_stats stats;
};

enum a64opt_rc a64opt_optimize_fn(const struct a64opt_fn_in *in, struct a64opt_fn_out *out);
void a64opt_fn_out_free(struct a64opt_fn_out *out);

#ifdef __cplusplus
}
#endif

#endif /* A64OPT_H */
