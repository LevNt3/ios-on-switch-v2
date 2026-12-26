/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_TEST_SUPPORT_H
#define SWITCH_A3_TEST_SUPPORT_H

#include <stddef.h>
#include <stdint.h>
#include "util.h"

#define SWITCH_TEST_DONE_MAGIC 0x53574133u

#define SWITCH_REQUIRE(condition) \
    do {                          \
        if (!(condition))         \
            return __LINE__;      \
    } while (0)

static inline void switch_test_zero(void *dst, size_t n)
{
    uint8_t *b = dst;
    for (size_t i = 0; i < n; ++i)
        b[i] = 0;
}

static inline void switch_test_copy(void *dst, const void *src, size_t n)
{
    uint8_t *out = dst;
    const uint8_t *in = src;
    for (size_t i = 0; i < n; ++i)
        out[i] = in[i];
}

static inline int switch_test_equal(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i])
            return 0;
    return 1;
}

#define SWITCH_A3_DEFINE_MEM_FUNCS()                                         \
    __attribute__((used)) void *memcpy(void *dst, const void *src, size_t n) \
    {                                                                        \
        switch_test_copy(dst, src, n);                                       \
        return dst;                                                          \
    }                                                                        \
    __attribute__((used)) void *memset(void *dst, int value, size_t n)       \
    {                                                                        \
        uint8_t *b = dst;                                                    \
        for (size_t i = 0; i < n; ++i)                                       \
            b[i] = (uint8_t)value;                                           \
        return dst;                                                          \
    }

#define SWITCH_A3_DEFINE_TEST_HEAP(size_bytes)                                \
    static uint8_t switch_test_heap_[size_bytes] __attribute__((aligned(8))); \
    static size_t switch_test_heap_used_;                                     \
    static inline void switch_test_heap_reset(void)                           \
    {                                                                         \
        switch_test_heap_used_ = 0;                                           \
    }                                                                         \
    void *switch_a3_malloc_zero(uint32_t length)                              \
    {                                                                         \
        const size_t aligned = ((size_t)length + 7u) & ~7u;                   \
        if (switch_test_heap_used_ + aligned > sizeof switch_test_heap_)      \
            return NULL;                                                      \
        void *ptr = switch_test_heap_ + switch_test_heap_used_;               \
        switch_test_heap_used_ += aligned;                                    \
        switch_test_zero(ptr, length);                                        \
        return ptr;                                                           \
    }

#define SWITCH_A3_DEFINE_SINGLE_HEAP(size_bytes)                              \
    static uint8_t switch_test_heap_[size_bytes] __attribute__((aligned(8))); \
    void *switch_a3_malloc_zero(uint32_t length)                              \
    {                                                                         \
        if (length > sizeof switch_test_heap_)                                \
            return NULL;                                                      \
        switch_test_zero(switch_test_heap_, length);                          \
        return switch_test_heap_;                                             \
    }

#define SWITCH_A3_CONTROL_RESULTS(count)                                        \
    __attribute__((used)) volatile uint32_t switch_control_test_results[count]; \
    volatile uint32_t switch_control_test_done

#endif
