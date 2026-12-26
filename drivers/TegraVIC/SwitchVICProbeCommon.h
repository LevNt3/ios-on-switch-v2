// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

inline uint32_t switch_vic_probe_pixel_distance(uint32_t a, uint32_t b)
{
    uint32_t most = 0;
    for (uint32_t shift = 0; shift < 32; shift += 8) {
        const uint32_t p = (a >> shift) & 0xff, q = (b >> shift) & 0xff;
        const uint32_t d = p > q ? p - q : q - p;
        most = d > most ? d : most;
    }
    return most;
}

template <class Reply, class CleanFn>
inline void switch_vic_probe_summarise(Reply *reply, uint32_t controlMask, CleanFn &&isClean)
{
    reply->cleanCases = 0;
    for (uint32_t i = 0; i < reply->count; i++) {
        if (isClean(reply->results[i]))
            reply->cleanCases |= 1u << i;
    }
    reply->controlsClean = (reply->cleanCases & controlMask) == controlMask;
}
