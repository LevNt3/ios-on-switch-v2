/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "supplicant.h"
#include "crypto_rom.h"
#include <stdint.h>

extern void switch_a3_test_aes_wrap(const uint8_t kek[16], const uint8_t *plain, uint32_t plain_len, uint8_t *cipher);

uint32_t switch_control_test_results[8];
uint32_t switch_control_test_done;

static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

static void zero_bytes(uint8_t *dst, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        dst[i] = 0;
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void ap_mic(uint8_t akm, const uint8_t kck[16], uint8_t *eapol, size_t len)
{
    zero_bytes(eapol + 81, 16);
    if (akm == SWITCH_A3_AKM_PSK) {
        uint8_t mac[20];
        switch_a3_rom_hmac_sha1(eapol, (int)len, kck, 16, mac);
        copy_bytes(eapol + 81, mac, 16);
    } else {
        switch_a3_rom_aes_cmac(eapol, (uint32_t)len, kck, 16, eapol + 81);
    }
}

static void ap_derive_ptk(uint8_t akm, const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                          const uint8_t anonce[32], const uint8_t snonce[32], uint8_t ptk[48])
{
    static const char label[] = "Pairwise key expansion";
    uint8_t data[76];
    int aa_first = 0;
    for (size_t i = 0; i < 6; ++i) {
        if (aa[i] != spa[i]) {
            aa_first = aa[i] < spa[i];
            break;
        }
    }
    int an_first = 0;
    for (size_t i = 0; i < 32; ++i) {
        if (anonce[i] != snonce[i]) {
            an_first = anonce[i] < snonce[i];
            break;
        }
    }
    copy_bytes(data, aa_first ? aa : spa, 6);
    copy_bytes(data + 6, aa_first ? spa : aa, 6);
    copy_bytes(data + 12, an_first ? anonce : snonce, 32);
    copy_bytes(data + 44, an_first ? snonce : anonce, 32);
    if (akm == SWITCH_A3_AKM_PSK) {
        uint8_t msg[sizeof label + sizeof data + 1], scratch[60];
        copy_bytes(msg, (const uint8_t *)label, sizeof label - 1);
        msg[sizeof label - 1] = 0;
        copy_bytes(msg + sizeof label, data, sizeof data);
        for (uint8_t i = 0; i < 3; ++i) {
            msg[sizeof label + sizeof data] = i;
            switch_a3_rom_hmac_sha1(msg, (int)sizeof msg, pmk, 32, scratch + (size_t)i * 20u);
        }
        copy_bytes(ptk, scratch, 48);
    } else {
        uint8_t scratch[64];
        switch_a3_rom_kdf_sha256(pmk, 32, (const uint8_t *)label, (int)(sizeof label - 1), data, sizeof data, scratch,
                                 48);
        copy_bytes(ptk, scratch, 48);
    }
}

static size_t build_ap_frame(uint8_t akm, uint16_t info, uint8_t replay_lo, const uint8_t *nonce, const uint8_t *rsc,
                             const uint8_t *kdes, size_t kdes_len, const uint8_t *kck, const uint8_t *kek,
                             uint8_t out[SWITCH_A3_SUP_MAX_FRAME])
{
    zero_bytes(out, SWITCH_A3_SUP_MAX_FRAME);
    out[0] = 2;
    out[1] = 3;
    out[4] = 2;
    put_be16(out + 5, info);
    out[16] = replay_lo;
    if (nonce)
        copy_bytes(out + 17, nonce, 32);
    if (rsc)
        copy_bytes(out + 65, rsc, 6);
    size_t data_len = 0;
    if (kdes && kdes_len) {
        uint8_t padded[280];
        size_t plen = kdes_len;
        copy_bytes(padded, kdes, plen);
        if (plen & 7u) {
            padded[plen++] = 0xddu;
            while (plen & 7u)
                padded[plen++] = 0;
        }
        switch_a3_test_aes_wrap(kek, padded, (uint32_t)plen, out + 99);
        data_len = plen + 8u;
    }
    put_be16(out + 97, (uint16_t)data_len);
    const size_t total = 99u + data_len;
    put_be16(out + 2, (uint16_t)(total - 4u));
    if (kck)
        ap_mic(akm, kck, out, total);
    return total;
}

static int run_4way_and_group(uint8_t akm, uint16_t ver, uint8_t mfp, int include_igtk, int include_td)
{
    static const uint8_t pmk[32] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
    };
    static const uint8_t spa[6] = {0x02, 0x01, 0x02, 0x03, 0x04, 0x05};
    static const uint8_t aa[6] = {0x06, 0x10, 0x20, 0x30, 0x40, 0x50};
    static const uint8_t anonce[32] = {
        0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
        0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
    };
    static const uint8_t m2_ies[25] = {
        48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0, 0xf4, 1, 0x20,
    };
    static const uint8_t gtk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static const uint8_t gtk2[16] = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    static const uint8_t igtk[16] = {0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
                                     0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f, 0xa0};
    static const uint8_t rsc[6] = {1, 0, 0, 0, 0, 0};

    uint32_t rng = 0xabcdef01u;
    struct switch_a3_sup_ctx sup;
    struct switch_a3_sup_step step;
    if (switch_a3_sup_init(&sup, akm, mfp, pmk, spa, m2_ies, sizeof m2_ies, &rng))
        return 0;

    uint8_t msg[SWITCH_A3_SUP_MAX_FRAME];
    size_t len = build_ap_frame(akm, (uint16_t)(ver | (1u << 3) | (1u << 7)), 1, anonce, 0, 0, 0, 0, 0, msg);
    if (switch_a3_sup_rx(&sup, aa, msg, len, 1000, &step) != 0 || !step.reply_len || !step.exempt_security)
        return 0;

    uint8_t ptk[48];
    ap_derive_ptk(akm, pmk, aa, spa, anonce, step.reply + 17, ptk);
    if (!switch_a3_ct_equal(step.reply + 99, m2_ies, sizeof m2_ies))
        return 0;

    uint8_t kdes[80];
    size_t klen = 0;
    kdes[klen++] = 0xddu;
    kdes[klen++] = 22;
    kdes[klen++] = 0x00;
    kdes[klen++] = 0x0f;
    kdes[klen++] = 0xac;
    kdes[klen++] = 1;
    kdes[klen++] = 2;
    kdes[klen++] = 0;
    copy_bytes(kdes + klen, gtk, 16);
    klen += 16;
    if (include_igtk) {
        kdes[klen++] = 0xddu;
        kdes[klen++] = 28;
        kdes[klen++] = 0x00;
        kdes[klen++] = 0x0f;
        kdes[klen++] = 0xac;
        kdes[klen++] = 9;
        kdes[klen++] = 4;
        kdes[klen++] = 0;
        kdes[klen++] = 1;
        kdes[klen++] = 2;
        kdes[klen++] = 3;
        kdes[klen++] = 4;
        kdes[klen++] = 5;
        kdes[klen++] = 6;
        copy_bytes(kdes + klen, igtk, 16);
        klen += 16;
    }
    if (include_td) {
        kdes[klen++] = 0xddu;
        kdes[klen++] = 5;
        kdes[klen++] = 0x50;
        kdes[klen++] = 0x6f;
        kdes[klen++] = 0x9a;
        kdes[klen++] = 0x14;
        kdes[klen++] = 0x01;
    }

    const uint16_t m3_info = (uint16_t)(ver | (1u << 3) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 12));
    len = build_ap_frame(akm, m3_info, 2, anonce, rsc, kdes, klen, ptk, ptk + 16, msg);
    if (switch_a3_sup_rx(&sup, aa, msg, len, 2500, &step) != 0)
        return 0;
    if (!step.completed || !step.has_ptk || !step.has_gtk || !step.exempt_security)
        return 0;
    if (!switch_a3_ct_equal(step.tk, ptk + 32, 16) || !switch_a3_ct_equal(step.gtk.key, gtk, 16) ||
        step.gtk.index != 2u)
        return 0;
    if (include_igtk && (!step.has_igtk || step.igtk.key_id != 4u || !switch_a3_ct_equal(step.igtk.key, igtk, 16)))
        return 0;
    if (include_td && (!step.has_td || step.tsn_disabled_flags != 0x01u))
        return 0;

    /* Replay of M3 must fail. */
    if (switch_a3_sup_rx(&sup, aa, msg, len, 3000, &step) == 0)
        return 0;

    /* Corrupted MIC on Group M1 must fail. */
    klen = 0;
    kdes[klen++] = 0xddu;
    kdes[klen++] = 22;
    kdes[klen++] = 0x00;
    kdes[klen++] = 0x0f;
    kdes[klen++] = 0xac;
    kdes[klen++] = 1;
    kdes[klen++] = 1;
    kdes[klen++] = 0;
    copy_bytes(kdes + klen, gtk2, 16);
    klen += 16;
    const uint16_t g1_info = (uint16_t)(ver | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 12));
    len = build_ap_frame(akm, g1_info, 3, 0, rsc, kdes, klen, ptk, ptk + 16, msg);
    msg[81] ^= 0x80u;
    if (switch_a3_sup_rx(&sup, aa, msg, len, 3500, &step) == 0)
        return 0;
    msg[81] ^= 0x80u;
    if (switch_a3_sup_rx(&sup, aa, msg, len, 4000, &step) != 0 || !step.has_gtk || step.gtk.index != 1u ||
        !switch_a3_ct_equal(step.gtk.key, gtk2, 16) || step.exempt_security)
        return 0;

    return 1;
}

