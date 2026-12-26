// SPDX-License-Identifier: BSD-2-Clause-Patent
// wifid's side of the Wi-Fi radio: the Apple80211 requests (ioctls on en0) it uses to scan, join and read state, and
// the Apple80211 events that tell it what the radio did. Nothing here talks to the radio: it calls the station
// interface (SwitchWLANStation.h) and turns what it answers into the structures the system's wireless framework
// reads. DHCP and everything above the link are iOS's own (configd, IPConfiguration).
//
// Ported from UniXNU-sheng package/WifiNet.cpp (BSD-2-Clause-Patent; iPadOS 17.7.11 21H461, the same build as ours,
// where wifid scans and joins WPA2 networks through it): request numbers and events are sheng's. Dropped: its
// unattended join.txt test join, the traffic and input-stall diagnostics (they use sheng's boot tracing). Changed: the
// key goes to our supplicant as wifid gives it (a 32-byte PMK for cipher 6, else the passphrase).
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include "SwitchWLANApple80211.h"
#include "SwitchWLANAwdlRadio.h"
#include "awdl/awdl_apple80211.h"
#include "SwitchWLANNet.h"
#include "SwitchWLANOffload.h"
#include "SwitchWLANStation.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchTime/SwitchTime.h"

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int swlan_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

namespace {

using namespace swlan::a80211;

bool gPower = true;
bool gKeyed;            // the last join used a key
bool gLinkAnnounced;    // wifid was told the link is up (an association) and not yet that it went down
uint32_t gBtFlags;      // wifid's APPLE80211_IOC_BT_COEX_FLAGS: SWLAN_BT_* (SwitchWLANCoex.h)
uint32_t gBtPower = 1;  // wifid's APPLE80211_IOC_BT_POWER
uint32_t gBtCoexProfileActive;
uint32_t gDisplayState = 1;
uint32_t gPowerSave = 2;
bool gWowEnabled = true;
uint32_t gWowFlags = SWLAN_WOWL_DEFAULT_MASK;
uint32_t gWowBeaconLossTime;
bool gWowEnableLpas;
bool gWowEnableCaptive;
bool gWowDenyListed;
wow_pattern *gWowPatterns;
uint32_t gWowPatternCount;

bool wowKeepAssociatedLocked()
{
    return (gWowEnabled || gWowEnableLpas) && !gWowDenyListed;
}

static_assert(SWLAN_WOW_PATTERN_MAX == SWLAN_WOWL_PATTERN_MAX_COUNT &&
                  SWLAN_WOW_PATTERN_MAX_LEN == SWLAN_WOWL_PATTERN_MAX_LEN,
              "WoW pattern limits match offload constants");
uint32_t gPrivateMacAutoEnable;
uint32_t gPrivateMacFlags;
uint32_t gPrivateMacTimeout;
int gAssocResult = kAssocOk;
uint32_t gConnectionId;                // one per association; 0 before the first
deauth_info gDeauth = {1, 0, {}, {}};  // the last link loss, for APPLE80211_IOC_DEAUTH asked
unsigned gScanCursor;
uint32_t gUserScanCount;

// The firmware's regulatory domain (US/0): 2.4 GHz 1-11, 5 GHz 36-48 and 149-165 scanned actively, and the
// DFS channels 52-64 and 100-144, scanned passively.
constexpr uint16_t kSupportedChannelFreqs[] = {
    2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785,
    5805, 5825, 5260, 5280, 5300, 5320, 5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
};

constexpr struct {
    int type;
    uint16_t size;
} kAcceptedFixedSets[] = {
    {kBtCoexProfile, sizeof(btcoex_profile_req)},
    {k6GMode, sizeof(mode_6g_req)},
    {kDhcpRenewalData, sizeof(uint8_t)},
    {kMovingNetwork, sizeof(uint8_t)},
    {kMimoConfig, sizeof(uint32_t)},
    {kPowerProfile, sizeof(uint32_t)},
    {kFastlaneProfileState, sizeof(uint8_t)},
    {kInterfaceSetting, sizeof(uint8_t)},
    {kExternalPowerState, sizeof(uint8_t)},
    {kAppState, sizeof(app_state_req)},
    {kIpv4Params, sizeof(ipv4_params_req)},
    {kInfraEnumerated, sizeof(uint8_t)},
    {kRoamParams, sizeof(roam_params_req)},
    {kAccessoryState, sizeof(accessory_state_req)},
    {kRealTime3PartyApp, sizeof(uint32_t)},
};

IOLock *gStateLock;

IOLock *state_lock()
{
    return switch_lazy_lock(gStateLock);
}

struct StateGuard {
    IOLock *lock;

    StateGuard() : lock(state_lock())
    {
        if (lock)
            IOLockLock(lock);
    }

    ~StateGuard()
    {
        if (lock)
            IOLockUnlock(lock);
    }

