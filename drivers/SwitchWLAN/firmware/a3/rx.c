/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "rx.h"
#include "rx_status.h"
#include "clock.h"
#include "util.h"
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
#include "beacon.h"
#include "scheduler.h"
#include "diagnostic.h"
#else
#define SWITCH_A3_DIAG_COUNT(name) ((void)0)
#define SWITCH_A3_DIAG(statement)  ((void)0)
#endif
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
#include "security.h"
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
#include "awdl_fullmac.h"
#endif

struct switch_a3_packet {
    uint32_t private_words[2];
    uint8_t *data;
    uint16_t length, flags;
    uint32_t private_word;
    uint16_t next, link;
};

struct switch_a3_fetch {
    struct switch_a3_packet *original;
    uint16_t headroom;
    int16_t host_offset;
    void (*callback)(struct switch_a3_packet *, struct switch_a3_packet *, void *, int);
    void *context;
    void *next;
};

_Static_assert(offsetof(struct switch_a3_packet, data) == 8, "A3 packet data");
_Static_assert(offsetof(struct switch_a3_packet, next) == 20, "A3 packet chain");
_Static_assert(sizeof(struct switch_a3_fetch) == 20, "A3 fetch request");

extern struct switch_a3_packet *switch_a3_packet_get(void *osh, uint32_t length);
extern void switch_a3_packet_free(void *osh, struct switch_a3_packet *packet, int send);
extern void *switch_a3_malloc_zero(uint32_t length);
extern void switch_a3_free(void *allocation);
extern int switch_a3_packet_fetch(struct switch_a3_fetch *request);
extern void switch_a3_raw_sendup(void *wl, void *interface, struct switch_a3_packet *packet);
extern void switch_a3_tsf_receive(void *wlc, const void *status, uint32_t *high, uint32_t *low);

static struct {
    uint8_t enabled;
    uint8_t address[6];
    void *wlc;
    uint32_t generation, session, clock_epoch, config_generation, pending;
} switch_a3_rx_state;

struct switch_a3_rx_pending {
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    uint8_t is_sae;
#endif
    uint16_t prefix_bytes, body_bytes;
    void *wlc;
    uint32_t generation;
    const uint8_t *prefix;
    struct switch_a3_fetch fetch;
    struct switch_a3_raw_rx header;
};

#define switch_a3_read16      switch_a3_rd16
#define switch_a3_copy        switch_a3_memcpy
#define switch_a3_equal(a, b) (switch_a3_memcmp((a), (b), 6) == 0)

static void *switch_a3_pointer(const void *base, size_t offset)
{
    return *(void *const *)((const uint8_t *)base + offset);
}

static __attribute__((noinline, noclone)) int switch_a3_rx_timestamp(void *wlc, const void *status, uint64_t *tsf)
{
    if (switch_a3_clock_read(wlc, tsf))
        return 0;
    uint32_t low = (uint32_t)*tsf, high = (uint32_t)(*tsf >> 32);
    switch_a3_tsf_receive(wlc, status, &high, &low);
    *tsf = ((uint64_t)high << 32) | low;
    return 1;
}

int switch_a3_rx_configure(void *wlc, const uint8_t address[6], int enabled, uint32_t session, uint32_t clock_epoch,
                           uint32_t config_generation)
{
    if (enabled && (!wlc || !switch_a3_mac_valid(address) || !session || !clock_epoch || !config_generation))
        return -2;
    switch_a3_rx_state.enabled = 0;
    ++switch_a3_rx_state.generation;
    switch_a3_rx_state.wlc = wlc;
    if (enabled) {
        switch_a3_copy(switch_a3_rx_state.address, address, 6);
        switch_a3_rx_state.session = session;
        switch_a3_rx_state.clock_epoch = clock_epoch;
        switch_a3_rx_state.config_generation = config_generation;
        switch_a3_rx_state.enabled = 1;
    }
    return 0;
}

uint32_t switch_a3_rx_pending(void)
{
    return switch_a3_rx_state.pending;
}

static void switch_a3_rx_deliver(void *wlc, struct switch_a3_packet *packet)
{
    packet->flags |= 0x80u;
    switch_a3_raw_sendup(switch_a3_pointer(wlc, 8), 0, packet);
}

__attribute__((noinline, noclone)) int switch_a3_rx_event(void *wlc, const void *data, uint32_t length)
{
    if (!wlc || !data || !length || length > SWITCH_A3_RX_BUFFER_BYTES - SWITCH_A3_RX_BUS_HEADROOM)
        return -2;
    struct switch_a3_packet *packet =
        switch_a3_packet_get(switch_a3_pointer(wlc, 4), SWITCH_A3_RX_BUS_HEADROOM + length);
    if (!packet)
        return -27;
    packet->data += SWITCH_A3_RX_BUS_HEADROOM;
    packet->length = length;
    switch_a3_copy(packet->data, data, length);
    switch_a3_rx_deliver(wlc, packet);
    return 0;
}

