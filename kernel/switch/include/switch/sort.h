// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_SORT_H
#define SWITCH_SORT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void switch_sort_swap(uint8_t *a, uint8_t *b, size_t size)
{
    uint8_t buf[64];
    while (size > 0u) {
        const size_t chunk = size < sizeof(buf) ? size : sizeof(buf);
        memcpy(buf, a, chunk);
        memcpy(a, b, chunk);
        memcpy(b, buf, chunk);
        a += chunk;
        b += chunk;
        size -= chunk;
    }
}

static inline void switch_sort_sift_down(uint8_t *base, size_t root, size_t count, size_t size,
                                         int (*compar)(const void *, const void *))
{
    for (;;) {
        const size_t left = root * 2u + 1u;
        if (left >= count) {
            return;
        }
        size_t child = left;
        const size_t right = left + 1u;
        if (right < count && compar(base + left * size, base + right * size) < 0) {
            child = right;
        }
        if (compar(base + root * size, base + child * size) >= 0) {
            return;
        }
        switch_sort_swap(base + root * size, base + child * size, size);
        root = child;
    }
}

/* In-place worst-case O(n log n) heapsort with O(1) stack space; avoids Berkeley qsort's O(n^2) behavior. */
static inline void switch_heapsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *))
{
    if (nmemb < 2u || size == 0u) {
        return;
    }
    uint8_t *bytes = (uint8_t *)base;
    for (size_t i = nmemb / 2u; i > 0u; --i) {
        switch_sort_sift_down(bytes, i - 1u, nmemb, size, compar);
    }
    for (size_t end = nmemb - 1u; end > 0u; --end) {
        switch_sort_swap(bytes, bytes + end * size, size);
        switch_sort_sift_down(bytes, 0u, end, size, compar);
    }
}

#ifdef __cplusplus
}
#endif

#endif
