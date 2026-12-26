#ifndef SWITCH_APFS_FLETCHER64_H
#define SWITCH_APFS_FLETCHER64_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Cortex-A57 8-lane NEON APFS Fletcher-64 (kernel/switch/vfs/apfs_fletcher64.S).
 * All entry points are leaf routines using only caller-saved GPRs (x0-x16) and
 * caller-saved NEON registers (v0-v7, v16-v19), safe in EL1 without register spills.
 */

/* Hashes (byte_len / 4) 32-bit LE words from `data` with initial state `init`
 * (lo32 = sum1, hi32 = sum2) and returns APFS check bytes ((c2 << 32) | c1). */
uint64_t switch_apfs_fletcher64(const void *data, size_t byte_len, uint64_t init);

/* Same as switch_apfs_fletcher64 with init = 0. */
uint64_t switch_apfs_fletcher64_0(const void *data, size_t byte_len);

/* Hashes (byte_len / 4) 32-bit LE words from `data` with initial state `init`
 * and returns reduced raw sums ((sum2 << 32) | sum1), each in [0, 0xFFFFFFFE]. */
uint64_t switch_apfs_fletcher64_raw(const void *data, size_t byte_len, uint64_t init);

/* APFS object checksum over `block`: skips the leading 8-byte o_cksum field and
 * returns ((c2 << 32) | c1). Matches boot/installer/apfs.c and tools/install/apfs.py. */
uint64_t switch_apfs_obj_checksum(const void *block, size_t block_bytes);

/* Portable scalar reference implementations (host tests & non-arm64 fallback). */
static inline uint64_t switch_apfs_fletcher64_raw_scalar(const void *data, size_t byte_len, uint64_t init)
{
    const uint64_t mod = 0xFFFFFFFFULL;
    const uint8_t *p = (const uint8_t *)data;
    uint64_t sum1 = (init & 0xFFFFFFFFULL) % mod;
    uint64_t sum2 = (init >> 32) % mod;
    const size_t words = byte_len >> 2;

    for (size_t i = 0; i < words; i++, p += 4) {
        uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        sum1 = (sum1 + w) % mod;
        sum2 = (sum2 + sum1) % mod;
    }
    return (sum2 << 32) | sum1;
}

static inline uint64_t switch_apfs_fletcher64_finalize_scalar(uint64_t raw_sums)
{
    const uint64_t mod = 0xFFFFFFFFULL;
    const uint64_t sum1 = (raw_sums & 0xFFFFFFFFULL) % mod;
    const uint64_t sum2 = (raw_sums >> 32) % mod;
    const uint64_t c1 = mod - ((sum1 + sum2) % mod);
    const uint64_t c2 = mod - ((sum1 + c1) % mod);
    return (c2 << 32) | c1;
}

static inline uint64_t switch_apfs_fletcher64_scalar(const void *data, size_t byte_len, uint64_t init)
{
    return switch_apfs_fletcher64_finalize_scalar(switch_apfs_fletcher64_raw_scalar(data, byte_len, init));
}

static inline uint64_t switch_apfs_obj_checksum_scalar(const void *block, size_t block_bytes)
{
    if (block_bytes <= 8) {
        return 0xFFFFFFFFFFFFFFFFULL;
    }
    return switch_apfs_fletcher64_scalar((const uint8_t *)block + 8, block_bytes - 8, 0);
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_APFS_FLETCHER64_H */
