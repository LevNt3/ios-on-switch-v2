/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "beacon.h"
#include "rx_status.h"
#include "channel.h"
#include "util.h"
#include <stddef.h>

extern void *switch_a3_malloc_zero(uint32_t length);

struct switch_a3_beacon_state {
    uint8_t dtim_period, dtim_count, multicast;
    uint16_t interval;
    void *wlc, *bsscfg, *information;
    uint64_t next_tbtt;
    struct switch_a3_beacon_anchor anchor;
};

static struct switch_a3_beacon_state *switch_a3_beacon;

static void *switch_a3_beacon_pointer(const void *base, size_t offset)
{
    return *(void *const *)((const uint8_t *)base + offset);
}

static __attribute__((noinline)) uint32_t switch_a3_beacon_phase(uint64_t elapsed, uint32_t period)
{
    uint32_t remainder = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        remainder = (remainder << 1) | (uint32_t)(elapsed >> 63);
        elapsed <<= 1;
        if (remainder >= period)
            remainder -= period;
    }
    return remainder;
}

void switch_a3_beacon_reset(void *wlc)
{
    struct switch_a3_beacon_state *const s = switch_a3_beacon;
    if (s && (!wlc || s->wlc == wlc))
        s->wlc = NULL;
}

static void *switch_a3_beacon_station(void *wlc)
{
    if (!wlc || !*((const uint8_t *)wlc + 25))
        return NULL;
    void *bsscfg = switch_a3_station_bsscfg(wlc);
    return bsscfg && *((const uint8_t *)bsscfg + 8) ? bsscfg : NULL;
}

__attribute__((noinline)) int switch_a3_beacon_observe(void *wlc, const void *status, uint32_t status_bytes,
                                                       const uint8_t *frame, uint32_t frame_bytes,
                                                       uint64_t received_tsf)
{
    void *bsscfg = switch_a3_beacon_station(wlc);
    if (!bsscfg || !status || status_bytes < 32 || !frame || frame_bytes < 42 || !received_tsf)
        return 0;
    const uint8_t *bssid = (const uint8_t *)bsscfg + 216;
    if ((switch_a3_rd16(frame) & 0x47ffu) != 0x80u || (frame[22] & 15u) || switch_a3_memcmp(frame + 10, bssid, 6) ||
        switch_a3_memcmp(frame + 16, bssid, 6))
        return 0;
    if (!switch_a3_rx_phy_valid(wlc, status))
        return 0;
    const uint16_t chanspec = *(const uint16_t *)((const uint8_t *)wlc + 0x466);
    const uint16_t received_channel = switch_a3_rd16((const uint8_t *)status + 22);
    const uint16_t primary = switch_a3_channel_control(chanspec);
    if (!chanspec || !received_channel || !primary || primary == UINT16_MAX ||
        switch_a3_channel_control(received_channel) != primary)
        return 0;
    void *information = switch_a3_beacon_pointer(bsscfg, 0x110);
    const uint16_t interval = switch_a3_rd16(frame + 32);
    if (!information || !interval || interval != *(const uint16_t *)((const uint8_t *)information + 0x2e))
        return 0;
    const uint8_t *tim = NULL;
    for (uint32_t offset = 36; offset + 2 <= frame_bytes;) {
        const uint32_t length = frame[offset + 1];
        if (length > frame_bytes - offset - 2)
            return 0;
        if (frame[offset] == 5) {
            if (length < 4 || length > 254)
                return 0;
            tim = frame + offset + 2;
            if (!tim[1] || tim[0] >= tim[1] || (uint32_t)(tim[2] & 0xfeu) + length - 3 > 251)
                return 0;
            break;
        }
        offset += length + 2;
    }
    if (!tim || tim[1] != *((const uint8_t *)information + 0x60))
        return 0;
    uint64_t timestamp;
    switch_a3_memcpy(&timestamp, frame + 24, sizeof timestamp);
    struct switch_a3_beacon_state *s = switch_a3_beacon;
    if (s && s->wlc == wlc && s->bsscfg == bsscfg && !switch_a3_memcmp(s->anchor.bssid, bssid, 6) &&
        received_tsf >= s->anchor.radio_tsf && timestamp <= s->anchor.ap_tsf)
        return 0;
    const uint32_t interval_us = (uint32_t)interval * 1024u;
    const uint32_t remaining = interval_us - switch_a3_beacon_phase(timestamp, interval_us);
    if (received_tsf > UINT64_MAX - remaining)
        return 0;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return 0;
        switch_a3_beacon = s;
    }
    s->wlc = wlc;
    s->bsscfg = bsscfg;
    s->information = information;
    s->anchor.radio_tsf = received_tsf;
    s->next_tbtt = received_tsf + remaining;
    s->anchor.ap_tsf = timestamp;
    s->anchor.chanspec = chanspec;
    s->interval = interval;
    s->dtim_count = tim[0];
    s->dtim_period = tim[1];
    s->multicast = tim[2] & 1u;
    switch_a3_memcpy(s->anchor.bssid, bssid, 6);
    return 1;
}

static void *switch_a3_beacon_current(void *wlc)
{
    const struct switch_a3_beacon_state *const s = switch_a3_beacon;
    void *current = switch_a3_beacon_station(wlc);
    if (!s || !current || s->wlc != wlc || s->bsscfg != current ||
        s->anchor.chanspec != *(const uint16_t *)((const uint8_t *)wlc + 0x466) ||
        switch_a3_memcmp(s->anchor.bssid, (const uint8_t *)current + 216, 6) ||
        s->information != switch_a3_beacon_pointer(current, 0x110))
        return NULL;
    return current;
}

#if DEVELOPMENT || DEBUG
const struct switch_a3_beacon_anchor *switch_a3_beacon_anchor(void *wlc)
{
    return switch_a3_beacon_current(wlc) ? &switch_a3_beacon->anchor : NULL;
}
#endif

int switch_a3_beacon_bound(void *wlc, uint16_t home_chanspec, uint64_t now, void **bsscfg, uint64_t *return_before_tsf)
{
    if (!bsscfg || !return_before_tsf)
        return -2;
    *bsscfg = NULL;
    *return_before_tsf = 0;
    void *current = switch_a3_beacon_current(wlc);
    const struct switch_a3_beacon_state *const s = switch_a3_beacon;
    if (!current || switch_a3_channel_control(home_chanspec) != switch_a3_channel_control(s->anchor.chanspec))
        return -25;
    const uint8_t *information = s->information;
    const uint32_t interval_us = (uint32_t)s->interval * 1024u;
    if (!interval_us || s->interval != *(const uint16_t *)(information + 0x2e) || s->dtim_period != information[0x60] ||
        now < s->anchor.radio_tsf)
        return -16;
    if (!s->dtim_count && s->multicast && now - s->anchor.radio_tsf < 16384u)
        return -11;
    /* Scale staleness with dtim_period because PM 2 + bcn_li_dtim=1 only wakes on DTIM beacons. */
    uint32_t max_beacons = s->dtim_period > 1u ? (uint32_t)s->dtim_period * 4u : 4u;
    if (max_beacons > 16u)
        max_beacons = 16u;
    if (now - s->anchor.radio_tsf >= (uint64_t)max_beacons * (uint64_t)interval_us)
        return -16;
    uint64_t next_tbtt = s->next_tbtt;
    while (next_tbtt <= now) {
        if (next_tbtt > UINT64_MAX - interval_us)
            return -16;
        next_tbtt += interval_us;
    }
    *bsscfg = current;
    *return_before_tsf = next_tbtt;
    return 0;
}
