/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "awdl_fullmac_internal.h"

#define fm_rd16 switch_a3_rd16
#define fm_wr16 switch_a3_wr16

_Static_assert(offsetof(struct awdl_fm_parsed, target_tx_time) == offsetof(struct awdl_fm_parsed, phy_tx_time) + 4,
               "AWDL parsed tx times contiguous");
_Static_assert(offsetof(struct awdl_fm_parsed, parent) == offsetof(struct awdl_fm_parsed, root) + 6,
               "AWDL parsed root/parent contiguous");
_Static_assert(offsetof(struct awdl_fm_parsed, self_metric) == offsetof(struct awdl_fm_parsed, root_counter) + 12 &&
                   offsetof(struct awdl_fm_parsed, self_metric) == offsetof(struct awdl_fm_parsed, root_metric) + 4,
               "AWDL parsed election metrics contiguous");
_Static_assert(offsetof(struct awdl_fm_state, parent) == offsetof(struct awdl_fm_state, root) + 6,
               "AWDL state root/parent contiguous");

static const uint8_t awdl_af_oui[6] = {0x7fu, 0x00u, 0x17u, 0xf2u, 0x08u, 0x10u};

static __attribute__((noinline)) void fm_wr32(uint8_t *p, uint32_t v)
{
    switch_a3_wr32(p, v);
}

static uint8_t fm_crc8_byte(uint8_t crc, uint8_t b)
{
    crc ^= b;
    for (unsigned bit = 0; bit < 8u; ++bit)
        crc = (uint8_t)((crc & 0x80u) ? (((unsigned)crc << 1) ^ 0x07u) : ((unsigned)crc << 1));
    return crc;
}

static __attribute__((noinline)) uint8_t fm_crc8_str(uint8_t crc, const char *p)
{
    while (*p)
        crc = fm_crc8_byte(crc, (uint8_t)*p++);
    return crc;
}

static int fm_tlv1_matches_bloom(const uint8_t *v, uint32_t l)
{
    static const char prefixes[] = "\x08_airplay\0\x05_raop\0\x08_airdrop\0\x03ip6\x04"
                                   "arpa\0\x03ip4\x04"
                                   "arpa";
    static const uint8_t pref_off[5] = {0u, 10u, 17u, 27u, 37u};
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !(fm->flags & SWITCH_A3_AWDL_CFG_HAS_BLOOM) || l < 4u)
        return 0;
    const uint16_t nlen = fm_rd16(v);
    const uint8_t *name;
    uint32_t len;
    if (nlen >= 2u && 2u + (uint32_t)nlen == l) {
        name = v + 2u;
        len = (uint32_t)nlen - 1u;
    } else if (l >= 6u) {
        name = v + 4u;
        len = l - 5u;
    } else {
        return 0;
    }
    uint8_t crc = 0, last = 1u;
    for (uint32_t i = 0; i < len;) {
        if (name[i] == 0xc0u) {
            if (i + 1u >= len)
                return 0;
            const uint8_t code = name[i + 1u];
            i += 2u;
            if (!code || code > 0x0eu)
                return 0;
            unsigned q = 0, r = (unsigned)code - 1u;
            while (r >= 3u) {
                r -= 3u;
                ++q;
            }
            if (q != 3u)
                crc = fm_crc8_str(crc, prefixes + pref_off[q < 3u ? q : 3u + r]);
            if (q <= 3u && (r < 2u || q == 3u)) {
                if (r < 2u)
                    crc = fm_crc8_str(crc, r == 0u ? "\x04_tcp" : "\x04_udp");
                crc = fm_crc8_str(crc, "\x05local");
            }
            last = 1u;
        } else {
            last = name[i++];
            crc = fm_crc8_byte(crc, last);
        }
    }
    if (last != 0u)
        crc = fm_crc8_byte(crc, 0u);
    return (fm->service_bloom[crc >> 3] & (1u << (crc & 7u))) != 0u;
}

static void fm_parse_arpa(const uint8_t *v, uint32_t n, char out[32])
{
    uint32_t at = 1u, w = 0u;
    out[0] = 0;
    while (at < n && v[at] && v[at] < 0xc0u) {
        const uint32_t l = v[at++];
        if (at + l > n)
            break;
        if (w && w + 1u < 32u)
            out[w++] = '.';
        for (uint32_t i = 0; i < l && w + 1u < 32u; ++i) {
            const uint8_t ch = v[at + i];
            out[w++] = (char)(ch >= 0x20u && ch < 0x7fu ? ch : '?');
        }
        at += l;
    }
    out[w < 32u ? w : 31u] = 0;
}

