// SPDX-License-Identifier: GPL-2.0-only
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "lzfse_internal.h"
#include "lzvn_decode_base.h"

#define SWITCH_LZFSE_MAGIC_EOS 0x24787662u /* "bvx$" */

_Static_assert(sizeof(lzfse_decoder_state) <= 65536u, "lzfse_decoder_state exceeds 64 KiB scratch slot");

static inline uint32_t switch_lzfse_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t switch_lzfse_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                                  size_t scratch_size)
{
    if (scratch == NULL || scratch_size < sizeof(lzfse_decoder_state)) {
        return 0u;
    }
    lzfse_decoder_state *s = (lzfse_decoder_state *)scratch;
    memset(s, 0, sizeof(*s));
    s->src = src;
    s->src_begin = src;
    s->src_end = src + src_size;
    s->dst = dst;
    s->dst_begin = dst;
    s->dst_end = dst + dst_size;
    const int ret = lzfse_decode(s);
    if (ret == LZFSE_STATUS_OK) {
        return (size_t)(s->dst - dst);
    }
    if (ret == LZFSE_STATUS_DST_FULL && s->dst == s->dst_end && s->src_end - s->src >= 4 &&
        switch_lzfse_le32(s->src) == SWITCH_LZFSE_MAGIC_EOS) {
        return dst_size;
    }
    return 0u;
}

size_t switch_lzvn_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
    lzvn_decoder_state dstate;
    memset(&dstate, 0, sizeof(dstate));
    dstate.src = src;
    dstate.src_end = src + src_size;
    dstate.dst = dst;
    dstate.dst_begin = dst;
    dstate.dst_end = dst + dst_size;
    lzvn_decode(&dstate);
    if (dstate.end_of_stream == 0 &&
        (dstate.dst != dstate.dst_end || dstate.src >= dstate.src_end || *dstate.src != 0x06u)) {
        return 0u;
    }
    return (size_t)(dstate.dst - dst);
}
