// Private Wi-Fi Address Apple80211 requests and events (drivers/SwitchWLAN/SwitchWLANApple80211.cpp), once per IPSW kind.
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "switch_wlan_apple80211_stubs.h"
#include "../SwitchWLANApple80211.h"
#include "../SwitchWLANNet.h"
#include "../SwitchWLANOffload.h"
#include "../SwitchWLANStation.h"

namespace {

struct WowSetCall {
    int enabled;
    uint32_t flags;
};

struct WowPatternsCall {
    std::vector<std::vector<uint8_t>> patterns;
};

ifnet gIf;
swlan_status gStatus;
swlan_telemetry gTelemetry;
bool gConnectHasPrivateMac;
uint8_t gConnectPrivateMac[6];
std::vector<std::vector<uint8_t>> gSetMacRadioCalls;
std::vector<WowSetCall> gWowSetCalls;
std::vector<WowPatternsCall> gWowPatternsCalls;
std::vector<uint32_t> gPowerSaveCalls;
uint8_t gStackMac[6];
unsigned gStackMacSets;

swlan::a80211::apple80211req makeReq(int32_t type, void *buf, uint32_t len, int32_t val = 0)
{
    swlan::a80211::apple80211req rq = {};
    strlcpy(rq.req_if_name, "en0", sizeof rq.req_if_name);
    rq.req_type = type;
    rq.req_val = val;
    rq.req_len = len;
    rq.req_data = reinterpret_cast<user_addr_t>(buf);
    return rq;
}

int doReq(bool set, int32_t type, void *buf = nullptr, uint32_t len = 0, int32_t val = 0)
{
    auto rq = makeReq(type, buf, len, val);
    return swlan::net::apple80211(set, &rq);
}

int getVal(int32_t type, int32_t &out, int32_t initial = -1)
{
    auto rq = makeReq(type, nullptr, 0, initial);
    const int rc = swlan::net::apple80211(false, &rq);
    out = rq.req_val;
    return rc;
}

void reset()
{
    gPostedEvents.clear();
    gStatus = {};
    gTelemetry = {};
    gTelemetry.noise_dbm = -95;
    gNowNs = 0;
    const uint8_t perm[6] = {0x98, 0xb6, 0xe9, 0x5c, 0x10, 0xc8};
    memcpy(gStatus.perm_mac, perm, 6);
    memcpy(gStatus.mac, perm, 6);
    memcpy(gStackMac, perm, 6);
    gStatus.power = 1;
    gConnectHasPrivateMac = false;
    memset(gConnectPrivateMac, 0, sizeof gConnectPrivateMac);
    gSetMacRadioCalls.clear();
    gStackMacSets = 0;

    auto wowParams = std::make_unique<swlan::a80211::wow_parameter_data>();
    memset(wowParams.get(), 0, sizeof *wowParams);
    wowParams->version = 1;
    wowParams->wake_cond_map = SWLAN_WOWL_DEFAULT_MASK;
    (void)doReq(true, swlan::a80211::kWowParameters, wowParams.get(), sizeof *wowParams);

#ifdef SWITCH_IPSW_KIND_21H461
    static const char kResetPlist[] = "<dict><key>IO80211InterfaceWoWParams</key><dict>"
                                      "<key>IO80211InterfaceEnableWoW</key><true/>"
                                      "<key>IO80211InterfaceEnableLowPwrAssocMode</key><false/>"
                                      "<key>IO80211InterfaceEnableWoWOnCaptive</key><false/>"
                                      "<key>IO80211InterfaceNetworkWoWDenyListed</key><false/>"
                                      "</dict></dict>";
    auto prop = std::make_unique<swlan::a80211::set_property_data>();
    memset(prop.get(), 0, sizeof *prop);
    prop->version = 1;
    prop->xml_len = sizeof(kResetPlist) - 1;
    memcpy(prop->xml_plist, kResetPlist, prop->xml_len);
    (void)doReq(true, swlan::a80211::kSetProperty, prop.get(), 8u + prop->xml_len);
#elif defined(SWITCH_IPSW_KIND_24B119)
    swlan::a80211::wow_lpas_config cfg = {1u, 0u, 0u, 0u};
    (void)doReq(true, swlan::a80211::kWowLpasConfig, &cfg, sizeof cfg);
#endif

    gWowSetCalls.clear();
    gWowPatternsCalls.clear();
    if (!gPowerSaveCalls.empty()) {
        (void)doReq(true, swlan::a80211::kPowerSave, nullptr, 0, 2);
        gPowerSaveCalls.clear();
    }
}

}  // namespace

