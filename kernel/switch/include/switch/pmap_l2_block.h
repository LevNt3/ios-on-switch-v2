// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pmap_hint.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_PMAP_L2_BLOCK_SHIFT 21u
#define SWITCH_PMAP_L2_BLOCK_SIZE  (1ULL << SWITCH_PMAP_L2_BLOCK_SHIFT)
#define SWITCH_PMAP_L2_BLOCK_MASK  (SWITCH_PMAP_L2_BLOCK_SIZE - 1ULL)
#define SWITCH_PMAP_L2_HW_PTES     512u

#define SWITCH_PMAP_TTE_EMPTY               0x0000000000000000ULL
#define SWITCH_PMAP_TTE_TYPE_MASK           0x0000000000000003ULL
#define SWITCH_PMAP_TTE_TYPE_BLOCK          0x0000000000000001ULL
#define SWITCH_PMAP_TTE_TYPE_TABLE          0x0000000000000003ULL
#define SWITCH_PMAP_TTE_BLOCK_PA_MASK       0x0000FFFFFFE00000ULL
#define SWITCH_PMAP_TTE_BLOCK_RES0_PA_MASK  0x00000000001FF000ULL
#define SWITCH_PMAP_TTE_BLOCK_ATTRINDX_MASK (0x7ULL << 2)
#define SWITCH_PMAP_TTE_BLOCK_NS_BIT        (1ULL << 5)
#define SWITCH_PMAP_TTE_BLOCK_AP_MASK       (0x3ULL << 6)
#define SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT     (1ULL << 7)
#define SWITCH_PMAP_TTE_BLOCK_AP_RORO       (0x3ULL << 6)
#define SWITCH_PMAP_TTE_BLOCK_SH_MASK       (0x3ULL << 8)
#define SWITCH_PMAP_TTE_BLOCK_SH_OSH        (0x2ULL << 8)
#define SWITCH_PMAP_TTE_BLOCK_SH_ISH        (0x3ULL << 8)
#define SWITCH_PMAP_TTE_BLOCK_AF_BIT        (1ULL << 10)
#define SWITCH_PMAP_TTE_BLOCK_NG_BIT        (1ULL << 11)
#define SWITCH_PMAP_TTE_BLOCK_PNX_BIT       (1ULL << 53)
#define SWITCH_PMAP_TTE_BLOCK_NX_BIT        (1ULL << 54)
#define SWITCH_PMAP_TTE_BLOCK_WIRED_BIT     (1ULL << 58)

#define SWITCH_PMAP_L2_COMMON_ATTR_MASK                                                                   \
    (SWITCH_PMAP_TTE_BLOCK_ATTRINDX_MASK | SWITCH_PMAP_TTE_BLOCK_NS_BIT | SWITCH_PMAP_TTE_BLOCK_AP_MASK | \
     SWITCH_PMAP_TTE_BLOCK_SH_MASK | SWITCH_PMAP_TTE_BLOCK_AF_BIT | SWITCH_PMAP_TTE_BLOCK_NG_BIT |        \
     SWITCH_PMAP_TTE_BLOCK_PNX_BIT | SWITCH_PMAP_TTE_BLOCK_NX_BIT | SWITCH_PMAP_TTE_BLOCK_WIRED_BIT)

#define SWITCH_PMAP_L2_PROMOTE_ATTR_MASK (SWITCH_PMAP_HINT_ATTR_MASK & ~SWITCH_PMAP_PTE_NG_BIT)

#define SWITCH_PMAP_L2_DSC_DEFAULT_CAP_BYTES (128ULL << 20)
#define SWITCH_PMAP_L2_DSC_MAX_CAP_BYTES     (512ULL << 20)
#define SWITCH_PMAP_L2_DSC_MAX_CHUNKS        (SWITCH_PMAP_L2_DSC_MAX_CAP_BYTES >> SWITCH_PMAP_L2_BLOCK_SHIFT)

typedef struct switch_pmap_l2_bbm_ops {
    void (*write_tte)(void *ctx, uint64_t *tte_p, uint64_t val);
    void (*dsb_ishst)(void *ctx);
    void (*tlbi_l2_block)(void *ctx, uint64_t block_va);
    void (*dsb_ish_isb)(void *ctx);
    void (*on_phase)(void *ctx, switch_pmap_hint_phase_t phase);
} switch_pmap_l2_bbm_ops_t;

