// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_APP_PREFETCH_INTERNAL_H
#define SWITCH_APP_PREFETCH_INTERNAL_H

#include <stdint.h>
#include <sys/mount.h>
#include "app_prefetch_model.h"
#include "prefetch_internal.h"

struct switch_app_raw_event {
    const void *vp;
    uint64_t offset;
    uint32_t length;
    uint32_t vid;
    uint8_t vol_idx;
    uint8_t ready;
    uint16_t reserved;
};

bool switch_app_store_load(uint64_t app_key, const struct switch_prefetch_header *vol_key,
                           struct switch_app_profile *out);
bool switch_app_store_save(const struct switch_app_profile *prof, const struct switch_prefetch_header *vol_key,
                           uint32_t *stopping);
uint32_t switch_app_store_resolve_events(struct switch_app_raw_event *events, uint32_t count, mount_t *mounts,
                                         const fsid_t *fsids, uint32_t *stopping, struct switch_app_run *out_runs);

#endif /* SWITCH_APP_PREFETCH_INTERNAL_H */