extern "C" {
int kev_post_msg(struct kev_msg *msg)
{
    PostedEvent ev;
    ev.code = msg->event_code;
    if (msg->dv[0].data_ptr && msg->dv[0].data_length)
        ev.ifname = std::string(static_cast<const char *>(msg->dv[0].data_ptr));
    if (msg->dv[1].data_ptr && msg->dv[1].data_length) {
        const auto *p = static_cast<const uint8_t *>(msg->dv[1].data_ptr);
        ev.payload.assign(p, p + msg->dv[1].data_length);
    }
    gPostedEvents.push_back(std::move(ev));
    return 0;
}

void switch_wlan_status_get(struct swlan_status *out)
{
    *out = gStatus;
}

void switch_wlan_telemetry_get(struct swlan_telemetry *out)
{
    *out = gTelemetry;
}

int switch_wlan_power(int)
{
    return 0;
}

int switch_wlan_scan_ex(const uint8_t *, size_t, const uint16_t *, size_t, uint32_t)
{
    return 0;
}

int switch_wlan_bss_count(void)
{
    return 0;
}

int switch_wlan_bss_get(int, struct swlan_bss *)
{
    return -1;
}

int switch_wlan_current_bss(struct swlan_bss *)
{
    return -1;
}

int switch_wlan_connect(const struct swlan_connect_params *params)
{
    gConnectHasPrivateMac = params->private_mac != nullptr;
    if (params->private_mac)
        memcpy(gConnectPrivateMac, params->private_mac, 6);
    else
        memset(gConnectPrivateMac, 0, sizeof gConnectPrivateMac);
    return 0;
}

int switch_wlan_set_mac(const uint8_t mac[6])
{
    gSetMacRadioCalls.emplace_back(mac, mac + 6);
    memcpy(gStatus.mac, mac, 6);
    return 0;
}

void switch_wlan_supplicant_info(struct swlan_supplicant_info *out)
{
    memset(out, 0, sizeof *out);
}

void switch_wlan_clear_pmksa(void)
{}

void switch_wlan_disconnect(void)
{}

void switch_wlan_bt_state(uint32_t, int)
{}

void switch_wlan_power_save(uint32_t mode)
{
    gPowerSaveCalls.push_back(mode);
}

void switch_wlan_wow_set(int enabled, uint32_t wake_flags)
{
    gWowSetCalls.push_back({enabled, wake_flags});
}

void switch_wlan_wow_patterns_set(const struct swlan_wow_pattern *patterns, unsigned count)
{
    WowPatternsCall call;
    if (patterns) {
        for (unsigned i = 0; i < count; ++i) {
            const size_t n = patterns[i].len <= SWLAN_WOW_PATTERN_MAX_LEN ? patterns[i].len : SWLAN_WOW_PATTERN_MAX_LEN;
            call.patterns.emplace_back(patterns[i].bytes, patterns[i].bytes + n);
        }
    }
    gWowPatternsCalls.push_back(std::move(call));
}

int switch_wlan_awdl_capable(void)
{
    return 0;
}

int switch_wlan_awdl_vif_create(void *, size_t)
{
    return EOPNOTSUPP;
}

int switch_wlan_awdl_vif_delete(const void *, size_t)
{
    return EOPNOTSUPP;
}

#ifdef SWITCH_IPSW_KIND_24B119
int switch_wlan_awdl_vif_state(const void *, size_t)
{
    return EOPNOTSUPP;
}
#endif
}

namespace swlan::net {

void set_link(bool)
{}

void purge()
{}

bool set_mac(const uint8_t mac[6])
{
    if (!memcmp(gStackMac, mac, 6))
        return false;
    memcpy(gStackMac, mac, 6);
    ++gStackMacSets;
    return true;
}

ifnet_t ifnet()
{
    return &gIf;
}

void schedule_cached_scan(uint32_t)
{}

void post_en0_iouc_event(uint32_t, const char *, const void *, uint32_t)
{}

}  // namespace swlan::net

class Apple80211PrivateMacTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        reset();
    }
};

TEST_F(Apple80211PrivateMacTest, AssociateForwardsValidPrivateMacAndClearsWhenAbsentOrInvalid)
{
    const uint8_t pmac[6] = {0xca, 0xa9, 0xfd, 0x0b, 0x59, 0x6b};
    swlan::a80211::assoc_request a = {};
    a.version = 1;
    a.ssid_length = 4;
    memcpy(a.ssid, "home", 4);
    a.flags1 = swlan::a80211::kAssocFlag1PrivateMac;
    memcpy(a.private_mac, pmac, 6);

    EXPECT_EQ(doReq(true, swlan::a80211::kAssociate, &a, sizeof a), 0);
    EXPECT_TRUE(gConnectHasPrivateMac);
    EXPECT_EQ(memcmp(gConnectPrivateMac, pmac, 6), 0);

    a.flags1 = 0;
    EXPECT_EQ(doReq(true, swlan::a80211::kAssociate, &a, sizeof a), 0);
    EXPECT_FALSE(gConnectHasPrivateMac);

    a.flags1 = 0x48;
    a.flags2 = 0xe0;
    EXPECT_EQ(doReq(true, swlan::a80211::kAssociate, &a, sizeof a), 0);
    EXPECT_TRUE(gConnectHasPrivateMac);
    EXPECT_EQ(memcmp(gConnectPrivateMac, pmac, 6), 0);

    a.private_mac[0] = 0xcb;
    EXPECT_EQ(doReq(true, swlan::a80211::kAssociate, &a, sizeof a), 0);
    EXPECT_FALSE(gConnectHasPrivateMac);
}

TEST_F(Apple80211PrivateMacTest, HwAddrReportsPermanentMacEvenWhileRandomized)
{
    const uint8_t pmac[6] = {0x6a, 0x5f, 0x06, 0x33, 0x8c, 0x7d};
    EXPECT_EQ(doReq(true, swlan::a80211::kSetMacAddress, const_cast<uint8_t *>(pmac), sizeof pmac), 0);
    ASSERT_EQ(gSetMacRadioCalls.size(), 1u);
    EXPECT_EQ(memcmp(gSetMacRadioCalls[0].data(), pmac, 6), 0);
    EXPECT_EQ(gStackMacSets, 1u);
    ASSERT_EQ(gPostedEvents.size(), 1u);
    EXPECT_EQ(gPostedEvents[0].code, static_cast<uint32_t>(swlan::a80211::kEvMacAddressChanged));
    EXPECT_EQ(gPostedEvents[0].ifname, "en0");
    ASSERT_EQ(gPostedEvents[0].payload.size(), 6u);
    EXPECT_EQ(memcmp(gPostedEvents[0].payload.data(), pmac, 6), 0);

    swlan::a80211::hw_addr_req hw = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kHwAddr, &hw, sizeof hw), 0);
    EXPECT_EQ(hw.version, 1u);
    EXPECT_EQ(memcmp(hw.addr, gStatus.perm_mac, 6), 0);
    EXPECT_NE(memcmp(hw.addr, pmac, 6), 0);
}