#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
static __attribute__((noinline)) void switch_a3_rx_deliver_eth(void *wlc, const uint8_t *frame, uint32_t flen,
                                                               const struct switch_a3_raw_rx *hdr)
{
    struct switch_a3_awdl_msdu msdus[8];
    const uint32_t count = switch_a3_awdl_rx_decap(wlc, frame, flen, hdr->tsf, msdus, 8u);
    void *osh = switch_a3_pointer(wlc, 4);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t eth_bytes = 14u + msdus[i].len;
        const uint32_t total = SWITCH_A3_RX_BUS_HEADROOM + sizeof(struct switch_a3_raw_rx) + eth_bytes;
        if (total > SWITCH_A3_RX_BUFFER_BYTES)
            continue;
        struct switch_a3_packet *pkt = switch_a3_packet_get(osh, total);
        if (!pkt) {
            SWITCH_A3_DIAG_COUNT(RX_DROP);
            continue;
        }
        pkt->data += SWITCH_A3_RX_BUS_HEADROOM;
        pkt->length = (uint16_t)(sizeof(struct switch_a3_raw_rx) + eth_bytes);
        struct switch_a3_raw_rx out_hdr;
        switch_a3_copy(&out_hdr, hdr, sizeof out_hdr);
        out_hdr.flags = SWITCH_A3_RX_ETHERNET;
        out_hdr.frame_bytes = (uint16_t)eth_bytes;
        switch_a3_copy(pkt->data, &out_hdr, sizeof out_hdr);
        uint8_t *eth = pkt->data + sizeof out_hdr;
        switch_a3_copy(eth, msdus[i].dst, 6u);
        switch_a3_copy(eth + 6, msdus[i].src, 6u);
        switch_a3_wr_be16(eth + 12, msdus[i].ethertype);
        if (msdus[i].len)
            switch_a3_copy(eth + 14, msdus[i].payload, msdus[i].len);
        SWITCH_A3_DIAG_COUNT(RX_EXPORT);
        switch_a3_rx_deliver(wlc, pkt);
    }
}

static __attribute__((noinline)) int switch_a3_rx_awdl_intercept(void *wlc, const uint8_t *frame, uint32_t frame_bytes,
                                                                 const struct switch_a3_raw_rx *hdr)
{
    const uint32_t flen = frame_bytes > 4u ? frame_bytes - 4u : 0u;
    if (flen < 24u)
        return 0;
    if ((frame[0] & 0xfcu) == 0xd0u && switch_a3_awdl_rx_action(wlc, frame, flen, hdr->tsf, hdr->rssi, hdr->chanspec))
        return 1;
    if ((frame[0] & 0x0cu) == 8u) {
        if (switch_a3_awdl_active()) {
            switch_a3_rx_deliver_eth(wlc, frame, flen, hdr);
            return 1;
        }
        switch_a3_awdl_rx_data(wlc, frame, flen, hdr->tsf);
    }
    return 0;
}
#endif

static void switch_a3_rx_fetched(struct switch_a3_packet *packet, struct switch_a3_packet *original, void *context,
                                 int cancelled)
{
    struct switch_a3_rx_pending *pending = context;
    void *wlc = pending->wlc;
    --switch_a3_rx_state.pending;
    void *osh = switch_a3_pointer(wlc, 4);
    int valid = !cancelled && packet && original == pending->fetch.original && packet->length == pending->body_bytes;
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    if (pending->is_sae) {
        if (valid && switch_a3_sec_sae_active()) {
            packet->data -= pending->prefix_bytes;
            packet->length += pending->prefix_bytes;
            switch_a3_copy(packet->data, pending->prefix, pending->prefix_bytes);
            if (packet->length >= 34u)
                switch_a3_sec_rx_auth(wlc, packet->data, packet->length - 4u);
        }
        valid = 0;
    } else
#endif
    {
        valid = valid && switch_a3_rx_state.enabled && switch_a3_rx_state.wlc == wlc &&
                switch_a3_rx_state.generation == pending->generation;
        if (valid) {
            const uint16_t prepend = sizeof pending->header + pending->prefix_bytes;
            packet->data -= prepend;
            packet->length += prepend;
            switch_a3_copy(packet->data, &pending->header, sizeof pending->header);
            switch_a3_copy(packet->data + sizeof pending->header, pending->prefix, pending->prefix_bytes);
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
            if (switch_a3_rx_awdl_intercept(wlc, packet->data + sizeof pending->header, pending->header.frame_bytes,
                                            &pending->header))
                valid = 0;
#endif
            if (valid)
                SWITCH_A3_DIAG_COUNT(RX_EXPORT);
        } else {
            SWITCH_A3_DIAG(if (pending->generation == switch_a3_rx_state.generation)
                               SWITCH_A3_DIAG_INDEX(SWITCH_A3_DIAG_RX_FETCH_FAILED));
        }
    }
    if (original)
        switch_a3_packet_free(osh, original, 0);
    switch_a3_free(pending);
    if (valid)
        switch_a3_rx_deliver(wlc, packet);
    else if (packet)
        switch_a3_packet_free(osh, packet, 0);
}

