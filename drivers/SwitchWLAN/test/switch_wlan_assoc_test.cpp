// SwitchWLANAssoc.h on the host, once per IPSW kind: an APPLE80211_IOC_ASSOCIATE request laid out byte by byte as that
// kind's IO80211.framework builds it reads back as the network, BSSID and key wifid asked for.
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "../SwitchWLANAssoc.h"

namespace {

using swlan::a80211::assoc_request;
using swlan::a80211::bssid_changed;
using swlan::a80211::join_report;

struct Offsets {
    size_t authUpper, ssidLength, ssid, bssid, keyLength, keyCipher, key;
    size_t rsnIeLen, rsnIe, flags, flags1, flags2, fallbackPmkLen, fallbackPmk, privateMac;
};

#ifdef SWITCH_IPSW_KIND_24B119
// 24B119: Apple80211Associate2's stores (macOS 27's IO80211-1585 shares the structure), and boot 15's request.
constexpr Offsets kFramework = {0x0c, 0x10,  0x14,  0x34,  0x40,  0x44,  0x4c, 0xd0,
                                0xd2, 0x1d3, 0x1d4, 0x1d5, 0x1d8, 0x1dc, 0x1fc};
#else
constexpr Offsets kFramework = {0x08, 0x0c,  0x10,  0x30,  0x3c,  0x40,  0x48, 0xcc,
                                0xce, 0x1cf, 0x1d0, 0x1d1, 0x1d4, 0x1d8, 0x1f8};
#endif

void put32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
    memcpy(b.data() + at, &v, 4);
}

std::vector<uint8_t> request(const std::string &ssid, const uint8_t bssid[6], const std::string &key, uint32_t cipher)
{
    std::vector<uint8_t> b(0x290, 0xaa);
    put32(b, 0, 1);
#ifdef SWITCH_IPSW_KIND_24B119
    put32(b, kFramework.authUpper, 8);
#else
    b[kFramework.authUpper] = 8;
    b[kFramework.authUpper + 1] = 0;
#endif
    put32(b, kFramework.ssidLength, static_cast<uint32_t>(ssid.size()));
    memset(b.data() + kFramework.ssid, 0, 32);
    memcpy(b.data() + kFramework.ssid, ssid.data(), ssid.size());
    memcpy(b.data() + kFramework.bssid, bssid, 6);
    put32(b, kFramework.keyLength, static_cast<uint32_t>(key.size()));
    put32(b, kFramework.keyCipher, cipher);
    memset(b.data() + kFramework.key, 0, 64);
    memcpy(b.data() + kFramework.key, key.data(), key.size());
    return b;
}

assoc_request parse(const std::vector<uint8_t> &b)
{
    assoc_request a;
    memcpy(&a, b.data(), sizeof a < b.size() ? sizeof a : b.size());
    return a;
}

TEST(SwitchWLANAssoc, NetworkBssidAndPassphrase)
{
    const uint8_t bssid[6] = {0x98, 0xb6, 0xe9, 0x01, 0x02, 0x03};
    const assoc_request a = parse(request("garden-iot", bssid, "correct horse", 10));
    ASSERT_EQ(a.ssid_length, 10u);
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(a.ssid), a.ssid_length), "garden-iot");
    EXPECT_EQ(memcmp(a.bssid, bssid, 6), 0);
    ASSERT_EQ(a.key_length, 13u);
    EXPECT_EQ(a.key_cipher, 10u);
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(a.key), a.key_length), "correct horse");
    EXPECT_EQ(static_cast<unsigned>(a.auth_upper), 8u);
}

TEST(SwitchWLANAssoc, PairwiseMasterKey)
{
    const uint8_t bssid[6] = {};
    const std::string pmk(32, '\x5a');
    const assoc_request a = parse(request("home", bssid, pmk, 6));
    EXPECT_EQ(a.ssid_length, 4u);
    EXPECT_EQ(a.key_length, 32u);
    EXPECT_EQ(a.key_cipher, 6u);
    EXPECT_EQ(memcmp(a.key, pmk.data(), 32), 0);
}

