// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_AWDL_TEST_COMMON_H
#define SWITCH_AWDL_TEST_COMMON_H

#include "../awdl.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int test_failures;

#define AWDL_CHECK(x)                                                    \
    do {                                                                 \
        if (!(x)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
            ++test_failures;                                             \
        }                                                                \
    } while (0)

static inline size_t awdl_test_unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t k = 0;
    while (s[0] && s[1] && k < cap) {
        if (s[0] == ' ') {
            ++s;
            continue;
        }
        unsigned v = 0;
        if (sscanf(s, "%2x", &v) != 1)
            break;
        out[k++] = (uint8_t)v;
        s += 2;
    }
    return k;
}

static inline uint32_t awdl_test_rnd(uint32_t *state, uint32_t n)
{
    *state = *state * 1103515245u + 12345u;
    return (*state >> 8) % n;
}

static inline int awdl_test_noop_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay_until,
                                    int no_ack)
{
    (void)ctx;
    (void)frame;
    (void)len;
    (void)freq;
    (void)stay_until;
    (void)no_ack;
    return 0;
}

#endif