TEST_F(Apple80211PrivateMacTest, SetMacAddressRejectsInvalidAddresses)
{
    uint8_t shortBuf[5] = {0x02, 1, 2, 3, 4};
    EXPECT_EQ(doReq(true, swlan::a80211::kSetMacAddress, shortBuf, sizeof shortBuf), EINVAL);

    uint8_t zero[6] = {};
    EXPECT_EQ(doReq(true, swlan::a80211::kSetMacAddress, zero, sizeof zero), EINVAL);

    uint8_t multicast[6] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01};
    EXPECT_EQ(doReq(true, swlan::a80211::kSetMacAddress, multicast, sizeof multicast), EINVAL);
    EXPECT_TRUE(gSetMacRadioCalls.empty());
    EXPECT_TRUE(gPostedEvents.empty());
}

TEST_F(Apple80211PrivateMacTest, PrivateMacIoctlRoundTripsAndRestoresHardwareMacOnDisable)
{
    const uint8_t pmac[6] = {0xca, 0xa9, 0xfd, 0x0b, 0x59, 0x6b};
    swlan::a80211::private_mac_req setPm = {};
    setPm.version = 1;
    setPm.auto_enable = 1;
    setPm.flags = 3;
    setPm.timeout = 86400;
    memcpy(setPm.addr, pmac, 6);

    EXPECT_EQ(doReq(true, swlan::a80211::kPrivateMac, &setPm, sizeof setPm), 0);
    ASSERT_EQ(gSetMacRadioCalls.size(), 1u);
    EXPECT_EQ(memcmp(gSetMacRadioCalls[0].data(), pmac, 6), 0);

    swlan::a80211::private_mac_req getPm = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kPrivateMac, &getPm, sizeof getPm), 0);
    EXPECT_EQ(getPm.version, 1u);
    EXPECT_EQ(getPm.auto_enable, 1u);
    EXPECT_EQ(getPm.flags, 3u);
    EXPECT_EQ(getPm.timeout, 86400u);
    EXPECT_EQ(memcmp(getPm.addr, pmac, 6), 0);

    swlan::a80211::private_mac_req badPm = setPm;
    badPm.addr[0] = 0xcb;
    EXPECT_EQ(doReq(true, swlan::a80211::kPrivateMac, &badPm, sizeof badPm), EINVAL);

    swlan::a80211::private_mac_req disablePm = {};
    disablePm.version = 1;
    EXPECT_EQ(doReq(true, swlan::a80211::kPrivateMac, &disablePm, sizeof disablePm), 0);
    ASSERT_EQ(gSetMacRadioCalls.size(), 2u);
    EXPECT_EQ(memcmp(gSetMacRadioCalls[1].data(), gStatus.perm_mac, 6), 0);
    EXPECT_EQ(memcmp(gStackMac, gStatus.perm_mac, 6), 0);
    EXPECT_EQ(gPostedEvents.size(), 2u);

    // Worker callback confirming the same address must not emit a duplicate event.
    swlan::net::mac_changed(gStatus.perm_mac);
    EXPECT_EQ(gPostedEvents.size(), 2u);
}

TEST_F(Apple80211PrivateMacTest, PhyModeReportsSupported11acAndActiveLinkMode)
{
    uint32_t words[3] = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kPhyMode, words, sizeof words), 0);
    EXPECT_EQ(words[0], 1u);
    EXPECT_EQ(words[1], 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x80u);
    EXPECT_EQ(words[2], 0u);

    gStatus.state = SWLAN_STA_UP;
    gStatus.freq_mhz = 5320;
    gStatus.phy_mode = 0x80u;
    EXPECT_EQ(doReq(false, swlan::a80211::kPhyMode, words, sizeof words), 0);
    EXPECT_EQ(words[2], 0x80u);

    gStatus.freq_mhz = 2437;
    gStatus.phy_mode = 0x10u;
    EXPECT_EQ(doReq(false, swlan::a80211::kPhyMode, words, sizeof words), 0);
    EXPECT_EQ(words[2], 0x10u);

    gStatus.freq_mhz = 5180;
    gStatus.phy_mode = 0u;
    EXPECT_EQ(doReq(false, swlan::a80211::kPhyMode, words, sizeof words), 0);
    EXPECT_EQ(words[2], 0x2u);
}

TEST_F(Apple80211PrivateMacTest, CardCapsAdvertisesWowBitsForBoth16And23ByteRequests)
{
    uint8_t caps16[16] = {};
    auto rq16 = makeReq(swlan::a80211::kCardCaps, caps16, sizeof caps16);
    EXPECT_EQ(swlan::net::apple80211(false, &rq16), 0);
    EXPECT_EQ(rq16.req_len, 16u);
    EXPECT_NE(caps16[2] & 0x10u, 0u);
    EXPECT_NE(caps16[5] & 0x01u, 0u);

    uint8_t caps23[23] = {};
    auto rq23 = makeReq(swlan::a80211::kCardCaps, caps23, sizeof caps23);
    EXPECT_EQ(swlan::net::apple80211(false, &rq23), 0);
    EXPECT_EQ(rq23.req_len, 23u);
    EXPECT_NE(caps23[2] & 0x10u, 0u);
    EXPECT_NE(caps23[5] & 0x01u, 0u);
}

TEST_F(Apple80211PrivateMacTest, WowParametersGetOverwritesPrefilledSentinelBuffer)
{
    auto buf = std::make_unique<swlan::a80211::wow_parameter_data>();
    memset(buf.get(), 0xAA, sizeof *buf);
    buf->pattern_count = swlan::a80211::kMaxWowPatterns;
    for (uint32_t i = 0; i < swlan::a80211::kMaxWowPatterns; ++i)
        buf->patterns[i].len = swlan::a80211::kMaxWowPatternLen;

    ASSERT_EQ(doReq(false, swlan::a80211::kWowParameters, buf.get(), sizeof *buf), 0);
    EXPECT_EQ(buf->version, 1u);
    EXPECT_EQ(buf->wake_cond_map, SWLAN_WOWL_DEFAULT_MASK);
    EXPECT_EQ(buf->beacon_loss_time, 0u);
    EXPECT_EQ(buf->pattern_count, 0u);
    EXPECT_EQ(buf->enable_lpas, 0u);
    EXPECT_EQ(buf->enable_captive, 0u);
    for (uint32_t i = 0; i < swlan::a80211::kMaxWowPatterns; ++i) {
        EXPECT_EQ(buf->patterns[i].len, 0u) << "slot " << i;
        for (uint32_t b = 0; b < swlan::a80211::kMaxWowPatternLen; ++b)
            ASSERT_EQ(buf->patterns[i].pattern[b], 0u) << "slot " << i << " byte " << b;
    }

    EXPECT_EQ(doReq(false, swlan::a80211::kWowParameters, buf.get(), 12u), EINVAL);
    EXPECT_EQ(doReq(false, swlan::a80211::kWowParameters, nullptr, sizeof *buf), EINVAL);
}

