#include <CommonCrypto/CommonCrypto.h>
#include <gtest/gtest.h>

#include <cstring>

#include "../AKSKeyWrap.h"
#include "../AKSPlatformIdentity.h"

namespace {
void sha256(const void *const *parts, const size_t *lengths, size_t count, uint8_t digest[32])
{
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    for (size_t i = 0; i < count; ++i)
        CC_SHA256_Update(&c, parts[i], (CC_LONG)lengths[i]);
    CC_SHA256_Final(digest, &c);
}

void hmacLabel(const uint8_t key[32], const char *label, uint8_t out[32])
{
    const void *parts[1] = {label};
    const size_t lengths[1] = {std::strlen(label)};
    aks::hmacSha256(sha256, key, 32, parts, lengths, 1, out);
}

bool inAlphabet(char c)
{
    return c != '\0' && std::strchr(aks::kSerialAlphabet, c) != nullptr;
}
}  // namespace

TEST(AKSPlatformIdentity, FormatSerialAndMlbBoundsAndPadding)
{
    uint8_t digest[32];
    for (size_t i = 0; i < sizeof digest; ++i)
        digest[i] = static_cast<uint8_t>(i * 19 + 7);

    char serial[aks::kPlatformIdentityBytes];
    std::memset(serial, 0xaa, sizeof serial);
    aks::formatPlatformSerial(digest, serial);
    EXPECT_EQ(std::strlen(serial), aks::kSerialLength);
    for (size_t i = 0; i < aks::kSerialLength; ++i) {
        EXPECT_TRUE(inAlphabet(serial[i]));
        EXPECT_NE(serial[i], 'I');
        EXPECT_NE(serial[i], 'O');
    }
    for (size_t i = aks::kSerialLength; i < sizeof serial; ++i)
        EXPECT_EQ(serial[i], '\0');

    char mlb[aks::kPlatformIdentityBytes];
    std::memset(mlb, 0xaa, sizeof mlb);
    aks::formatMlbSerial(digest, mlb);
    EXPECT_EQ(std::strlen(mlb), aks::kMlbSerialLength);
    for (size_t i = 0; i < aks::kMlbSerialLength; ++i) {
        EXPECT_TRUE(inAlphabet(mlb[i]));
        EXPECT_NE(mlb[i], 'I');
        EXPECT_NE(mlb[i], 'O');
    }
    for (size_t i = aks::kMlbSerialLength; i < sizeof mlb; ++i)
        EXPECT_EQ(mlb[i], '\0');
}

TEST(AKSPlatformIdentity, DeterministicAndDistinctPerConsoleAndLabel)
{
    uint8_t keyA[32], keyB[32];
    for (size_t i = 0; i < 32; ++i) {
        keyA[i] = static_cast<uint8_t>(i + 1);
        keyB[i] = static_cast<uint8_t>(0xff - i);
    }

    uint8_t dSerialA1[32], dSerialA2[32], dSerialB[32], dMlbA[32], dMlbB[32];
    hmacLabel(keyA, aks::kPlatformSerialLabel, dSerialA1);
    hmacLabel(keyA, aks::kPlatformSerialLabel, dSerialA2);
    hmacLabel(keyB, aks::kPlatformSerialLabel, dSerialB);
    hmacLabel(keyA, aks::kMlbSerialLabel, dMlbA);
    hmacLabel(keyB, aks::kMlbSerialLabel, dMlbB);

    char serialA1[aks::kPlatformIdentityBytes], serialA2[aks::kPlatformIdentityBytes];
    char serialB[aks::kPlatformIdentityBytes], mlbA[aks::kPlatformIdentityBytes], mlbB[aks::kPlatformIdentityBytes];
    aks::formatPlatformSerial(dSerialA1, serialA1);
    aks::formatPlatformSerial(dSerialA2, serialA2);
    aks::formatPlatformSerial(dSerialB, serialB);
    aks::formatMlbSerial(dMlbA, mlbA);
    aks::formatMlbSerial(dMlbB, mlbB);

    EXPECT_EQ(std::memcmp(serialA1, serialA2, sizeof serialA1), 0);
    EXPECT_NE(std::memcmp(serialA1, serialB, sizeof serialA1), 0);
    EXPECT_NE(std::memcmp(mlbA, mlbB, sizeof mlbA), 0);
    EXPECT_NE(std::strncmp(serialA1, mlbA, aks::kSerialLength), 0);
}

TEST(AKSPlatformIdentity, RejectsInvalidArguments)
{
    uint8_t digest[32] = {};
    char buf[16];
    EXPECT_FALSE(aks::formatSerial(digest, nullptr, sizeof buf, 10));
    EXPECT_FALSE(aks::formatSerial(digest, buf, sizeof buf, 0));
    EXPECT_FALSE(aks::formatSerial(digest, buf, sizeof buf, 16));
    EXPECT_FALSE(aks::formatSerial(digest, buf, 40, 33));
}
