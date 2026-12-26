// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_PMAP_HINT_SHIFT        16u
#define SWITCH_PMAP_HINT_SIZE         (1ULL << SWITCH_PMAP_HINT_SHIFT)
#define SWITCH_PMAP_HINT_MASK         (SWITCH_PMAP_HINT_SIZE - 1ULL)
#define SWITCH_PMAP_HINT_HW_SHIFT     12u
#define SWITCH_PMAP_HINT_HW_SIZE      (1ULL << SWITCH_PMAP_HINT_HW_SHIFT)
#define SWITCH_PMAP_HINT_HW_PTES      16u
#define SWITCH_PMAP_HINT_VM_PAGES_16K 4u

#define SWITCH_PMAP_PTE_EMPTY           0x0000000000000000ULL
#define SWITCH_PMAP_PTE_TYPE_MASK       0x0000000000000003ULL
#define SWITCH_PMAP_PTE_TYPE_VALID      0x0000000000000003ULL
#define SWITCH_PMAP_PTE_ATTRINDX_MASK   (0x7ULL << 2)
#define SWITCH_PMAP_PTE_NS_MASK         (1ULL << 5)
#define SWITCH_PMAP_PTE_AP_MASK         (0x3ULL << 6)
#define SWITCH_PMAP_PTE_SH_MASK         (0x3ULL << 8)
#define SWITCH_PMAP_PTE_AF_BIT          (1ULL << 10)
#define SWITCH_PMAP_PTE_NG_BIT          (1ULL << 11)
#define SWITCH_PMAP_PTE_PA_MASK         0x0000FFFFFFFFF000ULL
#define SWITCH_PMAP_HINT_BIT            0x0010000000000000ULL
#define SWITCH_PMAP_PTE_PNX_BIT         0x0020000000000000ULL
#define SWITCH_PMAP_PTE_NX_BIT          0x0040000000000000ULL
#define SWITCH_PMAP_PTE_WIRED_BIT       0x0400000000000000ULL
#define SWITCH_PMAP_PTE_WRITEABLE_BIT   0x0800000000000000ULL
#define SWITCH_PMAP_PTE_COMPRESSED_MASK 0xC000000000000000ULL

#define SWITCH_PMAP_HINT_ATTR_MASK                                                                                   \
    (SWITCH_PMAP_PTE_TYPE_MASK | SWITCH_PMAP_PTE_ATTRINDX_MASK | SWITCH_PMAP_PTE_NS_MASK | SWITCH_PMAP_PTE_AP_MASK | \
     SWITCH_PMAP_PTE_SH_MASK | SWITCH_PMAP_PTE_AF_BIT | SWITCH_PMAP_PTE_NG_BIT | SWITCH_PMAP_PTE_PNX_BIT |           \
     SWITCH_PMAP_PTE_NX_BIT | SWITCH_PMAP_PTE_WIRED_BIT | SWITCH_PMAP_PTE_WRITEABLE_BIT |                            \
     SWITCH_PMAP_PTE_COMPRESSED_MASK)

typedef enum switch_pmap_hint_phase {
    SWITCH_PMAP_HINT_PHASE_IDLE = 0,
    SWITCH_PMAP_HINT_PHASE_BREAKING,
    SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK,
    SWITCH_PMAP_HINT_PHASE_TLBI,
    SWITCH_PMAP_HINT_PHASE_BARRIER_TLBI,
    SWITCH_PMAP_HINT_PHASE_MAKING,
    SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE,
    SWITCH_PMAP_HINT_PHASE_DONE,
} switch_pmap_hint_phase_t;

typedef struct switch_pmap_hint_bbm_ops {
    void (*write_hw_pte)(void *ctx, uint64_t *slot, uint64_t val);
    void (*dsb_ishst)(void *ctx);
    void (*tlbi_block)(void *ctx, uint64_t block_va);
    void (*dsb_ish_isb)(void *ctx);
    void (*on_phase)(void *ctx, switch_pmap_hint_phase_t phase);
} switch_pmap_hint_bbm_ops_t;

static inline bool switch_pmap_hint_va_pa_aligned(uint64_t va, uint64_t pa)
{
    return ((va | pa) & SWITCH_PMAP_HINT_MASK) == 0ULL;
}

