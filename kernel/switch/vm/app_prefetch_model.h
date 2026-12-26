// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_APP_PREFETCH_MODEL_H
#define SWITCH_APP_PREFETCH_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_APP_PROFILE_MAGIC        "SWCHAP01"
#define SWITCH_APP_PROFILE_VERSION      1u
#define SWITCH_APP_PROFILE_DIR          "/private/var/Switch/app-prefetch"
#define SWITCH_APP_PROFILE_MAX_BYTES    4096u
#define SWITCH_APP_PREFETCH_VOLUMES     4u
#define SWITCH_APP_PREFETCH_PAGE_BYTES  4096u
#define SWITCH_APP_PREFETCH_MAX_RUNS    128u
#define SWITCH_APP_PREFETCH_MAX_RUN_PGS 128u  /* 512 KiB per run */
#define SWITCH_APP_PREFETCH_GAP_PGS     4u    /* coalesce gaps <= 16 KiB */
#define SWITCH_APP_PREFETCH_CAP_PGS     4096u /* 16 MiB launch budget */
#define SWITCH_APP_PREFETCH_LRU_CAP     64u
#define SWITCH_APP_PREFETCH_REFRESH_N   8u
#define SWITCH_APP_PREFETCH_CAPTURE_MS  2000u
#define SWITCH_APP_PREFETCH_SLOTS       4u
#define SWITCH_APP_PREFETCH_RAW_CAP     512u
#define SWITCH_APP_PREFETCH_UUID_BYTES  16u

#define SWITCH_APP_FNV64_OFFSET UINT64_C(0xcbf29ce484222325)
#define SWITCH_APP_FNV64_PRIME  UINT64_C(0x100000001b3)

struct switch_app_run {
    uint64_t file_id;
    uint32_t offset_pages;
    uint16_t page_count;
    uint8_t vol_idx;
    uint8_t flags;
};

struct switch_app_profile_header {
    uint8_t magic[8];
    uint32_t version;
    uint32_t header_bytes;
    uint32_t run_count;
    uint32_t launch_count;
    uint64_t app_key;
    uint8_t root_uuid[SWITCH_APP_PREFETCH_UUID_BYTES];
    uint8_t data_uuid[SWITCH_APP_PREFETCH_UUID_BYTES];
    uint64_t payload_fnv64;
};

struct switch_app_profile {
    uint64_t app_key;
    uint32_t launch_count;
    uint32_t run_count;
    struct switch_app_run runs[SWITCH_APP_PREFETCH_MAX_RUNS];
};

struct switch_app_lru_entry {
    bool valid;
    uint64_t last_use_seq;
    struct switch_app_profile profile;
};

struct switch_app_lru {
    uint64_t seq;
    uint32_t count;
    struct switch_app_lru_entry entries[SWITCH_APP_PREFETCH_LRU_CAP];
};

struct switch_app_capture_slot {
    bool active;
    int pid;
    uint64_t app_key;
    uint64_t deadline_ns;
    uint32_t count;
    struct switch_app_run events[SWITCH_APP_PREFETCH_RAW_CAP];
};

struct switch_app_capture_table {
    struct switch_app_capture_slot slots[SWITCH_APP_PREFETCH_SLOTS];
};

#if defined(__cplusplus)
static_assert(sizeof(struct switch_app_run) == 16, "app run wire size");
static_assert(sizeof(struct switch_app_profile_header) == 72, "app header wire size");
static_assert(sizeof(struct switch_app_profile_header) + SWITCH_APP_PREFETCH_MAX_RUNS * sizeof(struct switch_app_run) <=
                  SWITCH_APP_PROFILE_MAX_BYTES,
              "app profile must fit within 4 KiB");
#else
_Static_assert(sizeof(struct switch_app_run) == 16, "app run wire size");
_Static_assert(sizeof(struct switch_app_profile_header) == 72, "app header wire size");
_Static_assert(sizeof(struct switch_app_profile_header) +
                       SWITCH_APP_PREFETCH_MAX_RUNS * sizeof(struct switch_app_run) <=
                   SWITCH_APP_PROFILE_MAX_BYTES,
               "app profile must fit within 4 KiB");
#endif

static inline uint64_t switch_app_fnv1a_update(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        h = (h ^ (uint64_t)p[i]) * SWITCH_APP_FNV64_PRIME;
    }
    return h;
}

