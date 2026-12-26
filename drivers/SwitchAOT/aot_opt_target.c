// SPDX-License-Identifier: GPL-2.0-only
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

static __attribute__((noinline)) uint64_t leaf_atomic_bump(_Atomic uint64_t *dst, uint64_t delta)
{
    return atomic_fetch_add_explicit(dst, delta, memory_order_acq_rel);
}

static __attribute__((noinline)) uint32_t leaf_atomic_cas(_Atomic uint32_t *dst, uint32_t expect, uint32_t want)
{
    uint32_t cur = expect;
    (void)atomic_compare_exchange_strong_explicit(dst, &cur, want, memory_order_acq_rel, memory_order_acquire);
    return cur;
}

static __attribute__((noinline)) _Float16 leaf_half_poly(_Float16 x)
{
    return x * x * (_Float16)0.5f + x - (_Float16)1.25f;
}

static __attribute__((noinline)) void leaf_half_scale(const _Float16 *src, _Float16 *dst, size_t n, _Float16 scale)
{
    for (size_t i = 0; i < n; i++) {
        dst[i] = src[i] * scale + (_Float16)0.25f;
    }
}

int main(void)
{
    _Atomic uint64_t counter = 10;
    uint64_t sum_prev = 0;
    for (uint64_t i = 1; i <= 64; i++) {
        sum_prev += leaf_atomic_bump(&counter, i);
    }

    _Atomic uint32_t flag = 5;
    uint32_t c1 = leaf_atomic_cas(&flag, 5, 9);
    uint32_t c2 = leaf_atomic_cas(&flag, 5, 11);

    float poly_sum = 0.0f;
    for (int i = -8; i <= 8; i++) {
        poly_sum += (float)leaf_half_poly((_Float16)(i * 0.25f));
    }

    _Float16 in[32];
    _Float16 out[32];
    for (size_t i = 0; i < 32; i++) {
        in[i] = (_Float16)((float)i * 0.125f - 2.0f);
    }
    leaf_half_scale(in, out, 32, (_Float16)1.5f);
    float vec_sum = 0.0f;
    for (size_t i = 0; i < 32; i++) {
        vec_sum += (float)out[i];
    }

    printf("counter=%llu prev=%llu cas=%u,%u flag=%u poly=%.6f vec=%.6f\n", (unsigned long long)atomic_load(&counter),
           (unsigned long long)sum_prev, c1, c2, atomic_load(&flag), (double)poly_sum, (double)vec_sum);
    return 0;
}
