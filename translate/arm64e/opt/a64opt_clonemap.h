// SPDX-License-Identifier: GPL-2.0-only
#ifndef A64OPT_CLONEMAP_H
#define A64OPT_CLONEMAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A64OPT_CLONEMAP_MAGIC        0x504D4341u           /* 'ACMP' */
#define A64OPT_CLONEMAP_ANCHOR_MAGIC 0x504D434141363458ull /* 'X46AACMP' */
#define A64OPT_CLONEMAP_SHIFT        2u

/*
 * Offsets and lengths are in 4-byte instruction words (byte_offset = off << A64OPT_CLONEMAP_SHIFT)
 * relative to dsc_base, covering up to a 16 GiB DSC virtual address span in 16 bytes per entry.
 */
struct a64opt_clonemap_hdr {
    uint32_t magic;
    uint32_t count;
    uint64_t dsc_base;
    uint64_t hdr_unslid_va;
};

struct a64opt_clonemap_entry {
    uint32_t clone_off;
    uint32_t clone_len;
    uint32_t orig_off;
    uint32_t orig_len;
};

#ifdef __cplusplus
}
#endif

#endif /* A64OPT_CLONEMAP_H */
