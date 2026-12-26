// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_BOLT_ARENA_H
#define SWITCH_BOLT_ARENA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Must match translate/arm64e/opt/bolt_pack.h exactly. */
#define SWITCH_BOLT_ARENA_MAGIC   0x544C4F4231415357ULL /* "WSA1BOLT" little-endian */
#define SWITCH_BOLT_ARENA_VERSION 1u
#define SWITCH_BOLT_ARENA_MAX     64u

#define SWITCH_BOLT_ARENA_FLAG_L2_2M  (1u << 0)
#define SWITCH_BOLT_ARENA_FLAG_HINT64 (1u << 1)

#define SWITCH_BOLT_L2_BLOCK_BYTES  (2ULL << 20)
#define SWITCH_BOLT_HINT64_BYTES    (64ULL << 10)
#define SWITCH_BOLT_WIRED_CAP_BYTES (16ULL << 20)

struct switch_bolt_arena_entry {
    uint64_t unslid_va;
    uint64_t size;
    uint32_t flags;
    uint32_t clone_count;
    uint64_t hot_bytes;
};

struct switch_bolt_arena_table {
    uint64_t magic;
    uint32_t version;
    uint32_t count;
    uint64_t hdr_unslid_va;
    uint64_t total_hot_bytes;
    uint64_t total_cold_bytes;
    uint32_t total_hot_funcs;
    uint32_t total_cold_sunk;
    struct switch_bolt_arena_entry entries[SWITCH_BOLT_ARENA_MAX];
};

static inline bool switch_bolt_arena_table_valid(const struct switch_bolt_arena_table *tbl, uint64_t expected_hdr_va)
{
    if (tbl == NULL || tbl->magic != SWITCH_BOLT_ARENA_MAGIC || tbl->version != SWITCH_BOLT_ARENA_VERSION ||
        tbl->count == 0u || tbl->count > SWITCH_BOLT_ARENA_MAX || tbl->hdr_unslid_va != expected_hdr_va) {
        return false;
    }
    uint64_t prev_end = 0;
    for (uint32_t i = 0; i < tbl->count; ++i) {
        const struct switch_bolt_arena_entry *e = &tbl->entries[i];
        if (e->size == 0 || e->unslid_va == 0 || e->unslid_va + e->size < e->unslid_va || e->hot_bytes > e->size) {
            return false;
        }
        if ((e->flags & ~(SWITCH_BOLT_ARENA_FLAG_L2_2M | SWITCH_BOLT_ARENA_FLAG_HINT64)) != 0u || e->flags == 0u) {
            return false;
        }
        const uint64_t align =
            (e->flags & SWITCH_BOLT_ARENA_FLAG_L2_2M) ? SWITCH_BOLT_L2_BLOCK_BYTES : SWITCH_BOLT_HINT64_BYTES;
        if ((e->unslid_va & (align - 1ULL)) != 0ULL || (e->size & (align - 1ULL)) != 0ULL) {
            return false;
        }
        if (i > 0u && prev_end > e->unslid_va) {
            return false;
        }
        prev_end = e->unslid_va + e->size;
    }
    return true;
}

struct switch_bolt_wire_ranges {
    uint64_t l2_start;
    uint64_t l2_end;
    uint64_t prefix_hint_start;
    uint64_t prefix_hint_end;
    uint64_t suffix_hint_start;
    uint64_t suffix_hint_end;
};

static inline uint64_t switch_bolt_align_up_checked(uint64_t v, uint64_t align, bool *overflow_out)
{
    const uint64_t mask = align - 1ULL;
    if (v > UINT64_MAX - mask) {
        *overflow_out = true;
        return 0ULL;
    }
    *overflow_out = false;
    return (v + mask) & ~mask;
}

/*
 * Plan covering 2 MiB L2 blocks and 64 KiB HINT64 fallback slices for a slid BOLT arena
 * [slid_start, slid_end) contained within an immutable RX mapping [rx_lo, rx_hi).
 *
 * dyld's ASLR slide is 16 KiB-aligned, so a 2 MiB arena straddles a 2 MiB boundary on 127/128
 * boots. Expanding to covering aligned blocks clamped strictly inside [rx_lo, rx_hi) preserves
 * 2 MiB L2 coverage across arbitrary slides while any boundary tail falls back to 64 KiB HINT64.
 */
