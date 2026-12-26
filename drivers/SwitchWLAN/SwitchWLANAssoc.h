// SPDX-License-Identifier: BSD-2-Clause-Patent
// The association as the selected IPSW kind's IO80211.framework and CoreWiFi lay it out (the kind from
// switch_ipsw_volumes.h): APPLE80211_IOC_ASSOCIATE's apple80211_assoc_data (the network wifid joins, its BSSID when the
// join pins one, and the key; only what the driver reads is named) and the events that report the join.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace swlan::a80211 {

inline constexpr uint32_t kAuthUpperNone = 0;
inline constexpr uint32_t kAuthUpperWpa2Psk = 0x0008;
inline constexpr uint32_t kAuthUpperSha256Psk = 0x0400;
inline constexpr uint32_t kAuthUpperWpa3Sae = 0x1000;
inline constexpr uint8_t kAssocFlagMfpCapable = 0x40;
inline constexpr uint8_t kAssocFlagMfpRequired = 0xc0;
inline constexpr uint8_t kAssocFlag1PrivateMac = 0x08;
// Set by IO80211 when PRIVATE_MAC_ADDRESS_VALID is false (unverified on this network); private_mac is still active.
inline constexpr uint8_t kAssocFlag2PrivateMacUnverified = 0x40;

#ifdef SWITCH_IPSW_KIND_24B119
// 24B119's framework widened the authentication types to 32 bits, so everything from the SSID length on sits four bytes
// later than in 21H461 (boot 15: authentication 8 at +12, a 10-byte name's length at +16). A passphrase comes in
// the key as cipher 10.
struct assoc_request {
    uint32_t version;
    uint16_t mode, unused0;
    uint32_t auth_lower, auth_upper;
    uint32_t ssid_length;
    uint8_t ssid[32];
    uint8_t bssid[6], unused1[2];
    uint32_t key_version, key_length, key_cipher;
    uint16_t key_flags, key_index;
    uint8_t key[64];
    uint8_t unused2[0xd0 - 0x8c];
    uint16_t rsn_ie_len;
    uint8_t rsn_ie[257];
    uint8_t flags;
    uint8_t flags1;
    uint8_t flags2;
    uint8_t unused3[2];
    uint32_t fallback_pmk_len;
    uint8_t fallback_pmk[32];
    uint8_t private_mac[6];
    uint8_t unused4[0x290 - 0x202];
};

static_assert(sizeof(assoc_request) == 0x290 && offsetof(assoc_request, auth_upper) == 0x0c &&
                  offsetof(assoc_request, ssid_length) == 0x10 && offsetof(assoc_request, ssid) == 0x14 &&
                  offsetof(assoc_request, bssid) == 0x34 && offsetof(assoc_request, key_length) == 0x40 &&
                  offsetof(assoc_request, key_cipher) == 0x44 && offsetof(assoc_request, key) == 0x4c &&
                  offsetof(assoc_request, rsn_ie_len) == 0xd0 && offsetof(assoc_request, rsn_ie) == 0xd2 &&
                  offsetof(assoc_request, flags) == 0x1d3 && offsetof(assoc_request, flags1) == 0x1d4 &&
                  offsetof(assoc_request, flags2) == 0x1d5 && offsetof(assoc_request, fallback_pmk_len) == 0x1d8 &&
                  offsetof(assoc_request, fallback_pmk) == 0x1dc && offsetof(assoc_request, private_mac) == 0x1fc,
              "24B119 association layout");

inline constexpr bool kJoinEventData = true;  // BSSID_CHANGED and ASSOC_DONE carry bssid_changed and join_report
inline constexpr bool kAnswersDeauthGet = true;
#elif SWITCH_IPSW_KIND_21H461
struct assoc_request {  // 592 bytes
    uint32_t version;
    uint16_t mode, auth_lower, auth_upper, unused0;
    uint32_t ssid_length;
    uint8_t ssid[32];
    uint8_t bssid[6], unused1[2];
    uint32_t key_version, key_length, key_cipher;
    uint16_t key_flags, key_index;
    uint8_t key[64];
    uint8_t unused2[0xcc - 0x88];
    uint16_t rsn_ie_len;
    uint8_t rsn_ie[257];
    uint8_t flags;
    uint8_t flags1;
    uint8_t flags2;
    uint8_t unused3[2];
    uint32_t fallback_pmk_len;
    uint8_t fallback_pmk[32];
    uint8_t private_mac[6];
    uint8_t unused4[0x250 - 0x1fe];
};