typedef struct switch_pmap_l2_budget {
    uint64_t cap_bytes;
    uint64_t rx_soft_cap_bytes;
    uint64_t wired_bytes;
    uint64_t rx_wired_bytes;
    uint64_t ro_wired_bytes;
    uint64_t min_free_bytes;
    uint32_t max_chunks;
    uint32_t chunk_count;
} switch_pmap_l2_budget_t;

static inline bool switch_pmap_l2_block_va_pa_aligned(uint64_t va, uint64_t pa)
{
    return ((va | pa) & SWITCH_PMAP_L2_BLOCK_MASK) == 0ULL;
}

static inline bool switch_pmap_l2_block_same_phase(uint64_t va, uint64_t pa)
{
    return ((va ^ pa) & SWITCH_PMAP_L2_BLOCK_MASK) == 0ULL;
}

static inline uint64_t switch_pmap_l2_block_va(uint64_t va)
{
    return va & ~SWITCH_PMAP_L2_BLOCK_MASK;
}

static inline bool switch_pmap_l2_block_is_valid(uint64_t tte)
{
    return (tte & SWITCH_PMAP_TTE_TYPE_MASK) == SWITCH_PMAP_TTE_TYPE_BLOCK;
}

static inline bool switch_pmap_l2_block_is_table(uint64_t tte)
{
    return (tte & SWITCH_PMAP_TTE_TYPE_MASK) == SWITCH_PMAP_TTE_TYPE_TABLE;
}

static inline uint64_t switch_pmap_l2_block_pa(uint64_t tte)
{
    return tte & SWITCH_PMAP_TTE_BLOCK_PA_MASK;
}

static inline bool switch_pmap_l2_block_is_readonly(uint64_t tte)
{
    return switch_pmap_l2_block_is_valid(tte) && (tte & SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT) != 0ULL;
}

static inline bool switch_pmap_l2_block_is_exec(uint64_t tte)
{
    return switch_pmap_l2_block_is_valid(tte) && (tte & SWITCH_PMAP_TTE_BLOCK_NX_BIT) == 0ULL;
}

static inline bool switch_pmap_l2_block_translate(uint64_t tte, uint64_t va, uint64_t *pa_out)
{
    if (!switch_pmap_l2_block_is_valid(tte) || (tte & SWITCH_PMAP_TTE_BLOCK_RES0_PA_MASK) != 0ULL) {
        return false;
    }
    const uint64_t base_pa = switch_pmap_l2_block_pa(tte);
    if (base_pa == 0ULL) {
        return false;
    }
    if (pa_out != NULL) {
        *pa_out = base_pa | (va & SWITCH_PMAP_L2_BLOCK_MASK);
    }
    return true;
}