static inline uint64_t switch_app_key_from_cdhash(const uint8_t *cdhash, size_t len)
{
    if (cdhash == NULL || len == 0u) {
        return 0u;
    }
    bool any = false;
    for (size_t i = 0; i < len; ++i) {
        if (cdhash[i] != 0u) {
            any = true;
            break;
        }
    }
    if (!any) {
        return 0u;
    }
    const uint8_t tag = 0x43u;
    uint64_t h = switch_app_fnv1a_update(SWITCH_APP_FNV64_OFFSET, &tag, 1u);
    h = switch_app_fnv1a_update(h, cdhash, len);
    return h == 0u ? 1u : h;
}

static inline uint64_t switch_app_key_from_fsid_fileid(uint64_t fsid, uint64_t file_id)
{
    if (file_id == 0u) {
        return 0u;
    }
    const uint8_t tag = 0x49u;
    uint64_t h = switch_app_fnv1a_update(SWITCH_APP_FNV64_OFFSET, &tag, 1u);
    h = switch_app_fnv1a_update(h, &fsid, sizeof(fsid));
    h = switch_app_fnv1a_update(h, &file_id, sizeof(file_id));
    return h == 0u ? 1u : h;
}

static inline bool switch_app_str_has_prefix(const char *s, const char *prefix)
{
    while (*prefix != '\0') {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static inline bool switch_app_str_contains(const char *s, const char *needle)
{
    const size_t nlen = strlen(needle);
    for (const char *p = s; *p != '\0'; ++p) {
        if (*p == needle[0] && strncmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return nlen == 0u;
}

static inline bool switch_app_path_is_user_app(const char *path)
{
    if (path == NULL || path[0] != '/' || !switch_app_str_contains(path, ".app/")) {
        return false;
    }
    if (switch_app_str_contains(path, ".appex/") || switch_app_str_contains(path, "/PlugIns/") ||
        switch_app_str_contains(path, "/XPCServices/")) {
        return false;
    }
    return switch_app_str_has_prefix(path, "/Applications/") ||
           switch_app_str_has_prefix(path, "/System/Applications/") ||
           switch_app_str_has_prefix(path, "/var/containers/Bundle/Application/") ||
           switch_app_str_has_prefix(path, "/private/var/containers/Bundle/Application/") ||
           switch_app_str_has_prefix(path, "/private/preboot/Cryptexes/App/");
}

static inline bool switch_app_should_classify(const char *path, bool is_app_default)
{
    if (switch_app_path_is_user_app(path)) {
        return true;
    }
    if (!is_app_default || path == NULL || path[0] != '/') {
        return false;
    }
    return !switch_app_str_contains(path, ".appex/") && !switch_app_str_contains(path, "/PlugIns/") &&
           !switch_app_str_contains(path, "/XPCServices/");
}

static inline bool switch_app_uuid_nonzero(const uint8_t uuid[SWITCH_APP_PREFETCH_UUID_BYTES])
{
    for (size_t i = 0; i < SWITCH_APP_PREFETCH_UUID_BYTES; ++i) {
        if (uuid[i] != 0u) {
            return true;
        }
    }
    return false;
}

static inline bool switch_app_bytes_to_run(uint8_t vol_idx, uint64_t file_id, uint64_t offset, uint32_t size,
                                           struct switch_app_run *out)
{
    if (vol_idx >= SWITCH_APP_PREFETCH_VOLUMES || file_id == 0u || size == 0u || out == NULL) {
        return false;
    }
    const uint64_t sp = offset / SWITCH_APP_PREFETCH_PAGE_BYTES;
    const uint64_t ep =
        (offset + (uint64_t)size + SWITCH_APP_PREFETCH_PAGE_BYTES - 1u) / SWITCH_APP_PREFETCH_PAGE_BYTES;
    if (sp > UINT32_MAX || ep <= sp) {
        return false;
    }
    uint64_t cnt = ep - sp;
    if (cnt > UINT16_MAX) {
        cnt = UINT16_MAX;
    }
    out->file_id = file_id;
    out->offset_pages = (uint32_t)sp;
    out->page_count = (uint16_t)cnt;
    out->vol_idx = vol_idx;
    out->flags = 0u;
    return true;
}

static inline int switch_app_run_compare(const struct switch_app_run *a, const struct switch_app_run *b)
{
    if (a->vol_idx != b->vol_idx) {
        return a->vol_idx < b->vol_idx ? -1 : 1;
    }
    if (a->file_id != b->file_id) {
        return a->file_id < b->file_id ? -1 : 1;
    }
    if (a->offset_pages != b->offset_pages) {
        return a->offset_pages < b->offset_pages ? -1 : 1;
    }
    if (a->page_count != b->page_count) {
        return a->page_count < b->page_count ? -1 : 1;
    }
    return 0;
}

static inline void switch_app_runs_sort(struct switch_app_run *runs, uint32_t count)
{
    for (uint32_t gap = count / 2u; gap > 0u; gap /= 2u) {
        for (uint32_t i = gap; i < count; ++i) {
            const struct switch_app_run key = runs[i];
            uint32_t j = i;
            while (j >= gap && switch_app_run_compare(&runs[j - gap], &key) > 0) {
                runs[j] = runs[j - gap];
                j -= gap;
            }
            runs[j] = key;
        }
    }
}

static inline uint32_t switch_app_coalesce_and_sort(struct switch_app_run *raw, uint32_t raw_count,
                                                    struct switch_app_run *out, uint32_t out_cap)
{
    if (raw == NULL || out == NULL || raw_count == 0u || out_cap == 0u) {
        return 0u;
    }
    if (out_cap > SWITCH_APP_PREFETCH_MAX_RUNS) {
        out_cap = SWITCH_APP_PREFETCH_MAX_RUNS;
    }
    switch_app_runs_sort(raw, raw_count);

    uint32_t out_n = 0u, total_pages = 0u, i = 0u;
    while (i < raw_count && out_n < out_cap && total_pages < SWITCH_APP_PREFETCH_CAP_PGS) {
        if (raw[i].vol_idx >= SWITCH_APP_PREFETCH_VOLUMES || raw[i].file_id == 0u || raw[i].page_count == 0u) {
            ++i;
            continue;
        }
        const uint8_t vol = raw[i].vol_idx;
        const uint64_t fid = raw[i].file_id;
        uint64_t start = raw[i].offset_pages;
        uint64_t end = start + raw[i].page_count;
        for (++i; i < raw_count && raw[i].vol_idx == vol && raw[i].file_id == fid; ++i) {
            if (raw[i].page_count == 0u) {
                continue;
            }
            if ((uint64_t)raw[i].offset_pages > end + SWITCH_APP_PREFETCH_GAP_PGS) {
                break;
            }
            const uint64_t next_end = (uint64_t)raw[i].offset_pages + raw[i].page_count;
            if (next_end > end) {
                end = next_end;
            }
        }
        while (start < end && start <= UINT32_MAX && out_n < out_cap && total_pages < SWITCH_APP_PREFETCH_CAP_PGS) {
            uint64_t chunk = end - start;
            if (chunk > SWITCH_APP_PREFETCH_MAX_RUN_PGS) {
                chunk = SWITCH_APP_PREFETCH_MAX_RUN_PGS;
            }
            const uint32_t remain = SWITCH_APP_PREFETCH_CAP_PGS - total_pages;
            if (chunk > remain) {
                chunk = remain;
            }
            out[out_n].file_id = fid;
            out[out_n].offset_pages = (uint32_t)start;
            out[out_n].page_count = (uint16_t)chunk;
            out[out_n].vol_idx = vol;
            out[out_n].flags = 0u;
            ++out_n;
            total_pages += (uint32_t)chunk;
            start += chunk;
        }
    }
    return out_n;
}

static inline size_t switch_app_profile_wire_bytes(uint32_t run_count)
{
    return sizeof(struct switch_app_profile_header) + (size_t)run_count * sizeof(struct switch_app_run);
}

static inline size_t switch_app_profile_encode(const struct switch_app_profile *prof,
                                               const uint8_t root_uuid[SWITCH_APP_PREFETCH_UUID_BYTES],
                                               const uint8_t data_uuid[SWITCH_APP_PREFETCH_UUID_BYTES], uint8_t *buf,
                                               size_t cap)
{
    if (prof == NULL || root_uuid == NULL || data_uuid == NULL || buf == NULL || prof->app_key == 0u ||
        prof->run_count == 0u || prof->run_count > SWITCH_APP_PREFETCH_MAX_RUNS ||
        !switch_app_uuid_nonzero(root_uuid) || !switch_app_uuid_nonzero(data_uuid)) {
        return 0u;
    }
    const size_t total = switch_app_profile_wire_bytes(prof->run_count);
    if (total > cap || total > SWITCH_APP_PROFILE_MAX_BYTES) {
        return 0u;
    }
    const size_t runs_bytes = (size_t)prof->run_count * sizeof(struct switch_app_run);
    struct switch_app_profile_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SWITCH_APP_PROFILE_MAGIC, sizeof(hdr.magic));
    hdr.version = SWITCH_APP_PROFILE_VERSION;
    hdr.header_bytes = (uint32_t)sizeof(hdr);
    hdr.run_count = prof->run_count;
    hdr.launch_count = prof->launch_count;
    hdr.app_key = prof->app_key;
    memcpy(hdr.root_uuid, root_uuid, SWITCH_APP_PREFETCH_UUID_BYTES);
    memcpy(hdr.data_uuid, data_uuid, SWITCH_APP_PREFETCH_UUID_BYTES);
    hdr.payload_fnv64 = switch_app_fnv1a_update(SWITCH_APP_FNV64_OFFSET, prof->runs, runs_bytes);
    memcpy(buf, &hdr, sizeof(hdr));
    memcpy(buf + sizeof(hdr), prof->runs, runs_bytes);
    return total;
}

static inline bool switch_app_profile_decode(const uint8_t *buf, size_t len, uint64_t expected_key,
                                             const uint8_t expected_root[SWITCH_APP_PREFETCH_UUID_BYTES],
                                             const uint8_t expected_data[SWITCH_APP_PREFETCH_UUID_BYTES],
                                             struct switch_app_profile *out)
{
    if (buf == NULL || out == NULL || expected_root == NULL || expected_data == NULL || expected_key == 0u ||
        len < sizeof(struct switch_app_profile_header) || len > SWITCH_APP_PROFILE_MAX_BYTES) {
        return false;
    }
    struct switch_app_profile_header hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (memcmp(hdr.magic, SWITCH_APP_PROFILE_MAGIC, sizeof(hdr.magic)) != 0 ||
        hdr.version != SWITCH_APP_PROFILE_VERSION || hdr.header_bytes != sizeof(hdr) || hdr.app_key != expected_key ||
        hdr.run_count == 0u || hdr.run_count > SWITCH_APP_PREFETCH_MAX_RUNS ||
        len != switch_app_profile_wire_bytes(hdr.run_count)) {
        return false;
    }
    if (!switch_app_uuid_nonzero(expected_root) || !switch_app_uuid_nonzero(expected_data) ||
        memcmp(hdr.root_uuid, expected_root, SWITCH_APP_PREFETCH_UUID_BYTES) != 0 ||
        memcmp(hdr.data_uuid, expected_data, SWITCH_APP_PREFETCH_UUID_BYTES) != 0) {
        return false;
    }
    const size_t runs_bytes = (size_t)hdr.run_count * sizeof(struct switch_app_run);
    if (switch_app_fnv1a_update(SWITCH_APP_FNV64_OFFSET, buf + sizeof(hdr), runs_bytes) != hdr.payload_fnv64) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->app_key = hdr.app_key;
    out->launch_count = hdr.launch_count;
    out->run_count = hdr.run_count;
    memcpy(out->runs, buf + sizeof(hdr), runs_bytes);

    uint32_t total_pages = 0u;
    for (uint32_t i = 0; i < out->run_count; ++i) {
        const struct switch_app_run *r = &out->runs[i];
        if (r->vol_idx >= SWITCH_APP_PREFETCH_VOLUMES || r->file_id == 0u || r->page_count == 0u ||
            r->page_count > SWITCH_APP_PREFETCH_MAX_RUN_PGS) {
            return false;
        }
        if (i > 0u && switch_app_run_compare(&out->runs[i - 1u], r) >= 0) {
            return false;
        }
        total_pages += r->page_count;
        if (total_pages > SWITCH_APP_PREFETCH_CAP_PGS) {
            return false;
        }
    }
    return true;
}

static inline bool switch_app_profile_path(uint64_t app_key, char *out, size_t size)
{
    static const char hex[] = "0123456789abcdef";
    static const char prefix[] = SWITCH_APP_PROFILE_DIR "/";
    static const char suffix[] = ".bin";
    const size_t plen = sizeof(prefix) - 1u;
    const size_t slen = sizeof(suffix) - 1u;
    if (app_key == 0u || out == NULL || size < plen + 16u + slen + 1u) {
        return false;
    }
    memcpy(out, prefix, plen);
    for (unsigned i = 0; i < 16u; ++i) {
        out[plen + i] = hex[(app_key >> ((15u - i) * 4u)) & 0xfu];
    }
    memcpy(out + plen + 16u, suffix, slen + 1u);
    return true;
}

static inline void switch_app_lru_init(struct switch_app_lru *lru)
{
    memset(lru, 0, sizeof(*lru));
}

static inline struct switch_app_profile *switch_app_lru_lookup(struct switch_app_lru *lru, uint64_t app_key)
{
    if (lru == NULL || app_key == 0u) {
        return NULL;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_LRU_CAP; ++i) {
        if (lru->entries[i].valid && lru->entries[i].profile.app_key == app_key) {
            lru->entries[i].last_use_seq = ++lru->seq;
            return &lru->entries[i].profile;
        }
    }
    return NULL;
}

static inline struct switch_app_profile *switch_app_lru_upsert(struct switch_app_lru *lru,
                                                               const struct switch_app_profile *prof)
{
    if (lru == NULL || prof == NULL || prof->app_key == 0u) {
        return NULL;
    }
    uint32_t victim = 0u;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_LRU_CAP; ++i) {
        if (lru->entries[i].valid && lru->entries[i].profile.app_key == prof->app_key) {
            lru->entries[i].profile = *prof;
            lru->entries[i].last_use_seq = ++lru->seq;
            return &lru->entries[i].profile;
        }
        if (!lru->entries[i].valid) {
            victim = i;
            break;
        }
        if (lru->entries[i].last_use_seq < oldest) {
            oldest = lru->entries[i].last_use_seq;
            victim = i;
        }
    }
    if (!lru->entries[victim].valid) {
        ++lru->count;
    }
    lru->entries[victim].valid = true;
    lru->entries[victim].last_use_seq = ++lru->seq;
    lru->entries[victim].profile = *prof;
    return &lru->entries[victim].profile;
}

static inline bool switch_app_should_capture(bool profile_present, uint32_t launch_count)
{
    return !profile_present || (launch_count % SWITCH_APP_PREFETCH_REFRESH_N) == 0u;
}

static inline void switch_app_capture_table_init(struct switch_app_capture_table *t)
{
    memset(t, 0, sizeof(*t));
}

static inline bool switch_app_capture_begin(struct switch_app_capture_table *t, int pid, uint64_t app_key,
                                            uint64_t now_ns)
{
    if (t == NULL || pid <= 0 || app_key == 0u) {
        return false;
    }
    int idx = -1;
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        if (t->slots[i].active && t->slots[i].pid == pid) {
            idx = (int)i;
            break;
        }
        if (!t->slots[i].active && idx < 0) {
            idx = (int)i;
        }
    }
    if (idx < 0) {
        return false;
    }
    struct switch_app_capture_slot *s = &t->slots[idx];
    s->active = true;
    s->pid = pid;
    s->app_key = app_key;
    s->deadline_ns = now_ns + (uint64_t)SWITCH_APP_PREFETCH_CAPTURE_MS * 1000000ULL;
    s->count = 0u;
    return true;
}

static inline bool switch_app_prefetch_record(struct switch_app_capture_table *t, int pid, uint8_t vol_idx,
                                              uint64_t file_id, uint64_t offset, uint32_t size, uint64_t now_ns)
{
    if (t == NULL || pid <= 0) {
        return false;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        struct switch_app_capture_slot *s = &t->slots[i];
        if (!s->active || s->pid != pid) {
            continue;
        }
        if (now_ns > s->deadline_ns || s->count >= SWITCH_APP_PREFETCH_RAW_CAP) {
            return false;
        }
        if (!switch_app_bytes_to_run(vol_idx, file_id, offset, size, &s->events[s->count])) {
            return false;
        }
        ++s->count;
        return true;
    }
    return false;
}

static inline bool switch_app_capture_finish(struct switch_app_capture_table *t, int pid, uint32_t launch_count,
                                             struct switch_app_profile *out)
{
    if (t == NULL || pid <= 0 || out == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        struct switch_app_capture_slot *s = &t->slots[i];
        if (!s->active || s->pid != pid) {
            continue;
        }
        s->active = false;
        memset(out, 0, sizeof(*out));
        out->app_key = s->app_key;
        out->launch_count = launch_count;
        out->run_count = switch_app_coalesce_and_sort(s->events, s->count, out->runs, SWITCH_APP_PREFETCH_MAX_RUNS);
        s->pid = 0;
        s->count = 0u;
        return out->run_count > 0u;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_APP_PREFETCH_MODEL_H */