TEST_F(Apple80211PrivateMacTest, WowParametersSetRoundTripsValidatesAndFiltersFirmwarePatterns)
{
    auto in = std::make_unique<swlan::a80211::wow_parameter_data>();
    memset(in.get(), 0, sizeof *in);
    in->version = 1;
    in->wake_cond_map = 0xFFu;
    in->beacon_loss_time = 25u;
    in->enable_lpas = 1u;
    in->enable_captive = 1u;

    EXPECT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), 12u), EINVAL);
    EXPECT_EQ(doReq(true, swlan::a80211::kWowParameters, nullptr, sizeof *in), EINVAL);

    in->pattern_count = swlan::a80211::kMaxWowPatterns + 1u;
    EXPECT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), sizeof *in), EINVAL);

    in->pattern_count = 1u;
    in->patterns[0].len = swlan::a80211::kMaxWowPatternLen + 1u;
    EXPECT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), sizeof *in), EINVAL);
    EXPECT_TRUE(gWowPatternsCalls.empty());
    EXPECT_TRUE(gWowSetCalls.empty());

    memset(in.get(), 0, sizeof *in);
    in->version = 1;
    in->wake_cond_map = 0xFFu;
    in->beacon_loss_time = 25u;
    in->enable_lpas = 1u;
    in->enable_captive = 1u;
    in->pattern_count = 10u;

    in->patterns[0].len = 0u;
    memset(in->patterns[0].pattern, 0xCC, sizeof in->patterns[0].pattern);

    in->patterns[1].len = 200u;
    memset(in->patterns[1].pattern, 0x55, 200u);
    memset(in->patterns[1].pattern + 200u, 0xEE, sizeof(in->patterns[1].pattern) - 200u);

    const uint32_t validLens[8] = {1u, 7u, 8u, 9u, 16u, 32u, 64u, 128u};
    for (uint32_t k = 0; k < 8u; ++k) {
        const uint32_t slot = 2u + k;
        in->patterns[slot].len = validLens[k];
        memset(in->patterns[slot].pattern, 0xDD, sizeof in->patterns[slot].pattern);
        for (uint32_t b = 0; b < validLens[k]; ++b)
            in->patterns[slot].pattern[b] = static_cast<uint8_t>(0x10u + k * 16u + (b & 0x0Fu));
    }

    ASSERT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), sizeof *in), 0);
    ASSERT_EQ(gWowPatternsCalls.size(), 1u);
    ASSERT_EQ(gWowPatternsCalls[0].patterns.size(), 8u);
    for (uint32_t k = 0; k < 8u; ++k) {
        ASSERT_EQ(gWowPatternsCalls[0].patterns[k].size(), validLens[k]);
        EXPECT_EQ(memcmp(gWowPatternsCalls[0].patterns[k].data(), in->patterns[2u + k].pattern, validLens[k]), 0);
    }
    ASSERT_EQ(gWowSetCalls.size(), 1u);
    EXPECT_EQ(gWowSetCalls[0].enabled, 1);
    EXPECT_EQ(gWowSetCalls[0].flags, 0x3Fu);

    auto out = std::make_unique<swlan::a80211::wow_parameter_data>();
    memset(out.get(), 0xAA, sizeof *out);
    ASSERT_EQ(doReq(false, swlan::a80211::kWowParameters, out.get(), sizeof *out), 0);
    EXPECT_EQ(out->version, 1u);
    EXPECT_EQ(out->wake_cond_map, 0x3Fu);
    EXPECT_EQ(out->beacon_loss_time, 25u);
    EXPECT_EQ(out->pattern_count, 10u);
    EXPECT_EQ(out->enable_lpas, 1u);
    EXPECT_EQ(out->enable_captive, 1u);
    EXPECT_EQ(out->patterns[0].len, 0u);
    EXPECT_EQ(out->patterns[0].pattern[0], 0u);
    EXPECT_EQ(out->patterns[1].len, 200u);
    EXPECT_EQ(out->patterns[1].pattern[199], 0x55u);
    EXPECT_EQ(out->patterns[1].pattern[200], 0u);
    for (uint32_t k = 0; k < 8u; ++k) {
        const uint32_t slot = 2u + k;
        ASSERT_EQ(out->patterns[slot].len, validLens[k]);
        EXPECT_EQ(memcmp(out->patterns[slot].pattern, in->patterns[slot].pattern, validLens[k]), 0);
        for (uint32_t b = validLens[k]; b < swlan::a80211::kMaxWowPatternLen; ++b)
            ASSERT_EQ(out->patterns[slot].pattern[b], 0u) << "slot " << slot << " trailing byte " << b;
    }

    memset(in.get(), 0, sizeof *in);
    in->version = 1;
    in->wake_cond_map = 0x02u;
    in->pattern_count = 10u;
    for (uint32_t i = 0; i < 10u; ++i) {
        in->patterns[i].len = 4u;
        in->patterns[i].pattern[0] = static_cast<uint8_t>(0xA0u + i);
    }
    ASSERT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), sizeof *in), 0);
    ASSERT_EQ(gWowPatternsCalls.size(), 2u);
    ASSERT_EQ(gWowPatternsCalls[1].patterns.size(), SWLAN_WOWL_PATTERN_MAX_COUNT);
    for (uint32_t i = 0; i < SWLAN_WOWL_PATTERN_MAX_COUNT; ++i)
        EXPECT_EQ(gWowPatternsCalls[1].patterns[i][0], static_cast<uint8_t>(0xA0u + i));

    in->pattern_count = 0u;
    ASSERT_EQ(doReq(true, swlan::a80211::kWowParameters, in.get(), sizeof *in), 0);
    ASSERT_EQ(gWowPatternsCalls.size(), 3u);
    EXPECT_TRUE(gWowPatternsCalls[2].patterns.empty());
}

