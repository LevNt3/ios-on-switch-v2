// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stddef.h>
#include <stdint.h>

struct switch_dsc_l2_hot_table {
    uint8_t uuid[16];
    const uint64_t *unslid_vas;
    uint32_t count;
};

#if defined(SWITCH_IPSW_KIND_24B119)
#include "dsc_l2_hot_24B119.h"
#define SWITCH_DSC_L2_HOT_TABLES switch_dsc_l2_hot_24B119
#elif defined(KERNEL) && !defined(SWITCH_IPSW_KIND_21H461)
#error "dsc_l2_hot.h: missing owner_header / SWITCH_IPSW_KIND_*"
#endif

static inline const struct switch_dsc_l2_hot_table *
switch_dsc_l2_hot_match(const uint8_t uuid[16], const struct switch_dsc_l2_hot_table *tables, size_t count)
{
    if (uuid == NULL || tables == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        if (__builtin_memcmp(tables[i].uuid, uuid, 16) == 0) {
            return &tables[i];
        }
    }
    return NULL;
}

static inline const struct switch_dsc_l2_hot_table *switch_dsc_l2_hot_for_uuid(const uint8_t uuid[16])
{
#ifdef SWITCH_DSC_L2_HOT_TABLES
    return switch_dsc_l2_hot_match(uuid, SWITCH_DSC_L2_HOT_TABLES,
                                   sizeof(SWITCH_DSC_L2_HOT_TABLES) / sizeof(SWITCH_DSC_L2_HOT_TABLES[0]));
#else
    (void)uuid;
    return NULL;
#endif
}
