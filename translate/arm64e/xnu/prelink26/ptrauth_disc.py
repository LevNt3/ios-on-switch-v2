#!/usr/bin/env python3
"""ptrauth string discriminators matching clang's __builtin_ptrauth_string_discriminator.

LLVM derives a 16-bit non-zero discriminator from SipHash-2-4 with a fixed key
(llvm/lib/Support/SipHash.cpp getPointerAuthStableSipHash).
"""

import struct

_KEY = b'\xb5\xd4\xc9\xeb\x79\x10\x4a\x79\x6f\xec\x8b\x1b\x42\x87\x81\xd4'
_K0, _K1 = struct.unpack('<QQ', _KEY)
_V0 = 0x736F6D6570736575 ^ _K0
_V1 = 0x646F72616E646F6D ^ _K1
_V2 = 0x6C7967656E657261 ^ _K0
_V3 = 0x7465646279746573 ^ _K1
_MASK = 0xFFFFFFFFFFFFFFFF


def _siphash24(data: bytes) -> int:
    v0, v1, v2, v3 = _V0, _V1, _V2, _V3
    n = len(data)
    end = n & ~7
    for off in range(0, end, 8):
        m = struct.unpack_from('<Q', data, off)[0]
        v3 ^= m
        for _ in range(2):
            v0 = (v0 + v1) & _MASK
            v1 = ((v1 << 13) & _MASK) | (v1 >> 51)
            v1 ^= v0
            v0 = ((v0 << 32) & _MASK) | (v0 >> 32)
            v2 = (v2 + v3) & _MASK
            v3 = ((v3 << 16) & _MASK) | (v3 >> 48)
            v3 ^= v2
            v0 = (v0 + v3) & _MASK
            v3 = ((v3 << 21) & _MASK) | (v3 >> 43)
            v3 ^= v0
            v2 = (v2 + v1) & _MASK
            v1 = ((v1 << 17) & _MASK) | (v1 >> 47)
            v1 ^= v2
            v2 = ((v2 << 32) & _MASK) | (v2 >> 32)
        v0 ^= m
    b = (n & 0xFF) << 56
    for i, byte in enumerate(data[end:]):
        b |= byte << (8 * i)
    v3 ^= b
    for _ in range(2):
        v0 = (v0 + v1) & _MASK
        v1 = ((v1 << 13) & _MASK) | (v1 >> 51)
        v1 ^= v0
        v0 = ((v0 << 32) & _MASK) | (v0 >> 32)
        v2 = (v2 + v3) & _MASK
        v3 = ((v3 << 16) & _MASK) | (v3 >> 48)
        v3 ^= v2
        v0 = (v0 + v3) & _MASK
        v3 = ((v3 << 21) & _MASK) | (v3 >> 43)
        v3 ^= v0
        v2 = (v2 + v1) & _MASK
        v1 = ((v1 << 17) & _MASK) | (v1 >> 47)
        v1 ^= v2
        v2 = ((v2 << 32) & _MASK) | (v2 >> 32)
    v0 ^= b
    v2 ^= 0xFF
    for _ in range(4):
        v0 = (v0 + v1) & _MASK
        v1 = ((v1 << 13) & _MASK) | (v1 >> 51)
        v1 ^= v0
        v0 = ((v0 << 32) & _MASK) | (v0 >> 32)
        v2 = (v2 + v3) & _MASK
        v3 = ((v3 << 16) & _MASK) | (v3 >> 48)
        v3 ^= v2
        v0 = (v0 + v3) & _MASK
        v3 = ((v3 << 21) & _MASK) | (v3 >> 43)
        v3 ^= v0
        v2 = (v2 + v1) & _MASK
        v1 = ((v1 << 17) & _MASK) | (v1 >> 47)
        v1 ^= v2
        v2 = ((v2 << 32) & _MASK) | (v2 >> 32)
    return v0 ^ v1 ^ v2 ^ v3


def discriminator(name: str) -> int:
    return (_siphash24(name.encode('utf-8')) % 0xFFFF) + 1


def discriminators(names, cache_path=None, clang=None, macosx_sdk=None):
    del cache_path, clang, macosx_sdk
    unique = set(names)
    computed = {n: discriminator(n) for n in unique}
    return {n: computed[n] for n in names}
