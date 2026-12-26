/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_UTIL_H
#define SWITCH_A3_UTIL_H

#include <stddef.h>
#include <stdint.h>

#if defined(SWITCH_A3_ROM_LIBC) && SWITCH_A3_ROM_LIBC
extern int switch_a3_rom_memcmp(const void *a, const void *b, size_t n);
extern void *switch_a3_rom_memcpy(void *dst, const void *src, size_t n);
extern void *switch_a3_rom_memset(void *dst, int val, size_t n);

static inline void switch_a3_memcpy(void *dst, const void *src, size_t n)
{
    switch_a3_rom_memcpy(dst, src, n);
}

static inline void switch_a3_memzero(void *dst, size_t n)
{
    switch_a3_rom_memset(dst, 0, n);
}

static inline int switch_a3_memcmp(const void *a, const void *b, size_t n)
{
    return switch_a3_rom_memcmp(a, b, n);
}
#else
void switch_a3_memcpy(void *dst, const void *src, size_t n);
void switch_a3_memzero(void *dst, size_t n);
int switch_a3_memcmp(const void *a, const void *b, size_t n);
#endif

static inline uint16_t switch_a3_rd16(const void *p)
{
    const uint8_t *b = p;
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static inline uint32_t switch_a3_rd32(const void *p)
{
    const uint8_t *b = p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline void switch_a3_wr16(void *p, uint16_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
}

static inline void switch_a3_wr32(void *p, uint32_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static inline uint16_t switch_a3_rd_be16(const void *p)
{
    const uint8_t *b = p;
    return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}

static inline void switch_a3_wr_be16(void *p, uint16_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)(v >> 8);
    b[1] = (uint8_t)v;
}

static inline uint32_t switch_a3_rd_be32(const void *p)
{
    const uint8_t *b = p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static inline void switch_a3_wr_be32(void *p, uint32_t v)
{
    uint8_t *b = p;
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

static inline int switch_a3_mac_valid(const uint8_t mac[6])
{
    if (!mac || (mac[0] & 1u))
        return 0;
    uint8_t nonzero = 0;
    for (size_t i = 0; i < 6u; ++i)
        nonzero |= mac[i];
    return nonzero != 0;
}

extern uint32_t switch_a3_en0_activity;

#endif