static int switch_a3_rx_body_bytes(const struct switch_a3_packet *pkt, uint16_t *out)
{
    *out = 0;
    if (pkt->flags & 0x2000u) {
        if (*(const uint16_t *)((const uint8_t *)pkt + 84))
            return 0;
        *out = *(const uint16_t *)((const uint8_t *)pkt + 80);
    }
    return 1;
}

static __attribute__((noinline)) int switch_a3_rx_start_fetch(void *wlc, struct switch_a3_packet *original,
                                                              const uint8_t *frame, uint16_t prefix_bytes,
                                                              uint16_t body_bytes, uint16_t headroom,
                                                              const struct switch_a3_raw_rx *hdr)
{
    struct switch_a3_rx_pending *pending = switch_a3_malloc_zero(sizeof *pending);
    if (!pending)
        return 0;
    pending->fetch.original = original;
    pending->fetch.headroom = headroom;
    pending->fetch.callback = switch_a3_rx_fetched;
    pending->fetch.context = pending;
    pending->wlc = wlc;
    pending->prefix = frame;
    pending->prefix_bytes = prefix_bytes;
    pending->body_bytes = body_bytes;
    if (hdr) {
        switch_a3_copy(&pending->header, hdr, sizeof *hdr);
        pending->generation = switch_a3_rx_state.generation;
    }
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    else {
        pending->is_sae = 1u;
    }
#endif
    ++switch_a3_rx_state.pending;
    if (!switch_a3_packet_fetch(&pending->fetch))
        return 1;
    if (hdr)
        SWITCH_A3_DIAG_COUNT(RX_FETCH_FAILED);
    --switch_a3_rx_state.pending;
    switch_a3_free(pending);
    return 0;
}

#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
static
    __attribute__((noinline)) int switch_a3_rx_sae(void *wlc, struct switch_a3_packet *original, const uint8_t *status,
                                                   const uint8_t *frame, uint16_t prefix_bytes)
{
    if (prefix_bytes < 26u || switch_a3_read16(frame + 24) != 3u || !switch_a3_rx_phy_valid(wlc, status))
        return 0;
    uint16_t sae_body = 0;
    if (!switch_a3_rx_body_bytes(original, &sae_body))
        return 0;
    if (!sae_body) {
        if (prefix_bytes >= 34u && switch_a3_sec_rx_auth(wlc, frame, prefix_bytes - 4u)) {
            switch_a3_packet_free(switch_a3_pointer(wlc, 4), original, 0);
            return 1;
        }
        return 0;
    }
    const uint32_t hr = SWITCH_A3_RX_BUS_HEADROOM + prefix_bytes;
    return (uint32_t)prefix_bytes + sae_body >= 34u && hr + sae_body <= SWITCH_A3_RX_BUFFER_BYTES &&
           switch_a3_rx_start_fetch(wlc, original, frame, prefix_bytes, sae_body, (uint16_t)hr, 0);
}
#endif