TEST_F(Apple80211PrivateMacTest, WowEnabledGetAndSetWorksViaValAndBuffer)
{
    EXPECT_EQ(doReq(true, swlan::a80211::kWowEnabled, nullptr, 0, 0), 0);
    ASSERT_EQ(gWowSetCalls.size(), 1u);
    EXPECT_EQ(gWowSetCalls[0].enabled, 0);

    int32_t v = -1;
    EXPECT_EQ(getVal(swlan::a80211::kWowEnabled, v), 0);
    EXPECT_EQ(v, 0);

    uint32_t onBuf[2] = {1u, 1u};
    EXPECT_EQ(doReq(true, swlan::a80211::kWowEnabled, onBuf, sizeof onBuf), 0);
    ASSERT_EQ(gWowSetCalls.size(), 2u);
    EXPECT_EQ(gWowSetCalls[1].enabled, 1);

    uint32_t outBuf[2] = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kWowEnabled, outBuf, sizeof outBuf), 0);
    EXPECT_EQ(outBuf[0], 1u);
    EXPECT_EQ(outBuf[1], 1u);
}

TEST_F(Apple80211PrivateMacTest, PowerSaveDefaultGetAndSetWorksViaValAndBuffer)
{
    int32_t v = -1;
    EXPECT_EQ(getVal(swlan::a80211::kPowerSave, v), 0);
    EXPECT_EQ(v, 2);
    EXPECT_TRUE(gPowerSaveCalls.empty());

    uint32_t defBuf[2] = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kPowerSave, defBuf, sizeof defBuf), 0);
    EXPECT_EQ(defBuf[0], 1u);
    EXPECT_EQ(defBuf[1], 2u);

    EXPECT_EQ(doReq(true, swlan::a80211::kPowerSave, nullptr, 0, 0), 0);
    ASSERT_EQ(gPowerSaveCalls.size(), 1u);
    EXPECT_EQ(gPowerSaveCalls[0], 0u);

    EXPECT_EQ(getVal(swlan::a80211::kPowerSave, v), 0);
    EXPECT_EQ(v, 0);

    uint32_t fastBuf[2] = {1u, 2u};
    EXPECT_EQ(doReq(true, swlan::a80211::kPowerSave, fastBuf, sizeof fastBuf), 0);
    ASSERT_EQ(gPowerSaveCalls.size(), 2u);
    EXPECT_EQ(gPowerSaveCalls[1], 2u);

    uint32_t outBuf[2] = {};
    EXPECT_EQ(doReq(false, swlan::a80211::kPowerSave, outBuf, sizeof outBuf), 0);
    EXPECT_EQ(outBuf[0], 1u);
    EXPECT_EQ(outBuf[1], 2u);
}

#ifdef SWITCH_IPSW_KIND_21H461
TEST_F(Apple80211PrivateMacTest, SetPropertyParsesWowParamsPlistAndRejectsMalformedOr496)
{
    auto sendPlist = [](const std::string &xml) {
        auto prop = std::make_unique<swlan::a80211::set_property_data>();
        memset(prop.get(), 0, sizeof *prop);
        prop->version = 1;
        prop->xml_len = static_cast<uint32_t>(xml.size());
        memcpy(prop->xml_plist, xml.data(), xml.size());
        auto rq = makeReq(swlan::a80211::kSetProperty, prop.get(), 8u + prop->xml_len);
        return swlan::net::apple80211(true, &rq);
    };

    const std::string fullPlist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
        "<plist version=\"1.0\">\r\n"
        "<dict>\n"
        "\t<key>IO80211InterfaceWoWParams</key>\n"
        "\t<dict>\n"
        "\t\t<key>IO80211InterfaceEnableWoW</key>\r\n\t\t<true />\n"
        "\t\t<key>IO80211InterfaceEnableLowPwrAssocMode</key> <true/>\n"
        "\t\t<key>IO80211InterfaceEnableWoWOnCaptive</key>\t<true\t/>\n"
        "\t\t<key>IO80211InterfaceNetworkWoWDenyListed</key><false />\n"
        "\t\t<key>NestedUnknown</key><dict><key>IO80211InterfaceEnableWoW</key><false/></dict>\n"
        "\t</dict>\n"
        "</dict>\n"
        "</plist>";
    ASSERT_EQ(sendPlist(fullPlist), 0);
    ASSERT_EQ(gWowSetCalls.size(), 1u);
    EXPECT_EQ(gWowSetCalls[0].enabled, 1);

    auto wowOut = std::make_unique<swlan::a80211::wow_parameter_data>();
    auto getWow = makeReq(swlan::a80211::kWowParameters, wowOut.get(), sizeof *wowOut);
    ASSERT_EQ(swlan::net::apple80211(false, &getWow), 0);
    EXPECT_EQ(wowOut->enable_lpas, 1u);
    EXPECT_EQ(wowOut->enable_captive, 1u);

    const std::string denyWithEnable = "<dict><key>IO80211InterfaceWoWParams</key><dict>"
                                       "<key>IO80211InterfaceEnableWoW</key><true/>"
                                       "<key>IO80211InterfaceNetworkWoWDenyListed</key><true/>"
                                       "</dict></dict>";
    ASSERT_EQ(sendPlist(denyWithEnable), 0);
    ASSERT_EQ(gWowSetCalls.size(), 2u);
    EXPECT_EQ(gWowSetCalls[1].enabled, 0);

    const std::string clearDeny = "<dict><key>IO80211InterfaceWoWParams</key><dict>"
                                  "<key>IO80211InterfaceEnableWoW</key><true/>"
                                  "<key>IO80211InterfaceNetworkWoWDenyListed</key><false/>"
                                  "</dict></dict>";
    ASSERT_EQ(sendPlist(clearDeny), 0);
    ASSERT_EQ(gWowSetCalls.size(), 3u);
    EXPECT_EQ(gWowSetCalls[2].enabled, 1);

    const std::string denyOnly = "<dict><key>IO80211InterfaceWoWParams</key><dict>"
                                 "<key>IO80211InterfaceNetworkWoWDenyListed</key><true/>"
                                 "</dict></dict>";
    ASSERT_EQ(sendPlist(denyOnly), 0);
    ASSERT_EQ(gWowSetCalls.size(), 4u);
    EXPECT_EQ(gWowSetCalls[3].enabled, 0);

    const std::string lpasOnly = "<dict><key>IO80211InterfaceWoWParams</key><dict>"
                                 "<key>IO80211InterfaceEnableWoW</key><false/>"
                                 "<key>IO80211InterfaceEnableLowPwrAssocMode</key><true/>"
                                 "<key>IO80211InterfaceNetworkWoWDenyListed</key><false/>"
                                 "</dict></dict>";
    ASSERT_EQ(sendPlist(lpasOnly), 0);
    ASSERT_EQ(gWowSetCalls.size(), 5u);
    EXPECT_EQ(gWowSetCalls[4].enabled, 1);

    auto getEn = makeReq(swlan::a80211::kWowEnabled, nullptr, 0);
    EXPECT_EQ(swlan::net::apple80211(false, &getEn), 0);
    EXPECT_EQ(getEn.req_val, 0);

    EXPECT_EQ(sendPlist("<dict><key>OtherProp</key><dict><key>A</key><true/></dict></dict>"), EOPNOTSUPP);
    EXPECT_EQ(sendPlist("<dict><key>IO80211InterfaceWoWParams</key><dict><key>IO80211InterfaceEnableWoW</key><true/>"),
              EOPNOTSUPP);

    auto prop = std::make_unique<swlan::a80211::set_property_data>();
    memset(prop.get(), 0, sizeof *prop);
    EXPECT_EQ(doReq(true, swlan::a80211::kSetProperty, prop.get(), 4u), EINVAL);

    prop->xml_len = 0u;
    EXPECT_EQ(doReq(true, swlan::a80211::kSetProperty, prop.get(), 8u), EINVAL);

    prop->xml_len = 32u;
    EXPECT_EQ(doReq(true, swlan::a80211::kSetProperty, prop.get(), 16u), EINVAL);
    EXPECT_EQ(doReq(true, swlan::a80211::kSetProperty, prop.get(), sizeof(*prop) + 1u), EINVAL);
    EXPECT_EQ(doReq(true, swlan::a80211::kSetProperty, nullptr, 16u), EINVAL);

    uint32_t cfg24[4] = {1u, 1u, 1u, 0u};
    EXPECT_EQ(doReq(true, 496, cfg24, sizeof cfg24), EOPNOTSUPP);
}
#endif

#ifdef SWITCH_IPSW_KIND_24B119
TEST_F(Apple80211PrivateMacTest, WowLpasConfigUpdatesStateAndRejectsBadLenOr383)
{
    swlan::a80211::wow_lpas_config cfg = {1u, 1u, 1u, 0u};
    ASSERT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, sizeof cfg), 0);
    ASSERT_EQ(gWowSetCalls.size(), 1u);
    EXPECT_EQ(gWowSetCalls[0].enabled, 1);

    auto wowOut = std::make_unique<swlan::a80211::wow_parameter_data>();
    ASSERT_EQ(doReq(false, swlan::a80211::kWowParameters, wowOut.get(), sizeof *wowOut), 0);
    EXPECT_EQ(wowOut->enable_lpas, 1u);
    EXPECT_EQ(wowOut->enable_captive, 1u);

    cfg = {1u, 1u, 0u, 1u};
    ASSERT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, sizeof cfg), 0);
    ASSERT_EQ(gWowSetCalls.size(), 2u);
    EXPECT_EQ(gWowSetCalls[1].enabled, 0);

    int32_t v = -1;
    EXPECT_EQ(getVal(swlan::a80211::kWowEnabled, v), 0);
    EXPECT_EQ(v, 0);

    // LPAS enabled with 0 WoW clients (real iPadOS locked Wi-Fi state) must still keep the chip associated in sleep.
    cfg = {0u, 1u, 0u, 0u};
    ASSERT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, sizeof cfg), 0);
    ASSERT_EQ(gWowSetCalls.size(), 3u);
    EXPECT_EQ(gWowSetCalls[2].enabled, 1);

    v = -1;
    EXPECT_EQ(getVal(swlan::a80211::kWowEnabled, v), 0);
    EXPECT_EQ(v, 0);

    // Turning both WoW and LPAS off parks/releases the chip.
    cfg = {0u, 0u, 0u, 0u};
    ASSERT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, sizeof cfg), 0);
    ASSERT_EQ(gWowSetCalls.size(), 4u);
    EXPECT_EQ(gWowSetCalls[3].enabled, 0);

    EXPECT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, 12u), EINVAL);
    EXPECT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, &cfg, 20u), EINVAL);
    EXPECT_EQ(doReq(true, swlan::a80211::kWowLpasConfig, nullptr, sizeof cfg), EINVAL);

    uint8_t prop21[32] = {};
    EXPECT_EQ(doReq(true, 383, prop21, sizeof prop21), EOPNOTSUPP);
}
#endif

TEST_F(Apple80211PrivateMacTest, ChannelsInfoPopulatesDualBandRegulatoryTable)
{
    auto info = std::make_unique<swlan::a80211::channels_info_data>();
    memset(info.get(), 0xAA, sizeof *info);
    ASSERT_EQ(doReq(false, swlan::a80211::kChannelsInfo, info.get(), sizeof *info), 0);
    EXPECT_EQ(info->version, 1u);
    ASSERT_EQ(info->count, 36u);

    bool sawCh1 = false;
    bool sawCh36 = false;
    bool sawCh52Dfs = false;
    bool sawCh165 = false;
    for (uint16_t i = 0; i < info->count; ++i) {
        EXPECT_EQ(info->is_6g[i], 0u);
        if (info->ch_num[i] == 1u) {
            sawCh1 = true;
            EXPECT_EQ(info->dfs[i], 0u);
            EXPECT_EQ(info->passive[i], 0u);
            EXPECT_EQ(info->width_40mhz[i], 0u);
            EXPECT_EQ(info->width_80mhz[i], 0u);
        } else if (info->ch_num[i] == 36u) {
            sawCh36 = true;
            EXPECT_EQ(info->dfs[i], 0u);
            EXPECT_EQ(info->width_40mhz[i], 1u);
            EXPECT_EQ(info->width_80mhz[i], 1u);
        } else if (info->ch_num[i] == 52u) {
            sawCh52Dfs = true;
            EXPECT_EQ(info->dfs[i], 1u);
            EXPECT_EQ(info->passive[i], 1u);
            EXPECT_EQ(info->width_40mhz[i], 1u);
            EXPECT_EQ(info->width_80mhz[i], 1u);
        } else if (info->ch_num[i] == 165u) {
            sawCh165 = true;
            EXPECT_EQ(info->dfs[i], 0u);
            EXPECT_EQ(info->width_40mhz[i], 0u);
            EXPECT_EQ(info->width_80mhz[i], 0u);
        }
    }
    EXPECT_TRUE(sawCh1);
    EXPECT_TRUE(sawCh36);
    EXPECT_TRUE(sawCh52Dfs);
    EXPECT_TRUE(sawCh165);

    EXPECT_EQ(doReq(false, swlan::a80211::kChannelsInfo, info.get(), 128u), EINVAL);
}

TEST_F(Apple80211PrivateMacTest, LqmSummaryPowerDebugMcsAndRangingCapsUseCachedTelemetry)
{
    auto lqm = std::make_unique<swlan::a80211::lqm_summary_data>();
    EXPECT_EQ(doReq(false, swlan::a80211::kLqmSummary, lqm.get(), sizeof *lqm), ENOENT);
    EXPECT_EQ(doReq(false, swlan::a80211::kMcs), ENOENT);

    gStatus.state = SWLAN_STA_UP;
    gStatus.signal_dbm = -52;
    gStatus.bw_mhz = 80;
    gStatus.phy_mode = 0x80u;
    gStatus.tx_rate_kbps = 866700;
    gTelemetry.tx_total = 12345;
    gTelemetry.tx_retries = 42;
    gTelemetry.tx_failures = 3;
    gTelemetry.rx_total = 54321;
    gTelemetry.rx_unicast = 50000;
    gTelemetry.rx_group = 4321;
    gTelemetry.pm_dur_ms = 9876;
    gTelemetry.noise_dbm = -92;
    gTelemetry.valid = 1;
    gNowNs = 123456789000ULL;

    ASSERT_EQ(doReq(false, swlan::a80211::kLqmSummary, lqm.get(), sizeof *lqm), 0);
    EXPECT_EQ(lqm->rssi, -52);
    EXPECT_EQ(lqm->snr, 40);
    EXPECT_EQ(lqm->tx_frames, 12345u);
    EXPECT_EQ(lqm->tx_retries, 42u);
    EXPECT_EQ(lqm->tx_fails, 3u);
    EXPECT_EQ(lqm->rx_ucast_frames, 50000u);
    EXPECT_EQ(lqm->rx_mcast_frames, 4321u);
    EXPECT_EQ(lqm->rx_total_frames, 54321u);

    int32_t mcs = -1;
    ASSERT_EQ(getVal(swlan::a80211::kMcs, mcs), 0);
    EXPECT_EQ(mcs, 9);

    auto pwr = std::make_unique<swlan::a80211::power_debug_info_data>();
    ASSERT_EQ(doReq(false, swlan::a80211::kPowerDebugInfo, pwr.get(), sizeof *pwr), 0);
    EXPECT_EQ(pwr->instant_time_stamp, 123u);
    EXPECT_EQ(pwr->instant_time_stamp_usec, 456789u);
    EXPECT_EQ(pwr->instant_associated_sleep_duration, 9876u);
    EXPECT_EQ(pwr->cached_time_stamp, 123u);
    EXPECT_EQ(pwr->cached_time_stamp_usec, 456789u);
    EXPECT_EQ(pwr->cached_associated_sleep_duration, 9876u);

    swlan::a80211::ranging_caps_data caps = {};
    ASSERT_EQ(doReq(false, swlan::a80211::kRangingCaps, &caps, sizeof caps), 0);
    EXPECT_EQ(caps.version, 1u);
    EXPECT_EQ(caps.count, 0u);
}