static inline bool switch_pmap_hint_same_phase(uint64_t va, uint64_t pa)
{
    return ((va ^ pa) & SWITCH_PMAP_HINT_MASK) == 0ULL;
}

static inline bool switch_pmap_hint_preempt_safe(uint64_t va)
{
    return (va & SWITCH_PMAP_HINT_MASK) == 0ULL;
}

static inline uint64_t switch_pmap_hint_block_va(uint64_t va)
{
    return va & ~SWITCH_PMAP_HINT_MASK;
}

/* L3 page tables are at least 4 KiB aligned; 16 contiguous PTEs occupy one aligned 128 B slot. */
static inline uint64_t *switch_pmap_hint_block_base(uint64_t *pte_p)
{
    const uintptr_t align_mask = (uintptr_t)(SWITCH_PMAP_HINT_HW_PTES * sizeof(uint64_t) - 1u);
    return (uint64_t *)((uintptr_t)pte_p & ~align_mask);
}

static inline bool switch_pmap_hint_block_has_hint(const uint64_t block[SWITCH_PMAP_HINT_HW_PTES])
{
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        if ((block[i] & SWITCH_PMAP_HINT_BIT) != 0ULL) {
            return true;
        }
    }
    return false;
}

static inline bool switch_pmap_hint_block_is_contiguous(const uint64_t block[SWITCH_PMAP_HINT_HW_PTES],
                                                        bool expect_hint, uint64_t *base_pa_out)
{
    const uint64_t p0 = block[0];
    if ((p0 & SWITCH_PMAP_PTE_TYPE_MASK) != SWITCH_PMAP_PTE_TYPE_VALID) {
        return false;
    }
    if ((p0 & SWITCH_PMAP_PTE_COMPRESSED_MASK) != 0ULL) {
        return false;
    }
    if ((p0 & SWITCH_PMAP_PTE_AF_BIT) == 0ULL) {
        return false;
    }
    if ((p0 & SWITCH_PMAP_PTE_WRITEABLE_BIT) != 0ULL) {
        return false;
    }
    const uint64_t want_hint = expect_hint ? SWITCH_PMAP_HINT_BIT : 0ULL;
    if ((p0 & SWITCH_PMAP_HINT_BIT) != want_hint) {
        return false;
    }
    const uint64_t base_pa = p0 & SWITCH_PMAP_PTE_PA_MASK;
    if ((base_pa & SWITCH_PMAP_HINT_MASK) != 0ULL) {
        return false;
    }
    const uint64_t ref_attrs = p0 & SWITCH_PMAP_HINT_ATTR_MASK;
    for (uint32_t i = 1; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        const uint64_t pi = block[i];
        if ((pi & SWITCH_PMAP_HINT_BIT) != want_hint) {
            return false;
        }
        if ((pi & SWITCH_PMAP_HINT_ATTR_MASK) != ref_attrs) {
            return false;
        }
        if ((pi & SWITCH_PMAP_PTE_PA_MASK) != (base_pa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT))) {
            return false;
        }
    }
    if (base_pa_out != NULL) {
        *base_pa_out = base_pa;
    }
    return true;
}

static inline bool switch_pmap_hint_block_can_promote(const uint64_t block[SWITCH_PMAP_HINT_HW_PTES],
                                                      uint64_t *base_pa_out)
{
    return switch_pmap_hint_block_is_contiguous(block, false, base_pa_out);
}

static inline bool switch_pmap_hint_block_valid_hinted(const uint64_t block[SWITCH_PMAP_HINT_HW_PTES],
                                                       uint64_t *base_pa_out)
{
    return switch_pmap_hint_block_is_contiguous(block, true, base_pa_out);
}

/*
 * ARMv8.0-A (Cortex-A57) Break-Before-Make transition for a 16-PTE (64 KiB) block:
 * clear all 16 slots -> DSB ISHST -> TLBI [block_va, block_va + 64 KiB) -> DSB ISH + ISB
 * -> install replacement 16 slots -> DSB ISHST.
 */
