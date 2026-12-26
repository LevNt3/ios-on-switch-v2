/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "crypto_rom.h"
#include "util.h"

__attribute__((noinline)) void switch_a3_hmac_sha256_vec(const uint8_t *key, size_t key_len,
                                                         const uint8_t *const *parts, const size_t *lens, size_t count,
                                                         uint8_t out[32])
{
    uint8_t kblock[64];
    struct switch_a3_sha256_ctx ctx;
    switch_a3_memzero(kblock, sizeof kblock);
    if (key_len > 64)
        switch_a3_rom_sha256(key, key_len, kblock);
    else
        switch_a3_memcpy(kblock, key, key_len);
    const uint8_t *out_part = out;
    const size_t out_len = 32;
    for (unsigned pass = 0; pass < 2; ++pass) {
        const uint8_t mask = pass ? 0x6au : 0x36u;
        for (size_t i = 0; i < 64; ++i)
            kblock[i] ^= mask;
        switch_a3_rom_sha256_init(&ctx);
        switch_a3_rom_sha256_update(&ctx, kblock, 64);
        for (size_t i = 0; i < count; ++i)
            if (lens[i])
                switch_a3_rom_sha256_update(&ctx, parts[i], lens[i]);
        switch_a3_rom_sha256_final(out, &ctx);
        parts = &out_part;
        lens = &out_len;
        count = 1;
    }
}

__attribute__((noinline)) void switch_a3_hkdf_expand_sha256(const uint8_t prk[32], const uint8_t *info, size_t info_len,
                                                            uint8_t *out, size_t out_len)
{
    uint8_t prev[32];
    uint8_t counter = 1;
    const uint8_t *parts[3] = {prev, info, &counter};
    size_t lens[3] = {0, info_len, 1};
    for (size_t produced = 0; produced < out_len; ++counter) {
        switch_a3_hmac_sha256_vec(prk, 32, parts, lens, 3, prev);
        lens[0] = 32;
        const size_t take = (out_len - produced) < 32 ? (out_len - produced) : 32;
        switch_a3_memcpy(out + produced, prev, take);
        produced += take;
    }
}

__attribute__((noinline)) int switch_a3_ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

__attribute__((noinline)) void switch_a3_zero_secret(void *ptr, size_t len)
{
    volatile uint8_t *bytes = (volatile uint8_t *)ptr;
    for (size_t i = 0; i < len; ++i)
        bytes[i] = 0;
}