static_assert(sizeof(assoc_request) == 592 && offsetof(assoc_request, auth_upper) == 0x08 &&
                  offsetof(assoc_request, ssid) == 0x10 && offsetof(assoc_request, key) == 0x48 &&
                  offsetof(assoc_request, rsn_ie_len) == 0xcc && offsetof(assoc_request, rsn_ie) == 0xce &&
                  offsetof(assoc_request, flags) == 0x1cf && offsetof(assoc_request, flags1) == 0x1d0 &&
                  offsetof(assoc_request, flags2) == 0x1d1 && offsetof(assoc_request, fallback_pmk_len) == 0x1d4 &&
                  offsetof(assoc_request, fallback_pmk) == 0x1d8 && offsetof(assoc_request, private_mac) == 0x1f8,
              "21H461 association layout");

// 21H461's framework takes BSSID_CHANGED and ASSOC_DONE with nothing after the interface name and reads the result
// back (APPLE80211_IOC_ASSOCIATE_RESULT).
inline constexpr bool kJoinEventData = false;
inline constexpr bool kAnswersDeauthGet = false;
#else
#error "SwitchWLANAssoc.h: no APPLE80211_IOC_ASSOCIATE layout for this IPSW kind"
#endif

inline bool is_valid_unicast_mac(const uint8_t mac[6])
{
    if (!mac || (mac[0] & 1u) != 0u)
        return false;
    return (static_cast<unsigned>(mac[0]) | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

inline bool extract_private_mac(const assoc_request &a, uint8_t out[6])
{
    if (!(a.flags1 & kAssocFlag1PrivateMac) || !is_valid_unicast_mac(a.private_mac))
        return false;
    __builtin_memcpy(out, a.private_mac, 6);
    return true;
}

// 24B119's join events. APPLE80211_M_BSSID_CHANGED: CoreWiFi drops one that is not exactly these 28 bytes and reads
// only the reason (IO80211's BSSID_CHANGE_REASON_*, 1-5).
struct bssid_changed {
    uint8_t leading[0x18];
    uint32_t reason;
};

inline constexpr uint32_t kBssidChangeRoam = 2;
inline constexpr uint32_t kBssidChangeLinkUpJoin = 3;

// APPLE80211_M_ASSOC_DONE completes an Apple80211AssociateAsync (_dispatchAsyncAssocEvent), which reads this report
// whatever the event's length: a short one leaves the 0xaa its read buffer was filled with. The ten records are per
// BSS tried (JOIN_STATUS_SUBSTATE_INFO, for analytics). result_valid nonzero takes result as the join's
// APPLE80211_IOC_ASSOCIATE_RESULT (1: joined); zero reads that back.
struct join_bss {
    uint8_t bssid[6], unused0[2];
    uint32_t substate_flags;
    int32_t auth_status, auth_reason, assoc_status, assoc_reason;
    int32_t setssid_status, setssid_reason, supplicant_status, supplicant_reason;
    int32_t rssi;
    uint32_t age_ms;
};

struct join_report {
    join_bss bss[10];
    int32_t join_status;
    uint32_t unused1;
    int32_t extended_status;  // 1000-1010: an extended failure; anything else none
    uint32_t result, result_valid;
};

// APPLE80211_IOC_DEAUTH asked (a get, 16 bytes): why the last link went down, and from where.
struct deauth_info {
    uint32_t version, reason;
    uint8_t bssid[6], unused[2];
};

static_assert(sizeof(bssid_changed) == 28 && offsetof(bssid_changed, reason) == 0x18, "24B119 BSSID change layout");
static_assert(sizeof(join_bss) == 0x34 && offsetof(join_bss, rssi) == 0x2c && sizeof(join_report) == 0x21c &&
                  offsetof(join_report, join_status) == 0x208 && offsetof(join_report, extended_status) == 0x210 &&
                  offsetof(join_report, result) == 0x214 && offsetof(join_report, result_valid) == 0x218,
              "24B119 join report layout");
static_assert(sizeof(deauth_info) == 16, "deauthentication layout");

}  // namespace swlan::a80211
