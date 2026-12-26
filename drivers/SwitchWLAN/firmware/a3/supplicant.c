/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "supplicant.h"
#include "crypto_rom.h"
#include "util.h"

enum {
    SUP_EAPOL_KEY = 3,
    SUP_DESC_RSN = 2,
    SUP_INFO_VER_MASK = 0x0007u,
    SUP_INFO_PAIRWISE = 1u << 3,
    SUP_INFO_INSTALL = 1u << 6,
    SUP_INFO_ACK = 1u << 7,
    SUP_INFO_MIC = 1u << 8,
    SUP_INFO_SECURE = 1u << 9,
    SUP_INFO_ENCRYPTED = 1u << 12,
    SUP_HDR = 4,
    SUP_OFF_INFO = 5,
    SUP_OFF_REPLAY = 9,
    SUP_OFF_NONCE = 17,
    SUP_OFF_RSC = 65,
    SUP_OFF_MIC = 81,
    SUP_OFF_DATALEN = 97,
    SUP_OFF_DATA = 99,
};

#define sup_copy     switch_a3_memcpy
#define sup_zero     switch_a3_memzero
#define sup_cmp      switch_a3_memcmp
#define sup_be16     switch_a3_rd_be16
#define sup_le16     switch_a3_rd16
#define sup_put_be16 switch_a3_wr_be16

struct sup_kdes {
    struct switch_a3_sup_gtk gtk;
    struct switch_a3_sup_igtk igtk;
    uint8_t td_flags, got_igtk, got_td;
};

static int sup_uses_sha256(uint8_t akm)
{
    return akm == SWITCH_A3_AKM_PSK_SHA256 || akm == SWITCH_A3_AKM_SAE;
}

static int sup_version_ok(uint8_t akm, uint16_t ver)
{
    if (akm == SWITCH_A3_AKM_PSK)
        return ver == 2u;
    if (akm == SWITCH_A3_AKM_PSK_SHA256)
        return ver == 3u;
    return akm == SWITCH_A3_AKM_SAE && (ver == 0u || ver == 3u);
}

static void sup_mic(uint8_t akm, const uint8_t kck[16], const uint8_t *eapol, size_t len, uint8_t out[16])
{
    uint8_t buf[SWITCH_A3_SUP_MAX_FRAME];
    if (len > sizeof buf) {
        sup_zero(out, 16);
        return;
    }
    sup_copy(buf, eapol, len);
    sup_zero(buf + SUP_OFF_MIC, 16);
    if (sup_uses_sha256(akm)) {
        switch_a3_rom_aes_cmac(buf, (uint32_t)len, kck, 16, out);
    } else {
        uint8_t sha1_mac[20];
        switch_a3_rom_hmac_sha1(buf, (int)len, kck, 16, sha1_mac);
        sup_copy(out, sha1_mac, 16);
        switch_a3_zero_secret(sha1_mac, sizeof sha1_mac);
    }
    switch_a3_zero_secret(buf, len);
}

__attribute__((noinline)) static void sup_build_reply(uint8_t akm, uint8_t eapol_ver, uint16_t info,
                                                      const uint8_t replay[8], const uint8_t nonce[32],
                                                      const uint8_t *data, size_t data_len, const uint8_t kck[16],
                                                      struct switch_a3_sup_step *step)
{
    const size_t total = SUP_OFF_DATA + data_len;
    if (total > sizeof step->reply)
        return;
    sup_zero(step->reply, total);
    uint8_t *e = step->reply;
    e[0] = eapol_ver < 1u ? 1u : (eapol_ver > 2u ? 2u : eapol_ver);
    e[1] = SUP_EAPOL_KEY;
    sup_put_be16(e + 2, (uint16_t)(total - SUP_HDR));
    e[4] = SUP_DESC_RSN;
    sup_put_be16(e + SUP_OFF_INFO, info);
    sup_copy(e + SUP_OFF_REPLAY, replay, 8);
    if (nonce)
        sup_copy(e + SUP_OFF_NONCE, nonce, 32);
    sup_put_be16(e + SUP_OFF_DATALEN, (uint16_t)data_len);
    if (data_len && data)
        sup_copy(e + SUP_OFF_DATA, data, data_len);
    sup_mic(akm, kck, e, total, e + SUP_OFF_MIC);
    step->reply_len = (uint16_t)total;
}

