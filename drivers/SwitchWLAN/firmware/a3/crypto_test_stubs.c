/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "crypto_rom.h"
#include "util.h"
#include <stdint.h>

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static uint32_t rotl32(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32u - n));
}

#define rd_be32 switch_a3_rd_be32
#define wr_be32 switch_a3_wr_be32

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static void sha256_block(struct switch_a3_sha256_ctx *ctx, const uint8_t blk[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i)
        w[i] = rd_be32(blk + 4u * i);
    for (unsigned i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    uint32_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
    for (unsigned i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
        const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->h[0] += a;
    ctx->h[1] += b;
    ctx->h[2] += c;
    ctx->h[3] += d;
    ctx->h[4] += e;
    ctx->h[5] += f;
    ctx->h[6] += g;
    ctx->h[7] += h;
}

int switch_a3_rom_sha256_init(struct switch_a3_sha256_ctx *ctx)
{
    ctx->h[0] = 0x6a09e667u;
    ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u;
    ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu;
    ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu;
    ctx->h[7] = 0x5be0cd19u;
    ctx->nl = ctx->nh = ctx->num = 0;
    ctx->md_len = 32;
    return 1;
}

int switch_a3_rom_sha256_update(struct switch_a3_sha256_ctx *ctx, const void *data, size_t len)
{
    const uint8_t *p = data;
    uint8_t *buf = (uint8_t *)ctx->data;
    const uint64_t total = (((uint64_t)ctx->nh << 32) | ctx->nl) + ((uint64_t)len << 3);
    ctx->nl = (uint32_t)total;
    ctx->nh = (uint32_t)(total >> 32);
    for (size_t i = 0; i < len; ++i) {
        buf[ctx->num++] = p[i];
        if (ctx->num == 64u) {
            sha256_block(ctx, buf);
            ctx->num = 0;
        }
    }
    return 1;
}

int switch_a3_rom_sha256_final(uint8_t out[32], struct switch_a3_sha256_ctx *ctx)
{
    uint8_t *buf = (uint8_t *)ctx->data;
    buf[ctx->num++] = 0x80u;
    if (ctx->num > 56u) {
        while (ctx->num < 64u)
            buf[ctx->num++] = 0;
        sha256_block(ctx, buf);
        ctx->num = 0;
    }
    while (ctx->num < 56u)
        buf[ctx->num++] = 0;
    wr_be32(buf + 56, ctx->nh);
    wr_be32(buf + 60, ctx->nl);
    sha256_block(ctx, buf);
    for (unsigned i = 0; i < 8; ++i)
        wr_be32(out + 4u * i, ctx->h[i]);
    return 1;
}

void switch_a3_rom_sha256(const void *data, size_t len, uint8_t out[32])
{
    struct switch_a3_sha256_ctx ctx;
    switch_a3_rom_sha256_init(&ctx);
    switch_a3_rom_sha256_update(&ctx, data, len);
    switch_a3_rom_sha256_final(out, &ctx);
}

void switch_a3_rom_hmac_sha256(const uint8_t *key, int key_len, const uint8_t *data, int data_len, uint8_t out[32],
                               int *out_len)
{
    const uint8_t *parts[1] = {data};
    const size_t lens[1] = {(size_t)data_len};
    switch_a3_hmac_sha256_vec(key, (size_t)key_len, parts, lens, 1, out);
    if (out_len)
        *out_len = 32;
}

int switch_a3_rom_kdf_sha256(const uint8_t *key, int key_len, const uint8_t *prefix, int prefix_len,
                             const uint8_t *data, int data_len, uint8_t *out, int out_bytes)
{
    if (prefix_len + data_len > 127 || out_bytes <= 0)
        return -1;
    const uint16_t bits = (uint16_t)(out_bytes * 8);
    const uint8_t bits_le[2] = {(uint8_t)bits, (uint8_t)(bits >> 8)};
    const int blocks = (out_bytes + 31) / 32;
    for (int i = 1; i <= blocks; ++i) {
        const uint8_t ctr_le[2] = {(uint8_t)i, (uint8_t)(i >> 8)};
        const uint8_t *parts[4] = {ctr_le, prefix, data, bits_le};
        const size_t lens[4] = {2, (size_t)prefix_len, (size_t)data_len, 2};
        switch_a3_hmac_sha256_vec(key, (size_t)key_len, parts, lens, 4, out + (size_t)(i - 1) * 32u);
    }
    return 0;
}

static void sha1_block(uint32_t h[5], const uint8_t blk[64])
{
    uint32_t w[80];
    for (unsigned j = 0; j < 16; ++j)
        w[j] = rd_be32(blk + 4u * j);
    for (unsigned j = 16; j < 80; ++j)
        w[j] = rotl32(w[j - 3] ^ w[j - 8] ^ w[j - 14] ^ w[j - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (unsigned j = 0; j < 80; ++j) {
        uint32_t f, k;
        if (j < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999u;
        } else if (j < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (j < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        const uint32_t t = rotl32(a, 5) + f + e + k + w[j];
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void sha1_calc(const uint8_t *const *parts, const size_t *lens, size_t count, uint8_t out[20])
{
    uint32_t h[5] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u};
    uint8_t blk[64];
    unsigned pos = 0;
    uint64_t total_bits = 0;
    for (size_t p = 0; p < count; ++p) {
        total_bits += (uint64_t)lens[p] << 3;
        for (size_t i = 0; i < lens[p]; ++i) {
            blk[pos++] = parts[p][i];
            if (pos == 64u) {
                sha1_block(h, blk);
                pos = 0;
            }
        }
    }
    blk[pos++] = 0x80u;
    if (pos > 56u) {
        while (pos < 64u)
            blk[pos++] = 0;
        sha1_block(h, blk);
        pos = 0;
    }
    while (pos < 56u)
        blk[pos++] = 0;
    wr_be32(blk + 56, (uint32_t)(total_bits >> 32));
    wr_be32(blk + 60, (uint32_t)total_bits);
    sha1_block(h, blk);
    for (unsigned i = 0; i < 5; ++i)
        wr_be32(out + 4u * i, h[i]);
}

void switch_a3_rom_hmac_sha1(const uint8_t *data, int data_len, const uint8_t *key, int key_len, uint8_t out[20])
{
    uint8_t kblk[64], pad[64];
    for (unsigned i = 0; i < 64; ++i)
        kblk[i] = 0;
    if (key_len > 64) {
        const uint8_t *kp[1] = {key};
        const size_t kl[1] = {(size_t)key_len};
        sha1_calc(kp, kl, 1, kblk);
    } else {
        for (int i = 0; i < key_len; ++i)
            kblk[i] = key[i];
    }
    for (unsigned i = 0; i < 64; ++i)
        pad[i] = (uint8_t)(kblk[i] ^ 0x36u);
    const uint8_t *ip[2] = {pad, data};
    const size_t il[2] = {64, (size_t)data_len};
    sha1_calc(ip, il, 2, out);
    for (unsigned i = 0; i < 64; ++i)
        pad[i] = (uint8_t)(kblk[i] ^ 0x5cu);
    const uint8_t *op[2] = {pad, out};
    const size_t ol[2] = {64, 20};
    sha1_calc(op, ol, 2, out);
}

static int prf_sha1(const uint8_t *key, int key_len, const uint8_t *prefix, int prefix_len, const uint8_t *data,
                    int data_len, uint8_t *out, int out_bytes)
{
    if (prefix_len + data_len > 127 || out_bytes <= 0)
        return -1;
    uint8_t msg[132];
    int n = 0;
    for (int i = 0; i < prefix_len; ++i)
        msg[n++] = prefix[i];
    msg[n++] = 0;
    for (int i = 0; i < data_len; ++i)
        msg[n++] = data[i];
    const int blocks = (out_bytes + 19) / 20;
    for (int i = 0; i < blocks; ++i) {
        msg[n] = (uint8_t)i;
        switch_a3_rom_hmac_sha1(msg, n + 1, key, key_len, out + (size_t)i * 20u);
    }
    return 0;
}

int switch_a3_rom_do_passhash(struct switch_a3_rom_passhash *ph, int iters)
{
    if (ph->count > 2)
        return -1;
    uint8_t *out = ph->output + (ph->count - 1) * 20;
    if (ph->iters == 0) {
        uint8_t salt[36];
        const int slen = ph->ssidlen < 32 ? ph->ssidlen : 32;
        for (int i = 0; i < slen; ++i)
            salt[i] = ph->ssid[i];
        wr_be32(salt + slen, (uint32_t)ph->count);
        switch_a3_rom_hmac_sha1(salt, slen + 4, ph->password, ph->passlen, out);
        for (unsigned i = 0; i < 20; ++i)
            ph->u[i] = out[i];
        ph->iters = 1;
        --iters;
    }
    int run = iters;
    if (ph->iters + run > 4096)
        run = 4096 - ph->iters;
    for (int i = 0; i < run; ++i) {
        uint8_t tmp[20];
        switch_a3_rom_hmac_sha1(ph->u, 20, ph->password, ph->passlen, tmp);
        for (unsigned j = 0; j < 20; ++j) {
            out[j] ^= tmp[j];
            ph->u[j] = tmp[j];
        }
    }
    ph->iters += run;
    if (ph->iters == 4096) {
        ph->count += 1;
        ph->iters = 0;
        return ph->count > 2 ? 0 : 1;
    }
    return 1;
}

static void wpa_ptk_data(const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32], const uint8_t snonce[32],
                         uint8_t data[76])
{
    int aa_first = 0;
    for (unsigned i = 0; i < 6; ++i) {
        if (aa[i] != spa[i]) {
            aa_first = aa[i] < spa[i];
            break;
        }
    }
    int an_first = 0;
    for (unsigned i = 0; i < 32; ++i) {
        if (anonce[i] != snonce[i]) {
            an_first = anonce[i] < snonce[i];
            break;
        }
    }
    for (unsigned i = 0; i < 6; ++i) {
        data[i] = aa_first ? aa[i] : spa[i];
        data[6 + i] = aa_first ? spa[i] : aa[i];
    }
    for (unsigned i = 0; i < 32; ++i) {
        data[12 + i] = an_first ? anonce[i] : snonce[i];
        data[44 + i] = an_first ? snonce[i] : anonce[i];
    }
}

void switch_a3_rom_wpa_calc_ptk(const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32],
                                const uint8_t snonce[32], const uint8_t *pmk, uint32_t pmk_len, uint8_t *out,
                                uint32_t out_len)
{
    static const uint8_t label[] = "Pairwise key expansion";
    uint8_t data[76], scratch[80];
    wpa_ptk_data(aa, spa, anonce, snonce, data);
    prf_sha1(pmk, (int)pmk_len, label, (int)(sizeof label - 1), data, sizeof data, scratch, (int)out_len);
    for (uint32_t i = 0; i < out_len; ++i)
        out[i] = scratch[i];
}

void switch_a3_rom_wpa_calc_ptk_sha256(const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32],
                                       const uint8_t snonce[32], const uint8_t *pmk, uint32_t pmk_len, uint8_t *out,
                                       uint32_t out_len)
{
    static const uint8_t label[] = "Pairwise key expansion";
    uint8_t data[76], scratch[80];
    wpa_ptk_data(aa, spa, anonce, snonce, data);
    switch_a3_rom_kdf_sha256(pmk, (int)pmk_len, label, (int)(sizeof label - 1), data, sizeof data, scratch,
                             (int)out_len);
    for (uint32_t i = 0; i < out_len; ++i)
        out[i] = scratch[i];
}

const uint8_t *switch_a3_rom_wpa_find_kde(const uint8_t *buf, uint32_t len, uint8_t type)
{
    int32_t rem = (int32_t)len;
    const uint8_t *p = buf;
    while (rem > 1) {
        const uint8_t id = p[0];
        const uint8_t elen = p[1];
        const int32_t step = (int32_t)elen + 2;
        if (id == 0xddu && step <= rem && elen > 3u && p[2] == 0x00u && p[3] == 0x0fu && p[4] == 0xacu && p[5] == type)
            return p;
        p += step;
        rem -= step;
    }
    return 0;
}

static const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9,
    0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f,
    0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07,
    0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3,
    0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58,
    0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3,
    0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f,
    0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
    0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac,
    0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a,
    0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70,
    0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42,
    0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t aes_inv_sbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39,
    0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2,
    0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e, 0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76,
    0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc,
    0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d,
    0x84, 0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c,
    0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41, 0x4f,
    0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73, 0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85,
    0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62,
    0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd,
    0x5a, 0xf4, 0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f, 0x60,
    0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61, 0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6,
    0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u));
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (b & 1u)
            p ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

static void aes128_expand(const uint8_t key[16], uint8_t rk[176])
{
    static const uint8_t rcon[10] = {1, 2, 4, 8, 16, 32, 64, 128, 27, 54};
    for (unsigned i = 0; i < 16; ++i)
        rk[i] = key[i];
    for (unsigned i = 4; i < 44; ++i) {
        uint8_t t[4] = {rk[(i - 1) * 4], rk[(i - 1) * 4 + 1], rk[(i - 1) * 4 + 2], rk[(i - 1) * 4 + 3]};
        if ((i & 3u) == 0) {
            const uint8_t z = t[0];
            t[0] = aes_sbox[t[1]] ^ rcon[i / 4 - 1];
            t[1] = aes_sbox[t[2]];
            t[2] = aes_sbox[t[3]];
            t[3] = aes_sbox[z];
        }
        for (unsigned j = 0; j < 4; ++j)
            rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
    }
}

static void aes128_enc(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
    static const uint8_t sr[16] = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};
    uint8_t s[16];
    for (unsigned i = 0; i < 16; ++i)
        s[i] = in[i] ^ rk[i];
    for (unsigned r = 1; r <= 10; ++r) {
        uint8_t t[16];
        for (unsigned i = 0; i < 16; ++i)
            t[i] = aes_sbox[s[sr[i]]];
        if (r < 10) {
            for (unsigned c = 0; c < 4; ++c) {
                const uint8_t a0 = t[c * 4], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                const uint8_t x = a0 ^ a1 ^ a2 ^ a3;
                s[c * 4] = a0 ^ x ^ xtime(a0 ^ a1);
                s[c * 4 + 1] = a1 ^ x ^ xtime(a1 ^ a2);
                s[c * 4 + 2] = a2 ^ x ^ xtime(a2 ^ a3);
                s[c * 4 + 3] = a3 ^ x ^ xtime(a3 ^ a0);
            }
        } else {
            switch_a3_memcpy(s, t, 16);
        }
        for (unsigned i = 0; i < 16; ++i)
            s[i] ^= rk[r * 16 + i];
    }
    switch_a3_memcpy(out, s, 16);
}

static void aes128_dec(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
    static const uint8_t isr[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
    uint8_t s[16];
    for (unsigned i = 0; i < 16; ++i)
        s[i] = in[i] ^ rk[160 + i];
    for (int r = 9; r >= 0; --r) {
        uint8_t t[16];
        for (unsigned i = 0; i < 16; ++i)
            t[i] = aes_inv_sbox[s[isr[i]]] ^ rk[r * 16 + i];
        if (r > 0) {
            for (unsigned c = 0; c < 4; ++c) {
                const uint8_t a0 = t[c * 4], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                s[c * 4] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
                s[c * 4 + 1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
                s[c * 4 + 2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11);
                s[c * 4 + 3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
            }
        } else {
            switch_a3_memcpy(s, t, 16);
        }
    }
    switch_a3_memcpy(out, s, 16);
}

static void cmac_shift(const uint8_t in[16], uint8_t out[16])
{
    uint8_t carry = 0;
    for (int i = 15; i >= 0; --i) {
        out[i] = (uint8_t)((in[i] << 1) | carry);
        carry = (in[i] >> 7) & 1u;
    }
    if (in[0] & 0x80u)
        out[15] ^= 0x87u;
}

void switch_a3_rom_aes_cmac(const uint8_t *buf, uint32_t len, const uint8_t *key, uint32_t key_len, uint8_t out[16])
{
    (void)key_len;
    uint8_t rk[176], zero[16], l[16], k1[16], k2[16], x[16], blk[16];
    aes128_expand(key, rk);
    for (unsigned i = 0; i < 16; ++i)
        zero[i] = x[i] = 0;
    aes128_enc(rk, zero, l);
    cmac_shift(l, k1);
    cmac_shift(k1, k2);
    const uint32_t n = len ? (len + 15u) / 16u : 1u;
    const int complete = len && (len % 16u == 0);
    for (uint32_t b = 0; b + 1u < n; ++b) {
        for (unsigned i = 0; i < 16; ++i)
            x[i] ^= buf[b * 16u + i];
        aes128_enc(rk, x, x);
    }
    for (unsigned i = 0; i < 16; ++i)
        blk[i] = 0;
    const uint32_t last_off = (n - 1u) * 16u;
    const uint32_t rem = len - last_off;
    for (uint32_t i = 0; i < rem; ++i)
        blk[i] = buf[last_off + i];
    if (complete) {
        for (unsigned i = 0; i < 16; ++i)
            blk[i] ^= k1[i];
    } else {
        blk[rem] = 0x80u;
        for (unsigned i = 0; i < 16; ++i)
            blk[i] ^= k2[i];
    }
    for (unsigned i = 0; i < 16; ++i)
        x[i] ^= blk[i];
    aes128_enc(rk, x, out);
}

int switch_a3_rom_aes_unwrap(uint32_t kek_len, const uint8_t *kek, uint32_t cipher_len, const uint8_t *cipher,
                             uint8_t *plain)
{
    (void)kek_len;
    if (cipher_len < 16u || (cipher_len & 7u))
        return -1;
    const uint32_t n = (cipher_len / 8u) - 1u;
    uint8_t rk[176], a[8], b[16];
    aes128_expand(kek, rk);
    for (unsigned i = 0; i < 8; ++i)
        a[i] = cipher[i];
    for (uint32_t i = 0; i < n * 8u; ++i)
        plain[i] = cipher[8u + i];
    for (int j = 5; j >= 0; --j) {
        for (uint32_t i = n; i >= 1u; --i) {
            const uint32_t t = (uint32_t)j * n + i;
            for (unsigned k = 0; k < 8; ++k)
                b[k] = a[k];
            b[4] ^= (uint8_t)(t >> 24);
            b[5] ^= (uint8_t)(t >> 16);
            b[6] ^= (uint8_t)(t >> 8);
            b[7] ^= (uint8_t)t;
            for (unsigned k = 0; k < 8; ++k)
                b[8 + k] = plain[(i - 1u) * 8u + k];
            aes128_dec(rk, b, b);
            for (unsigned k = 0; k < 8; ++k) {
                a[k] = b[k];
                plain[(i - 1u) * 8u + k] = b[8 + k];
            }
        }
    }
    for (unsigned i = 0; i < 8; ++i)
        if (a[i] != 0xa6u)
            return -1;
    return 0;
}

void switch_a3_test_aes_wrap(const uint8_t kek[16], const uint8_t *plain, uint32_t plain_len, uint8_t *cipher)
{
    const uint32_t n = plain_len / 8u;
    uint8_t rk[176], a[8], b[16];
    aes128_expand(kek, rk);
    for (unsigned i = 0; i < 8; ++i)
        a[i] = 0xa6u;
    for (uint32_t i = 0; i < plain_len; ++i)
        cipher[8u + i] = plain[i];
    for (uint32_t j = 0; j < 6u; ++j) {
        for (uint32_t i = 1u; i <= n; ++i) {
            const uint32_t t = j * n + i;
            for (unsigned k = 0; k < 8; ++k)
                b[k] = a[k];
            for (unsigned k = 0; k < 8; ++k)
                b[8 + k] = cipher[i * 8u + k];
            aes128_enc(rk, b, b);
            for (unsigned k = 0; k < 8; ++k) {
                a[k] = b[k];
                cipher[i * 8u + k] = b[8 + k];
            }
            a[4] ^= (uint8_t)(t >> 24);
            a[5] ^= (uint8_t)(t >> 16);
            a[6] ^= (uint8_t)(t >> 8);
            a[7] ^= (uint8_t)t;
        }
    }
    for (unsigned i = 0; i < 8; ++i)
        cipher[i] = a[i];
}

void switch_a3_rom_getrand(void *wlc, uint8_t *buf, int len)
{
    uint32_t *state = (uint32_t *)wlc;
    uint32_t x = state ? *state : 0x12345678u;
    for (int i = 0; i < len; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        buf[i] = (uint8_t)x;
    }
    if (state)
        *state = x;
}