int switch_a3_rx_consume(void *wlc, void *opaque_packet)
{
    static const uint8_t switch_bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
    struct switch_a3_packet *original = opaque_packet;
    if (!wlc || !original)
        return 0;
    const int rx_on = switch_a3_rx_state.enabled && wlc == switch_a3_rx_state.wlc;
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    const int sae_on = switch_a3_sec_sae_active();
#else
    const int sae_on = 0;
#endif
    if (!rx_on && !sae_on)
        return 0;
    const uint32_t status_bytes = *(const uint32_t *)((const uint8_t *)wlc + 0x5f0);
    const uint8_t *status = original->data;
    uint32_t skip = 0;
    int hdr_ok =
        !original->next && !original->link && status && status_bytes >= 32u && status_bytes <= original->length;
    if (hdr_ok) {
        skip = status_bytes + ((switch_a3_read16(status + 16) & 4u) ? 2u : 0u) + 6u;
        hdr_ok = skip + 24u <= original->length;
    }
    const uint8_t *frame = status + skip;
    const uint16_t prefix_bytes = (uint16_t)(original->length - skip);
    const uint16_t fc = hdr_ok ? switch_a3_read16(frame) : 0u;
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    if (sae_on && hdr_ok && (fc & 0x40fcu) == 0x00b0u && switch_a3_rx_sae(wlc, original, status, frame, prefix_bytes))
        return 1;
#endif
    if (!rx_on)
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_HOOK);
    if (!hdr_ok)
        return 0;
    /* Fast-reject infrastructure ToDS/FromDS/protected data and control frames before touching PHY status. */
    if ((fc & 0x4303u) || ((fc & 0xfcu) != 0xd0u && (fc & 0x0cu) != 8u && (fc & 0xffu) != 0x80u))
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_HEADER);
    if (!switch_a3_rx_phy_valid(wlc, status))
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_PHY);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
    static const uint8_t vendor[6] = {0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10};
    SWITCH_A3_DIAG(if ((fc & 0xffu) == 0xd0u) {
        SWITCH_A3_DIAG_COUNT(RX_ACTION);
        if (prefix_bytes >= 31 && switch_a3_equal(frame + 24, vendor)) {
            if (frame[30] == 0)
                SWITCH_A3_DIAG_COUNT(RX_PSF);
            else if (frame[30] == 3)
                SWITCH_A3_DIAG_COUNT(RX_MIF);
        }
    });
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
    if ((fc & 0xffu) == 0x80u) {
        uint64_t tsf;
        if (switch_a3_rx_timestamp(wlc, status, &tsf) &&
            switch_a3_beacon_observe(wlc, status, status_bytes, frame, prefix_bytes, tsf))
            switch_a3_scheduler_observed(wlc);
        return 0;
    }
#else
    if ((fc & 0xffu) == 0x80u)
        return 0;
#endif
    if (!switch_a3_equal(frame + 16, switch_bssid))
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_BSSID);
    if (!(frame[4] & 1u) && !switch_a3_equal(frame + 4, switch_a3_rx_state.address))
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_DEST);
    uint16_t body_bytes = 0;
    if (!switch_a3_rx_body_bytes(original, &body_bytes))
        return 0;
    const uint32_t frame_bytes = (uint32_t)prefix_bytes + body_bytes;
    const uint32_t headroom = SWITCH_A3_RX_BUS_HEADROOM + sizeof(struct switch_a3_raw_rx) + prefix_bytes;
    if (frame_bytes - 28u >
        SWITCH_A3_RX_BUFFER_BYTES - SWITCH_A3_RX_BUS_HEADROOM - sizeof(struct switch_a3_raw_rx) - 28u)
        return 0;
    struct switch_a3_raw_rx header;
    header.magic = SWITCH_A3_RX_MAGIC;
    header.version = SWITCH_A3_RX_VERSION;
    header.header_bytes = sizeof header;
    header.frame_bytes = frame_bytes;
    header.chanspec = switch_a3_read16(status + 22);
    header.rssi = (int8_t)status[28];
    header.flags = SWITCH_A3_RX_FCS_PRESENT;
    header.reserved = 0;
    header.session = switch_a3_rx_state.session;
    header.clock_epoch = switch_a3_rx_state.clock_epoch;
    header.config_generation = switch_a3_rx_state.config_generation;
    header.reserved2 = 0;
    if (!switch_a3_rx_timestamp(wlc, status, &header.tsf))
        return 0;
    SWITCH_A3_DIAG_COUNT(RX_MATCH);
    void *osh = switch_a3_pointer(wlc, 4);
    if (body_bytes) {
        SWITCH_A3_DIAG_COUNT(RX_SPLIT);
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
        if (switch_a3_rx_state.pending < 16 &&
            switch_a3_rx_start_fetch(wlc, original, frame, prefix_bytes, body_bytes, (uint16_t)headroom, &header))
            return 1;
#else
        if (switch_a3_rx_start_fetch(wlc, original, frame, prefix_bytes, body_bytes, (uint16_t)headroom, &header))
            return 1;
#endif
    } else {
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
        if (switch_a3_rx_awdl_intercept(wlc, frame, prefix_bytes, &header)) {
            switch_a3_packet_free(osh, original, 0);
            return 1;
        }
#endif
        struct switch_a3_packet *packet = switch_a3_packet_get(osh, headroom);
        if (packet) {
            packet->data += SWITCH_A3_RX_BUS_HEADROOM;
            packet->length = sizeof header + prefix_bytes;
            switch_a3_copy(packet->data, &header, sizeof header);
            switch_a3_copy(packet->data + sizeof header, frame, prefix_bytes);
            switch_a3_packet_free(osh, original, 0);
            SWITCH_A3_DIAG_COUNT(RX_EXPORT);
            switch_a3_rx_deliver(wlc, packet);
            return 1;
        }
    }
    SWITCH_A3_DIAG_COUNT(RX_DROP);
    switch_a3_packet_free(osh, original, 0);
    return 1;
}
