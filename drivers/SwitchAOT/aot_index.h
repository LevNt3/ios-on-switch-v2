// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_AOT_INDEX_H
#define SWITCH_AOT_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_AOT_CDHASH_LEN 20u
#define SWITCH_AOT_HEX_LEN    40u
#define SWITCH_AOT_MAX_ITEMS  2048u

struct switch_aot_item {
    uint8_t orig_cdhash[SWITCH_AOT_CDHASH_LEN];
    uint64_t data_file_id;
    uint64_t text_size;
    uint64_t last_used;
};

struct switch_aot_index {
    struct switch_aot_item items[SWITCH_AOT_MAX_ITEMS];
    size_t count;
    uint64_t total_bytes;
};

void switch_aot_cdhash_hex(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], char out[SWITCH_AOT_HEX_LEN + 1]);
bool switch_aot_parse_cdhash_hex(const char *hex, uint8_t out[SWITCH_AOT_CDHASH_LEN]);

void switch_aot_index_init(struct switch_aot_index *idx);
int switch_aot_index_load(struct switch_aot_index *idx, const char *path);
int switch_aot_index_save(const struct switch_aot_index *idx, const char *path);
bool switch_aot_index_upsert(struct switch_aot_index *idx, const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN],
                             uint64_t data_file_id, uint64_t text_size, uint64_t last_used);
bool switch_aot_index_remove(struct switch_aot_index *idx, const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN]);
size_t switch_aot_index_evict_lru(struct switch_aot_index *idx, uint64_t max_bytes, struct switch_aot_item *evicted_out,
                                  size_t max_evict);

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_AOT_INDEX_H */
