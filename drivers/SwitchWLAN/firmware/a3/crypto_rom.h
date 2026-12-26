/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_CRYPTO_ROM_H
#define SWITCH_A3_CRYPTO_ROM_H

#include <stddef.h>
#include <stdint.h>

struct switch_a3_sha256_ctx {
    uint32_t h[8];
    uint32_t nl, nh;
    uint32_t data[16];
    uint32_t num, md_len;
};

_Static_assert(sizeof(struct switch_a3_sha256_ctx) == 112, "ROM SHA256_CTX size");

struct switch_a3_rom_passhash {
    uint8_t u[20];
    int32_t count;
    uint8_t output[40];
    const uint8_t *password;
    int32_t passlen;
    const uint8_t *ssid;
    int32_t ssidlen;
    int32_t iters;
};

_Static_assert(sizeof(struct switch_a3_rom_passhash) == 84, "ROM passhash_t size");

extern int switch_a3_rom_sha256_init(struct switch_a3_sha256_ctx *ctx);
extern int switch_a3_rom_sha256_update(struct switch_a3_sha256_ctx *ctx, const void *data, size_t len);
extern int switch_a3_rom_sha256_final(uint8_t out[32], struct switch_a3_sha256_ctx *ctx);
extern void switch_a3_rom_sha256(const void *data, size_t len, uint8_t out[32]);
extern void switch_a3_rom_hmac_sha256(const uint8_t *key, int key_len, const uint8_t *data, int data_len,
                                      uint8_t out[32], int *out_len);
extern int switch_a3_rom_kdf_sha256(const uint8_t *key, int key_len, const uint8_t *prefix, int prefix_len,
                                    const uint8_t *data, int data_len, uint8_t *out, int out_bytes);
extern void switch_a3_rom_hmac_sha1(const uint8_t *data, int data_len, const uint8_t *key, int key_len,
                                    uint8_t out[20]);
extern int switch_a3_rom_do_passhash(struct switch_a3_rom_passhash *ph, int iters);
extern void switch_a3_rom_wpa_calc_ptk(const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32],
                                       const uint8_t snonce[32], const uint8_t *pmk, uint32_t pmk_len, uint8_t *out,
                                       uint32_t out_len);
extern void switch_a3_rom_wpa_calc_ptk_sha256(const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32],
                                              const uint8_t snonce[32], const uint8_t *pmk, uint32_t pmk_len,
                                              uint8_t *out, uint32_t out_len);
extern const uint8_t *switch_a3_rom_wpa_find_kde(const uint8_t *buf, uint32_t len, uint8_t type);
extern void switch_a3_rom_aes_cmac(const uint8_t *buf, uint32_t len, const uint8_t *key, uint32_t key_len,
                                   uint8_t out[16]);
extern int switch_a3_rom_aes_unwrap(uint32_t kek_len, const uint8_t *kek, uint32_t cipher_len, const uint8_t *cipher,
                                    uint8_t *plain);
extern void switch_a3_rom_getrand(void *wlc, uint8_t *buf, int len);

void switch_a3_hmac_sha256_vec(const uint8_t *key, size_t key_len, const uint8_t *const *parts, const size_t *lens,
                               size_t count, uint8_t out[32]);
void switch_a3_hkdf_expand_sha256(const uint8_t prk[32], const uint8_t *info, size_t info_len, uint8_t *out,
                                  size_t out_len);
int switch_a3_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);
void switch_a3_zero_secret(void *ptr, size_t len);

#endif
