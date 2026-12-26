// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_ENDIAN_H
#define SWITCH_ENDIAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline uint16_t switch_le16(const void *p)
{
    uint16_t v = 0;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t switch_le32(const void *p)
{
    uint32_t v = 0;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t switch_le64(const void *p)
{
    uint64_t v = 0;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t switch_be16(const void *p)
{
    return __builtin_bswap16(switch_le16(p));
}

static inline uint32_t switch_be32(const void *p)
{
    return __builtin_bswap32(switch_le32(p));
}

static inline uint64_t switch_be64(const void *p)
{
    return __builtin_bswap64(switch_le64(p));
}

static inline void switch_put_le16(void *p, uint16_t v)
{
    __builtin_memcpy(p, &v, sizeof(v));
}

static inline void switch_put_le32(void *p, uint32_t v)
{
    __builtin_memcpy(p, &v, sizeof(v));
}

static inline void switch_put_le64(void *p, uint64_t v)
{
    __builtin_memcpy(p, &v, sizeof(v));
}

static inline void switch_put_be16(void *p, uint16_t v)
{
    const uint16_t swapped = __builtin_bswap16(v);
    __builtin_memcpy(p, &swapped, sizeof(swapped));
}

static inline void switch_put_be32(void *p, uint32_t v)
{
    const uint32_t swapped = __builtin_bswap32(v);
    __builtin_memcpy(p, &swapped, sizeof(swapped));
}

static inline void switch_put_be64(void *p, uint64_t v)
{
    const uint64_t swapped = __builtin_bswap64(v);
    __builtin_memcpy(p, &swapped, sizeof(swapped));
}

static inline uint32_t switch_volatile_le32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t switch_volatile_be32(const volatile uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t switch_volatile_le64(const volatile uint8_t *p)
{
    return (uint64_t)switch_volatile_le32(p) | ((uint64_t)switch_volatile_le32(p + 4) << 32);
}

#ifdef __cplusplus
}
#endif

#endif
