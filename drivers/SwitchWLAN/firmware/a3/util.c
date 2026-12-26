/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "util.h"

uint32_t switch_a3_en0_activity;

#if !defined(SWITCH_A3_ROM_LIBC) || !SWITCH_A3_ROM_LIBC
__attribute__((noinline)) void switch_a3_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}

__attribute__((noinline)) void switch_a3_memzero(void *dst, size_t n)
{
    uint8_t *d = dst;
    for (size_t i = 0; i < n; ++i)
        d[i] = 0;
}

__attribute__((noinline)) int switch_a3_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a;
    const uint8_t *y = b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return 0;
}
#endif