static __attribute__((noinline)) uint8_t *fm_tlv(uint8_t *p, uint8_t type, uint16_t n)
{
    p[0] = type;
    fm_wr16(p + 1, n);
    return p + 3;
}

static __attribute__((noinline)) void fm_put_chanseq(uint8_t *dst, const struct awdl_fm_state *fm)
{
    static const uint8_t hdr[6] = {SWITCH_A3_AWDL_SLOTS - 1u, 3u, 0u, 3u, 0xffu, 0xffu};
    switch_a3_memcpy(dst, hdr, sizeof hdr);
    switch_a3_memcpy(dst + 6, fm->seq, sizeof fm->seq);
}

__attribute__((noinline)) uint16_t switch_a3_awdl_fm_build_af(uint8_t subtype, uint64_t now, uint8_t *buf, uint16_t cap)
{
    static const uint8_t ff6[6] = {0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu};
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return 0u;

    uint32_t mask = 0;
    uint16_t nz = 0;
    if (fm->flags & SWITCH_A3_AWDL_CFG_HAS_BLOOM) {
        for (unsigned i = 0; i < 32u; ++i)
            if (fm->service_bloom[i]) {
                mask |= 1u << i;
                ++nz;
            }
    }
    unsigned streams = fm->ht_streams ? fm->ht_streams : 1u;
    if (streams > 4u)
        streams = 4u;
    const uint16_t arpa_len = (subtype == 3u && (fm->flags & SWITCH_A3_AWDL_CFG_HAS_ARPA)) ? fm->arpa_len : 0u;
    /* Header(40) + TLV4(76) + TLV5(24) + TLV18(44) + TLV24(43) + TLV6(12+nz) + [TLV7(10+streams) + ARPA] + TLV12(18) +
     * TLV21(5). */
    const uint32_t base_len = 262u + nz + (subtype == 3u ? 10u + streams + arpa_len : 0u);
    if (base_len > cap)
        return 0u;
    uint16_t svc_fit = 0;
    if (subtype == 3u && fm->service_len) {
        while ((uint32_t)svc_fit + 3u <= fm->service_len) {
            const uint32_t tlv_len = 3u + fm_rd16(fm->service_tlvs + svc_fit + 1u);
            if ((uint32_t)svc_fit + tlv_len > fm->service_len || base_len + svc_fit + tlv_len > cap)
                break;
            svc_fit = (uint16_t)(svc_fit + tlv_len);
        }
    }
    const uint16_t total = (uint16_t)(base_len + svc_fit);
    if (!buf)
        return total;

    switch_a3_memzero(buf, base_len);
    const uint64_t eaw = switch_a3_awdl_fm_eaw_start(now);
    const uint32_t past_tu = ((uint32_t)(now - eaw) >> 10) & 63u;
    const uint16_t counter = (uint16_t)(AWDL_EAW_TU - past_tu);
    const uint16_t aw = switch_a3_awdl_fm_aw_seq(now);

    uint8_t *p = buf;
    p[0] = 0xd0u;
    switch_a3_memcpy(p + 4, ff6, 6u);
    switch_a3_memcpy(p + 10, fm->addr, 6u);
    switch_a3_memcpy(p + 16, awdl_fm_bssid, 6u);
    fm_wr16(p + 22, (uint16_t)((fm->mgmt_seq++ & 0xfffu) << 4));
    switch_a3_memcpy(p + 24, awdl_af_oui, sizeof awdl_af_oui);
    p[30] = subtype;
    fm_wr32(p + 32, (uint32_t)now);
    fm_wr32(p + 36, (uint32_t)eaw + (past_tu << 10));
    p += 40;

    p = fm_tlv(p, 4u, 73u);
    p[0] = fm->seq[switch_a3_awdl_fm_slot_of(aw)].number;
    fm_wr16(p + 1, counter);
    p[3] = switch_a3_awdl_fm_master_channel();
    p[5] = p[11] = p[13] = AWDL_AW_TU;
    fm_wr16(p + 7, fm->role == 2u ? 440u : 110u);
    p[10] = 0x18u;
    fm_wr16(p + 15, (uint16_t)(past_tu < AWDL_AW_TU ? AWDL_AW_TU - past_tu : 0u));
    fm_wr32(p + 17, 0x03030303u);
    switch_a3_memcpy(p + 21, fm->root, 6u);
    p[27] = 4u;
    fm_wr16(p + 29, aw);
    fm_put_chanseq(p + 33, fm);
    p += 73;

    p = fm_tlv(p, 5u, 21u);
    p[3] = (uint8_t)fm->hops;
    switch_a3_memcpy(p + 5, fm->root, 6u);
    fm_wr32(p + 11, fm->root_metric);
    fm_wr32(p + 15, fm->self_metric);
    p += 21;

    p = fm_tlv(p, 18u, 41u);
    fm_put_chanseq(p, fm);
    p += 41;

    p = fm_tlv(p, 24u, 40u);
    switch_a3_memcpy(p, fm->root, 12u);
    fm_wr32(p + 12, fm->root_counter);
    fm_wr32(p + 16, fm->hops);
    fm_wr32(p + 20, fm->root_metric);
    fm_wr32(p + 24, fm->self_metric);
    fm_wr32(p + 36, fm->self_counter);
    p += 40;

    p = fm_tlv(p, 6u, (uint16_t)(9u + nz));
    fm_wr16(p + 3, fm->sui);
    fm_wr32(p + 5, mask);
    p += 9;
    for (unsigned i = 0; nz && i < 32u; ++i)
        if (fm->service_bloom[i])
            *p++ = fm->service_bloom[i];

    if (subtype == 3u) {
        /* 20 MHz HT capabilities (0x11ac): SGI20 on, 40 MHz width and SGI40 off since excursions run 20 MHz. */
        static const uint8_t ht_hdr[5] = {0u, 0u, 0xacu, 0x11u, 0x1bu};
        p = fm_tlv(p, 7u, (uint16_t)(7u + streams));
        switch_a3_memcpy(p, ht_hdr, sizeof ht_hdr);
        switch_a3_memcpy(p + 5, ff6, streams);
        p += 7u + streams;
        if (arpa_len) {
            switch_a3_memcpy(p, fm->arpa_tlv, arpa_len);
            p += arpa_len;
        }
    }

    p = fm_tlv(p, 12u, 15u);
    fm_wr16(p, 0x8f24u);
    p[2] = fm->country[0];
    p[3] = fm->country[1];
    fm_wr16(p + 5, switch_a3_awdl_fm_social_map());
    switch_a3_memcpy(p + 7, fm->addr, 6u);
    p += 15;

    p = fm_tlv(p, 21u, 2u);
    p[0] = fm->awdl_version;
    p[1] = fm->device_class;
    p += 2;

    if (svc_fit)
        switch_a3_memcpy(p, fm->service_tlvs, svc_fit);
    return total;
}

