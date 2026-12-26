// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reference Montgomery modular exponentiation (up to 2048-bit) and FIPS 180-4 SHA-384/SHA-512 for TegraSE host tests.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace se_ref {

inline bool geWords(const uint32_t *a, const uint32_t *b, unsigned n)
{
    for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
        if (a[i] != b[i])
            return a[i] > b[i];
    }
    return true;
}

inline void subWords(uint32_t *a, const uint32_t *b, unsigned n)
{
    uint64_t borrow = 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint64_t sub = static_cast<uint64_t>(b[i]) + borrow;
        const uint64_t ai = a[i];
        a[i] = static_cast<uint32_t>(ai - sub);
        borrow = ai < sub ? 1u : 0u;
    }
}

inline void montMul(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *m, uint32_t m0inv, unsigned n)
{
    uint32_t t[66] = {};
    for (unsigned i = 0; i < n; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a[i];
        for (unsigned j = 0; j < n; ++j) {
            const uint64_t v = static_cast<uint64_t>(t[j]) + ai * b[j] + carry;
            t[j] = static_cast<uint32_t>(v);
            carry = v >> 32;
        }
        uint64_t sum = static_cast<uint64_t>(t[n]) + carry;
        t[n] = static_cast<uint32_t>(sum);
        t[n + 1] = static_cast<uint32_t>(sum >> 32);

        const uint64_t u = static_cast<uint32_t>(t[0] * m0inv);
        carry = (static_cast<uint64_t>(t[0]) + u * m[0]) >> 32;
        for (unsigned j = 1; j < n; ++j) {
            const uint64_t v = static_cast<uint64_t>(t[j]) + u * m[j] + carry;
            t[j - 1] = static_cast<uint32_t>(v);
            carry = v >> 32;
        }
        sum = static_cast<uint64_t>(t[n]) + carry;
        t[n - 1] = static_cast<uint32_t>(sum);
        t[n] = t[n + 1] + static_cast<uint32_t>(sum >> 32);
        t[n + 1] = 0;
    }
    if (t[n] != 0u || geWords(t, m, n)) {
        subWords(t, m, n);
    }
    memcpy(out, t, static_cast<size_t>(n) * sizeof(uint32_t));
}

// Compute out = base^exp mod mod for little-endian 32-bit word arrays (word 0 = LSW).
inline bool rsaModExpWords(uint32_t *out, const uint32_t *base, const uint32_t *exp, unsigned expWords,
                           const uint32_t *mod, unsigned modWords)
{
    if (modWords == 0 || modWords > 64 || expWords == 0 || expWords > 64 || (mod[0] & 1u) == 0u)
        return false;
    uint32_t inv = 1;
    for (unsigned k = 0; k < 5; ++k)
        inv *= 2u - mod[0] * inv;
    const uint32_t m0inv = 0u - inv;

    uint32_t r2[64] = {};
    r2[0] = 1u;
    for (unsigned bit = 0; bit < 2u * 32u * modWords; ++bit) {
        uint32_t carry = 0;
        for (unsigned i = 0; i < modWords; ++i) {
            const uint32_t next = r2[i] >> 31;
            r2[i] = (r2[i] << 1) | carry;
            carry = next;
        }
        if (carry || geWords(r2, mod, modWords))
            subWords(r2, mod, modWords);
    }

    uint32_t reducedBase[64] = {};
    memcpy(reducedBase, base, static_cast<size_t>(modWords) * sizeof(uint32_t));
    while (geWords(reducedBase, mod, modWords))
        subWords(reducedBase, mod, modWords);

    uint32_t one[64] = {};
    one[0] = 1u;
    uint32_t acc[64] = {};
    uint32_t baseM[64] = {};
    uint32_t tmp[64] = {};
    montMul(acc, one, r2, mod, m0inv, modWords);
    montMul(baseM, reducedBase, r2, mod, m0inv, modWords);

    for (int wi = static_cast<int>(expWords) - 1; wi >= 0; --wi) {
        const uint32_t w = exp[wi];
        for (int bi = 31; bi >= 0; --bi) {
            montMul(tmp, acc, acc, mod, m0inv, modWords);
            memcpy(acc, tmp, static_cast<size_t>(modWords) * sizeof(uint32_t));
            if ((w >> bi) & 1u) {
                montMul(tmp, acc, baseM, mod, m0inv, modWords);
                memcpy(acc, tmp, static_cast<size_t>(modWords) * sizeof(uint32_t));
            }
        }
    }
    montMul(out, acc, one, mod, m0inv, modWords);
    return true;
}

inline constexpr uint64_t kSha384Init[8] = {
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
    0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
};

inline constexpr uint64_t kSha512Init[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};

inline constexpr uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

inline uint64_t rotr64(uint64_t x, unsigned n)
{
    return (x >> n) | (x << (64u - n));
}

inline void sha512Compress(uint64_t state[8], size_t nblocks, const uint8_t *data)
{
    for (size_t blk = 0; blk < nblocks; ++blk, data += 128) {
        uint64_t w[80];
        for (unsigned i = 0; i < 16; ++i) {
            const uint8_t *p = data + static_cast<size_t>(i) * 8u;
            w[i] = (static_cast<uint64_t>(p[0]) << 56) | (static_cast<uint64_t>(p[1]) << 48) |
                   (static_cast<uint64_t>(p[2]) << 40) | (static_cast<uint64_t>(p[3]) << 32) |
                   (static_cast<uint64_t>(p[4]) << 24) | (static_cast<uint64_t>(p[5]) << 16) |
                   (static_cast<uint64_t>(p[6]) << 8) | static_cast<uint64_t>(p[7]);
        }
        for (unsigned i = 16; i < 80; ++i) {
            const uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint64_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint64_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (unsigned i = 0; i < 80; ++i) {
            const uint64_t s1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
            const uint64_t ch = (e & f) ^ ((~e) & g);
            const uint64_t t1 = h + s1 + ch + kSha512K[i] + w[i];
            const uint64_t s0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
            const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint64_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}

inline void sha512OneShot(bool is384, const uint8_t *data, size_t len, uint64_t outState[8])
{
    memcpy(outState, is384 ? kSha384Init : kSha512Init, 64);
    const size_t full = len / 128u;
    if (full)
        sha512Compress(outState, full, data);
    uint8_t pad[256] = {};
    const size_t rem = len % 128u;
    if (rem)
        memcpy(pad, data + full * 128u, rem);
    pad[rem] = 0x80u;
    const size_t total = rem < 112u ? 128u : 256u;
    const uint64_t bits = static_cast<uint64_t>(len) << 3;
    for (unsigned i = 0; i < 8; ++i)
        pad[total - 1u - i] = static_cast<uint8_t>(bits >> (8u * i));
    sha512Compress(outState, total / 128u, pad);
}

}  // namespace se_ref