static int sup_unwrap_kdes(const uint8_t kek[16], const uint8_t *enc, size_t enc_len, const uint8_t rsc[6],
                           struct sup_kdes *kdes)
{
    kdes->got_igtk = 0;
    kdes->got_td = 0;
    if (enc_len < 24u || enc_len > 288u || (enc_len & 7u) != 0)
        return 0;
    uint8_t plain[288];
    if (switch_a3_rom_aes_unwrap(16, kek, (uint32_t)enc_len, enc, plain) != 0)
        return 0;
    const size_t plen = enc_len - 8u;
    const uint8_t *kde = switch_a3_rom_wpa_find_kde(plain, (uint32_t)plen, 1u);
    int got_gtk = 0;
    if (kde && kde[1] == 22u) {
        kdes->gtk.index = kde[6] & 3u;
        sup_copy(kdes->gtk.key, kde + 8, 16);
        sup_copy(kdes->gtk.rsc, rsc, 6);
        got_gtk = 1;
        kde = switch_a3_rom_wpa_find_kde(plain, (uint32_t)plen, 9u);
        if (kde && kde[1] == 28u) {
            kdes->igtk.key_id = sup_le16(kde + 6);
            sup_copy(kdes->igtk.ipn, kde + 8, 6);
            sup_copy(kdes->igtk.key, kde + 14, 16);
            kdes->got_igtk = 1;
        }
        static const uint8_t td_oui[4] = {0x50u, 0x6fu, 0x9au, 0x14u};
        for (size_t at = 0; at + 2u <= plen;) {
            const uint8_t len = plain[at + 1u];
            if ((plain[at] == 0xddu && len == 0u) || at + 2u + len > plen)
                break;
            if (plain[at] == 0xddu && len >= 5u && sup_cmp(plain + at + 2u, td_oui, 4u) == 0) {
                kdes->td_flags = plain[at + 6u];
                kdes->got_td = 1;
                break;
            }
            at += 2u + len;
        }
    }
    switch_a3_zero_secret(plain, sizeof plain);
    return got_gtk;
}

void switch_a3_sup_wipe(struct switch_a3_sup_ctx *ctx)
{
    if (ctx)
        switch_a3_zero_secret(ctx, sizeof *ctx);
}

int switch_a3_sup_init(struct switch_a3_sup_ctx *ctx, uint8_t akm, uint8_t mfp_active, const uint8_t pmk[32],
                       const uint8_t spa[6], const uint8_t *m2_ies, size_t m2_ies_len, void *rand_ctx)
{
    if (!ctx || !pmk || !spa || !m2_ies || !m2_ies_len || m2_ies_len > SWITCH_A3_SUP_MAX_IE)
        return -2;
    if (akm != SWITCH_A3_AKM_PSK && akm != SWITCH_A3_AKM_PSK_SHA256 && akm != SWITCH_A3_AKM_SAE)
        return -2;
    switch_a3_sup_wipe(ctx);
    ctx->active = 1;
    ctx->akm = akm;
    ctx->mfp_active = mfp_active ? 1u : 0u;
    sup_copy(ctx->pmk, pmk, 32);
    sup_copy(ctx->spa, spa, 6);
    sup_copy(ctx->m2_ies, m2_ies, m2_ies_len);
    ctx->m2_ies_len = (uint8_t)m2_ies_len;
    ctx->rand_ctx = rand_ctx;
    return 0;
}

__attribute__((noinline)) static void sup_install_group_keys(struct switch_a3_sup_ctx *ctx, const struct sup_kdes *kdes,
                                                             struct switch_a3_sup_step *step)
{
    if (!ctx->have_gtk || kdes->gtk.index != ctx->gtk.index || !switch_a3_ct_equal(kdes->gtk.key, ctx->gtk.key, 16)) {
        sup_copy(&ctx->gtk, &kdes->gtk, sizeof ctx->gtk);
        ctx->have_gtk = 1;
        sup_copy(&step->gtk, &kdes->gtk, sizeof step->gtk);
        step->has_gtk = 1;
    }
    if (kdes->got_igtk && (!ctx->have_igtk || kdes->igtk.key_id != ctx->igtk.key_id ||
                           !switch_a3_ct_equal(kdes->igtk.key, ctx->igtk.key, 16))) {
        sup_copy(&ctx->igtk, &kdes->igtk, sizeof ctx->igtk);
        ctx->have_igtk = 1;
        sup_copy(&step->igtk, &kdes->igtk, sizeof step->igtk);
        step->has_igtk = 1;
    }
}

__attribute__((noinline)) static int sup_verify_unwrap(struct switch_a3_sup_ctx *ctx, const uint8_t ptk[48],
                                                       const uint8_t *eapol, size_t frame_len, size_t data_len,
                                                       struct sup_kdes *kdes, uint8_t fail_base)
{
    uint8_t expected[16];
    sup_mic(ctx->akm, ptk, eapol, frame_len, expected);
    const int ok = switch_a3_ct_equal(expected, eapol + SUP_OFF_MIC, 16);
    switch_a3_zero_secret(expected, sizeof expected);
    if (!ok) {
        ctx->fail_code = fail_base;
        return -3;
    }
    if (!sup_unwrap_kdes(ptk + 16, eapol + SUP_OFF_DATA, data_len, eapol + SUP_OFF_RSC, kdes)) {
        ctx->fail_code = (uint8_t)(fail_base + 1u);
        return -3;
    }
    return 0;
}

