// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_HEX_H
#define SWITCH_HEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int switch_hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static inline bool switch_hex_decode(const char *hex, uint8_t *out, size_t out_bytes)
{
    for (size_t i = 0; i < out_bytes; ++i) {
        const int hi = switch_hex_nibble(hex[i * 2]);
        const int lo = switch_hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif
