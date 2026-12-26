// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Apple80211 requests and events as IO80211.framework (21H461) lays them out: the ioctls wifid sends on en0 and
// the kernel events it reads back. UniXNU-sheng's package/WifiNet.cpp layouts (BSD-2-Clause-Patent).
#pragma once

#include <net/if.h>
#include <net/if_media.h>
#include <stdint.h>
#include <sys/sockio.h>
#include <sys/types.h>
#include "SwitchWLANAssoc.h"
#include "SwitchWLANScan.h"

#define SIOCSA80211 0x802869c8UL  // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL  // _IOWR('i', 201, struct apple80211req)

namespace swlan::a80211 {

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    user_addr_t req_data __attribute__((aligned(8)));
};

// request types
enum {
    kSsid = 1,
    kAuthType = 2,
    kCipherKey = 3,
    kChannel = 4,
    kPowerSave = 5,
    kTxPower = 7,
    kRate = 8,
    kBssid = 9,
    kScanReq = 10,
    kScanResult = 11,
    kCardCaps = 12,
    kState = 13,
    kPhyMode = 14,
    kOpMode = 15,
    kRssi = 16,
    kNoise = 17,
    kPower = 19,
    kAssociate = 20,
    kAssociateResult = 21,
    kDisassociate = 22,
    kHostApMode = 25,
    kSupportedChannels = 27,
    kLocale = 28,
    kDeauth = 29,
    kDriverVersion = 43,
    kHardwareVersion = 44,
    kRsnIe = 46,
    kCountryCode = 51,
    kRadioInfo = 54,
    kMcs = 57,
    kWowParameters = 69,
    kWowEnabled = 70,
    kScanReqMultiple = 86,
    kClearPmksaCache = 89,
    kScanCacheClear = 90,
    kVirtualIfCreate = 94,  // wifip2pd's awdl0 (SwitchWLANAwdl.cpp), only once en0 advertised AWDL
    kVirtualIfDelete = 95,
    kBtCoexFlags = 102,  // wifid's Bluetooth state (SwitchWLANCoex.h), the value in req_val
    kCurrentNetwork = 103,
    kBtPower = 104,
    kRssiBounds = 106,
    kPowerDebugInfo = 115,
    kChannelsInfo = 207,
    kPrivateMac = 238,
    kHwSupportedChannels = 254,
    kBtCoexProfile = 255,
    kBtCoexProfileActive = 256,
    kRangingCaps = 266,
    kHwAddr = 359,
    kDisplayState = 365,
    kSetMacAddress = 368,
#ifdef SWITCH_IPSW_KIND_21H461
    kSetProperty = 383,
#endif
    kLqmSummary = 386,
    k6GMode = 422,
    kRsnXe = 457,
    kDhcpRenewalData = 470,
    kMovingNetwork = 471,
    kMimoConfig = 473,
    kPowerProfile = 479,
    kFastlaneProfileState = 480,
    kHeartbeat = 481,
    kInterfaceSetting = 482,
    kExternalPowerState = 483,
    kAppState = 485,
    kIpv4Params = 489,
#ifdef SWITCH_IPSW_KIND_24B119
    kWowLpasConfig = 496,
#endif
    kIpv6Params = 510,
    kInfraEnumerated = 512,
    kRoamParams = 531,
    // IPConfiguration reads the association's ID at link up (4 bytes) and hands it back once it has cleaned up the
    // previous network's addresses (WiFiAcknowledgeConnectionID).
    kProtocolCleanupComplete = 560,
    kConnectionId = 563,
    kFilterMonitorEvents = 564,
    kAccessoryState = 572,
    kRealTime3PartyApp = 582,
};

// events
enum {
    kEvPowerChanged = 1,
    kEvSsidChanged = 2,
    kEvBssidChanged = 3,
    kEvLinkChanged = 4,
    kEvAssocDone = 9,
    kEvScanDone = 10,
    kEvMacAddressChanged = 59
};

struct private_mac_req {
    uint32_t version, auto_enable, flags, timeout;
    uint8_t addr[6], reserved[6];
};

struct hw_addr_req {
    uint32_t version;
    uint8_t addr[6], reserved[2];
};

