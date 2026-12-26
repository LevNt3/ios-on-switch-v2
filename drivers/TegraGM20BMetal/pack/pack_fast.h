// SPDX-License-Identifier: MIT
// Native hot-path ABI loaded via ctypes by packfile.py and directlink.py.
#pragma once
#include <stddef.h>
#include <stdint.h>

enum {
    SWITCH_PACK_METHOD_SLOTS = 4096,
};

typedef struct {
    uint32_t defaults[SWITCH_PACK_METHOD_SLOTS];
    uint32_t override_val[SWITCH_PACK_METHOD_SLOTS];
    uint32_t override_count[SWITCH_PACK_METHOD_SLOTS];
    uint32_t gen[SWITCH_PACK_METHOD_SLOTS];
    uint8_t varies[SWITCH_PACK_METHOD_SLOTS];
    uint8_t owned[SWITCH_PACK_METHOD_SLOTS];
    uint32_t state_count;
    uint32_t target_count[8];
} SwitchPackRegScan;

typedef struct {
    uint32_t val[SWITCH_PACK_METHOD_SLOTS];
    uint32_t gen[SWITCH_PACK_METHOD_SLOTS];
    uint32_t cur_gen;
} SwitchPackRegLookup;

uint64_t switch_pack_fnv1a_64(const uint8_t *data, size_t len, uint64_t seed);
uint64_t switch_pack_fnv1a_2(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint64_t seed);
uint64_t switch_pack_fnv1a_5(const uint8_t *p0, size_t l0, const uint8_t *p1, size_t l1, const uint8_t *p2, size_t l2,
                             const uint8_t *p3, size_t l3, const uint8_t *p4, size_t l4, uint64_t seed);
int switch_pack_reg_scan_state(SwitchPackRegScan *s, const uint8_t *regs_bin, size_t regs_bytes, uint32_t targets_mask,
                               uint32_t has_vs, uint32_t vs_lo, uint32_t has_fs, uint32_t fs_lo);
int switch_pack_lookup_regs(SwitchPackRegLookup *st, const uint8_t *regs_bin, size_t regs_bytes,
                            const uint32_t *methods, const uint32_t *defaults, size_t n_methods, uint32_t *out_values);
