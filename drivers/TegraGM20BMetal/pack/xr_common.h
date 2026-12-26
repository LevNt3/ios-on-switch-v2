// SPDX-License-Identifier: MIT
#pragma once

// The half nearest n / d for |n / d| < 2 and 0 < d <= 510, from integers alone: its exponent e
// (2^e <= |n| / d < 2^(e + 1), at least -9) and its 11-bit significand rounded to nearest even.
static half quotient(int n, uint d)
{
    if (n == 0)
        return 0.0h;
    const uint m = uint(abs(n));
    int e = 0;
    for (uint k = m; k < d; k <<= 1)
        e--;
    const uint scaled = m << uint(10 - e);
    uint q = scaled / d;
    const uint r = scaled - q * d;
    if (2 * r > d || (2 * r == d && (q & 1)))
        q++;
    if (q == 2048) {
        q = 1024;
        e++;
    }
    return as_type<half>(ushort((n < 0 ? 0x8000u : 0u) | uint(e + 15) << 10 | (q - 1024)));
}

constant ushort kSrgbDecode[640] = {
#include "xr_srgb_decode.h"
};

static half xrSrgbDecodeHalf(uint code)
{
    const uint s = kSrgbDecode[code < 384 ? 384 - code : code - 384];
    const uint k = s < 2048 ? 1 : s < 4096 ? 2 : s < 8192 ? 4 : 8;
    const half v = half(float((s + k / 2) / k * k) * (1.0f / 8192.0f));
    return code < 384 ? -v : v;
}