static inline void switch_pmap_hint_bbm_transition(uint64_t *block, uint64_t block_va,
                                                   const uint64_t next_ptes[SWITCH_PMAP_HINT_HW_PTES],
                                                   const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BREAKING);
    }
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        ops->write_hw_pte(ctx, &block[i], SWITCH_PMAP_PTE_EMPTY);
    }
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK);
    }
    ops->dsb_ishst(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_TLBI);
    }
    ops->tlbi_block(ctx, switch_pmap_hint_block_va(block_va));

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_TLBI);
    }
    ops->dsb_ish_isb(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_MAKING);
    }
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        if (next_ptes[i] != SWITCH_PMAP_PTE_EMPTY) {
            ops->write_hw_pte(ctx, &block[i], next_ptes[i]);
        }
    }
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE);
    }
    ops->dsb_ishst(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_DONE);
    }
}

static inline bool switch_pmap_hint_promote_block(uint64_t *block, uint64_t block_va,
                                                  const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    uint64_t cur[SWITCH_PMAP_HINT_HW_PTES];
    uint64_t next[SWITCH_PMAP_HINT_HW_PTES];
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        cur[i] = block[i];
    }
    if (!switch_pmap_hint_block_can_promote(cur, NULL)) {
        return false;
    }
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        next[i] = cur[i] | SWITCH_PMAP_HINT_BIT;
    }
    switch_pmap_hint_bbm_transition(block, block_va, next, ops, ctx);
    return true;
}

/*
 * Enters a hinted block into sixteen empty slots. Empty is not the same as absent from every TLB: a remove driven from
 * a page's PV list clears the PTE under that page's lock alone and invalidates afterwards, so a 4 KiB entry for one of
 * these addresses can still be live on another core. A 64 KiB entry loaded over it is a TLB conflict, which is why
 * the block goes in through the same invalidate-then-make transition as a fold.
 */
static inline bool switch_pmap_hint_install_block(uint64_t *block, uint64_t block_va, uint64_t base_pte,
                                                  const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    if ((base_pte & SWITCH_PMAP_HINT_BIT) == 0ULL ||
        (base_pte & SWITCH_PMAP_PTE_PA_MASK & SWITCH_PMAP_HINT_MASK) != 0ULL) {
        return false;
    }
    uint64_t next[SWITCH_PMAP_HINT_HW_PTES];
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        if (block[i] != SWITCH_PMAP_PTE_EMPTY) {
            return false;
        }
        next[i] = base_pte + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT);
    }
    switch_pmap_hint_bbm_transition(block, block_va, next, ops, ctx);
    return true;
}

static inline bool switch_pmap_hint_unfold_block(uint64_t *block, uint64_t block_va,
                                                 const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    uint64_t cur[SWITCH_PMAP_HINT_HW_PTES];
    uint64_t next[SWITCH_PMAP_HINT_HW_PTES];
    bool has_hint = false;
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        cur[i] = block[i];
        if ((cur[i] & SWITCH_PMAP_HINT_BIT) != 0ULL) {
            has_hint = true;
        }
        next[i] = cur[i] & ~SWITCH_PMAP_HINT_BIT;
    }
    if (!has_hint) {
        return false;
    }
    switch_pmap_hint_bbm_transition(block, block_va, next, ops, ctx);
    return true;
}

static inline bool switch_pmap_hint_unfold_subrange(uint64_t *block, uint64_t block_va, uint32_t hw_start,
                                                    uint32_t hw_count, const uint64_t *replacement,
                                                    const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    if (hw_start > SWITCH_PMAP_HINT_HW_PTES || hw_count > SWITCH_PMAP_HINT_HW_PTES - hw_start) {
        return false;
    }
    uint64_t cur[SWITCH_PMAP_HINT_HW_PTES];
    uint64_t next[SWITCH_PMAP_HINT_HW_PTES];
    bool has_hint = false;
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        cur[i] = block[i];
        if ((cur[i] & SWITCH_PMAP_HINT_BIT) != 0ULL) {
            has_hint = true;
        }
        next[i] = cur[i] & ~SWITCH_PMAP_HINT_BIT;
    }
    if (!has_hint) {
        return false;
    }
    for (uint32_t i = 0; i < hw_count; ++i) {
        const uint64_t rep = replacement != NULL ? (replacement[i] & ~SWITCH_PMAP_HINT_BIT) : SWITCH_PMAP_PTE_EMPTY;
        next[hw_start + i] = rep;
    }
    switch_pmap_hint_bbm_transition(block, block_va, next, ops, ctx);
    return true;
}