static inline uint64_t switch_pmap_l2_block_encode_ex(uint64_t pa, bool executable, uint64_t sh_bits,
                                                      uint64_t attrindx_bits, bool wired, bool non_global)
{
    if (pa == 0ULL || (pa & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL || (pa & ~SWITCH_PMAP_TTE_BLOCK_PA_MASK) != 0ULL) {
        return SWITCH_PMAP_TTE_EMPTY;
    }
    uint64_t tte = pa | SWITCH_PMAP_TTE_TYPE_BLOCK | SWITCH_PMAP_TTE_BLOCK_AF_BIT | SWITCH_PMAP_TTE_BLOCK_AP_RORO |
                   SWITCH_PMAP_TTE_BLOCK_PNX_BIT | (sh_bits & SWITCH_PMAP_TTE_BLOCK_SH_MASK) |
                   (attrindx_bits & SWITCH_PMAP_TTE_BLOCK_ATTRINDX_MASK);
    if (non_global) {
        tte |= SWITCH_PMAP_TTE_BLOCK_NG_BIT;
    }
    if (!executable) {
        tte |= SWITCH_PMAP_TTE_BLOCK_NX_BIT;
    }
    if (wired) {
        tte |= SWITCH_PMAP_TTE_BLOCK_WIRED_BIT;
    }
    return tte;
}

static inline uint64_t switch_pmap_l2_block_encode(uint64_t pa, bool executable, uint64_t sh_bits,
                                                   uint64_t attrindx_bits, bool wired)
{
    return switch_pmap_l2_block_encode_ex(pa, executable, sh_bits, attrindx_bits, wired, true);
}

static inline uint64_t switch_pmap_l2_block_to_pte_attrs(uint64_t block_tte)
{
    return (block_tte & SWITCH_PMAP_L2_COMMON_ATTR_MASK) | SWITCH_PMAP_PTE_TYPE_VALID;
}

static inline bool switch_pmap_l2_block_desc_valid(uint64_t block_tte)
{
    if (!switch_pmap_l2_block_is_valid(block_tte) || (block_tte & SWITCH_PMAP_TTE_BLOCK_AF_BIT) == 0ULL ||
        (block_tte & SWITCH_PMAP_TTE_BLOCK_PNX_BIT) == 0ULL || (block_tte & SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT) == 0ULL ||
        (block_tte & SWITCH_PMAP_TTE_BLOCK_RES0_PA_MASK) != 0ULL) {
        return false;
    }
    const uint64_t pa = switch_pmap_l2_block_pa(block_tte);
    return pa != 0ULL && (pa & SWITCH_PMAP_L2_BLOCK_MASK) == 0ULL;
}

/*
 * ARMv8.0-A Break-Before-Make transition on a single L2 2 MiB TTE slot:
 * write FAULT -> DSB ISHST -> TLBI [block_va, block_va + 2 MiB) -> DSB ISH + ISB
 * -> optionally install replacement TTE -> DSB ISHST.
 */
static inline void switch_pmap_l2_bbm_transition(uint64_t *tte_p, uint64_t block_va, uint64_t next_tte,
                                                 const switch_pmap_l2_bbm_ops_t *ops, void *ctx)
{
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BREAKING);
    }
    ops->write_tte(ctx, tte_p, SWITCH_PMAP_TTE_EMPTY);
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK);
    }
    ops->dsb_ishst(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_TLBI);
    }
    ops->tlbi_l2_block(ctx, switch_pmap_l2_block_va(block_va));

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_TLBI);
    }
    ops->dsb_ish_isb(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_MAKING);
    }
    if (next_tte != SWITCH_PMAP_TTE_EMPTY) {
        ops->write_tte(ctx, tte_p, next_tte);
    }
    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE);
    }
    ops->dsb_ishst(ctx);

    if (ops->on_phase != NULL) {
        ops->on_phase(ctx, SWITCH_PMAP_HINT_PHASE_DONE);
    }
}