TEST(SwitchWLANAssoc, Wpa3SaeTailFields)
{
    const uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::vector<uint8_t> b = request("wpa3-net", bssid, "sae-secret", 10);
#ifdef SWITCH_IPSW_KIND_24B119
    put32(b, kFramework.authUpper, swlan::a80211::kAuthUpperWpa3Sae);
#else
    b[kFramework.authUpper] = static_cast<uint8_t>(swlan::a80211::kAuthUpperWpa3Sae & 0xffu);
    b[kFramework.authUpper + 1] = static_cast<uint8_t>(swlan::a80211::kAuthUpperWpa3Sae >> 8);
#endif
    const uint8_t rsn[6] = {48, 4, 1, 0, 0x00, 0x0f};
    b[kFramework.rsnIeLen] = sizeof rsn;
    b[kFramework.rsnIeLen + 1] = 0;
    memcpy(b.data() + kFramework.rsnIe, rsn, sizeof rsn);
    b[kFramework.flags] = swlan::a80211::kAssocFlagMfpRequired;
    put32(b, kFramework.fallbackPmkLen, 32);
    memset(b.data() + kFramework.fallbackPmk, 0x7c, 32);

    const assoc_request a = parse(b);
    EXPECT_EQ(static_cast<uint32_t>(a.auth_upper), swlan::a80211::kAuthUpperWpa3Sae);
    EXPECT_EQ(a.rsn_ie_len, sizeof rsn);
    EXPECT_EQ(memcmp(a.rsn_ie, rsn, sizeof rsn), 0);
    EXPECT_EQ(a.flags, swlan::a80211::kAssocFlagMfpRequired);
    EXPECT_EQ(a.fallback_pmk_len, 32u);
    for (uint8_t byte : a.fallback_pmk)
        EXPECT_EQ(byte, 0x7cu);
}

TEST(SwitchWLANAssoc, PrivateMacExtraction)
{
    const uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t pmac[6] = {0xca, 0xa9, 0xfd, 0x0b, 0x59, 0x6b};
    std::vector<uint8_t> b = request("private-net", bssid, "secretpass", 10);
    b[kFramework.flags1] = 0;
    b[kFramework.flags2] = 0;
    memset(b.data() + kFramework.privateMac, 0, 6);

    uint8_t out[6] = {};
    EXPECT_FALSE(swlan::a80211::extract_private_mac(parse(b), out));

    memcpy(b.data() + kFramework.privateMac, pmac, 6);
    EXPECT_FALSE(swlan::a80211::extract_private_mac(parse(b), out));

    b[kFramework.flags1] = swlan::a80211::kAssocFlag1PrivateMac;
    ASSERT_TRUE(swlan::a80211::extract_private_mac(parse(b), out));
    EXPECT_EQ(memcmp(out, pmac, 6), 0);

    b[kFramework.flags1] = 0x48;
    b[kFramework.flags2] = 0xe0;  // includes kAssocFlag2PrivateMacUnverified (0x40)
    memset(out, 0, sizeof out);
    ASSERT_TRUE(swlan::a80211::extract_private_mac(parse(b), out));
    EXPECT_EQ(memcmp(out, pmac, 6), 0);

    b[kFramework.flags2] = 0;
    b[kFramework.privateMac] = 0xcb;  // multicast bit set
    EXPECT_FALSE(swlan::a80211::extract_private_mac(parse(b), out));

    memset(b.data() + kFramework.privateMac, 0, 6);
    EXPECT_FALSE(swlan::a80211::extract_private_mac(parse(b), out));
}

uint32_t word(const uint8_t *bytes, size_t at)
{
    uint32_t v;
    memcpy(&v, bytes + at, 4);
    return v;
}

// What 24B119's _dispatchAsyncAssocEvent and CoreWiFi read from the events, at their offsets.
TEST(SwitchWLANAssoc, JoinEventsAsTheFrameworkReadsThem)
{
    join_report report = {};
    report.bss[0].bssid[5] = 0x4a;
    report.bss[0].rssi = -48;
    report.result = 1;
    report.result_valid = 1;
    const auto *r = reinterpret_cast<const uint8_t *>(&report);
    EXPECT_EQ(r[5], 0x4a);
    EXPECT_EQ(static_cast<int32_t>(word(r, 0x2c)), -48);
    EXPECT_EQ(word(r, 0x214), 1u);
    EXPECT_NE(word(r, 0x218), 0u);
    EXPECT_EQ(sizeof report, 0x21cu);

    bssid_changed change = {};
    change.reason = swlan::a80211::kBssidChangeLinkUpJoin;
    EXPECT_EQ(sizeof change, 28u);
    EXPECT_EQ(word(reinterpret_cast<const uint8_t *>(&change), 0x18), 3u);
}

TEST(SwitchWLANAssoc, OnlyTwentySevenSendsJoinData)
{
#ifdef SWITCH_IPSW_KIND_24B119
    EXPECT_TRUE(swlan::a80211::kJoinEventData);
    EXPECT_TRUE(swlan::a80211::kAnswersDeauthGet);
#else
    EXPECT_FALSE(swlan::a80211::kJoinEventData);
    EXPECT_FALSE(swlan::a80211::kAnswersDeauthGet);
#endif
}

}  // namespace
