// SPDX-License-Identifier: GPL-2.0-only
#include <kern/misc_protos.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>

#include <switch/readahead_policy.h>

/* Cached bytes + 1 so 0 means uninitialized and 1 means disabled (switch-rdonly-ra-kb=0). */
static uint32_t switch_ra_rdonly_cached;

uint32_t switch_readahead_rdonly_base_bytes(void)
{
    uint32_t cached = os_atomic_load(&switch_ra_rdonly_cached, relaxed);
    if (__probable(cached != 0)) {
        return cached - 1u;
    }
    const uint32_t default_bytes = switch_readahead_clamp_bytes(SWITCH_RA_RDONLY_DEFAULT_KB, PAGE_SIZE);
    if (PE_state.bootArgs == NULL) {
        return default_bytes;
    }
    uint32_t kb = SWITCH_RA_RDONLY_DEFAULT_KB;
    if (!PE_parse_boot_argn("switch-rdonly-ra-kb", &kb, (int)sizeof(kb))) {
        kb = SWITCH_RA_RDONLY_DEFAULT_KB;
    }
    const uint32_t bytes = switch_readahead_clamp_bytes(kb, PAGE_SIZE);
    os_atomic_store(&switch_ra_rdonly_cached, bytes + 1u, relaxed);
    return bytes;
}
