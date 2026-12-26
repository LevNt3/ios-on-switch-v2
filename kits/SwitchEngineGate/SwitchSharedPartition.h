// SPDX-License-Identifier: BSD-2-Clause-Patent
// Owner bitmask for a PMC partition shared by multiple host1x engines (e.g. T210 partition 26 shared by NVDEC and
// NVJPG). Keying by owner bit rather than an integer count prevents underflow if an engine releases twice after a
// failed bring-up or wedge.
#pragma once
#include <stdint.h>

struct SwitchSharedPartition {
    uint32_t owners = 0;

    bool acquire(uint32_t owner)
    {
        return __atomic_fetch_or(&owners, owner, __ATOMIC_ACQ_REL) == 0;
    }

    bool release(uint32_t owner)
    {
        return __atomic_and_fetch(&owners, ~owner, __ATOMIC_ACQ_REL) == 0;
    }

    bool any() const
    {
        return __atomic_load_n(&owners, __ATOMIC_ACQUIRE) != 0;
    }

    bool heldBy(uint32_t owner) const
    {
        return (__atomic_load_n(&owners, __ATOMIC_ACQUIRE) & owner) != 0;
    }
};