static_assert(sizeof(private_mac_req) == 28 && offsetof(private_mac_req, addr) == 16, "private MAC layout");
static_assert(sizeof(hw_addr_req) == 12 && offsetof(hw_addr_req, addr) == 4, "hardware address layout");

// APPLE80211_M_SUPPLICANT_EVENT (wifid starts monitoring 76 right after 80, ROAM_STATUS). IO80211.framework
// (21H461, the event 76 case of __eventRead) takes exactly these 40 bytes and makes the dictionary wifid reads:
// status and reason, transition-disable flags, the 4-way handshake's phase durations in us, joining a new network.
enum {
    kEvSupplicant = 76
};

struct supplicant_event {
    uint32_t status, reason, unused0, tsn_disabled_flags;
    uint32_t eapol_start_m1_us, m1_m2_us, m2_m3_us, m3_m4_us, total_us;
    uint8_t joining_new_network, unused1[3];
};

static_assert(sizeof(supplicant_event) == 40, "supplicant event layout");

// results of an association, as the framework numbers them
enum {
    kAssocOk = 1,
    kAssocFailed = 2,
    kAssocTimeout = 9,
    kAssocBadKey = 21
};

struct channels_list {
    uint32_t version, count;
    channel list[401];
    uint32_t unused;
};  // 4824 bytes

struct link_event {
    uint8_t down, unused0[3];
    int32_t rssi;
    uint16_t snr, noise;
    uint8_t unused1[4];
    uint8_t involuntary, unused2[3];
    uint32_t reason, subreason;
    uint8_t unused3[4];
};

static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");
static_assert(sizeof(struct ifmediareq64) == 44 && SIOCGIFMEDIA64 == SIOCGIFMEDIA,
              "media request as userland sends it");

inline constexpr unsigned kChannelsInfoMax = 400u;

struct channels_info_data {
    uint32_t version;
    uint8_t pad0[8];
    uint16_t count;
    uint8_t pad1[0x320];
    uint8_t ch_num[kChannelsInfoMax];
    uint8_t indoor_restricted[kChannelsInfoMax];
    uint8_t dfs[kChannelsInfoMax];
    uint8_t passive[kChannelsInfoMax];
    uint8_t width_40mhz[kChannelsInfoMax];
    uint8_t width_80mhz[kChannelsInfoMax];
    uint8_t pad2[0x642];
    uint32_t ch_bitmap[kChannelsInfoMax];
    uint8_t pad3[0x190];
    uint8_t is_6g[kChannelsInfoMax];
    uint8_t pad4[0xaf0];
};

static_assert(sizeof(channels_info_data) == 0x2720 && offsetof(channels_info_data, count) == 0x000c &&
                  offsetof(channels_info_data, ch_num) == 0x032e &&
                  offsetof(channels_info_data, indoor_restricted) == 0x04be &&
                  offsetof(channels_info_data, dfs) == 0x064e && offsetof(channels_info_data, passive) == 0x07de &&
                  offsetof(channels_info_data, width_40mhz) == 0x096e &&
                  offsetof(channels_info_data, width_80mhz) == 0x0afe &&
                  offsetof(channels_info_data, ch_bitmap) == 0x12d0 && offsetof(channels_info_data, is_6g) == 0x1aa0,
              "channels_info layout");

struct lqm_summary_data {
    int8_t cca;
    int8_t rssi;
    int16_t snr;
    uint32_t data_stall_score;
    uint32_t net_score;
    uint32_t pad0;
    uint64_t tx_retries;
    uint64_t tx_fails;
    uint64_t tx_frames;
    uint64_t rx_counters[11];
    uint64_t rx_ucast_frames;
    uint64_t rx_mcast_frames;
    uint64_t rx_total_frames;
    uint64_t rx_rts_ucast;
    uint8_t log_tail[0x1500];
};

