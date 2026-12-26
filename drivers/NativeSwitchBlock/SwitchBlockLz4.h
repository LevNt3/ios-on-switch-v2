// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_BLOCK_LZ4_H
#define SWITCH_BLOCK_LZ4_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

constexpr uint32_t kSwitchLz4BlockBytes = 4096u;
constexpr uint32_t kSwitchLz4HashBits = 10u;
constexpr uint32_t kSwitchLz4HashSize = 1u << kSwitchLz4HashBits;
constexpr uint32_t kSwitchLz4MaxCompressedBytes = 3072u;
constexpr uint16_t kSwitchLz4Incompressible = 0xffffu;

inline uint32_t switchLz4Load32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline uint16_t switchLz4Load16(const uint8_t *p)
{
    uint16_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t switchLz4Load64(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline bool switchLz4IsAllZero(const uint8_t *src, size_t len = kSwitchLz4BlockBytes)
{
    uint64_t acc = 0;
    size_t i = 0;
    for (; i + 32u <= len; i += 32u) {
        acc |= switchLz4Load64(src + i) | switchLz4Load64(src + i + 8u) | switchLz4Load64(src + i + 16u) |
               switchLz4Load64(src + i + 24u);
        if (acc != 0)
            return false;
    }
    for (; i < len; ++i) {
        if (src[i] != 0)
            return false;
    }
    return true;
}

inline uint32_t switchLz4Hash4(uint32_t seq)
{
    return (seq * 2654435761u) >> (32u - kSwitchLz4HashBits);
}

inline bool switchLz4EmitExtLen(uint8_t *dst, size_t &op, size_t maxOut, size_t extra)
{
    while (extra >= 255u) {
        if (op >= maxOut)
            return false;
        dst[op++] = 255u;
        extra -= 255u;
    }
    if (op >= maxOut)
        return false;
    dst[op++] = static_cast<uint8_t>(extra);
    return true;
}

// Compresses a 4096-byte block into LZ4 raw block format. Returns 0 for an all-zero block, 1..maxOut on success,
// or kSwitchLz4Incompressible if the output would exceed maxOut.
inline uint16_t switchBlockLz4Compress(const uint8_t *src, uint8_t *dst, uint16_t maxOut,
                                       uint16_t hashTable[kSwitchLz4HashSize])
{
    if (!src || !dst || !hashTable || maxOut == 0 || maxOut > kSwitchLz4BlockBytes)
        return kSwitchLz4Incompressible;
    if (switchLz4IsAllZero(src, kSwitchLz4BlockBytes))
        return 0;

    memset(hashTable, 0, kSwitchLz4HashSize * sizeof(uint16_t));
    constexpr size_t kMinMatch = 4u;
    constexpr size_t kLastLiterals = 5u;
    constexpr size_t kMfLimit = kSwitchLz4BlockBytes - 12u;
    constexpr size_t kMatchLimit = kSwitchLz4BlockBytes - kLastLiterals;

    size_t ip = 0;
    size_t anchor = 0;
    size_t op = 0;

    hashTable[switchLz4Hash4(switchLz4Load32(src))] = 0;
    ip = 1u;

    while (ip <= kMfLimit) {
        size_t ref = 0;
        size_t step = 1u;
        size_t searchMatchNb = 1u << 6;
        bool found = false;
        while (ip <= kMfLimit) {
            const uint32_t seq = switchLz4Load32(src + ip);
            const uint32_t h = switchLz4Hash4(seq);
            ref = hashTable[h];
            hashTable[h] = static_cast<uint16_t>(ip);
            if (ip > ref && switchLz4Load32(src + ref) == seq) {
                found = true;
                break;
            }
            ip += step;
            step = (searchMatchNb++) >> 6;
        }
        if (!found)
            break;

        while (ip > anchor && ref > 0 && src[ip - 1u] == src[ref - 1u]) {
            --ip;
            --ref;
        }

        const size_t litLen = ip - anchor;
        const size_t tokenPos = op;
        if (op >= maxOut)
            return kSwitchLz4Incompressible;
        dst[op++] = 0;
        if (litLen >= 15u) {
            dst[tokenPos] = 0xf0u;
            if (!switchLz4EmitExtLen(dst, op, maxOut, litLen - 15u))
                return kSwitchLz4Incompressible;
        } else {
            dst[tokenPos] = static_cast<uint8_t>(litLen << 4);
        }
        if (op + litLen + 2u > maxOut)
            return kSwitchLz4Incompressible;
        if (litLen > 0) {
            memcpy(dst + op, src + anchor, litLen);
            op += litLen;
        }

        const uint16_t offset = static_cast<uint16_t>(ip - ref);
        dst[op++] = static_cast<uint8_t>(offset & 0xffu);
        dst[op++] = static_cast<uint8_t>(offset >> 8);

        ip += kMinMatch;
        ref += kMinMatch;
        size_t matchExtra = 0;
        while (ip + 8u <= kMatchLimit && switchLz4Load64(src + ip) == switchLz4Load64(src + ref)) {
            ip += 8u;
            ref += 8u;
            matchExtra += 8u;
        }
        while (ip < kMatchLimit && src[ip] == src[ref]) {
            ++ip;
            ++ref;
            ++matchExtra;
        }

        if (matchExtra >= 15u) {
            dst[tokenPos] |= 0x0fu;
            if (!switchLz4EmitExtLen(dst, op, maxOut, matchExtra - 15u))
                return kSwitchLz4Incompressible;
        } else {
            dst[tokenPos] |= static_cast<uint8_t>(matchExtra);
        }

        anchor = ip;
        if (ip > kMfLimit)
            break;
        hashTable[switchLz4Hash4(switchLz4Load32(src + ip - 2u))] = static_cast<uint16_t>(ip - 2u);
    }

    const size_t lastLit = kSwitchLz4BlockBytes - anchor;
    if (op >= maxOut)
        return kSwitchLz4Incompressible;
    if (lastLit >= 15u) {
        dst[op++] = 0xf0u;
        if (!switchLz4EmitExtLen(dst, op, maxOut, lastLit - 15u))
            return kSwitchLz4Incompressible;
    } else {
        dst[op++] = static_cast<uint8_t>(lastLit << 4);
    }
    if (op + lastLit > maxOut)
        return kSwitchLz4Incompressible;
    if (lastLit > 0) {
        memcpy(dst + op, src + anchor, lastLit);
        op += lastLit;
    }
    return static_cast<uint16_t>(op);
}

inline bool switchBlockLz4Decompress(const uint8_t *src, size_t srcLen, uint8_t *dst)
{
    if (!dst)
        return false;
    if (srcLen == 0) {
        memset(dst, 0, kSwitchLz4BlockBytes);
        return true;
    }
    if (!src)
        return false;

    size_t ip = 0;
    size_t op = 0;
    while (ip < srcLen) {
        const uint8_t token = src[ip++];
        size_t litLen = token >> 4;
        if (litLen == 15u) {
            uint8_t s = 0;
            do {
                if (ip >= srcLen)
                    return false;
                s = src[ip++];
                litLen += s;
                if (litLen > kSwitchLz4BlockBytes - op)
                    return false;
            } while (s == 255u);
        }
        if (litLen > srcLen - ip || litLen > kSwitchLz4BlockBytes - op)
            return false;
        if (litLen > 0) {
            memcpy(dst + op, src + ip, litLen);
            ip += litLen;
            op += litLen;
        }
        if (ip == srcLen)
            break;

        if (srcLen - ip < 2u)
            return false;
        const size_t offset = switchLz4Load16(src + ip);
        ip += 2u;
        if (offset == 0 || offset > op)
            return false;

        size_t matchLen = (token & 0x0fu) + 4u;
        if ((token & 0x0fu) == 15u) {
            uint8_t s = 0;
            do {
                if (ip >= srcLen)
                    return false;
                s = src[ip++];
                matchLen += s;
                if (matchLen > kSwitchLz4BlockBytes - op)
                    return false;
            } while (s == 255u);
        }
        if (matchLen > kSwitchLz4BlockBytes - op)
            return false;

        if (offset >= 8u) {
            size_t rem = matchLen;
            while (rem >= 8u) {
                memcpy(dst + op, dst + op - offset, 8u);
                op += 8u;
                rem -= 8u;
            }
            for (size_t i = 0; i < rem; ++i)
                dst[op + i] = dst[op - offset + i];
            op += rem;
        } else {
            for (size_t i = 0; i < matchLen; ++i)
                dst[op + i] = dst[op - offset + i];
            op += matchLen;
        }
    }
    return op == kSwitchLz4BlockBytes;
}

#endif
