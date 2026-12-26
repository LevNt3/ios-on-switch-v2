// SPDX-License-Identifier: MIT
// Native hot-path helpers loaded via ctypes by packfile.py and directlink.py.
#include "pack_fast.h"
#include <string.h>

static const uint32_t kMethodLimit = (uint32_t)SWITCH_PACK_METHOD_SLOTS * 4u;
static const uint32_t kProgramVs = 0x2044u;
static const uint32_t kProgramFs = 0x2144u;

static inline uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int target_of(uint32_t m)
{
    if (m >= 0x1E00u && m < 0x1F00u)
        return (int)((m - 0x1E00u) >> 5);
    if (m >= 0x1A00u && m < 0x1A20u)
        return (int)((m - 0x1A00u) >> 2);
    if (m >= 0x1360u && m < 0x1380u)
        return (int)((m - 0x1360u) >> 2);
    return -1;
}

static inline uint32_t norm_reg(uint32_t m, uint32_t v)
{
    if (m >= 0x1C00u && m < 0x1E00u && ((m - 0x1C00u) & 0xFu) == 0u && !(v & 0x1000u))
        return 0u;
    return v;
}

static inline void record_override(SwitchPackRegScan *s, uint32_t idx, uint32_t v)
{
    if (s->owned[idx] || v == s->defaults[idx])
        return;
    if (s->override_count[idx] == 0u) {
        s->override_val[idx] = v;
    } else if (s->override_val[idx] != v) {
        s->varies[idx] = 1u;
    }
    s->override_count[idx]++;
}

uint64_t switch_pack_fnv1a_64(const uint8_t *data, size_t len, uint64_t seed)
{
    uint64_t h = seed;
    for (size_t i = 0; i < len; i++)
        h = (h ^ data[i]) * UINT64_C(0x100000001B3);
    return h;
}

uint64_t switch_pack_fnv1a_2(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint64_t seed)
{
    uint64_t h = switch_pack_fnv1a_64(a, alen, seed);
    return blen ? switch_pack_fnv1a_64(b, blen, h) : h;
}

uint64_t switch_pack_fnv1a_5(const uint8_t *p0, size_t l0, const uint8_t *p1, size_t l1, const uint8_t *p2, size_t l2,
                             const uint8_t *p3, size_t l3, const uint8_t *p4, size_t l4, uint64_t seed)
{
    uint64_t h = seed;
    if (l0)
        h = switch_pack_fnv1a_64(p0, l0, h);
    if (l1)
        h = switch_pack_fnv1a_64(p1, l1, h);
    if (l2)
        h = switch_pack_fnv1a_64(p2, l2, h);
    if (l3)
        h = switch_pack_fnv1a_64(p3, l3, h);
    if (l4)
        h = switch_pack_fnv1a_64(p4, l4, h);
    return h;
}

int switch_pack_reg_scan_state(SwitchPackRegScan *s, const uint8_t *regs_bin, size_t regs_bytes, uint32_t targets_mask,
                               uint32_t has_vs, uint32_t vs_lo, uint32_t has_fs, uint32_t fs_lo)
{
    if ((regs_bytes & 7u) != 0u)
        return -1;
    const size_t n_pairs = regs_bytes >> 3;
    for (size_t i = 0; i < n_pairs; i++) {
        const uint32_t m = read_le32(regs_bin + (i << 3));
        if (m >= kMethodLimit || (m & 3u) != 0u)
            return -1;
    }
    const uint32_t cur_gen = ++s->state_count;
    for (uint32_t t = 0; t < 8u; t++) {
        if ((targets_mask >> t) & 1u)
            s->target_count[t]++;
    }
    if (has_vs) {
        const uint32_t vs_idx = kProgramVs >> 2u;
        s->gen[vs_idx] = cur_gen;
        record_override(s, vs_idx, vs_lo);
    }
    if (has_fs) {
        const uint32_t fs_idx = kProgramFs >> 2u;
        s->gen[fs_idx] = cur_gen;
        record_override(s, fs_idx, fs_lo);
    }
    // Walk backwards so last write wins, matching dict(zip(...)) semantics.
    for (size_t i = n_pairs; i > 0; i--) {
        const uint8_t *p = regs_bin + ((i - 1u) << 3);
        const uint32_t m = read_le32(p);
        const uint32_t idx = m >> 2;
        if (s->gen[idx] == cur_gen)
            continue;
        s->gen[idx] = cur_gen;
        const int target = target_of(m);
        if (target >= 0 && !((targets_mask >> (uint32_t)target) & 1u))
            continue;
        record_override(s, idx, norm_reg(m, read_le32(p + 4)));
    }
    return 0;
}

int switch_pack_lookup_regs(SwitchPackRegLookup *st, const uint8_t *regs_bin, size_t regs_bytes,
                            const uint32_t *methods, const uint32_t *defaults, size_t n_methods, uint32_t *out_values)
{
    if ((regs_bytes & 7u) != 0u)
        return -1;
    if (++st->cur_gen == 0u) {
        memset(st->gen, 0, sizeof(st->gen));
        st->cur_gen = 1u;
    }
    const uint32_t cur_gen = st->cur_gen;
    const size_t n_pairs = regs_bytes >> 3;
    for (size_t i = 0; i < n_pairs; i++) {
        const uint8_t *p = regs_bin + (i << 3);
        const uint32_t m = read_le32(p);
        if (m >= kMethodLimit || (m & 3u) != 0u)
            return -1;
        const uint32_t idx = m >> 2;
        st->gen[idx] = cur_gen;
        st->val[idx] = norm_reg(m, read_le32(p + 4));
    }
    for (size_t i = 0; i < n_methods; i++) {
        const uint32_t m = methods[i];
        if (m >= kMethodLimit || (m & 3u) != 0u)
            return -1;
        const uint32_t idx = m >> 2;
        out_values[i] = (st->gen[idx] == cur_gen) ? st->val[idx] : defaults[i];
    }
    return 0;
}
