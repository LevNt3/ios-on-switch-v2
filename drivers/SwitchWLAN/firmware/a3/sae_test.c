/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "sae.h"
#include "crypto_rom.h"
#include <stdint.h>

uint32_t switch_control_test_results[10];
uint32_t switch_control_test_done;

static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

static enum switch_a3_sae_action run_to_stop(struct switch_a3_sae_ctx *ctx, struct switch_a3_sae_tx *tx)
{
    enum switch_a3_sae_action act = SWITCH_A3_SAE_ACT_MORE;
    for (unsigned guard = 0; guard < 128 && act == SWITCH_A3_SAE_ACT_MORE; ++guard)
        act = switch_a3_sae_step(ctx, 16, tx);
    return act;
}

static int loopback_handshake(uint8_t h2e, int with_act, int test_reflection, int out_of_order_confirm,
                              const char *ap_pass, size_t ap_pass_len)
{
    static const uint8_t sta_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t ap_mac[6] = {0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    static const uint8_t ssid[] = "SwitchWPA3Test";
    static const uint8_t sta_pass[] = "correct-horse-battery-staple";
    uint32_t sta_rng = 0x11223344u, ap_rng = 0x55667788u;
    struct switch_a3_sae_ctx sta, ap;
    struct switch_a3_sae_tx sta_tx, ap_tx, retry_tx;

    if (switch_a3_sae_start(&sta, sta_mac, ap_mac, ssid, sizeof ssid - 1, sta_pass, sizeof sta_pass - 1, h2e, &sta_rng))
        return 0;
    if (switch_a3_sae_start(&ap, ap_mac, sta_mac, ssid, sizeof ssid - 1, (const uint8_t *)ap_pass, ap_pass_len, h2e,
                            &ap_rng))
        return 0;

    if (run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX || sta_tx.seq != 1u)
        return 0;
    if (run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX || ap_tx.seq != 1u)
        return 0;

    if (with_act) {
        static const uint8_t act_tok[8] = {0xde, 0xad, 0xbe, 0xef, 0xca, 0xfe, 0xba, 0xbe};
        if (h2e) {
            static const uint8_t act_body[13] = {19, 0, 0xff, 9, 93, 0xde, 0xad, 0xbe, 0xef, 0xca, 0xfe, 0xba, 0xbe};
            if (switch_a3_sae_rx(&sta, 1, SWITCH_A3_SAE_STATUS_ACT_REQ, act_body, sizeof act_body, &retry_tx) !=
                SWITCH_A3_SAE_ACT_TX)
                return 0;
            if (retry_tx.len != sta_tx.len + 11u || !switch_a3_ct_equal(retry_tx.body + 2, sta_tx.body + 2, 96))
                return 0;
            if (retry_tx.body[98] != 0xffu || retry_tx.body[99] != 9u || retry_tx.body[100] != 93u ||
                !switch_a3_ct_equal(retry_tx.body + 101, act_tok, 8))
                return 0;
        } else {
            static const uint8_t act_body[10] = {19, 0, 0xde, 0xad, 0xbe, 0xef, 0xca, 0xfe, 0xba, 0xbe};
            if (switch_a3_sae_rx(&sta, 1, SWITCH_A3_SAE_STATUS_ACT_REQ, act_body, sizeof act_body, &retry_tx) !=
                SWITCH_A3_SAE_ACT_TX)
                return 0;
            if (retry_tx.len != sta_tx.len + 8u || !switch_a3_ct_equal(retry_tx.body + 2, act_tok, 8))
                return 0;
            if (!switch_a3_ct_equal(retry_tx.body + 10, sta_tx.body + 2, 96))
                return 0;
        }
    }

    if (test_reflection) {
        if (switch_a3_sae_rx(&sta, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) !=
                SWITCH_A3_SAE_ACT_NONE ||
            sta.state != SWITCH_A3_SAE_WAIT_PEER_COMMIT)
            return 0;
    }

    if (switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) != SWITCH_A3_SAE_ACT_MORE)
        return 0;
    if (switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) != SWITCH_A3_SAE_ACT_MORE)
        return 0;

    if (run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX || ap_tx.seq != 2u)
        return 0;

    if (out_of_order_confirm) {
        if (switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) != SWITCH_A3_SAE_ACT_NONE)
            return 0;
        if (run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX || sta_tx.seq != 2u ||
            sta.state != SWITCH_A3_SAE_ACCEPTED)
            return 0;
        if (switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) !=
            SWITCH_A3_SAE_ACT_DONE)
            return 0;
    } else {
        if (run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX || sta_tx.seq != 2u)
            return 0;
        const enum switch_a3_sae_action sta_fin =
            switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx);
        const enum switch_a3_sae_action ap_fin =
            switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx);
        if (sta_fin != SWITCH_A3_SAE_ACT_DONE || ap_fin != SWITCH_A3_SAE_ACT_DONE)
            return 0;
    }

    return switch_a3_ct_equal(sta.pmk, ap.pmk, 32) && switch_a3_ct_equal(sta.kck, ap.kck, 32) &&
           switch_a3_ct_equal(sta.pmkid, ap.pmkid, 16);
}