static_assert(sizeof(lqm_summary_data) == 0x15a0 && offsetof(lqm_summary_data, rssi) == 0x01 &&
                  offsetof(lqm_summary_data, snr) == 0x02 && offsetof(lqm_summary_data, tx_retries) == 0x10 &&
                  offsetof(lqm_summary_data, tx_fails) == 0x18 && offsetof(lqm_summary_data, tx_frames) == 0x20 &&
                  offsetof(lqm_summary_data, rx_ucast_frames) == 0x80 &&
                  offsetof(lqm_summary_data, rx_mcast_frames) == 0x88 &&
                  offsetof(lqm_summary_data, rx_total_frames) == 0x90,
              "lqm_summary layout");

struct power_debug_info_data {
    uint32_t instant_time_stamp;
    uint32_t instant_associated_sleep_duration;
    uint32_t instant_unassociated_sleep_duration;
    uint8_t pad0[0x40];
    uint32_t instant_user_scan_count;
    uint8_t pad1[0x1a8];
    uint32_t instant_time_stamp_usec;
    uint8_t pad2[0x164];
    uint32_t cached_time_stamp;
    uint32_t cached_associated_sleep_duration;
    uint32_t cached_unassociated_sleep_duration;
    uint8_t pad3[0x40];
    uint32_t cached_user_scan_count;
    uint8_t pad4[0x1a8];
    uint32_t cached_time_stamp_usec;
    uint8_t pad5[0x4ac];
};

static_assert(sizeof(power_debug_info_data) == 0xa08 &&
                  offsetof(power_debug_info_data, instant_associated_sleep_duration) == 0x004 &&
                  offsetof(power_debug_info_data, instant_unassociated_sleep_duration) == 0x008 &&
                  offsetof(power_debug_info_data, instant_user_scan_count) == 0x04c &&
                  offsetof(power_debug_info_data, instant_time_stamp_usec) == 0x1f8 &&
                  offsetof(power_debug_info_data, cached_time_stamp) == 0x360 &&
                  offsetof(power_debug_info_data, cached_associated_sleep_duration) == 0x364 &&
                  offsetof(power_debug_info_data, cached_unassociated_sleep_duration) == 0x368 &&
                  offsetof(power_debug_info_data, cached_user_scan_count) == 0x3ac &&
                  offsetof(power_debug_info_data, cached_time_stamp_usec) == 0x558,
              "power_debug_info layout");

struct ranging_caps_data {
    uint32_t version;
    uint32_t count;
    uint32_t caps[4];
};

struct btcoex_profile_req {
    uint32_t version;
    uint8_t payload[52];
};

struct mode_6g_req {
    uint32_t version;
    uint32_t mode;
};

struct app_state_req {
    uint8_t in_home_screen;
    uint8_t latency_sensitive;
};

struct ipv4_params_req {
    uint32_t ipv4;
    uint32_t router_ipv4;
    uint8_t router_mac[6];
    uint8_t pad[2];
};

struct ipv6_params_req {
    uint32_t count;
    uint8_t addrs[10][16];
};

struct roam_params_req {
    uint8_t profile;
    uint8_t multi_ap;
    uint8_t motion;
    uint8_t rssi_delta;
    uint8_t extra[2];
};

struct accessory_state_req {
    uint32_t words[3];
};

static_assert(sizeof(ranging_caps_data) == 0x18, "ranging_caps layout");
static_assert(sizeof(btcoex_profile_req) == 0x38, "btcoex_profile layout");
static_assert(sizeof(mode_6g_req) == 8, "6g_mode layout");
static_assert(sizeof(app_state_req) == 2, "app_state layout");
static_assert(sizeof(ipv4_params_req) == 16, "ipv4_params layout");
static_assert(sizeof(ipv6_params_req) == 164, "ipv6_params layout");
static_assert(sizeof(roam_params_req) == 6, "roam_params layout");
static_assert(sizeof(accessory_state_req) == 12, "accessory_state layout");