static inline bool switch_pmap_l2_block_install(uint64_t *tte_p, uint64_t block_va, uint64_t block_tte,
                                                const switch_pmap_l2_bbm_ops_t *ops, void *ctx)
{
    if (tte_p == NULL || ops == NULL || *tte_p != SWITCH_PMAP_TTE_EMPTY) {
        return false;
    }
    if ((block_va & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL || !switch_pmap_l2_block_desc_valid(block_tte)) {
        return false;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, block_tte, ops, ctx);
    return true;
}

static inline bool switch_pmap_l2_block_replace(uint64_t *tte_p, uint64_t block_va, uint64_t block_tte,
                                                const switch_pmap_l2_bbm_ops_t *ops, void *ctx)
{
    if (tte_p == NULL || ops == NULL) {
        return false;
    }
    const uint64_t cur = *tte_p;
    if (!switch_pmap_l2_block_is_table(cur) && !switch_pmap_l2_block_is_valid(cur)) {
        return false;
    }
    if ((block_va & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL || !switch_pmap_l2_block_desc_valid(block_tte)) {
        return false;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, block_tte, ops, ctx);
    return true;
}

static inline bool switch_pmap_l2_block_set_ng(uint64_t *tte_p, uint64_t block_va, const switch_pmap_l2_bbm_ops_t *ops,
                                               void *ctx)
{
    if (tte_p == NULL || ops == NULL) {
        return false;
    }
    const uint64_t cur = *tte_p;
    if (!switch_pmap_l2_block_is_valid(cur) || (cur & SWITCH_PMAP_TTE_BLOCK_NG_BIT) != 0ULL) {
        return false;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, cur | SWITCH_PMAP_TTE_BLOCK_NG_BIT, ops, ctx);
    return true;
}

static inline bool switch_pmap_l2_block_remove(uint64_t *tte_p, uint64_t block_va, const switch_pmap_l2_bbm_ops_t *ops,
                                               void *ctx)
{
    if (tte_p == NULL || ops == NULL || !switch_pmap_l2_block_is_valid(*tte_p)) {
        return false;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, SWITCH_PMAP_TTE_EMPTY, ops, ctx);
    return true;
}

static inline bool switch_pmap_l2_block_demote(uint64_t *tte_p, uint64_t block_va, uint64_t table_tte,
                                               uint64_t l3_ptes[SWITCH_PMAP_L2_HW_PTES], uint64_t pte_attr_template,
                                               const switch_pmap_l2_bbm_ops_t *ops, void *ctx)
{
    if (tte_p == NULL || l3_ptes == NULL || ops == NULL) {
        return false;
    }
    const uint64_t cur = *tte_p;
    if (!switch_pmap_l2_block_is_valid(cur)) {
        return false;
    }
    if (!switch_pmap_l2_block_is_table(table_tte)) {
        return false;
    }
    const uint64_t base_pa = switch_pmap_l2_block_pa(cur);
    const uint64_t ng = (cur & SWITCH_PMAP_TTE_BLOCK_NG_BIT) ? SWITCH_PMAP_PTE_NG_BIT : 0ULL;
    const uint64_t base_attrs =
        (pte_attr_template != 0ULL) ? pte_attr_template : switch_pmap_l2_block_to_pte_attrs(cur);
    const uint64_t attrs = (base_attrs & ~SWITCH_PMAP_HINT_BIT) | ng;
    for (uint32_t i = 0; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
        l3_ptes[i] = (base_pa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT)) | attrs;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, table_tte, ops, ctx);
    return true;
}

static inline bool switch_pmap_l2_block_l3_can_promote(const uint64_t l3_ptes[SWITCH_PMAP_L2_HW_PTES],
                                                       uint64_t *base_pa_out, uint64_t *block_tte_out)
{
    if (l3_ptes == NULL) {
        return false;
    }
    const uint64_t p0 = l3_ptes[0];
    if ((p0 & SWITCH_PMAP_PTE_TYPE_MASK) != SWITCH_PMAP_PTE_TYPE_VALID ||
        (p0 & SWITCH_PMAP_PTE_COMPRESSED_MASK) != 0ULL || (p0 & SWITCH_PMAP_PTE_AF_BIT) == 0ULL ||
        (p0 & SWITCH_PMAP_PTE_PNX_BIT) == 0ULL || (p0 & SWITCH_PMAP_PTE_WRITEABLE_BIT) != 0ULL ||
        (p0 & SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT) == 0ULL) {
        return false;
    }
    const uint64_t base_pa = p0 & SWITCH_PMAP_PTE_PA_MASK;
    if (base_pa == 0ULL || (base_pa & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL ||
        (base_pa & ~SWITCH_PMAP_TTE_BLOCK_PA_MASK) != 0ULL) {
        return false;
    }
    const uint64_t ref_attrs = p0 & SWITCH_PMAP_L2_PROMOTE_ATTR_MASK;
    uint64_t ng_bit = (p0 & SWITCH_PMAP_PTE_NG_BIT) ? SWITCH_PMAP_TTE_BLOCK_NG_BIT : 0ULL;
    for (uint32_t i = 1; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
        const uint64_t pi = l3_ptes[i];
        if ((pi & SWITCH_PMAP_L2_PROMOTE_ATTR_MASK) != ref_attrs) {
            return false;
        }
        if ((pi & SWITCH_PMAP_PTE_PA_MASK) != (base_pa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT))) {
            return false;
        }
        if (pi & SWITCH_PMAP_PTE_NG_BIT) {
            ng_bit = SWITCH_PMAP_TTE_BLOCK_NG_BIT;
        }
    }
    const uint64_t block_tte = base_pa | ((p0 & SWITCH_PMAP_L2_COMMON_ATTR_MASK) & ~SWITCH_PMAP_TTE_BLOCK_NG_BIT) |
                               SWITCH_PMAP_TTE_TYPE_BLOCK | ng_bit;
    if (!switch_pmap_l2_block_desc_valid(block_tte)) {
        return false;
    }
    if (base_pa_out != NULL) {
        *base_pa_out = base_pa;
    }
    if (block_tte_out != NULL) {
        *block_tte_out = block_tte;
    }
    return true;
}

static inline bool switch_pmap_l2_block_promote(uint64_t *tte_p, uint64_t block_va,
                                                const uint64_t l3_ptes[SWITCH_PMAP_L2_HW_PTES], uint64_t *base_pa_out,
                                                const switch_pmap_l2_bbm_ops_t *ops, void *ctx)
{
    if (tte_p == NULL || ops == NULL || !switch_pmap_l2_block_is_table(*tte_p) ||
        (block_va & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL) {
        return false;
    }
    uint64_t base_pa = 0ULL;
    uint64_t block_tte = SWITCH_PMAP_TTE_EMPTY;
    if (!switch_pmap_l2_block_l3_can_promote(l3_ptes, &base_pa, &block_tte)) {
        return false;
    }
    switch_pmap_l2_bbm_transition(tte_p, block_va, block_tte, ops, ctx);
    if (base_pa_out != NULL) {
        *base_pa_out = base_pa;
    }
    return true;
}

static inline void switch_pmap_l2_budget_init(switch_pmap_l2_budget_t *budget, uint64_t cap_bytes,
                                              uint64_t min_free_bytes, uint32_t max_chunks)
{
    if (budget == NULL) {
        return;
    }
    if (cap_bytes > SWITCH_PMAP_L2_DSC_MAX_CAP_BYTES) {
        cap_bytes = SWITCH_PMAP_L2_DSC_MAX_CAP_BYTES;
    }
    cap_bytes &= ~SWITCH_PMAP_L2_BLOCK_MASK;
    uint64_t rx_soft = ((cap_bytes * 3ULL) / 4ULL) & ~SWITCH_PMAP_L2_BLOCK_MASK;
    if (cap_bytes >= SWITCH_PMAP_L2_BLOCK_SIZE && rx_soft == 0ULL) {
        rx_soft = SWITCH_PMAP_L2_BLOCK_SIZE;
    }
    budget->cap_bytes = cap_bytes;
    budget->rx_soft_cap_bytes = rx_soft;
    budget->wired_bytes = 0ULL;
    budget->rx_wired_bytes = 0ULL;
    budget->ro_wired_bytes = 0ULL;
    budget->min_free_bytes = min_free_bytes;
    budget->max_chunks = max_chunks;
    budget->chunk_count = 0u;
}

static inline bool switch_pmap_l2_budget_can_wire(const switch_pmap_l2_budget_t *budget, uint64_t chunk_size,
                                                  bool is_exec, bool allow_spillover, uint64_t avail_free_bytes)
{
    if (budget == NULL || chunk_size != SWITCH_PMAP_L2_BLOCK_SIZE) {
        return false;
    }
    if (budget->chunk_count >= budget->max_chunks) {
        return false;
    }
    if (budget->wired_bytes + chunk_size > budget->cap_bytes) {
        return false;
    }
    if (avail_free_bytes < budget->min_free_bytes || (avail_free_bytes - budget->min_free_bytes) < chunk_size) {
        return false;
    }
    if (is_exec && !allow_spillover && budget->rx_wired_bytes + chunk_size > budget->rx_soft_cap_bytes) {
        return false;
    }
    return true;
}

static inline void switch_pmap_l2_budget_commit(switch_pmap_l2_budget_t *budget, uint64_t chunk_size, bool is_exec)
{
    if (budget == NULL) {
        return;
    }
    budget->wired_bytes += chunk_size;
    if (is_exec) {
        budget->rx_wired_bytes += chunk_size;
    } else {
        budget->ro_wired_bytes += chunk_size;
    }
    budget->chunk_count++;
}

#ifdef __cplusplus
}
#endif