    StateGuard(const StateGuard &) = delete;
    StateGuard &operator=(const StateGuard &) = delete;
};

// Events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface's name. None before
// IONetworkStack attached en0: nothing has asked about it yet.
void post_event(uint32_t code, void *payload, size_t length)
{
    ifnet_t ifp = swlan::net::ifnet();
    if (!ifp)
        return;
    char name[16] = {};
    snprintf(name, sizeof name, "%s%u", ifnet_name(ifp), ifnet_unit(ifp));
    struct kev_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;
    msg.kev_subclass = 1;
    msg.event_code = code;
    msg.dv[0].data_length = sizeof name;
    msg.dv[0].data_ptr = name;
    msg.dv[1].data_length = static_cast<uint32_t>(length);
    msg.dv[1].data_ptr = payload;
    swlan::net::post_en0_iouc_event(code, name, payload, static_cast<uint32_t>(length));
    if (const int e = swlan_kev_post(&msg))
        IOLog("SwitchWLAN: event %u (%zu bytes) not posted: %d\n", code, length, e);
}

template <typename T> T load_state(const T &src)
{
    const StateGuard guard;
    return src;
}

void on_scan_done()
{
    {
        const StateGuard guard;
        gScanCursor = 0;
    }
    post_event(kEvScanDone, nullptr, 0);
}

// A link down carries the last signal too: wifid keeps it as the network's RSSI at the loss and lets the network
// auto-join again once a scan sees it better than that (__WiFiDeviceManagerHasNetworkRssiImproved; 0 is "invalid
// blacklistedRssi").
void post_link_event(bool up, int reason)
{
    link_event ev;
    memset(&ev, 0, sizeof ev);
    swlan_status st;
    switch_wlan_status_get(&st);
    swlan_telemetry tel;
    switch_wlan_telemetry_get(&tel);
    const int32_t noise = tel.noise_dbm ? tel.noise_dbm : -95;
    ev.rssi = st.signal_dbm;
    ev.noise = static_cast<uint16_t>(noise);
    ev.snr = static_cast<uint16_t>(st.signal_dbm - noise);
    if (!up) {
        ev.down = 1;
        ev.involuntary = 1;
        ev.reason = static_cast<uint32_t>(reason);
    }
    {
        const StateGuard guard;
        gLinkAnnounced = up;
    }
    post_event(kEvLinkChanged, &ev, sizeof ev);
}

void fill_result(scan_result &r, const swlan_bss &b)
{
    uint64_t now = 0;
#ifdef SWITCH_IPSW_KIND_24B119
    now = switch_abs_to_ns(mach_continuous_time());
#endif
    fill_scan_result(r, b, now);
}

int copy_out(const apple80211req &rq, bool kernelBuf, const void *src, size_t size, uint32_t *written = nullptr)
{
    if (rq.req_len == 0 || !rq.req_data)
        return EINVAL;
    const size_t n = rq.req_len < size ? rq.req_len : size;
    if (written)
        *written = static_cast<uint32_t>(n);
    if (kernelBuf) {
        memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}

int copy_in_raw(const apple80211req &rq, bool kernelBuf, void *dst, size_t len)
{
    if (!rq.req_data)
        return EINVAL;
    if (!len)
        return 0;
    if (kernelBuf) {
        memcpy(dst, reinterpret_cast<const void *>(rq.req_data), len);
        return 0;
    }
    return copyin(rq.req_data, dst, len) ? EFAULT : 0;
}

int copy_in_exact(const apple80211req &rq, bool kernelBuf, void *dst, size_t size)
{
    if (rq.req_len != size || !rq.req_data)
        return EINVAL;
    return copy_in_raw(rq, kernelBuf, dst, size);
}

// A set's single value: in req_val without a buffer, else the buffer's {version, value}.
uint32_t set_value(const apple80211req &rq, bool kernelBuf)
{
    uint32_t w[2] = {};
    if (rq.req_len >= sizeof(w) && rq.req_data && !copy_in_raw(rq, kernelBuf, w, sizeof(w)))
        return w[1];
    return static_cast<uint32_t>(rq.req_val);
}

// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, bool kernelBuf, uint32_t value, uint32_t *written = nullptr)
{
    if (rq.req_len == 0 || !rq.req_data) {
        rq.req_val = static_cast<int32_t>(value);
        if (written)
            *written = 0;
        return 0;
    }
    const uint32_t w[2] = {1, value};
    return copy_out(rq, kernelBuf, w, sizeof w, written);
}

// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, bool kernelBuf, const void *src, uint32_t size, uint32_t *written = nullptr)
{
    if (!rq.req_data)
        return EINVAL;
    const uint32_t n = rq.req_len < size ? rq.req_len : size;
    rq.req_len = size;
    if (written)
        *written = n;
    if (kernelBuf) {
        if (n)
            memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}

int copy_in(const apple80211req &rq, bool kernelBuf, void *dst, size_t size)
{
    if (!rq.req_data)
        return EINVAL;
    memset(dst, 0, size);
    const size_t n = rq.req_len < size ? rq.req_len : size;
    return copy_in_raw(rq, kernelBuf, dst, n);
}

bool extract_scan_channels(const uint8_t *buf, size_t len, size_t count_off, size_t list_off, uint16_t *out,
                           size_t out_cap, size_t &out_count)
{
    out_count = 0;
    if (len < list_off)
        return false;
    uint32_t n = 0;
    memcpy(&n, buf + count_off, 4);
    if (!n || n > 128 || list_off + size_t{n} * 12 > len)
        return false;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t w[3];
        memcpy(w, buf + list_off + size_t{i} * 12, sizeof w);
        if (w[0] != 1 || w[1] < 1 || w[1] > 177 || !(w[2] & 0x18u)) {
            out_count = 0;
            return false;
        }
        if (out_count < out_cap)
            out[out_count++] = static_cast<uint16_t>(w[1]);
    }
    return out_count != 0;
}

// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest
// network that has one), else "XX".
void country(char cc[3])
{
    cc[0] = 'X';
    cc[1] = 'X';
    cc[2] = 0;
    int best = -200;
    swlan_bss *b = static_cast<swlan_bss *>(IOMallocData(sizeof(swlan_bss)));
    if (!b)
        return;
    for (int i = 0, n = switch_wlan_bss_count(); i < n; ++i) {
        if (switch_wlan_bss_get(i, b) || b->signal_dbm <= best)
            continue;
        for (unsigned o = 0; o + 2 <= b->ie_len && o + 2 + b->ie[o + 1] <= b->ie_len; o += 2 + b->ie[o + 1]) {
            if (b->ie[o] == 7 && b->ie[o + 1] >= 2 && b->ie[o + 2] >= 'A' && b->ie[o + 2] <= 'Z' &&
                b->ie[o + 3] >= 'A' && b->ie[o + 3] <= 'Z') {
                cc[0] = static_cast<char>(b->ie[o + 2]);
                cc[1] = static_cast<char>(b->ie[o + 3]);
                best = b->signal_dbm;
                break;
            }
        }
    }
    IOFreeData(b, sizeof(swlan_bss));
}

// APPLE80211_S_*: init, scan, auth, assoc, run. As in net80211, run starts at the association (the link up wifid is
// given then); the key handshake happens in it.
int map_state(unsigned s)
{
    switch (s) {
    case SWLAN_STA_SCANNING:
        return 1;
    case SWLAN_STA_AUTH:
        return 2;
    case SWLAN_STA_ASSOC:
        return 3;
    case SWLAN_STA_KEYS:
    case SWLAN_STA_UP:
        return 4;
    default:
        return 0;
    }
}

template <typename T> struct HeapBuf {
    T *p;

    HeapBuf() : p(static_cast<T *>(IOMallocZeroData(sizeof(T))))
    {}

    ~HeapBuf()
    {
        if (p)
            IOFreeData(p, sizeof(T));
    }

    HeapBuf(const HeapBuf &) = delete;
    HeapBuf &operator=(const HeapBuf &) = delete;
};

struct HeapBytes {
    uint8_t *p;
    size_t n;

    explicit HeapBytes(size_t size) : p(static_cast<uint8_t *>(IOMallocZeroData(size))), n(size)
    {}

    ~HeapBytes()
    {
        if (p)
            IOFreeData(p, n);
    }

    HeapBytes(const HeapBytes &) = delete;
    HeapBytes &operator=(const HeapBytes &) = delete;
};

int apply_mac_address(const uint8_t mac[6])
{
    const int r = switch_wlan_set_mac(mac);
    if (r)
        return r > 0 ? r : EINVAL;
    swlan::net::mac_changed(mac);
    return 0;
}

int set_state_value(const apple80211req &rq, bool kernelBuf, uint32_t &dst)
{
    const uint32_t v = set_value(rq, kernelBuf);
    const StateGuard guard;
    dst = v;
    return 0;
}

int set_wow_parameters(const apple80211req &rq, bool kernelBuf)
{
    if (rq.req_len != sizeof(wow_parameter_data) || !rq.req_data)
        return EINVAL;
    const HeapBuf<wow_parameter_data> buf;
    if (!buf.p)
        return ENOMEM;
    if (const int err = copy_in_raw(rq, kernelBuf, buf.p, sizeof(wow_parameter_data)))
        return err;
    if (buf.p->pattern_count > kMaxWowPatterns)
        return EINVAL;
    for (uint32_t i = 0; i < buf.p->pattern_count; ++i) {
        if (buf.p->patterns[i].len > kMaxWowPatternLen)
            return EINVAL;
    }
    wow_pattern *newPatterns = nullptr;
    if (buf.p->pattern_count > 0 && !__atomic_load_n(&gWowPatterns, __ATOMIC_ACQUIRE)) {
        newPatterns = static_cast<wow_pattern *>(IOMallocZeroData(sizeof(wow_pattern) * kMaxWowPatterns));
        if (!newPatterns)
            return ENOMEM;
    }
    swlan_wow_pattern fwPatterns[SWLAN_WOWL_PATTERN_MAX_COUNT] = {};
    unsigned fwCount = 0;
    for (uint32_t i = 0; i < buf.p->pattern_count; ++i) {
        const uint32_t len = buf.p->patterns[i].len;
        if (len >= 1u && len <= SWLAN_WOWL_PATTERN_MAX_LEN && fwCount < SWLAN_WOWL_PATTERN_MAX_COUNT) {
            fwPatterns[fwCount].len = static_cast<uint16_t>(len);
            memcpy(fwPatterns[fwCount].bytes, buf.p->patterns[i].pattern, len);
            ++fwCount;
        }
    }
    bool wowEnabled = false;
    uint32_t wowFlags = 0;
    {
        const StateGuard guard;
        if (newPatterns && !gWowPatterns) {
            __atomic_store_n(&gWowPatterns, newPatterns, __ATOMIC_RELEASE);
            newPatterns = nullptr;
        }
        gWowFlags = buf.p->wake_cond_map & 0x3Fu;
        gWowBeaconLossTime = buf.p->beacon_loss_time;
        gWowEnableLpas = buf.p->enable_lpas != 0;
        gWowEnableCaptive = buf.p->enable_captive != 0;
        gWowPatternCount = buf.p->pattern_count;
        if (gWowPatterns) {
            for (uint32_t i = 0; i < buf.p->pattern_count; ++i) {
                const uint32_t len = buf.p->patterns[i].len;
                memset(&gWowPatterns[i], 0, sizeof gWowPatterns[i]);
                gWowPatterns[i].len = len;
                if (len)
                    memcpy(gWowPatterns[i].pattern, buf.p->patterns[i].pattern, len);
            }
        }
        wowEnabled = wowKeepAssociatedLocked();
        wowFlags = gWowFlags;
    }
    if (newPatterns)
        IOFreeData(newPatterns, sizeof(wow_pattern) * kMaxWowPatterns);
    switch_wlan_wow_patterns_set(fwCount ? fwPatterns : nullptr, fwCount);
    switch_wlan_wow_set(wowEnabled ? 1 : 0, wowFlags);
    return 0;
}

int get_wow_parameters(const apple80211req &rq, bool kernelBuf, uint32_t *written)
{
    if (rq.req_len != sizeof(wow_parameter_data) || !rq.req_data)
        return EINVAL;
    const HeapBuf<wow_parameter_data> buf;
    if (!buf.p)
        return ENOMEM;
    {
        const StateGuard guard;
        buf.p->version = 1;
        buf.p->wake_cond_map = static_cast<uint8_t>(gWowFlags & 0x3Fu);
        buf.p->beacon_loss_time = gWowBeaconLossTime;
        buf.p->pattern_count = gWowPatternCount;
        if (gWowPatterns) {
            for (uint32_t i = 0; i < gWowPatternCount && i < kMaxWowPatterns; ++i) {
                const uint32_t len = gWowPatterns[i].len <= kMaxWowPatternLen ? gWowPatterns[i].len : kMaxWowPatternLen;
                buf.p->patterns[i].len = len;
                if (len)
                    memcpy(buf.p->patterns[i].pattern, gWowPatterns[i].pattern, len);
            }
        }
        buf.p->enable_lpas = gWowEnableLpas ? 1u : 0u;
        buf.p->enable_captive = gWowEnableCaptive ? 1u : 0u;
    }
    return copy_out(rq, kernelBuf, buf.p, sizeof(wow_parameter_data), written) ? EFAULT : 0;
}

int get_channels_info(const apple80211req &rq, bool kernelBuf, uint32_t *written)
{
    if (rq.req_len != sizeof(channels_info_data) || !rq.req_data)
        return EINVAL;
    const HeapBuf<channels_info_data> buf;
    if (!buf.p)
        return ENOMEM;
    buf.p->version = 1;
    uint16_t count = 0;
    for (const uint16_t f : kSupportedChannelFreqs) {
        if (count >= kChannelsInfoMax)
            break;
        channel ch = {};
        fill_channel(ch, f);
        const bool five = f >= 4900u;
        const bool dfs = f >= 5250u && f <= 5730u;
        const bool wide = five && ch.channel != 165u;
        buf.p->ch_num[count] = static_cast<uint8_t>(ch.channel);
        buf.p->dfs[count] = dfs ? 1u : 0u;
        buf.p->passive[count] = dfs ? 1u : 0u;
        buf.p->width_40mhz[count] = wide ? 1u : 0u;
        buf.p->width_80mhz[count] = wide ? 1u : 0u;
        ++count;
    }
    buf.p->count = count;
    return copy_out(rq, kernelBuf, buf.p, sizeof(channels_info_data), written) ? EFAULT : 0;
}

int get_lqm_summary(const apple80211req &rq, bool kernelBuf, const swlan_status &st, uint32_t *written)
{
    if (st.state < SWLAN_STA_ASSOC)
        return ENOENT;
    if (rq.req_len != sizeof(lqm_summary_data) || !rq.req_data)
        return EINVAL;
    const HeapBuf<lqm_summary_data> buf;
    if (!buf.p)
        return ENOMEM;
    swlan_telemetry tel = {};
    switch_wlan_telemetry_get(&tel);
    const int32_t noise = tel.noise_dbm ? tel.noise_dbm : -95;
    buf.p->rssi = st.signal_dbm;
    buf.p->snr = static_cast<int16_t>(static_cast<int32_t>(st.signal_dbm) - noise);
    buf.p->tx_retries = tel.tx_retries;
    buf.p->tx_fails = tel.tx_failures;
    buf.p->tx_frames = tel.tx_total;
    buf.p->rx_ucast_frames = tel.rx_unicast;
    buf.p->rx_mcast_frames = tel.rx_group;
    buf.p->rx_total_frames = tel.rx_total ? tel.rx_total : (static_cast<uint64_t>(tel.rx_unicast) + tel.rx_group);
    return copy_out(rq, kernelBuf, buf.p, sizeof(lqm_summary_data), written) ? EFAULT : 0;
}

int get_power_debug_info(const apple80211req &rq, bool kernelBuf, uint32_t *written)
{
    if (rq.req_len != sizeof(power_debug_info_data) || !rq.req_data)
        return EINVAL;
    const HeapBuf<power_debug_info_data> buf;
    if (!buf.p)
        return ENOMEM;
    const uint64_t nowNs = switch_abs_to_ns(mach_continuous_time());
    const uint32_t sec = static_cast<uint32_t>(nowNs / 1000000000ULL);
    const uint32_t usec = static_cast<uint32_t>((nowNs % 1000000000ULL) / 1000ULL);
    swlan_telemetry tel = {};
    switch_wlan_telemetry_get(&tel);
    const uint32_t scanCount = load_state(gUserScanCount);
    buf.p->instant_time_stamp = sec;
    buf.p->instant_time_stamp_usec = usec;
    buf.p->instant_associated_sleep_duration = tel.pm_dur_ms;
    buf.p->instant_user_scan_count = scanCount;
    buf.p->cached_time_stamp = sec;
    buf.p->cached_time_stamp_usec = usec;
    buf.p->cached_associated_sleep_duration = tel.pm_dur_ms;
    buf.p->cached_user_scan_count = scanCount;
    return copy_out(rq, kernelBuf, buf.p, sizeof(power_debug_info_data), written) ? EFAULT : 0;
}

int answer(bool set, apple80211req &rq, bool kernelBuf = false, uint32_t *written = nullptr)
{
    swlan_status st;
    switch_wlan_status_get(&st);
    const int type = rq.req_type;

    if (set) {
        switch (type) {
        case kPower: {
            uint32_t in[6];
            if (copy_in(rq, kernelBuf, in, sizeof in))
                return EFAULT;
            const bool on = in[2] != 0;
            {
                const StateGuard guard;
                gPower = on;
            }
            switch_wlan_power(static_cast<int>(on));
            if (!on)
                swlan::net::set_link(false);
            post_event(kEvPowerChanged, nullptr, 0);
            return 0;
        }
        case kScanReq:
        case kScanReqMultiple: {
            constexpr size_t kScanReqMax = 5120;
            const HeapBytes raw(kScanReqMax);
            if (!raw.p)
                return ENOMEM;
            const size_t copyLen = rq.req_len < kScanReqMax ? rq.req_len : kScanReqMax;
            if (copy_in(rq, kernelBuf, raw.p, kScanReqMax))
                return EFAULT;
            {
                const StateGuard guard;
                ++gUserScanCount;
            }
            uint32_t ssidLength = 0;
            const uint8_t *ssid = raw.p + 20;
            uint32_t scanType = 0;
            uint16_t dwellMs = 0;
            uint16_t channels[36] = {};
            size_t channelCount = 0;
            if (type == kScanReq) {
                if (copyLen >= 52)
                    memcpy(&ssidLength, raw.p + 16, 4);
                if (copyLen >= 62) {
                    memcpy(&scanType, raw.p + 52, 4);
                    memcpy(&dwellMs, raw.p + 60, 2);
                }
                extract_scan_channels(raw.p, copyLen, 68, 72, channels, 36, channelCount);
            } else {
                uint32_t ssidCount = 0;
                if (copyLen >= 12)
                    memcpy(&ssidCount, raw.p + 8, 4);
                if (ssidCount == 1 && copyLen >= 52)
                    memcpy(&ssidLength, raw.p + 16, 4);
                if (copyLen >= 532) {
                    memcpy(&scanType, raw.p + 512, 4);
                    memcpy(&dwellMs, raw.p + 520, 2);
                    extract_scan_channels(raw.p, copyLen, 528, 532, channels, 36, channelCount);
                }
            }
            const bool cacheOnly = scanType == 3 || scanType == 5;
            {
                const StateGuard guard;
                gScanCursor = 0;
            }
            if (cacheOnly || ((st.state >= SWLAN_STA_AUTH || scanType == 4) && switch_wlan_bss_count() > 0)) {
                swlan::net::schedule_cached_scan(cacheOnly ? 5u : 10u);
                return 0;
            }
            return switch_wlan_scan_ex(ssidLength && ssidLength <= 32 ? ssid : nullptr,
                                       ssidLength <= 32 ? ssidLength : 0, channelCount ? channels : nullptr,
                                       channelCount, dwellMs)
                       ? EBUSY
                       : 0;
        }
        case kAssociate: {
            assoc_request a;
            if (copy_in(rq, kernelBuf, &a, sizeof a))
                return EFAULT;
            if (a.ssid_length > 32 || a.key_length > 64)
                return EINVAL;
            const bool pmk = a.key_length == 32 && a.key_cipher == 6;
            size_t keyLen = a.key_length;
            if (!pmk && a.key_cipher == 10) {
                while (keyLen && a.key[keyLen - 1] == 0)
                    --keyLen;
            }
            const bool hasKey = keyLen != 0;
            const bool hasFallback = a.fallback_pmk_len == 32;
            const size_t rsnIeLen = a.rsn_ie_len <= sizeof a.rsn_ie ? a.rsn_ie_len : 0;
            uint8_t privateMac[6] = {};
            const bool hasPrivateMac = extract_private_mac(a, privateMac);
            {
                const StateGuard guard;
                gAssocResult = kAssocFailed;
                gKeyed = hasKey || hasFallback;
            }
            const char *how = "with a passphrase";
            if (!hasKey && !hasFallback) {
                how = "open";
            } else if (pmk) {
                how = "with its PMK";
            }
#if DEVELOPMENT || DEBUG
            IOLog("SwitchWLAN: wifid asks to join a %u-byte name, %s (auth %#x flags %#x/%#x/%#x pmac %u cipher %u "
                  "klen %zu/%u fb %u)\n",
                  a.ssid_length, how, static_cast<unsigned>(a.auth_upper), static_cast<unsigned>(a.flags),
                  static_cast<unsigned>(a.flags1), static_cast<unsigned>(a.flags2),
                  static_cast<unsigned>(hasPrivateMac), static_cast<unsigned>(a.key_cipher), keyLen,
                  static_cast<unsigned>(a.key_length), static_cast<unsigned>(a.fallback_pmk_len));
#else
            IOLog("SwitchWLAN: wifid asks to join a %u-byte name, %s (auth %#x flags %#x%s)\n", a.ssid_length, how,
                  static_cast<unsigned>(a.auth_upper), static_cast<unsigned>(a.flags),
                  hasPrivateMac ? " private-mac" : "");
#endif
            swlan_connect_params cp = {};
            cp.ssid = a.ssid;
            cp.ssid_len = a.ssid_length;
            cp.bssid = a.bssid;
            cp.auth_upper = a.auth_upper;
            cp.assoc_flags = a.flags;
            cp.key = hasKey ? a.key : nullptr;
            cp.key_len = hasKey ? keyLen : 0;
            cp.key_is_pmk = static_cast<int>(pmk);
            cp.fallback_pmk = hasFallback ? a.fallback_pmk : nullptr;
            cp.fallback_pmk_len = hasFallback ? a.fallback_pmk_len : 0;
            cp.rsn_ie = rsnIeLen ? a.rsn_ie : nullptr;
            cp.rsn_ie_len = rsnIeLen;
            cp.private_mac = hasPrivateMac ? privateMac : nullptr;
            const int r = switch_wlan_connect(&cp);
            memset(&a, 0, sizeof a);
            memset(&cp, 0, sizeof cp);
            return r ? EINVAL : 0;
        }
        case kPrivateMac: {
            private_mac_req pm = {};
            if (rq.req_len < offsetof(private_mac_req, reserved) || copy_in(rq, kernelBuf, &pm, sizeof pm))
                return rq.req_len < offsetof(private_mac_req, reserved) ? EINVAL : EFAULT;
            const bool hasAddr = (static_cast<unsigned>(pm.addr[0]) | pm.addr[1] | pm.addr[2] | pm.addr[3] |
                                  pm.addr[4] | pm.addr[5]) != 0u;
            if (hasAddr && !is_valid_unicast_mac(pm.addr))
                return EINVAL;
            {
                const StateGuard guard;
                gPrivateMacAutoEnable = pm.auto_enable;
                gPrivateMacFlags = pm.flags;
                gPrivateMacTimeout = pm.timeout;
            }
            const uint8_t *target = nullptr;
            if (hasAddr) {
                target = pm.addr;
            } else if (!pm.auto_enable && !pm.flags && is_valid_unicast_mac(st.perm_mac)) {
                target = st.perm_mac;
            }
            if (target)
                return apply_mac_address(target);
            return 0;
        }
        case kSetMacAddress: {
            uint8_t mac[6] = {};
            if (rq.req_len < sizeof mac)
                return EINVAL;
            if (copy_in(rq, kernelBuf, mac, sizeof mac))
                return EFAULT;
            if (!is_valid_unicast_mac(mac))
                return EINVAL;
            return apply_mac_address(mac);
        }
        case kClearPmksaCache:
            switch_wlan_clear_pmksa();
            return 0;
        case kDisassociate:
        case kDeauth:
            switch_wlan_disconnect();
            swlan::net::set_link(false);
            swlan::net::purge();
            {
                const StateGuard guard;
                gLinkAnnounced = false;  // wifid's own leaving: it knows
            }
            return 0;
        case kHostApMode:
            return set_value(rq, kernelBuf) == 0u ? 0 : EOPNOTSUPP;
        case kVirtualIfCreate:
        case kVirtualIfDelete: {
            uint8_t vif[32];
            if (copy_in(rq, kernelBuf, vif, sizeof vif))
                return EFAULT;
            const int r = type == kVirtualIfCreate ? switch_wlan_awdl_vif_create(vif, sizeof vif)
                                                   : switch_wlan_awdl_vif_delete(vif, sizeof vif);
            // the created interface's name goes back in the caller's buffer
            if (!r && type == kVirtualIfCreate && copy_out(rq, kernelBuf, vif, sizeof vif))
                return EFAULT;
            return r;
        }
#if defined(SWITCH_IPSW_KIND_24B119)
        case A80211_IOC_VIRTUAL_IF_STATE: {
            if (rq.req_len != sizeof(switch_a80211_virtual_if_state))
                return EINVAL;
            switch_a80211_virtual_if_state state;
            if (copy_in(rq, kernelBuf, &state, sizeof state))
                return EFAULT;
            return switch_wlan_awdl_vif_state(&state, sizeof state);
        }
#endif
        case kBtCoexFlags:
        case kBtPower: {
            // What Bluetooth does, for the radio's coexistence handling and its stats line (SwitchWLANCoex.h); wifid
            // logged "APPLE80211_IOC_BT_COEX_FLAGS return -3903" at every A2DP start and stop while this was refused.
            const uint32_t v = set_value(rq, kernelBuf);
            uint32_t btFlags = 0;
            uint32_t btPower = 0;
            {
                const StateGuard guard;
                if (type == kBtCoexFlags)
                    gBtFlags = v;
                else
                    gBtPower = static_cast<uint32_t>(v != 0);
                btFlags = gBtFlags;
                btPower = gBtPower;
            }
            switch_wlan_bt_state(btFlags, static_cast<int>(btPower != 0));
            return 0;
        }
        case kBtCoexProfileActive:
            return set_state_value(rq, kernelBuf, gBtCoexProfileActive);
        case kDisplayState:
            return set_state_value(rq, kernelBuf, gDisplayState);
        case kWowEnabled: {
            const bool en = set_value(rq, kernelBuf) != 0;
            bool wowKeep = false;
            uint32_t wowFlags = 0;
            {
                const StateGuard guard;
                gWowEnabled = en;
                wowKeep = wowKeepAssociatedLocked();
                wowFlags = gWowFlags;
            }
            switch_wlan_wow_set(wowKeep ? 1 : 0, wowFlags);
            return 0;
        }
        case kWowParameters:
            return set_wow_parameters(rq, kernelBuf);
#ifdef SWITCH_IPSW_KIND_21H461
        case kSetProperty: {
            if (rq.req_len < 8 || rq.req_len > sizeof(set_property_data) || !rq.req_data)
                return EINVAL;
            const HeapBytes raw(rq.req_len + 1u);
            if (!raw.p)
                return ENOMEM;
            if (const int err = copy_in_raw(rq, kernelBuf, raw.p, rq.req_len))
                return err;
            uint32_t xmlLen = 0;
            memcpy(&xmlLen, raw.p + 4, sizeof xmlLen);
            if (xmlLen == 0 || xmlLen > rq.req_len - 8)
                return EINVAL;
            raw.p[8 + xmlLen] = 0;
            wow_lpas_params params = {};
            if (!parse_wow_params_plist(reinterpret_cast<const char *>(raw.p + 8), xmlLen, params))
                return EOPNOTSUPP;
            bool wowEnabled = false;
            uint32_t wowFlags = 0;
            {
                const StateGuard guard;
                if (params.has_enable_lpas)
                    gWowEnableLpas = params.enable_lpas;
                if (params.has_enable_captive)
                    gWowEnableCaptive = params.enable_captive;
                if (params.has_deny_listed)
                    gWowDenyListed = params.deny_listed;
                if (params.has_enable_wow) {
                    gWowEnabled = params.enable_wow && !gWowDenyListed;
                } else if (params.has_deny_listed && params.deny_listed) {
                    gWowEnabled = false;
                }
                wowEnabled = wowKeepAssociatedLocked();
                wowFlags = gWowFlags;
            }
            switch_wlan_wow_set(wowEnabled ? 1 : 0, wowFlags);
            return 0;
        }
#endif
#ifdef SWITCH_IPSW_KIND_24B119
        case kWowLpasConfig: {
            wow_lpas_config cfg = {};
            if (const int err = copy_in_exact(rq, kernelBuf, &cfg, sizeof cfg))
                return err;
            bool wowEnabled = false;
            uint32_t wowFlags = 0;
            {
                const StateGuard guard;
                gWowEnableLpas = cfg.enable_lpas != 0;
                gWowEnableCaptive = cfg.enable_captive != 0;
                gWowDenyListed = cfg.deny_listed != 0;
                gWowEnabled = cfg.enable_wow != 0 && cfg.deny_listed == 0;
                wowEnabled = wowKeepAssociatedLocked();
                wowFlags = gWowFlags;
            }
            switch_wlan_wow_set(wowEnabled ? 1 : 0, wowFlags);
            return 0;
        }
#endif
        case kHeartbeat:
            return rq.req_len == 0 ? 0 : EINVAL;
        case kIpv6Params: {
            ipv6_params_req v6 = {};
            if (const int err = copy_in_exact(rq, kernelBuf, &v6, sizeof v6))
                return err;
            return v6.count > 10u ? EINVAL : 0;
        }
        case kPowerSave: {
            const uint32_t ps = set_value(rq, kernelBuf);
            {
                const StateGuard guard;
                gPowerSave = ps;
            }
            switch_wlan_power_save(ps);
            return 0;
        }
        case kScanCacheClear:
        case kLocale:
        case kCountryCode:
        case kAuthType:
        case kCipherKey:
        case kProtocolCleanupComplete:
        // The events this caller monitors (IO80211's Apple80211FilterMonitoringEvent: a flag and a 256-bit map). en0
        // posts every event to every listener, a superset of any filter. 24B119's wifid stops setting up its Wi-Fi
        // device (WiFiDeviceScheduleWithQueue) when this is refused.
        case kFilterMonitorEvents:
            return 0;
        default:
            for (const auto &entry : kAcceptedFixedSets) {
                if (entry.type == type) {
                    uint8_t discard[64];
                    return copy_in_exact(rq, kernelBuf, discard, entry.size);
                }
            }
            return EOPNOTSUPP;
        }
    }
    switch (type) {
    case kPower: {
        const uint32_t w[6] = {1u, 1u, load_state(gPower) ? 1u : 0u, 0u, 0u, 0u};
        return copy_out(rq, kernelBuf, w, sizeof w, written);
    }
    case kState:
        return answer_value(rq, kernelBuf, static_cast<uint32_t>(load_state(gPower) ? map_state(st.state) : 0),
                            written);
    case kOpMode:
        return answer_value(rq, kernelBuf, 1, written);  // station
    case kAuthType: {
        swlan_supplicant_info info = {};
        switch_wlan_supplicant_info(&info);
        const uint32_t w[3] = {
            1u, 1u, info.auth_upper ? info.auth_upper : (load_state(gKeyed) ? kAuthUpperWpa2Psk : kAuthUpperNone)};
        return copy_out(rq, kernelBuf, w, sizeof w, written);
    }
    case kPowerSave:
        return answer_value(rq, kernelBuf, load_state(gPowerSave), written);
    case kCardCaps: {
        // Bit 52 (APPLE80211_CAP_MFP) is what iOS wifid reads from cardCaps[6] & 0x10 to set 80211W_ENABLED; without
        // it IO80211's __getMFPCaps returns 0 and _Apple80211IsAuthSelAllowed rejects WPA3-SAE (authSel 0 / -3900).
        uint8_t caps[23] = {};
        static const uint8_t has[] = {2, 3, 6, 9, 10, 14, 17, 19, 20, 40, 48, 49, 52, 75};
        for (const uint8_t bit : has)
            caps[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8u));
        // AWDL (bit 32, what wifip2pd gates awdl0 on) when the radio's probe found the firmware's AWDL (SwitchWLANAwdl.cpp)
        if (switch_wlan_awdl_capable() == 1)
            caps[4] |= 1;
        const uint32_t capLen = rq.req_len && rq.req_len < 23 ? rq.req_len : 23;
        return answer_bytes(rq, kernelBuf, caps, capLen, written);
    }
    case kRsnIe:
    case kRsnXe: {
        if (st.state < SWLAN_STA_ASSOC)
            return ENOENT;
        swlan_supplicant_info info = {};
        switch_wlan_supplicant_info(&info);
        const uint8_t *ie = type == kRsnIe ? info.rsn_ie : info.rsnxe;
        const uint32_t ieLen = type == kRsnIe ? info.rsn_ie_len : info.rsnxe_len;
        if (!ieLen)
            return ENOENT;
        return answer_bytes(rq, kernelBuf, ie, ieLen, written);
    }
    case kPhyMode: {
        const uint32_t w[3] = {
            1u,
            0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x80u,
            st.state >= SWLAN_STA_ASSOC ? (st.phy_mode ? st.phy_mode : (st.freq_mhz >= 4900 ? 0x2u : 0x8u)) : 0u,
        };
        return copy_out(rq, kernelBuf, w, sizeof w, written);
    }
    case kSsid:
        if (st.state < SWLAN_STA_ASSOC)
            return ENOENT;
        return answer_bytes(rq, kernelBuf, st.ssid, st.ssid_len, written);
    case kBssid:
        if (st.state < SWLAN_STA_ASSOC)
            return ENOENT;
        return answer_bytes(rq, kernelBuf, st.bssid, 6, written);
    case kChannel: {
        if (st.state < SWLAN_STA_AUTH)
            return ENOENT;

        struct {
            uint32_t version;
            channel ch;
        } resp = {1u, {}};

        fill_channel(resp.ch, st.freq_mhz, st.bw_mhz, st.center);
        return copy_out(rq, kernelBuf, &resp, sizeof resp, written);
    }
    case kRssi:
    case kNoise: {  // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
        if (type == kRssi && st.state < SWLAN_STA_ASSOC)
            return ENOENT;
        swlan_telemetry tel = {};
        if (type == kNoise)
            switch_wlan_telemetry_get(&tel);
        const int32_t noise = tel.noise_dbm ? tel.noise_dbm : -95;
        const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : noise);
        uint32_t w[13] = {1u, 1u, 0u};
        for (int i = 3; i < 13; i++)
            w[i] = v;
        return copy_out(rq, kernelBuf, w, sizeof w, written);
    }
    case kMcs:
        if (st.state < SWLAN_STA_ASSOC)
            return ENOENT;
        return answer_value(rq, kernelBuf, estimate_mcs(st.tx_rate_kbps, st.bw_mhz, st.phy_mode), written);
    case kRate:  // Mb/s: the firmware's transmit rate once known, 54 until then
        if (st.state < SWLAN_STA_ASSOC)
            return answer_value(rq, kernelBuf, 0, written);
        return answer_value(rq, kernelBuf, st.tx_rate_kbps ? st.tx_rate_kbps / 1000 : 54, written);
    case kTxPower:
        return answer_value(rq, kernelBuf, 15, written);
    case kDriverVersion:
    case kHardwareVersion: {
        char ver[256] = {};
        strlcpy(ver, type == kDriverVersion ? "SwitchWLAN 1" : "BCM4356A3", sizeof ver);
        return copy_out(rq, kernelBuf, ver, sizeof ver, written);
    }
    case kCountryCode: {
        char cc[3];
        country(cc);
        return answer_bytes(rq, kernelBuf, cc, 3, written);
    }  // two letters and a NUL
    case kAssociateResult:
        return answer_value(rq, kernelBuf, static_cast<uint32_t>(load_state(gAssocResult)), written);
    case kConnectionId: {
        const uint32_t connId = load_state(gConnectionId);
        return answer_bytes(rq, kernelBuf, &connId, sizeof connId, written);
    }
    case kDeauth: {
        if (!kAnswersDeauthGet)
            return EOPNOTSUPP;
        const deauth_info deauth = load_state(gDeauth);
        return copy_out(rq, kernelBuf, &deauth, sizeof deauth, written);
    }
    case kBtCoexFlags:
        return answer_value(rq, kernelBuf, load_state(gBtFlags), written);
    case kBtPower:
        return answer_value(rq, kernelBuf, load_state(gBtPower), written);
    case kBtCoexProfileActive:
        return answer_value(rq, kernelBuf, load_state(gBtCoexProfileActive), written);
    case kDisplayState:
        return answer_value(rq, kernelBuf, load_state(gDisplayState), written);
    case kWowEnabled:
        return answer_value(rq, kernelBuf, load_state(gWowEnabled) ? 1u : 0u, written);
    case kWowParameters:
        return get_wow_parameters(rq, kernelBuf, written);
    case kPowerDebugInfo:
        return get_power_debug_info(rq, kernelBuf, written);
    case kChannelsInfo:
        return get_channels_info(rq, kernelBuf, written);
    case kRangingCaps: {
        ranging_caps_data caps = {};
        caps.version = 1;
        return copy_out(rq, kernelBuf, &caps, sizeof caps, written);
    }
    case kLqmSummary:
        return get_lqm_summary(rq, kernelBuf, st, written);
    case kSupportedChannels:
    case kHwSupportedChannels: {
        const HeapBuf<channels_list> chans;
        if (!chans.p)
            return ENOMEM;
        chans.p->version = 1;
        unsigned n = 0;
        for (const uint16_t f : kSupportedChannelFreqs) {
            fill_channel(chans.p->list[n], f);
            const bool dfs = f >= 5250 && f <= 5730;
            chans.p->list[n].flags |= dfs ? 0x100u : 0x80u;
            n++;
        }
        chans.p->count = n;
        return copy_out(rq, kernelBuf, chans.p, sizeof *chans.p, written);
    }
    case kScanResult: {
        const HeapBuf<swlan_bss> b;
        const HeapBuf<scan_result> res;
        if (!b.p || !res.p)
            return ENOMEM;
        const int count = switch_wlan_bss_count();
        unsigned idx = 0;
        {
            const StateGuard guard;
            if (count <= 0 || gScanCursor >= static_cast<unsigned>(count)) {
                gScanCursor = 0;
                return EIO;  // after the last record
            }
            idx = gScanCursor++;
        }
        if (switch_wlan_bss_get(static_cast<int>(idx), b.p)) {
            const StateGuard guard;
            gScanCursor = 0;
            return EIO;
        }
        fill_result(*res.p, *b.p);
        return copy_out(rq, kernelBuf, res.p, sizeof *res.p, written);
    }
    case kRssiBounds: {
        // {version, minimum, maximum, threshold} dBm (IO80211.framework 21H461 makes RSSI_MIN, RSSI_MAX, RSSI_THRESHOLD
        // of words 1-3). wifid reads it once, when it makes the Wi-Fi device, and auto-joins only networks above the
        // threshold: unanswered it is 0 and every network is "Below minimum RSSI threshold" (r3j, r3v, r4a).
        const uint32_t w[4] = {
            1u,
            static_cast<uint32_t>(-100),
            0u,
            static_cast<uint32_t>(-80),  // wifid's own bad-RSSI line (WiFiUsagePoorLinkSession badRssiThreshold)
        };
        return copy_out(rq, kernelBuf, w, sizeof w, written);
    }
    case kCurrentNetwork: {  // the access point the firmware joined, which need not be in the scan table
        const HeapBuf<swlan_bss> b;
        const HeapBuf<scan_result> res;
        if (!b.p || !res.p)
            return ENOMEM;
        if (switch_wlan_current_bss(b.p))
            return ENOENT;
        fill_result(*res.p, *b.p);
        return copy_out(rq, kernelBuf, res.p, sizeof *res.p, written);
    }
    case kPrivateMac: {
        private_mac_req pm = {};
        pm.version = 1;
        {
            const StateGuard guard;
            pm.auto_enable = gPrivateMacAutoEnable;
            pm.flags = gPrivateMacFlags;
            pm.timeout = gPrivateMacTimeout;
        }
        memcpy(pm.addr, st.mac, sizeof pm.addr);
        return copy_out(rq, kernelBuf, &pm, sizeof pm, written);
    }
    case kHwAddr: {
        hw_addr_req h = {};
        h.version = 1;
        memcpy(h.addr, st.perm_mac, sizeof h.addr);
        return copy_out(rq, kernelBuf, &h, sizeof h, written);
    }
    default:
        return EOPNOTSUPP;
    }
}

