// SPDX-License-Identifier: GPL-2.0-only
#ifndef ARM64E_TEST_STATE_JIT_H
#define ARM64E_TEST_STATE_JIT_H

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

struct a64x_test_state {
    uint64_t x[31];
    uint64_t nzcv;
    uint64_t q[32][2];
} __attribute__((aligned(16)));

typedef void (*a64x_test_state_fn)(struct a64x_test_state *);

#define A64X_TEST_FRAME_HEAD (2 + 5 + 4 + 1 + 32 + 2 + 29 + 1)

static inline int a64x_test_emit_frame(uint32_t *c, const uint32_t *body, int nbody)
{
    int n = 0;
    c[n++] = 0xA9BF7BFDu;
    c[n++] = 0xD10283FFu;
    for (int i = 0; i < 5; i++)
        c[n++] = 0xA9000000u | ((uint32_t)(2 * i) << 15) | ((20u + 2 * i) << 10) | (31u << 5) | (19u + 2 * i);
    for (int i = 0; i < 4; i++)
        c[n++] = 0x6D000000u | ((uint32_t)(10 + 2 * i) << 15) | ((9u + 2 * i) << 10) | (31u << 5) | (8u + 2 * i);
    c[n++] = 0xF9004BE0u;
    for (uint32_t i = 0; i < 32; i++)
        c[n++] = 0x3DC00000u | ((256u / 16 + i) << 10) | i;
    c[n++] = 0xF9407C01u;
    c[n++] = 0xD51B4201u;
    for (uint32_t i = 1; i < 31; i++)
        if (i != 18)
            c[n++] = 0xF9400000u | (i << 10) | i;
    c[n++] = 0xF9400000u;
    memcpy(c + n, body, (size_t)nbody * 4);
    n += nbody;
    c[n++] = 0xA9BF07E0u;
    c[n++] = 0xF94053E0u;
    for (uint32_t i = 2; i < 31; i++)
        if (i != 18)
            c[n++] = 0xF9000000u | (i << 10) | i;
    c[n++] = 0xD53B4201u;
    c[n++] = 0xF9007C01u;
    c[n++] = 0xA8C10FE2u;
    c[n++] = 0xF9000002u;
    c[n++] = 0xF9000403u;
    for (uint32_t i = 0; i < 32; i++)
        c[n++] = 0x3D800000u | ((256u / 16 + i) << 10) | i;
    for (int i = 0; i < 5; i++)
        c[n++] = 0xA9400000u | ((uint32_t)(2 * i) << 15) | ((20u + 2 * i) << 10) | (31u << 5) | (19u + 2 * i);
    for (int i = 0; i < 4; i++)
        c[n++] = 0x6D400000u | ((uint32_t)(10 + 2 * i) << 15) | ((9u + 2 * i) << 10) | (31u << 5) | (8u + 2 * i);
    c[n++] = 0x910283FFu;
    c[n++] = 0xA8C17BFDu;
    c[n++] = 0xD65F03C0u;
    return n;
}

static inline a64x_test_state_fn a64x_test_compile_frame(uint32_t *at, const uint32_t *body, int nbody)
{
    pthread_jit_write_protect_np(0);
    int n = a64x_test_emit_frame(at, body, nbody);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(at, (size_t)n * 4);
    return (a64x_test_state_fn)(uintptr_t)at;
}

static inline uint32_t *a64x_test_alloc_jit(size_t bytes)
{
    return (uint32_t *)mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
}

static inline uint64_t a64x_test_xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

#endif
