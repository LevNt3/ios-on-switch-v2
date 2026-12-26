// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_PREFETCH_INTERNAL_H
#define SWITCH_PREFETCH_INTERNAL_H

#include <stdint.h>
#include <sys/mount.h>
#include <switch/prefetch_vm.h>
#include "prefetch_list.h"

#define SWITCH_PREFETCH_LOG_ENTRIES (1u << 18) /* 262144 x 32 B = 8 MiB (4 GiB / 512) */
#define SWITCH_PREFETCH_MAX_RUNS    (1u << 18)
#define SWITCH_PREFETCH_CAP_PAGES   ((2ULL << 30) / 4096ULL)

struct switch_prefetch_file_meta {
    uint64_t file_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
};

/* What a save writes: the list's path, its name in the log, the pages its runs may cover and the record log's size. */
struct switch_prefetch_save_target {
    const char *path;
    const char *what;
    uint64_t cap_pages;
    uint32_t log_capacity;
};

struct switch_prefetch_run;
struct switch_named_file;

void switch_prefetch_list_path(char *out, size_t size);
void switch_prefetch_user_list_path(char *out, size_t size);
/* prefetch_load.c: the identity this boot's lists must carry (false: not known yet), and the runs of the list at
 * `path` saved under `expected`'s identity, or NULL and why. */
bool switch_prefetch_expected_key(struct switch_prefetch_header *key);
struct switch_prefetch_run *switch_prefetch_load_list(const char *path, const struct switch_prefetch_header *expected,
                                                      uint32_t *count_out, size_t *alloc_bytes_out,
                                                      const char **why_out);
/* files: run_count slots for the files it opens, which the save names this boot's reads by. Returns how many. `user`:
 * a replay after Boot Complete, every run read at once. */
uint32_t switch_prefetch_replay_runs(const struct switch_prefetch_run *runs, uint32_t run_count,
                                     struct switch_named_file *files, bool user);
uint64_t switch_prefetch_replay_list_bytes(void);
void switch_prefetch_mounts(mount_t *mounts, const fsid_t **fsids);
void switch_cryptex_mounted(unsigned index, mount_t mount);
void switch_prefetch_volumes_mounted(mount_t root_mount, mount_t data_mount);
void switch_boot_io_report(void);
void switch_boot_io_complete(void);
mount_t switch_prefetch_busy_mount(mount_t expected_mp, fsid_t fsid);
bool switch_prefetch_vnode_meta(vnode_t vp, mount_t expected_mount, uint64_t expected_file_id, vfs_context_t ctx,
                                uint64_t *file_id_out, struct switch_prefetch_file_meta *meta_out);
bool switch_prefetch_vget_regular(mount_t mp, fsid_t fsid, uint64_t file_id, vfs_context_t ctx, vnode_t *vp_out,
                                  struct switch_prefetch_file_meta *meta_out);
/* The next list is this boot's record log alone: what it read and what it used of the replay, in first-need order.
 * files: the replay's, for naming; sorted here. Takes ownership of *log_p and frees it once ranges are built. */
void switch_prefetch_save_next(struct switch_record_entry **log_p, size_t log_bytes, uint32_t appended,
                               struct switch_named_file *files, uint32_t file_count,
                               const struct switch_prefetch_header *expected_key, mount_t *mounts, const fsid_t *fsids,
                               uint32_t mount_count, const struct switch_prefetch_save_target *target);

/* prefetch_user.c */
struct switch_prefetch_user {
    struct switch_record_entry *log;
    struct switch_named_file *files;
    size_t files_bytes;
    uint32_t file_count;
    bool list_loaded;
    uint64_t list_bytes;
};

/* At Boot Complete, once the boot's record has stopped: starts the window's record and replays the last user list. */
void switch_prefetch_user_begin(const struct switch_prefetch_header *key, struct switch_prefetch_user *user);
/* Waits the window out, then saves its record as the next user list; ends at once on shutdown, saving nothing. */
void switch_prefetch_user_finish(const struct switch_prefetch_header *key, struct switch_prefetch_user *user);

#endif