static int test_large_m3_and_trailing_padding(void)
{
    static const uint8_t pmk[32] = {
        0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f,
    };
    static const uint8_t spa[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    static const uint8_t aa[6] = {0x06, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t anonce[32] = {0x55};
    static const uint8_t m2_ie[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2};
    static const uint8_t gtk[16] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    static const uint8_t rsc[6] = {2, 0, 0, 0, 0, 0};

    uint32_t rng = 0x12345678u;
    struct switch_a3_sup_ctx sup;
    struct switch_a3_sup_step step;
    if (switch_a3_sup_init(&sup, SWITCH_A3_AKM_PSK, 0, pmk, spa, m2_ie, sizeof m2_ie, &rng))
        return 0;
    uint8_t msg[SWITCH_A3_SUP_MAX_FRAME];
    size_t len =
        build_ap_frame(SWITCH_A3_AKM_PSK, (uint16_t)(2u | (1u << 3) | (1u << 7)), 1, anonce, 0, 0, 0, 0, 0, msg);
    if (switch_a3_sup_rx(&sup, aa, msg, len, 1000, &step) != 0)
        return 0;
    uint8_t ptk[48];
    ap_derive_ptk(SWITCH_A3_AKM_PSK, pmk, aa, spa, anonce, step.reply + 17, ptk);

    uint8_t kdes[192];
    zero_bytes(kdes, sizeof kdes);
    size_t klen = 0;
    kdes[klen++] = 48u;
    kdes[klen++] = 150u;
    klen += 150u;
    kdes[klen++] = 0xddu;
    kdes[klen++] = 22u;
    kdes[klen++] = 0x00u;
    kdes[klen++] = 0x0fu;
    kdes[klen++] = 0xacu;
    kdes[klen++] = 1u;
    kdes[klen++] = 1u;
    kdes[klen++] = 0u;
    copy_bytes(kdes + klen, gtk, 16);
    klen += 16u;
    /* Non-standard trailing bytes after GTK KDE (not 0xdd 0x00) must not discard the GTK. */
    kdes[klen++] = 0x00u;
    kdes[klen++] = 0x40u;
    klen = 184u;

    const uint16_t m3_info = (uint16_t)(2u | (1u << 3) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 12));
    len = build_ap_frame(SWITCH_A3_AKM_PSK, m3_info, 2, anonce, rsc, kdes, klen, ptk, ptk + 16, msg);
    if (len <= 256u)
        return 0;
    if (switch_a3_sup_rx(&sup, aa, msg, len, 2000, &step) != 0)
        return 0;
    return step.completed && step.has_ptk && step.has_gtk && switch_a3_ct_equal(step.gtk.key, gtk, 16);
}

void switch_control_test_run(void)
{
    static const uint8_t expect_pmk[32] = {
        0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef, 0x9e, 0xbb, 0x4b, 0x90, 0xb3, 0x8a, 0x5f, 0x90,
        0x2e, 0x83, 0xfe, 0x1b, 0x13, 0x5a, 0x70, 0xe2, 0x3a, 0xed, 0x76, 0x2e, 0x97, 0x10, 0xa1, 0x2e,
    };
    struct switch_a3_rom_passhash pb;
    zero_bytes((uint8_t *)&pb, sizeof pb);
    pb.count = 1;
    pb.password = (const uint8_t *)"password";
    pb.passlen = 8;
    pb.ssid = (const uint8_t *)"IEEE";
    pb.ssidlen = 4;
    uint32_t steps = 0;
    int ph_rc;
    while ((ph_rc = switch_a3_rom_do_passhash(&pb, 256)) > 0)
        ++steps;
    if (steps != 31u || ph_rc != 0 || switch_a3_rom_do_passhash(&pb, 1) != -1 ||
        !switch_a3_ct_equal(pb.output, expect_pmk, 32))
        switch_control_test_results[0] = __LINE__;

    zero_bytes((uint8_t *)&pb, sizeof pb);
    pb.count = 1;
    pb.password = (const uint8_t *)"password";
    pb.passlen = 8;
    pb.ssid = (const uint8_t *)"IEEE";
    pb.ssidlen = 4;
    if (switch_a3_rom_do_passhash(&pb, 8192) != 1 || pb.count != 2 || pb.iters != 0 ||
        switch_a3_rom_do_passhash(&pb, 4096) != 0 || !switch_a3_ct_equal(pb.output, expect_pmk, 32))
        switch_control_test_results[0] = __LINE__;

    /* Short (<8 B) and 64-byte non-NUL passphrases work when populating struct switch_a3_rom_passhash directly. */
    static const uint8_t short_pass[3] = {'a', 'b', 'c'};
    static const uint8_t long_pass[64] = {
        '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f', '0', '1', '2', '3', '4', '5',
        '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b',
        'c', 'd', 'e', 'f', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
    };
    zero_bytes((uint8_t *)&pb, sizeof pb);
    pb.count = 1;
    pb.password = short_pass;
    pb.passlen = 3;
    pb.ssid = (const uint8_t *)"IEEE";
    pb.ssidlen = 4;
    while (switch_a3_rom_do_passhash(&pb, 4096) > 0) {
    }
    if (pb.count != 3)
        switch_control_test_results[0] = __LINE__;
    zero_bytes((uint8_t *)&pb, sizeof pb);
    pb.count = 1;
    pb.password = long_pass;
    pb.passlen = 64;
    pb.ssid = (const uint8_t *)"IEEE";
    pb.ssidlen = 4;
    while (switch_a3_rom_do_passhash(&pb, 4096) > 0) {
    }
    if (pb.count != 3)
        switch_control_test_results[0] = __LINE__;

    if (!run_4way_and_group(SWITCH_A3_AKM_PSK, 2, 0, 0, 0))
        switch_control_test_results[1] = __LINE__;

    if (!run_4way_and_group(SWITCH_A3_AKM_PSK_SHA256, 3, 1, 1, 0))
        switch_control_test_results[2] = __LINE__;

    if (!run_4way_and_group(SWITCH_A3_AKM_SAE, 0, 1, 1, 1))
        switch_control_test_results[3] = __LINE__;

    if (!run_4way_and_group(SWITCH_A3_AKM_SAE, 3, 1, 1, 1))
        switch_control_test_results[4] = __LINE__;

    /* MFP active without IGTK KDE in M3 must be rejected. */
    if (run_4way_and_group(SWITCH_A3_AKM_SAE, 0, 1, 0, 0))
        switch_control_test_results[5] = __LINE__;

    /* Wrong key descriptor version for AKM 2 must be rejected. */
    if (run_4way_and_group(SWITCH_A3_AKM_PSK, 3, 0, 0, 0))
        switch_control_test_results[6] = __LINE__;

    if (!test_large_m3_and_trailing_padding())
        switch_control_test_results[7] = __LINE__;

    switch_control_test_done = 0x53574133u;
}
