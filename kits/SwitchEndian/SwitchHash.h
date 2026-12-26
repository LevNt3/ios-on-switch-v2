// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_HASH_H
#define SWITCH_HASH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_FNV1A_32_OFFSET UINT32_C(0x811c9dc5)
#define SWITCH_FNV1A_32_PRIME  UINT32_C(0x01000193)
#define SWITCH_FNV1A_64_OFFSET UINT64_C(0xcbf29ce484222325)
#define SWITCH_FNV1A_64_PRIME  UINT64_C(0x100000001b3)

static inline uint32_t switch_fnv1a_32_update(uint32_t hash, const void *data, size_t length)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < length; ++i) {
        hash ^= p[i];
        hash *= SWITCH_FNV1A_32_PRIME;
    }
    return hash;
}

static inline uint32_t switch_fnv1a_32(const void *data, size_t length)
{
    return switch_fnv1a_32_update(SWITCH_FNV1A_32_OFFSET, data, length);
}

static inline uint64_t switch_fnv1a_64_update(uint64_t hash, const void *data, size_t length)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < length; ++i) {
        hash ^= p[i];
        hash *= SWITCH_FNV1A_64_PRIME;
    }
    return hash;
}

static inline uint64_t switch_fnv1a_64(const void *data, size_t length)
{
    return switch_fnv1a_64_update(SWITCH_FNV1A_64_OFFSET, data, length);
}

#ifdef __cplusplus
}
#endif

#endif