// SIOCGIFMEDIA: IO80211.framework lists wireless interfaces by the 802.11 media type, configd reads the link state
// from the status. The family's own answer is its medium dictionary's, which has no 802.11 media.
int answer_media(struct ifmediareq64 &m)
{
    swlan_status st;
    switch_wlan_status_get(&st);
    static const int media = IFM_IEEE80211 | IFM_AUTO;
    m.ifm_current = media;
    m.ifm_mask = 0;
    // NOLINTNEXTLINE(bugprone-signed-bitwise): IFM_* are int, as ifm_status is
    m.ifm_status = IFM_AVALID | (st.state == SWLAN_STA_UP ? IFM_ACTIVE : 0);
    m.ifm_active = media;
    if (m.ifmu_ulist && m.ifm_count > 0 && copyout(&media, m.ifmu_ulist, sizeof media))
        return EFAULT;
    m.ifm_count = 1;
    return 0;
}

}  // namespace

namespace swlan::net {

int apple80211(bool set, void *request)
{
    return answer(set, *static_cast<apple80211req *>(request));
}

int apple80211_iouc(bool set, int32_t type, int32_t *val, void *buf, uint32_t *len, uint32_t capacity)
{
    apple80211req rq = {};
    rq.req_type = type;
    rq.req_val = val ? *val : 0;
    rq.req_len = capacity;
    rq.req_data = reinterpret_cast<user_addr_t>(buf);
    uint32_t written = 0;
    const int err = answer(set, rq, true, &written);
    if (val)
        *val = rq.req_val;
    if (len)
        *len = written;
    return err;
}

int media(void *request)
{
    return answer_media(*static_cast<struct ifmediareq64 *>(request));
}

void scan_done()
{
    on_scan_done();
}

// The order wifid (21H461) needs, as an iPad's own driver gives it: the link up at the association, the join's
// completion after the key handshake. wifid finds the joined network for a link up (APPLE80211_IOC_CURRENT_NETWORK;
// none: "Link up event with no current network detected. Dropping."), ranks en0 for routes (SetInterfaceRank
// Default) and, for a secured network, holds the link up from its clients ("Hold off dispatching client link up
// event until 4 way completes"). The association's completion (ASSOC_DONE, then __WiFiManagerJoinDoneCallback)
// hands the held link up to them; one that completes first finds nothing held, and Settings never shows the network
// joined (r3j: completion, then the link up, held for good).
void associated()
{
    {
        const StateGuard guard;
        if (++gConnectionId == 0)
            gConnectionId = 1;
    }
    post_event(kEvSsidChanged, nullptr, 0);
    bssid_changed bssid = {};
    bssid.reason = kBssidChangeLinkUpJoin;
    post_event(kEvBssidChanged, &bssid, kJoinEventData ? sizeof bssid : 0);
    swlan_status st;
    switch_wlan_status_get(&st);
    {
        const StateGuard guard;
        memcpy(gDeauth.bssid, st.bssid, sizeof gDeauth.bssid);
        gDeauth.reason = 0;
    }
    post_link_event(true, 0);
}

void roamed()
{
    bssid_changed bssid = {};
    bssid.reason = kBssidChangeRoam;
    post_event(kEvBssidChanged, &bssid, kJoinEventData ? sizeof bssid : 0);
    swlan_status st;
    switch_wlan_status_get(&st);
    {
        const StateGuard guard;
        memcpy(gDeauth.bssid, st.bssid, sizeof gDeauth.bssid);
    }
}

void connect_done(int result)
{
    int assocResult = kAssocFailed;
    switch (result) {
    case SWLAN_RES_OK:
        assocResult = kAssocOk;
        break;
    case SWLAN_RES_BAD_KEY:
        assocResult = kAssocBadKey;
        break;
    case SWLAN_RES_TIMEOUT:
        assocResult = kAssocTimeout;
        break;
    default:
        assocResult = kAssocFailed;
        break;
    }
    bool keyed = false;
    {
        const StateGuard guard;
        gAssocResult = assocResult;
        keyed = gKeyed;
    }
    if (result == SWLAN_RES_OK) {
        set_link(true);  // en0 carries data from here: the keys are in
        if (keyed) {
            swlan_supplicant_info info = {};
            switch_wlan_supplicant_info(&info);
            supplicant_event sup;
            memset(&sup, 0, sizeof sup);
            sup.tsn_disabled_flags = info.tsn_disabled_flags;
            sup.m1_m2_us = info.m1_m2_us;
            sup.m2_m3_us = info.m2_m3_us;
            sup.m3_m4_us = info.m3_m4_us;
            sup.total_us = info.total_us;
            sup.joining_new_network = 1;
            post_event(kEvSupplicant, &sup, sizeof sup);
        }
    }
    join_report report = {};
    swlan_status st;
    switch_wlan_status_get(&st);
    memcpy(report.bss[0].bssid, st.bssid, sizeof st.bssid);
    report.bss[0].rssi = st.signal_dbm;
    report.result = static_cast<uint32_t>(assocResult);
    report.result_valid = 1;
    post_event(kEvAssocDone, &report, kJoinEventData ? sizeof report : 0);
    // A join that failed after the association (the key handshake): the link up wifid was given goes down again.
    if (result != SWLAN_RES_OK && load_state(gLinkAnnounced))
        post_link_event(false, 0);
}

void link_lost(int reason)
{
    {
        const StateGuard guard;
        gDeauth.reason = static_cast<uint32_t>(reason);
    }
    set_link(false);
    post_link_event(false, reason);
    purge();
}

void mac_changed(const uint8_t mac[6])
{
    if (!set_mac(mac))
        return;
    uint8_t addr[6];
    memcpy(addr, mac, sizeof addr);
    post_event(kEvMacAddressChanged, addr, sizeof addr);
}

}  // namespace swlan::net