TEST_F(Apple80211PrivateMacTest, VerifiedSetSelectorsValidatePayloadSizesAndIoucWorks)
{
    EXPECT_EQ(doReq(true, swlan::a80211::kHostApMode, nullptr, 0, 0), 0);
    EXPECT_EQ(doReq(true, swlan::a80211::kHostApMode, nullptr, 0, 1), EOPNOTSUPP);

    swlan::a80211::btcoex_profile_req btProf = {};
    btProf.version = 1;
    EXPECT_EQ(doReq(true, swlan::a80211::kBtCoexProfile, &btProf, sizeof btProf), 0);
    EXPECT_EQ(doReq(true, swlan::a80211::kBtCoexProfile, &btProf, 8u), EINVAL);

    int32_t v = -1;
    EXPECT_EQ(doReq(true, swlan::a80211::kBtCoexProfileActive, nullptr, 0, 1), 0);
    EXPECT_EQ(getVal(swlan::a80211::kBtCoexProfileActive, v), 0);
    EXPECT_EQ(v, 1);

    EXPECT_EQ(doReq(true, swlan::a80211::kDisplayState, nullptr, 0, 0), 0);
    EXPECT_EQ(getVal(swlan::a80211::kDisplayState, v), 0);
    EXPECT_EQ(v, 0);

    swlan::a80211::mode_6g_req m6 = {1u, 0u};
    EXPECT_EQ(doReq(true, swlan::a80211::k6GMode, &m6, sizeof m6), 0);

    uint8_t b = 1;
    for (int32_t sel :
         {swlan::a80211::kDhcpRenewalData, swlan::a80211::kMovingNetwork, swlan::a80211::kFastlaneProfileState,
          swlan::a80211::kInterfaceSetting, swlan::a80211::kExternalPowerState, swlan::a80211::kInfraEnumerated}) {
        EXPECT_EQ(doReq(true, sel, &b, sizeof b), 0) << "selector " << sel;
        EXPECT_EQ(doReq(true, sel, &b, 2u), EINVAL) << "selector " << sel;
    }

    uint32_t u = 1;
    for (int32_t sel : {swlan::a80211::kMimoConfig, swlan::a80211::kPowerProfile, swlan::a80211::kRealTime3PartyApp}) {
        EXPECT_EQ(doReq(true, sel, &u, sizeof u), 0) << "selector " << sel;
        EXPECT_EQ(doReq(true, sel, &u, 1u), EINVAL) << "selector " << sel;
    }

    EXPECT_EQ(doReq(true, swlan::a80211::kHeartbeat), 0);
    EXPECT_EQ(doReq(true, swlan::a80211::kHeartbeat, nullptr, 4u), EINVAL);

    swlan::a80211::app_state_req app = {1u, 0u};
    EXPECT_EQ(doReq(true, swlan::a80211::kAppState, &app, sizeof app), 0);

    swlan::a80211::ipv4_params_req v4 = {};
    EXPECT_EQ(doReq(true, swlan::a80211::kIpv4Params, &v4, sizeof v4), 0);

    swlan::a80211::ipv6_params_req v6 = {};
    v6.count = 2;
    EXPECT_EQ(doReq(true, swlan::a80211::kIpv6Params, &v6, sizeof v6), 0);
    v6.count = 11;
    EXPECT_EQ(doReq(true, swlan::a80211::kIpv6Params, &v6, sizeof v6), EINVAL);

    swlan::a80211::roam_params_req roam = {};
    EXPECT_EQ(doReq(true, swlan::a80211::kRoamParams, &roam, sizeof roam), 0);

    swlan::a80211::accessory_state_req acc = {};
    EXPECT_EQ(doReq(true, swlan::a80211::kAccessoryState, &acc, sizeof acc), 0);

    // UserClient kernel-buffer GET and SET path (scalar GET + buffer GET + SET).
    int32_t val = 0;
    uint32_t outLen = 0;
    EXPECT_EQ(swlan::net::apple80211_iouc(false, swlan::a80211::kPowerSave, &val, nullptr, &outLen, 0), 0);
    EXPECT_EQ(val, 2);
    char drvVer[256] = {};
    EXPECT_EQ(swlan::net::apple80211_iouc(false, swlan::a80211::kDriverVersion, &val, drvVer, &outLen, sizeof drvVer),
              0);
    EXPECT_STREQ(drvVer, "SwitchWLAN 1");
    EXPECT_EQ(swlan::net::apple80211_iouc(true, swlan::a80211::kBtCoexProfile, &val, &btProf, &outLen, sizeof btProf),
              0);
}

TEST_F(Apple80211PrivateMacTest, ConcurrentRequestsNeverCorruptPerCallBuffersOrHoldLockAcrossCopy)
{
    gApple80211CopyLockViolations.store(0u, std::memory_order_relaxed);
    std::atomic<unsigned> failures{0};
    constexpr unsigned kThreads = 4;
    constexpr unsigned kIters = 200;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (unsigned t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            auto chans = std::make_unique<swlan::a80211::channels_list>();
            auto chInfo = std::make_unique<swlan::a80211::channels_info_data>();
            auto wowOut = std::make_unique<swlan::a80211::wow_parameter_data>();
            for (unsigned i = 0; i < kIters; ++i) {
                memset(chans.get(), 0x5A, sizeof *chans);
                if (doReq(false, swlan::a80211::kSupportedChannels, chans.get(), sizeof *chans) != 0 ||
                    chans->version != 1u || chans->count != 36u)
                    failures.fetch_add(1u, std::memory_order_relaxed);

                char drvVer[256] = {};
                if (doReq(false, swlan::a80211::kDriverVersion, drvVer, sizeof drvVer) != 0 ||
                    strcmp(drvVer, "SwitchWLAN 1") != 0)
                    failures.fetch_add(1u, std::memory_order_relaxed);

                if (doReq(true, swlan::a80211::kDisplayState, nullptr, 0, static_cast<int32_t>((t + i) & 1u)) != 0)
                    failures.fetch_add(1u, std::memory_order_relaxed);

                int32_t dispVal = -1;
                if (getVal(swlan::a80211::kDisplayState, dispVal) != 0 || (dispVal != 0 && dispVal != 1))
                    failures.fetch_add(1u, std::memory_order_relaxed);

                memset(chInfo.get(), 0xA5, sizeof *chInfo);
                if (doReq(false, swlan::a80211::kChannelsInfo, chInfo.get(), sizeof *chInfo) != 0 ||
                    chInfo->version != 1u || chInfo->count != 36u)
                    failures.fetch_add(1u, std::memory_order_relaxed);

                memset(wowOut.get(), 0xCC, sizeof *wowOut);
                if (doReq(false, swlan::a80211::kWowParameters, wowOut.get(), sizeof *wowOut) != 0 ||
                    wowOut->version != 1u)
                    failures.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }
    for (auto &th : workers)
        th.join();

    EXPECT_EQ(failures.load(), 0u);
    EXPECT_EQ(gApple80211CopyLockViolations.load(), 0u);
}