inline uint32_t estimate_mcs(uint32_t rate_kbps, uint16_t bw_mhz, uint32_t phy_mode)
{
    if (rate_kbps == 0)
        return 0;
    const bool vht = (phy_mode & 0x80u) != 0u;
    const uint32_t max_mcs = vht ? 9u : 7u;
    // 1-stream LGI thresholds in kb/s for 20 / 40 / 80 MHz; halve 2-stream rates before lookup.
    static constexpr uint32_t kBw20[10] = {6500, 13000, 19500, 26000, 39000, 52000, 58500, 65000, 78000, 86700};
    static constexpr uint32_t kBw40[10] = {13500, 27000, 40500, 54000, 81000, 108000, 121500, 135000, 162000, 180000};
    static constexpr uint32_t kBw80[10] = {29300, 58500, 87800, 117000, 175500, 234000, 263300, 292500, 351000, 390000};
    const uint32_t *table = bw_mhz >= 80u ? kBw80 : (bw_mhz >= 40u ? kBw40 : kBw20);
    const uint32_t one_stream_max = table[max_mcs] + (table[max_mcs] / 8u);
    const uint32_t r = rate_kbps > one_stream_max ? rate_kbps / 2u : rate_kbps;
    uint32_t mcs = 0;
    for (uint32_t i = 0; i <= max_mcs; ++i) {
        if (r >= table[i])
            mcs = i;
    }
    return mcs;
}

inline constexpr uint32_t kMaxWowPatterns = 10u;
inline constexpr uint32_t kMaxWowPatternLen = 1500u;

struct wow_pattern {
    uint32_t len;
    uint8_t pattern[kMaxWowPatternLen];
};

struct wow_parameter_data {
    uint32_t version;
    uint8_t wake_cond_map;
    uint8_t pad0[3];
    uint32_t beacon_loss_time;
    uint32_t pattern_count;
    wow_pattern patterns[kMaxWowPatterns];
    uint32_t enable_lpas;
    uint32_t enable_captive;
};

static_assert(sizeof(wow_pattern) == 0x5e0, "wow pattern layout");
static_assert(sizeof(wow_parameter_data) == 0x3ad8 && offsetof(wow_parameter_data, wake_cond_map) == 0x0004 &&
                  offsetof(wow_parameter_data, beacon_loss_time) == 0x0008 &&
                  offsetof(wow_parameter_data, pattern_count) == 0x000c &&
                  offsetof(wow_parameter_data, patterns) == 0x0010 &&
                  offsetof(wow_parameter_data, enable_lpas) == 0x3ad0 &&
                  offsetof(wow_parameter_data, enable_captive) == 0x3ad4,
              "wow parameter data layout");

#ifdef SWITCH_IPSW_KIND_21H461
struct set_property_data {
    uint32_t version;
    uint32_t xml_len;
    char xml_plist[4096];
};

static_assert(sizeof(set_property_data) == 0x1008 && offsetof(set_property_data, xml_len) == 4 &&
                  offsetof(set_property_data, xml_plist) == 8,
              "21H461 set property layout");

struct wow_lpas_params {
    bool has_enable_wow;
    bool enable_wow;
    bool has_enable_lpas;
    bool enable_lpas;
    bool has_enable_captive;
    bool enable_captive;
    bool has_deny_listed;
    bool deny_listed;
};

inline bool is_xml_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline const char *skip_xml_space(const char *p, const char *end)
{
    while (p < end && is_xml_space(*p))
        ++p;
    return p;
}

inline bool xml_eq(const char *a, size_t a_len, const char *b)
{
    size_t i = 0;
    while (i < a_len && b[i] != '\0') {
        if (a[i] != b[i])
            return false;
        ++i;
    }
    return i == a_len && b[i] == '\0';
}

inline bool consume_open_tag(const char *&p, const char *end, const char *name)
{
    const char *q = p;
    if (q >= end || *q != '<')
        return false;
    ++q;
    while (*name) {
        if (q >= end || *q != *name)
            return false;
        ++q;
        ++name;
    }
    q = skip_xml_space(q, end);
    if (q >= end || *q != '>')
        return false;
    p = q + 1;
    return true;
}

inline bool consume_empty_tag(const char *&p, const char *end, const char *name)
{
    const char *q = p;
    if (q >= end || *q != '<')
        return false;
    ++q;
    while (*name) {
        if (q >= end || *q != *name)
            return false;
        ++q;
        ++name;
    }
    q = skip_xml_space(q, end);
    if (q + 1 >= end || q[0] != '/' || q[1] != '>')
        return false;
    p = q + 2;
    return true;
}

