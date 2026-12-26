// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace aks {

constexpr size_t kPlatformIdentityBytes = 32;
constexpr size_t kSerialLength = 10;
constexpr size_t kMlbSerialLength = 17;
constexpr char kSerialAlphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";
constexpr char kPlatformSerialLabel[] = "Switch platform serial";
constexpr char kMlbSerialLabel[] = "Switch platform MLB serial";

inline bool formatSerial(const uint8_t digest[32], char *out, size_t outSize, size_t length)
{
    if (!out || length == 0 || length > 32 || length >= outSize)
        return false;
    constexpr size_t kAlphabetSize = sizeof(kSerialAlphabet) - 1;
    for (size_t i = 0; i < length; ++i)
        out[i] = kSerialAlphabet[digest[i] % kAlphabetSize];
    for (size_t i = length; i < outSize; ++i)
        out[i] = '\0';
    return true;
}

inline void formatPlatformSerial(const uint8_t digest[32], char out[kPlatformIdentityBytes])
{
    (void)formatSerial(digest, out, kPlatformIdentityBytes, kSerialLength);
}

inline void formatMlbSerial(const uint8_t digest[32], char out[kPlatformIdentityBytes])
{
    (void)formatSerial(digest, out, kPlatformIdentityBytes, kMlbSerialLength);
}

}  // namespace aks