static int fm_parse_chanseq(const uint8_t *p, uint32_t n, struct awdl_fm_parsed *a)
{
    if (n < 6u)
        return 0;
    const uint32_t count = (uint32_t)p[0] + 1u;
    const uint8_t enc = p[1];
    const uint32_t width = enc == 0u ? 1u : 2u;
    if (enc != 0u && enc != 1u && enc != 3u)
        return 0;
    if (6u + count * width > n)
        return 0;
    const uint8_t take = (uint8_t)(count > SWITCH_A3_AWDL_SLOTS ? SWITCH_A3_AWDL_SLOTS : count);
    for (uint8_t i = 0; i < take; ++i) {
        const uint8_t *e = p + 6u + (uint32_t)i * width;
        if (enc == 0u) {
            a->seq[i] = e[0];
        } else if (enc == 1u) {
            int primary = e[1];
            if ((e[0] & 0x0cu) == 0x0cu) {
                if ((e[0] & 3u) == 1u)
                    primary -= 2;
                else if ((e[0] & 3u) == 2u)
                    primary += 2;
            }
            a->seq[i] = primary > 0 && primary <= 255 ? (uint8_t)primary : 0u;
        } else {
            const struct switch_a3_awdl_chan c = {e[0], e[1]};
            a->seq[i] = switch_a3_awdl_fm_chan_primary(c);
        }
    }
    a->seq_count = take;
    return 1;
}

