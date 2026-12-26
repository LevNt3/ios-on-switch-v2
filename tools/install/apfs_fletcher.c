#include <stddef.h>
#include <stdint.h>

uint64_t switch_apfs_fletcher64(const uint8_t *block, size_t size)
{
    const uint64_t mod = 0xFFFFFFFFULL;
    uint64_t sum1 = 0;
    uint64_t sum2 = 0;
    size_t words = size > 8 ? (size - 8) / 4 : 0;
    const uint8_t *p = block + 8;

    // Defer modulo in 1024-word chunks: sum1 < 2^43 and sum2 < 2^52 stay well within uint64_t.
    while (words > 0) {
        size_t chunk = words > 1024 ? 1024 : words;
        for (size_t i = 0; i < chunk; i++) {
            uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            p += 4;
            sum1 += w;
            sum2 += sum1;
        }
        sum1 %= mod;
        sum2 %= mod;
        words -= chunk;
    }

    uint64_t c1 = mod - ((sum1 + sum2) % mod);
    uint64_t c2 = mod - ((sum1 + c1) % mod);
    return (c2 << 32) | c1;
}