__attribute__((noinline)) int switch_a3_sup_rx(struct switch_a3_sup_ctx *ctx, const uint8_t peer_mac[6],
                                               const uint8_t *eapol, size_t eapol_len, uint32_t now_us,
                                               struct switch_a3_sup_step *step)
{
    if (!ctx || !ctx->active || !peer_mac || !eapol || !step)
        return -2;
    sup_zero(step, sizeof *step);
    if (eapol_len < SUP_OFF_DATA || eapol[1] != SUP_EAPOL_KEY || eapol[4] != SUP_DESC_RSN)
        return -1;
    const size_t frame_len = SUP_HDR + sup_be16(eapol + 2);
    if (frame_len < SUP_OFF_DATA || frame_len > eapol_len || frame_len > SWITCH_A3_SUP_MAX_FRAME)
        return -1;
    const uint16_t info = sup_be16(eapol + SUP_OFF_INFO);
    const uint16_t ver = info & SUP_INFO_VER_MASK;
    const uint16_t data_len = sup_be16(eapol + SUP_OFF_DATALEN);
    if (SUP_OFF_DATA + (size_t)data_len > frame_len || !sup_version_ok(ctx->akm, ver))
        return -1;
    if (ctx->have_aa && sup_cmp(ctx->aa, peer_mac, 6) != 0)
        return -1;

    const uint8_t *replay = eapol + SUP_OFF_REPLAY;
    const uint8_t *nonce = eapol + SUP_OFF_NONCE;
    if (ctx->have_replay && sup_cmp(replay, ctx->replay, 8) <= 0)
        return -1;

    const int pairwise = (info & SUP_INFO_PAIRWISE) != 0;
    const int with_mic = (info & SUP_INFO_MIC) != 0;
    const int with_ack = (info & SUP_INFO_ACK) != 0;
    const int with_install = (info & SUP_INFO_INSTALL) != 0;

    if (pairwise && !with_mic && with_ack) {
        sup_copy(ctx->aa, peer_mac, 6);
        ctx->have_aa = 1;
        if (!ctx->have_tptk || sup_cmp(nonce, ctx->anonce, 32) != 0 ||
            (ctx->have_ptk && switch_a3_ct_equal(ctx->tptk, ctx->ptk, 48))) {
            sup_copy(ctx->anonce, nonce, 32);
            switch_a3_rom_getrand(ctx->rand_ctx, ctx->snonce, 32);
            (sup_uses_sha256(ctx->akm) ? switch_a3_rom_wpa_calc_ptk_sha256 : switch_a3_rom_wpa_calc_ptk)(
                peer_mac, ctx->spa, ctx->anonce, ctx->snonce, ctx->pmk, 32u, ctx->tptk, 48u);
            ctx->have_tptk = 1;
            ctx->t_m1_us = now_us;
        }
        sup_build_reply(ctx->akm, eapol[0], (uint16_t)(ver | SUP_INFO_PAIRWISE | SUP_INFO_MIC), replay, ctx->snonce,
                        ctx->m2_ies, ctx->m2_ies_len, ctx->tptk, step);
        step->exempt_security = 1;
        ctx->t_m2_us = now_us;
        ctx->m1_m2_us = ctx->t_m2_us - ctx->t_m1_us;
        return 0;
    }

    if (with_mic && with_ack && (!pairwise || with_install)) {
        if (!(info & SUP_INFO_ENCRYPTED))
            return -1;
        if (pairwise ? (!ctx->have_tptk || sup_cmp(nonce, ctx->anonce, 32) != 0) : !ctx->have_ptk)
            return -1;
        const uint8_t *key = pairwise ? ctx->tptk : ctx->ptk;
        struct sup_kdes kdes;
        const int rc = sup_verify_unwrap(ctx, key, eapol, frame_len, data_len, &kdes, pairwise ? 1u : 4u);
        if (rc)
            return rc;
        if (pairwise && ctx->mfp_active && !kdes.got_igtk) {
            ctx->fail_code = 3u;
            return -3;
        }
        sup_copy(ctx->replay, replay, 8);
        ctx->have_replay = 1;
        sup_build_reply(ctx->akm, eapol[0],
                        (uint16_t)(ver | (pairwise ? SUP_INFO_PAIRWISE : 0u) | SUP_INFO_MIC | SUP_INFO_SECURE), replay,
                        0, 0, 0, key, step);
        if (pairwise) {
            ctx->t_m3_us = now_us;
            ctx->m2_m3_us = ctx->t_m3_us - ctx->t_m2_us;
            step->exempt_security = !ctx->have_ptk;
            if (!ctx->have_ptk || !switch_a3_ct_equal(ctx->ptk, ctx->tptk, 48)) {
                sup_copy(ctx->ptk, ctx->tptk, 48);
                ctx->have_ptk = 1;
                sup_copy(step->tk, ctx->ptk + 32, 16);
                step->has_ptk = 1;
            }
            if (kdes.got_td) {
                ctx->tsn_disabled_flags = kdes.td_flags;
                step->tsn_disabled_flags = kdes.td_flags;
                step->has_td = 1;
            }
            ctx->m3_m4_us = now_us - ctx->t_m3_us;
            ctx->total_us = now_us - ctx->t_m1_us;
            step->completed = 1;
        }
        sup_install_group_keys(ctx, &kdes, step);
        return 0;
    }

    return -1;
}