static uint32_t fm_fnv1a_bytes(uint32_t h, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

__attribute__((noinline)) int switch_a3_awdl_fm_parse_af(const uint8_t *f, uint32_t len, struct awdl_fm_parsed *a)
{
    if (len < 40u || (f[0] & 0xfcu) != 0xd0u || switch_a3_memcmp(f + 16, awdl_fm_bssid, 6) != 0 ||
        switch_a3_memcmp(f + 24, awdl_af_oui, 5) != 0)
        return -1;
    switch_a3_memzero(a, sizeof *a);
    a->svc_hash = 2166136261u;
    switch_a3_memcpy(a->src, f + 10, 6);
    a->subtype = f[30];
    switch_a3_memcpy(&a->phy_tx_time, f + 32, 8);

    for (uint32_t at = 40u; at + 3u <= len;) {
        const uint8_t type = f[at];
        const uint32_t l = fm_rd16(f + at + 1);
        if (l > len - at - 3u)
            return -1;
        const uint8_t *v = f + at + 3;
        if (type == 1u || type == 2u) {
            a->has_service = 1u;
            a->svc_hash = fm_fnv1a_bytes(a->svc_hash, f + at, 3u + l);
            if (type == 1u) {
                a->has_tlv1 = 1u;
                if (!a->has_service_match && fm_tlv1_matches_bloom(v, l))
                    a->has_service_match = 1u;
            } else {
                a->has_tlv2 = 1u;
            }
        } else if (type == 4u && l >= 33u) {
            a->has_sync = 1u;
            a->tx_counter = fm_rd16(v + 1);
            a->master_channel = v[3];
            a->aw_seq = fm_rd16(v + 29);
            if (l > 39u) {
                a->has_seq = 1u;
                if (!a->seq_count)
                    (void)fm_parse_chanseq(v + 33, l - 33u, a);
            }
        } else if (type == 5u && l >= 19u && !a->has_v2) {
            switch_a3_memcpy(a->root, v + 5, 6);
            switch_a3_memcpy(a->parent, a->src, 6);
            a->hops = v[3];
            switch_a3_memcpy(&a->root_metric, v + 11, 8);
            a->has_v2 = 1u;
        } else if (type == 6u && l >= 5u) {
            a->has_sui = 1u;
            a->sui = fm_rd16(v + 3);
        } else if (type == 24u && l >= 40u) {
            switch_a3_memcpy(a->root, v, 12);
            switch_a3_memcpy(&a->root_counter, v + 12, 16);
            a->has_v2 = 2u;
        } else if (type == 18u && l >= 6u) {
            a->has_seq = 1u;
            (void)fm_parse_chanseq(v, l, a);
        } else if (type == 12u && l >= 2u) {
            a->has_dps = 1u;
        } else if (type == 16u && l >= 2u) {
            fm_parse_arpa(v, l, a->hostname);
        } else if (type == 21u && l >= 2u) {
            a->has_version = 1u;
            a->awdl_version = v[0];
            a->device_class = v[1];
        }
        at += 3u + l;
    }
    return 0;
}

static int fm_msdu_at(const uint8_t *p, uint32_t n, const uint8_t *dst, const uint8_t *src,
                      struct switch_a3_awdl_msdu *m, uint16_t *seq)
{
    static const uint8_t rfc1042[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
    static const uint8_t llc[10] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00, 0x03, 0x04};
    if (n >= 24u && !switch_a3_memcmp(p, rfc1042, sizeof rfc1042)) {
        const uint32_t inner = switch_a3_rd_be16(p + 6);
        if (inner < 16u || inner > n - 8u)
            return 0;
        p += 8u;
        n = inner;
    }
    if (n < 16u || switch_a3_memcmp(p, llc, sizeof llc) != 0)
        return 0;
    m->dst = dst;
    m->src = src;
    m->ethertype = switch_a3_rd_be16(p + 14);
    m->payload = p + 16;
    m->len = (uint16_t)(n - 16u);
    if (seq)
        *seq = switch_a3_rd16(p + 10);
    return 1;
}

__attribute__((noinline)) uint32_t switch_a3_awdl_fm_parse_data(const uint8_t *f, uint32_t len,
                                                                struct switch_a3_awdl_msdu *out, uint32_t max,
                                                                uint16_t *seq, int *retry)
{
    if (!f || len < 24u || (f[0] & 0x0cu) != 0x08u || (f[1] & 0x03u) ||
        switch_a3_memcmp(f + 16, awdl_fm_bssid, 6) != 0 || !out || !max)
        return 0u;
    if ((f[0] & 0x40u) == 0x40u)
        return 0u;
    uint32_t at = 24u;
    int amsdu = 0;
    if (f[0] & 0x80u) {
        if (at + 2u > len)
            return 0u;
        amsdu = (f[at] & 0x80u) != 0;
        at += 2u;
        if (f[1] & 0x80u)
            at += 4u;
    }
    if (at > len)
        return 0u;
    if (retry)
        *retry = (f[1] & 0x08u) != 0;
    if (!amsdu)
        return (uint32_t)fm_msdu_at(f + at, len - at, f + 4, f + 10, out, seq);
    uint32_t n = 0u;
    while (at + 14u <= len && n < max) {
        const uint32_t l = switch_a3_rd_be16(f + at + 12);
        if (l > len - at - 14u)
            return 0u;
        if (!fm_msdu_at(f + at + 14, l, f + at, f + at + 6, &out[n], n ? NULL : seq))
            return 0u;
        ++n;
        const uint32_t sub = 14u + l;
        at += sub;
        const uint32_t pad = (4u - (sub & 3u)) & 3u;
        if (pad <= len - at)
            at += pad;
        else
            break;
    }
    return n;
}
