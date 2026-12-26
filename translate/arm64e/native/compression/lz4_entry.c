#define LZ4_STATIC_LINKING_ONLY
#include "lz4.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define APPLE_LZ4_COMP_MAGIC   0x31347662u /* 'bv41' */
#define APPLE_LZ4_UNCOMP_MAGIC 0x2d347662u /* 'bv4-' */
#define APPLE_LZ4_EOS_MAGIC    0x24347662u /* 'bv4$' */
#define APPLE_LZ4_BLOCK_SIZE   (64u * 1024u)

static uint32_t load_le32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void store_le32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

size_t switch_lz4raw_decode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
    if (!dst_size || !src_size || src_size > (size_t)INT_MAX)
        return 0;
    int cap = dst_size > (size_t)INT_MAX ? INT_MAX : (int)dst_size;
    int n = LZ4_decompress_safe_partial((const char *)src, (char *)dst, (int)src_size, cap, cap);
    return n < 0 ? 0 : (size_t)n;
}

size_t switch_lz4raw_encode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch)
{
    if (!src_size || !dst_size || !scratch || src_size > (size_t)LZ4_MAX_INPUT_SIZE)
        return 0;
    int cap = dst_size > (size_t)INT_MAX ? INT_MAX : (int)dst_size;
    int n = LZ4_compress_fast_extState(scratch, (const char *)src, (char *)dst, (int)src_size, cap, 1);
    return n < 0 ? 0 : (size_t)n;
}

size_t switch_lz4_decode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
    uint8_t *dst_ptr = dst;
    size_t dst_rem = dst_size;
    const uint8_t *src_ptr = src;
    size_t src_rem = src_size;

    while (dst_rem > 0) {
        if (src_rem < 4)
            return 0;
        uint32_t magic = load_le32(src_ptr);
        if (magic == APPLE_LZ4_COMP_MAGIC) {
            if (src_rem < 12)
                return 0;
            uint32_t uncomp = load_le32(src_ptr + 4);
            uint32_t comp = load_le32(src_ptr + 8);
            src_ptr += 12;
            src_rem -= 12;
            if (src_rem < comp || comp > (uint32_t)INT_MAX)
                return 0;
            size_t dict_len = (size_t)(dst_ptr - dst);
            if (dict_len > 65536u)
                dict_len = 65536u;
            const char *dict = (const char *)(dst_ptr - dict_len);
            int out_cap = dst_rem > (size_t)INT_MAX ? INT_MAX : (int)dst_rem;
            int n;
            if (dst_rem >= uncomp) {
                n = LZ4_decompress_safe_usingDict((const char *)src_ptr, (char *)dst_ptr, (int)comp, out_cap, dict,
                                                  (int)dict_len);
                if (n != (int)uncomp)
                    return 0;
            } else {
                n = LZ4_decompress_safe_partial_usingDict((const char *)src_ptr, (char *)dst_ptr, (int)comp, out_cap,
                                                          out_cap, dict, (int)dict_len);
                if (n < 0)
                    return 0;
                return (size_t)(dst_ptr - dst) + (size_t)n;
            }
            dst_ptr += n;
            dst_rem -= (size_t)n;
            src_ptr += comp;
            src_rem -= comp;
        } else if (magic == APPLE_LZ4_UNCOMP_MAGIC) {
            if (src_rem < 8)
                return 0;
            uint32_t uncomp = load_le32(src_ptr + 4);
            src_ptr += 8;
            src_rem -= 8;
            if (src_rem < uncomp)
                return 0;
            if (dst_rem <= uncomp) {
                memcpy(dst_ptr, src_ptr, dst_rem);
                return (size_t)(dst_ptr - dst) + dst_rem;
            }
            memcpy(dst_ptr, src_ptr, uncomp);
            dst_ptr += uncomp;
            dst_rem -= uncomp;
            src_ptr += uncomp;
            src_rem -= uncomp;
        } else if (magic == APPLE_LZ4_EOS_MAGIC) {
            return (size_t)(dst_ptr - dst);
        } else {
            return 0;
        }
    }
    return (size_t)(dst_ptr - dst);
}

size_t switch_lz4_encode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch)
{
    if (!scratch)
        return 0;
    uint8_t *dst_ptr = dst;
    size_t dst_rem = dst_size;
    const uint8_t *src_ptr = src;
    size_t src_rem = src_size;

    while (src_rem > 0) {
        size_t chunk = src_rem > APPLE_LZ4_BLOCK_SIZE ? APPLE_LZ4_BLOCK_SIZE : src_rem;
        int compressed = 0;
        if (dst_rem > 12) {
            size_t avail = dst_rem - 12;
            int cap = avail > chunk ? (int)chunk : (int)avail;
            compressed =
                LZ4_compress_fast_extState(scratch, (const char *)src_ptr, (char *)(dst_ptr + 12), (int)chunk, cap, 1);
        }
        if (compressed > 0 && (size_t)compressed + 4 < chunk) {
            store_le32(dst_ptr, APPLE_LZ4_COMP_MAGIC);
            store_le32(dst_ptr + 4, (uint32_t)chunk);
            store_le32(dst_ptr + 8, (uint32_t)compressed);
            dst_ptr += 12 + (size_t)compressed;
            dst_rem -= 12 + (size_t)compressed;
        } else {
            if (dst_rem < 8 + chunk)
                return 0;
            store_le32(dst_ptr, APPLE_LZ4_UNCOMP_MAGIC);
            store_le32(dst_ptr + 4, (uint32_t)chunk);
            memcpy(dst_ptr + 8, src_ptr, chunk);
            dst_ptr += 8 + chunk;
            dst_rem -= 8 + chunk;
        }
        src_ptr += chunk;
        src_rem -= chunk;
    }

    if (dst_rem < 4)
        return 0;
    store_le32(dst_ptr, APPLE_LZ4_EOS_MAGIC);
    return (size_t)(dst_ptr - dst) + 4;
}