static inline bool switch_pmap_hint_set_ng_block(uint64_t *block, uint64_t block_va, bool preserve_hint,
                                                 const switch_pmap_hint_bbm_ops_t *ops, void *ctx)
{
    uint64_t cur[SWITCH_PMAP_HINT_HW_PTES];
    uint64_t next[SWITCH_PMAP_HINT_HW_PTES];
    bool has_hint = false;
    bool needs_ng = false;
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        cur[i] = block[i];
        if ((cur[i] & SWITCH_PMAP_HINT_BIT) != 0ULL) {
            has_hint = true;
        }
        if ((cur[i] & SWITCH_PMAP_PTE_TYPE_MASK) == SWITCH_PMAP_PTE_TYPE_VALID &&
            (cur[i] & SWITCH_PMAP_PTE_COMPRESSED_MASK) == 0ULL && (cur[i] & SWITCH_PMAP_PTE_NG_BIT) == 0ULL) {
            needs_ng = true;
        }
    }
    if (!has_hint || !needs_ng) {
        return false;
    }
    const bool keep_hint = preserve_hint && switch_pmap_hint_block_valid_hinted(cur, NULL);
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        uint64_t p = cur[i];
        if ((p & SWITCH_PMAP_PTE_TYPE_MASK) == SWITCH_PMAP_PTE_TYPE_VALID &&
            (p & SWITCH_PMAP_PTE_COMPRESSED_MASK) == 0ULL) {
            p |= SWITCH_PMAP_PTE_NG_BIT;
        }
        if (!keep_hint) {
            p &= ~SWITCH_PMAP_HINT_BIT;
        }
        next[i] = p;
    }
    switch_pmap_hint_bbm_transition(block, block_va, next, ops, ctx);
    return true;
}

/*
 * 2-bit object alignment phase for 16 KiB VM pages mapped into 64 KiB contiguous blocks:
 * slot = ((obj_offset >> vm_page_shift) + phase) & (subpages - 1) matches (va >> vm_page_shift) & (subpages - 1).
 */
static inline uint8_t switch_vm_contig_phase(uint64_t va, uint64_t obj_offset, uint32_t vm_page_shift)
{
    if (vm_page_shift >= SWITCH_PMAP_HINT_SHIFT) {
        return 0u;
    }
    const uint64_t mask = (1ULL << (SWITCH_PMAP_HINT_SHIFT - vm_page_shift)) - 1ULL;
    return (uint8_t)(((va >> vm_page_shift) - (obj_offset >> vm_page_shift)) & mask);
}

static inline uint8_t switch_vm_contig_subpage(uint64_t obj_offset, uint8_t phase, uint32_t vm_page_shift)
{
    if (vm_page_shift >= SWITCH_PMAP_HINT_SHIFT) {
        return 0u;
    }
    const uint64_t mask = (1ULL << (SWITCH_PMAP_HINT_SHIFT - vm_page_shift)) - 1ULL;
    return (uint8_t)(((obj_offset >> vm_page_shift) + (uint64_t)phase) & mask);
}

static inline uint64_t switch_vm_contig_block_id(uint64_t obj_offset, uint8_t phase, uint32_t vm_page_shift)
{
    if (vm_page_shift >= SWITCH_PMAP_HINT_SHIFT) {
        return obj_offset >> vm_page_shift;
    }
    const uint32_t sub_shift = SWITCH_PMAP_HINT_SHIFT - vm_page_shift;
    return ((obj_offset >> vm_page_shift) + (uint64_t)phase) >> sub_shift;
}

static inline bool switch_vm_contig_block_start(uint64_t obj_offset, uint8_t phase, uint32_t vm_page_shift,
                                                uint64_t *block_off_out)
{
    const uint64_t slot = (uint64_t)switch_vm_contig_subpage(obj_offset, phase, vm_page_shift);
    const uint64_t delta = slot << vm_page_shift;
    if (obj_offset < delta) {
        return false;
    }
    if (block_off_out != NULL) {
        *block_off_out = obj_offset - delta;
    }
    return true;
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_KPROF) && SWITCH_KPROF
#define SWITCH_HINT_COUNT(counter) os_atomic_inc(&(counter), relaxed)
#else
#define SWITCH_HINT_COUNT(counter) ((void)0)
#endif

#ifdef __cplusplus
}
#endif