void switch_control_test_run(void)
{
    static const char good_pass[] = "correct-horse-battery-staple";
    static const char bad_pass[] = "wrong-password-12345";

    if (!loopback_handshake(1, 0, 0, 0, good_pass, sizeof good_pass - 1))
        switch_control_test_results[0] = __LINE__;

    if (!loopback_handshake(0, 0, 0, 0, good_pass, sizeof good_pass - 1))
        switch_control_test_results[1] = __LINE__;

    if (!loopback_handshake(1, 1, 0, 0, good_pass, sizeof good_pass - 1) ||
        !loopback_handshake(0, 1, 0, 0, good_pass, sizeof good_pass - 1))
        switch_control_test_results[2] = __LINE__;

    if (!loopback_handshake(1, 0, 1, 0, good_pass, sizeof good_pass - 1))
        switch_control_test_results[3] = __LINE__;

    if (!loopback_handshake(1, 0, 0, 1, good_pass, sizeof good_pass - 1))
        switch_control_test_results[4] = __LINE__;

    if (loopback_handshake(1, 0, 0, 0, bad_pass, sizeof bad_pass - 1))
        switch_control_test_results[5] = __LINE__;

    if (loopback_handshake(0, 0, 0, 0, bad_pass, sizeof bad_pass - 1))
        switch_control_test_results[6] = __LINE__;

    struct switch_a3_pmksa_cache cache;
    switch_a3_pmksa_clear(&cache);
    for (uint8_t i = 0; i < 10; ++i) {
        uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, i};
        uint8_t pmkid[16], pmk[32];
        for (size_t k = 0; k < 16; ++k)
            pmkid[k] = (uint8_t)(i + k);
        for (size_t k = 0; k < 32; ++k)
            pmk[k] = (uint8_t)(i * 3u + k);
        switch_a3_pmksa_store(&cache, bssid, pmkid, pmk);
    }
    static const uint8_t evicted[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0};
    static const uint8_t kept[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 9};
    const struct switch_a3_pmksa_entry *e0 = switch_a3_pmksa_find(&cache, evicted);
    const struct switch_a3_pmksa_entry *e9 = switch_a3_pmksa_find(&cache, kept);
    if (e0 != 0 || !e9 || e9->pmk[0] != 27u)
        switch_control_test_results[7] = __LINE__;
    switch_a3_pmksa_clear(&cache);
    if (switch_a3_pmksa_find(&cache, kept) != 0)
        switch_control_test_results[7] = __LINE__;

    /* Case 8: H2E Commit rejected with status 37 falls back once to HnP and succeeds against HnP AP. */
    {
        static const uint8_t sta_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
        static const uint8_t ap_mac[6] = {0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
        static const uint8_t ssid[] = "SwitchWPA3Test";
        uint32_t sta_rng = 0x12345678u, ap_rng = 0x87654321u;
        struct switch_a3_sae_ctx sta, ap;
        struct switch_a3_sae_tx sta_tx, ap_tx, retry_tx;
        if (switch_a3_sae_start(&sta, sta_mac, ap_mac, ssid, sizeof ssid - 1, (const uint8_t *)good_pass,
                                sizeof good_pass - 1, 1, &sta_rng) ||
            switch_a3_sae_start(&ap, ap_mac, sta_mac, ssid, sizeof ssid - 1, (const uint8_t *)good_pass,
                                sizeof good_pass - 1, 0, &ap_rng) ||
            run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX || sta_tx.status != SWITCH_A3_SAE_STATUS_H2E ||
            run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX || ap_tx.status != SWITCH_A3_SAE_STATUS_OK) {
            switch_control_test_results[8] = __LINE__;
        } else {
            static const uint8_t rej[2] = {19, 0};
            if (switch_a3_sae_rx(&sta, 1u, 37u, rej, sizeof rej, &retry_tx) != SWITCH_A3_SAE_ACT_MORE ||
                sta.h2e != 0u || sta.h2e_fallback_tried != 1u || sta.state != SWITCH_A3_SAE_DERIVE_PWE_HNP) {
                switch_control_test_results[8] = __LINE__;
            } else if (run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX || sta_tx.status != SWITCH_A3_SAE_STATUS_OK) {
                switch_control_test_results[8] = __LINE__;
            } else if (switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) !=
                           SWITCH_A3_SAE_ACT_MORE ||
                       switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) !=
                           SWITCH_A3_SAE_ACT_MORE ||
                       run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX ||
                       run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX ||
                       switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) !=
                           SWITCH_A3_SAE_ACT_DONE ||
                       switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) !=
                           SWITCH_A3_SAE_ACT_DONE ||
                       !switch_a3_ct_equal(sta.pmk, ap.pmk, 32)) {
                switch_control_test_results[8] = __LINE__;
            }
        }
    }

    /* Case 9: Commit reject sets bad_key=0; Confirm reject/mismatch sets bad_key=1; stray seq=1 ignored in Confirm. */
    {
        static const uint8_t sta_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
        static const uint8_t ap_mac[6] = {0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
        static const uint8_t ssid[] = "SwitchWPA3Test";
        uint32_t sta_rng = 0x22223333u, ap_rng = 0x44445555u;
        struct switch_a3_sae_ctx sta, ap;
        struct switch_a3_sae_tx sta_tx, ap_tx, retry_tx;
        static const uint8_t rej[2] = {19, 0};
        if (switch_a3_sae_start(&sta, sta_mac, ap_mac, ssid, sizeof ssid - 1, (const uint8_t *)good_pass,
                                sizeof good_pass - 1, 0, &sta_rng) ||
            run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX ||
            switch_a3_sae_rx(&sta, 1u, 37u, rej, sizeof rej, &retry_tx) != SWITCH_A3_SAE_ACT_FAIL ||
            sta.bad_key != 0u) {
            switch_control_test_results[9] = __LINE__;
        } else if (switch_a3_sae_start(&sta, sta_mac, ap_mac, ssid, sizeof ssid - 1, (const uint8_t *)good_pass,
                                       sizeof good_pass - 1, 1, &sta_rng) ||
                   switch_a3_sae_start(&ap, ap_mac, sta_mac, ssid, sizeof ssid - 1, (const uint8_t *)bad_pass,
                                       sizeof bad_pass - 1, 1, &ap_rng) ||
                   run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX ||
                   run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX ||
                   switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) !=
                       SWITCH_A3_SAE_ACT_MORE ||
                   switch_a3_sae_rx(&ap, sta_tx.seq, sta_tx.status, sta_tx.body, sta_tx.len, &retry_tx) !=
                       SWITCH_A3_SAE_ACT_MORE ||
                   run_to_stop(&sta, &sta_tx) != SWITCH_A3_SAE_ACT_TX ||
                   run_to_stop(&ap, &ap_tx) != SWITCH_A3_SAE_ACT_TX) {
            switch_control_test_results[9] = __LINE__;
        } else if (switch_a3_sae_rx(&sta, 1u, 37u, rej, sizeof rej, &retry_tx) != SWITCH_A3_SAE_ACT_NONE ||
                   switch_a3_sae_rx(&sta, ap_tx.seq, ap_tx.status, ap_tx.body, ap_tx.len, &retry_tx) !=
                       SWITCH_A3_SAE_ACT_FAIL ||
                   sta.bad_key != 1u) {
            switch_control_test_results[9] = __LINE__;
        }
    }
    (void)copy_bytes;

    switch_control_test_done = 0x53574133u;
}
