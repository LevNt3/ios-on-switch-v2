// SPDX-License-Identifier: GPL-2.0-only
#include "aot_index.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../kits/SwitchEndian/SwitchHex.h"

static const char kIndexMagic[] = "SWAOT01";

void switch_aot_cdhash_hex(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], char out[SWITCH_AOT_HEX_LEN + 1])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < SWITCH_AOT_CDHASH_LEN; i++) {
        out[2 * i] = digits[cdhash[i] >> 4];
        out[2 * i + 1] = digits[cdhash[i] & 0xFu];
    }
    out[SWITCH_AOT_HEX_LEN] = '\0';
}

bool switch_aot_parse_cdhash_hex(const char *hex, uint8_t out[SWITCH_AOT_CDHASH_LEN])
{
    if (hex == NULL) {
        return false;
    }
    return switch_hex_decode(hex, out, SWITCH_AOT_CDHASH_LEN) && hex[SWITCH_AOT_HEX_LEN] == '\0';
}

void switch_aot_index_init(struct switch_aot_index *idx)
{
    memset(idx, 0, sizeof(*idx));
}

static ssize_t index_find(const struct switch_aot_index *idx, const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN])
{
    for (size_t i = 0; i < idx->count; i++) {
        if (memcmp(idx->items[i].orig_cdhash, cdhash, SWITCH_AOT_CDHASH_LEN) == 0) {
            return (ssize_t)i;
        }
    }
    return -1;
}

bool switch_aot_index_upsert(struct switch_aot_index *idx, const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN],
                             uint64_t data_file_id, uint64_t text_size, uint64_t last_used)
{
    if (data_file_id == 0 || text_size == 0) {
        return false;
    }
    ssize_t at = index_find(idx, cdhash);
    if (at >= 0) {
        struct switch_aot_item *it = &idx->items[at];
        if (idx->total_bytes >= it->text_size) {
            idx->total_bytes -= it->text_size;
        } else {
            idx->total_bytes = 0;
        }
        it->data_file_id = data_file_id;
        it->text_size = text_size;
        it->last_used = last_used;
        idx->total_bytes += text_size;
        return true;
    }
    if (idx->count >= SWITCH_AOT_MAX_ITEMS) {
        return false;
    }
    struct switch_aot_item *it = &idx->items[idx->count++];
    memcpy(it->orig_cdhash, cdhash, SWITCH_AOT_CDHASH_LEN);
    it->data_file_id = data_file_id;
    it->text_size = text_size;
    it->last_used = last_used;
    idx->total_bytes += text_size;
    return true;
}

bool switch_aot_index_remove(struct switch_aot_index *idx, const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN])
{
    ssize_t at = index_find(idx, cdhash);
    if (at < 0) {
        return false;
    }
    uint64_t sz = idx->items[at].text_size;
    if (idx->total_bytes >= sz) {
        idx->total_bytes -= sz;
    } else {
        idx->total_bytes = 0;
    }
    idx->count--;
    if ((size_t)at < idx->count) {
        idx->items[at] = idx->items[idx->count];
    }
    return true;
}

size_t switch_aot_index_evict_lru(struct switch_aot_index *idx, uint64_t max_bytes, struct switch_aot_item *evicted_out,
                                  size_t max_evict)
{
    size_t evicted = 0;
    while (idx->total_bytes > max_bytes && idx->count > 0) {
        size_t oldest = 0;
        for (size_t i = 1; i < idx->count; i++) {
            if (idx->items[i].last_used < idx->items[oldest].last_used) {
                oldest = i;
            }
        }
        struct switch_aot_item victim = idx->items[oldest];
        if (evicted_out != NULL && evicted < max_evict) {
            evicted_out[evicted] = victim;
        }
        evicted++;
        (void)switch_aot_index_remove(idx, victim.orig_cdhash);
        if (evicted_out != NULL && evicted >= max_evict) {
            break;
        }
    }
    return evicted;
}

int switch_aot_index_load(struct switch_aot_index *idx, const char *path)
{
    switch_aot_index_init(idx);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return errno == ENOENT ? 0 : -1;
    }
    char line[256];
    if (fgets(line, sizeof(line), f) == NULL) {
        fclose(f);
        return 0;
    }
    size_t magic_len = strlen(kIndexMagic);
    if (strncmp(line, kIndexMagic, magic_len) != 0 || (line[magic_len] != '\n' && line[magic_len] != '\0')) {
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char hex[64] = {0};
        uint64_t file_id = 0, text_size = 0, last_used = 0;
        if (sscanf(line, "%63s %" SCNu64 " %" SCNu64 " %" SCNu64, hex, &file_id, &text_size, &last_used) != 4) {
            continue;
        }
        uint8_t cdhash[SWITCH_AOT_CDHASH_LEN];
        if (!switch_aot_parse_cdhash_hex(hex, cdhash)) {
            continue;
        }
        (void)switch_aot_index_upsert(idx, cdhash, file_id, text_size, last_used);
    }
    fclose(f);
    return 0;
}

int switch_aot_index_save(const struct switch_aot_index *idx, const char *path)
{
    char tmp[1024];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return -1;
    }
    FILE *f = fdopen(fd, "w");
    if (f == NULL) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    bool ok = fprintf(f, "%s\n", kIndexMagic) > 0;
    for (size_t i = 0; i < idx->count && ok; i++) {
        char hex[SWITCH_AOT_HEX_LEN + 1];
        switch_aot_cdhash_hex(idx->items[i].orig_cdhash, hex);
        ok = fprintf(f, "%s %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", hex, idx->items[i].data_file_id,
                     idx->items[i].text_size, idx->items[i].last_used) > 0;
    }
    if (!ok || fflush(f) != 0 || fsync(fileno(f)) != 0) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    if (fclose(f) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}