static inline struct switch_bolt_wire_ranges switch_bolt_plan_arena_ranges(uint64_t slid_start, uint64_t slid_end,
                                                                           uint64_t rx_lo, uint64_t rx_hi, bool want_l2)
{
    struct switch_bolt_wire_ranges out = {0, 0, 0, 0, 0, 0};
    if (slid_end <= slid_start || rx_hi <= rx_lo || slid_start < rx_lo || slid_end > rx_hi) {
        return out;
    }

    bool rx_h64_ovf = false;
    const uint64_t rx_h64_lo = switch_bolt_align_up_checked(rx_lo, SWITCH_BOLT_HINT64_BYTES, &rx_h64_ovf);
    const uint64_t rx_h64_hi = rx_hi & ~(SWITCH_BOLT_HINT64_BYTES - 1ULL);

    if (want_l2) {
        bool rx_l2_ovf = false;
        const uint64_t rx_l2_lo = switch_bolt_align_up_checked(rx_lo, SWITCH_BOLT_L2_BLOCK_BYTES, &rx_l2_ovf);
        const uint64_t rx_l2_hi = rx_hi & ~(SWITCH_BOLT_L2_BLOCK_BYTES - 1ULL);
        if (!rx_l2_ovf && rx_l2_lo < rx_l2_hi) {
            const uint64_t cover_lo = slid_start & ~(SWITCH_BOLT_L2_BLOCK_BYTES - 1ULL);
            bool cover_ovf = false;
            const uint64_t cover_hi_raw =
                switch_bolt_align_up_checked(slid_end, SWITCH_BOLT_L2_BLOCK_BYTES, &cover_ovf);
            const uint64_t cover_hi = cover_ovf ? rx_l2_hi : cover_hi_raw;
            const uint64_t l2_lo = cover_lo > rx_l2_lo ? cover_lo : rx_l2_lo;
            const uint64_t l2_hi = cover_hi < rx_l2_hi ? cover_hi : rx_l2_hi;
            if (l2_lo < l2_hi) {
                out.l2_start = l2_lo;
                out.l2_end = l2_hi;
            }
        }
    }

    if (rx_h64_ovf || rx_h64_lo >= rx_h64_hi) {
        return out;
    }

    if (out.l2_start < out.l2_end) {
        if (slid_start < out.l2_start) {
            const uint64_t p_lo_raw = slid_start & ~(SWITCH_BOLT_HINT64_BYTES - 1ULL);
            const uint64_t p_lo = p_lo_raw > rx_h64_lo ? p_lo_raw : rx_h64_lo;
            const uint64_t p_lim = slid_end < out.l2_start ? slid_end : out.l2_start;
            bool p_ovf = false;
            const uint64_t p_hi_raw = switch_bolt_align_up_checked(p_lim, SWITCH_BOLT_HINT64_BYTES, &p_ovf);
            const uint64_t p_hi = (p_ovf || p_hi_raw > out.l2_start) ? out.l2_start : p_hi_raw;
            if (p_lo < p_hi) {
                out.prefix_hint_start = p_lo;
                out.prefix_hint_end = p_hi;
            }
        }
        if (slid_end > out.l2_end) {
            const uint64_t s_base = slid_start > out.l2_end ? slid_start : out.l2_end;
            const uint64_t s_lo_raw = s_base & ~(SWITCH_BOLT_HINT64_BYTES - 1ULL);
            const uint64_t s_lo = s_lo_raw > out.l2_end ? s_lo_raw : out.l2_end;
            bool s_ovf = false;
            const uint64_t s_hi_raw = switch_bolt_align_up_checked(slid_end, SWITCH_BOLT_HINT64_BYTES, &s_ovf);
            const uint64_t s_hi = (s_ovf || s_hi_raw > rx_h64_hi) ? rx_h64_hi : s_hi_raw;
            if (s_lo < s_hi) {
                out.suffix_hint_start = s_lo;
                out.suffix_hint_end = s_hi;
            }
        }
        return out;
    }

    const uint64_t h_lo_raw = slid_start & ~(SWITCH_BOLT_HINT64_BYTES - 1ULL);
    const uint64_t h_lo = h_lo_raw > rx_h64_lo ? h_lo_raw : rx_h64_lo;
    bool h_ovf = false;
    const uint64_t h_hi_raw = switch_bolt_align_up_checked(slid_end, SWITCH_BOLT_HINT64_BYTES, &h_ovf);
    const uint64_t h_hi = (h_ovf || h_hi_raw > rx_h64_hi) ? rx_h64_hi : h_hi_raw;
    if (h_lo < h_hi) {
        out.prefix_hint_start = h_lo;
        out.prefix_hint_end = h_hi;
    }
    return out;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_BOLT_ARENA_H */
