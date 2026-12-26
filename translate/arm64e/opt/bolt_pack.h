// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_BOLT_PACK_H
#define SWITCH_BOLT_PACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kernel/switch/include/switch/bolt_arena.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_BOLT_MAX_CLUSTER  (128ull << 10)
#define SWITCH_BOLT_BUCKET_BYTES 64ull

struct bolt_prof_node {
    uint64_t va;
    uint64_t weight;
};

struct bolt_prof_edge {
    uint64_t caller_va;
    uint64_t callee_va;
    uint64_t weight;
};

struct bolt_profile {
    struct bolt_prof_node *nodes;
    size_t nnodes;
    struct bolt_prof_node *buckets;
    size_t nbuckets;
    struct bolt_prof_edge *edges;
    size_t nedges;
};

struct bolt_node {
    uint64_t orig_va;
    uint32_t size_bytes;
    uint32_t tier;
    uint64_t weight;
};

struct bolt_edge {
    uint32_t caller;
    uint32_t callee;
    uint64_t weight;
};

struct bolt_cluster_stats {
    uint32_t clusters_final;
    uint32_t merges;
    uint64_t intra_cluster_weight;
    uint64_t total_edge_weight;
};

/* Framework hotness weight multiplier (1..16) from a DSC dylib install path. */
uint32_t bolt_framework_tier(const char *image_path);

bool bolt_profile_load(const char *path, struct bolt_profile *out);
void bolt_profile_free(struct bolt_profile *prof);
uint64_t bolt_profile_node_weight(const struct bolt_profile *prof, uint64_t va);
uint64_t bolt_profile_bucket_weight(const struct bolt_profile *prof, uint64_t fn_va, uint64_t fn_end);
uint64_t bolt_profile_edge_weight(const struct bolt_profile *prof, uint64_t caller_va, uint64_t callee_va);

/*
 * Deterministic C3 / hfsort call-chain clustering. Writes a permutation of [0, nnodes)
 * into order_out, placing dense caller-callee chains contiguously at the front.
 */
bool bolt_cluster_order(const struct bolt_node *nodes, uint32_t nnodes, const struct bolt_edge *edges, size_t nedges,
                        uint32_t *order_out, struct bolt_cluster_stats *stats_out);

/*
 * Locate the trailing sunk-cold suffix emitted by a64opt (pure BRK-terminating sink
 * blocks with no calls). Returns nwords when no splittable cold tail exists.
 */
uint32_t bolt_find_cold_split(const uint32_t *words, uint32_t nwords, uint32_t cold_blocks_sunk);

/*
 * Split [0, hot_nwords) at hot_va and [hot_nwords, nwords) at cold_va, relocating every
 * branch and PC-relative reference. Returns false if any reference is out of range or
 * the cold tail contains a call (preserving exact libunwind clone-map coverage).
 * hot_out must hold at least hot_nwords + 1 words; cold_out at least nwords - hot_nwords.
 */
bool bolt_split_hot_cold(const uint32_t *words, uint32_t nwords, uint32_t hot_nwords, uint64_t hot_va, uint64_t cold_va,
                         uint32_t *hot_out, uint32_t *hot_out_nwords, uint32_t *cold_out, uint32_t *cold_out_nwords);

bool bolt_arena_table_valid(const struct switch_bolt_arena_table *tbl, uint64_t expected_hdr_va);

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_BOLT_PACK_H */