inline bool consume_close_tag(const char *&p, const char *end, const char *name)
{
    const char *q = p;
    if (q + 1 >= end || q[0] != '<' || q[1] != '/')
        return false;
    q += 2;
    while (*name) {
        if (q >= end || *q != *name)
            return false;
        ++q;
        ++name;
    }
    q = skip_xml_space(q, end);
    if (q >= end || *q != '>')
        return false;
    p = q + 1;
    return true;
}

inline bool parse_wow_params_plist(const char *xml, size_t xml_len, wow_lpas_params &out)
{
    out = {};
    if (!xml || xml_len == 0)
        return false;
    size_t len = 0;
    while (len < xml_len && xml[len] != '\0')
        ++len;
    const char *p = xml;
    const char *const end = xml + len;

    bool found_key = false;
    while (p < end) {
        if (*p != '<') {
            ++p;
            continue;
        }
        if (consume_open_tag(p, end, "key")) {
            const char *const key_start = p;
            while (p < end && *p != '<')
                ++p;
            const char *const key_end = p;
            if (!consume_close_tag(p, end, "key"))
                return false;
            if (xml_eq(key_start, static_cast<size_t>(key_end - key_start), "IO80211InterfaceWoWParams")) {
                found_key = true;
                break;
            }
            continue;
        }
        ++p;
    }
    if (!found_key)
        return false;

    p = skip_xml_space(p, end);
    if (consume_empty_tag(p, end, "dict"))
        return true;
    if (!consume_open_tag(p, end, "dict"))
        return false;

    unsigned depth = 0;
    while (p < end) {
        p = skip_xml_space(p, end);
        if (p >= end)
            return false;
        if (*p != '<') {
            ++p;
            continue;
        }
        if (consume_close_tag(p, end, "dict")) {
            if (depth == 0)
                return true;
            --depth;
            continue;
        }
        if (consume_empty_tag(p, end, "dict"))
            continue;
        if (consume_open_tag(p, end, "dict")) {
            ++depth;
            continue;
        }
        if (depth == 0 && consume_open_tag(p, end, "key")) {
            const char *const key_start = p;
            while (p < end && *p != '<')
                ++p;
            const char *const key_end = p;
            if (!consume_close_tag(p, end, "key"))
                return false;
            const size_t key_len = static_cast<size_t>(key_end - key_start);
            p = skip_xml_space(p, end);
            bool val = false;
            bool is_bool = false;
            if (consume_empty_tag(p, end, "true")) {
                val = true;
                is_bool = true;
            } else if (consume_empty_tag(p, end, "false")) {
                val = false;
                is_bool = true;
            }
            if (is_bool) {
                if (xml_eq(key_start, key_len, "IO80211InterfaceEnableWoW")) {
                    out.has_enable_wow = true;
                    out.enable_wow = val;
                } else if (xml_eq(key_start, key_len, "IO80211InterfaceEnableLowPwrAssocMode")) {
                    out.has_enable_lpas = true;
                    out.enable_lpas = val;
                } else if (xml_eq(key_start, key_len, "IO80211InterfaceEnableWoWOnCaptive")) {
                    out.has_enable_captive = true;
                    out.enable_captive = val;
                } else if (xml_eq(key_start, key_len, "IO80211InterfaceNetworkWoWDenyListed")) {
                    out.has_deny_listed = true;
                    out.deny_listed = val;
                }
            }
            continue;
        }
        ++p;
        while (p < end && *p != '>')
            ++p;
        if (p < end)
            ++p;
    }
    return false;
}
#endif

#ifdef SWITCH_IPSW_KIND_24B119
struct wow_lpas_config {
    uint32_t enable_wow;
    uint32_t enable_lpas;
    uint32_t enable_captive;
    uint32_t deny_listed;
};

static_assert(sizeof(wow_lpas_config) == 16 && offsetof(wow_lpas_config, enable_wow) == 0 &&
                  offsetof(wow_lpas_config, enable_lpas) == 4 && offsetof(wow_lpas_config, enable_captive) == 8 &&
                  offsetof(wow_lpas_config, deny_listed) == 12,
              "24B119 wow LPAS config layout");
#endif

}  // namespace swlan::a80211
