/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "security.h"
#include "clock.h"
#include "crypto_rom.h"
#include "mfp.h"
#include "sae.h"
#include "supplicant.h"
#include "util.h"

extern void *switch_a3_malloc_zero(uint32_t length);
extern int32_t switch_a3_iem_add_build_fn_mft(void *iemi, uint16_t fstbmp, uint8_t tag, void *calc_fn, void *build_fn,
                                              void *ctx);
extern void *switch_a3_wl_init_timer(void *wl, void (*fn)(void *), void *arg, const char *name);
extern void switch_a3_wl_add_timer(void *wl, void *timer, uint32_t ms, int periodic);
extern int switch_a3_wl_del_timer(void *wl, void *timer);
extern void *switch_a3_frame_get_mgmt(void *wlc, uint16_t fc, const uint8_t *da, const uint8_t *sa,
                                      const uint8_t *bssid, uint32_t body_len, uint8_t **pbody);
extern int switch_a3_queue_80211_frag(void *wlc, void *pkt, void *qi, void *scb, void *bsscfg, int short_preamble,
                                      void *key, uint32_t rate);
extern void *switch_a3_orig_sendauth(void *bsscfg, const uint8_t *da, void *bi, void *scb, uint16_t alg, uint16_t seq,
                                     uint16_t status, void *key, void *challenge, int short_preamble);
extern void switch_a3_auth_complete(void *bsscfg, uint32_t status, const uint8_t *bssid, uint32_t auth_status,
                                    uint32_t auth_type);
extern int switch_a3_orig_rx_eapol(void *wlc, void *scb, void *frminfo);
extern void switch_a3_sec_pktfree(void *osh, void *pkt, int send);
extern void *switch_a3_eapol_pktget(void *wlc, void *bsscfg, const uint8_t *ea, uint32_t len);
extern int switch_a3_sendpkt(void *wlc, void *pkt, void *wlcif);
extern void switch_a3_wpa_plumb_tk(void *wlc, void *bsscfg, const uint8_t *tk, uint32_t tk_len, uint32_t cipher,
                                   const uint8_t *ea);
extern int switch_a3_wpa_plumb_gtk(void *wlc, void *bsscfg, const uint8_t *gtk, uint32_t gtk_len, uint32_t key_index,
                                   uint32_t cipher, const uint8_t *rsc, int primary);
extern int switch_a3_key_delete(void *wlc, void *bsscfg, void *key);
extern int switch_a3_mfp_igtk_update(void *mfp, void *bsscfg, int key_len, uint16_t key_id, const uint8_t ipn[6],
                                     const uint8_t key[16]);
extern void switch_a3_bss_mac_event(void *wlc, void *bsscfg, uint32_t msg, const void *addr, uint32_t result,
                                    uint32_t status, uint32_t auth_type, void *data, int datalen);
extern uint32_t switch_a3_orig_rsn_calc(void *ctx, void *calc_data);
extern int32_t switch_a3_orig_rsn_build(void *ctx, void *build_data);
extern int32_t switch_a3_orig_rsn_parse(void *ctx, void *parse_data);

enum {
    SEC_WLC_E_PSK_SUP = 46,
    SEC_CRYPTO_ALGO_AES_CCM = 4,
    SEC_SAE_SLICE_BITS = 32,
    SEC_SAE_SLICE_MS = 2,
    SEC_SAE_RETX_US = 400000,
    SEC_SAE_MAX_RETRIES = 4,
    SEC_SAE_TIMEOUT_MS = 4000,
    SEC_PBKDF2_SLICE_ITERS = 256,
};

struct sec_state {
    void *wlc;
    void *work_timer;
    uint8_t configured;
    uint8_t akm;
    uint8_t flags;
    uint8_t ssid_len;
    uint8_t key_len;
    uint8_t rsn_ie_len;
    uint8_t rsnxe_len;
    uint8_t sae_running;
    uint8_t sup_active;
    uint8_t keyed;
    uint8_t sup_failed;
    uint8_t use_pmksa;
    uint8_t pmk_ready;
    uint8_t sae_retries;
    uint8_t sae_assoc_extended;
#if DEVELOPMENT || DEBUG
    uint8_t last_fail_stage;
    uint8_t last_sae_state;
    uint16_t last_rx_seq;
    uint16_t last_rx_status;
#endif
    uint32_t sae_last_tx_us;
    uint32_t sae_elapsed_ms;
    void *sae_bsscfg;
    void *sae_scb;
    int sae_short_preamble;
    uint32_t sae_start_us;
    uint32_t sae_commits_tx;
    uint32_t sae_confirms_tx;
    uint32_t eapol_rx;
    uint32_t eapol_tx;
    uint8_t ssid[32];
    uint8_t key[64];
    uint8_t rsn_ie[64];
    uint8_t rsnxe[8];
    uint8_t sae_bssid[6];
    uint8_t pmksa_pmkid[16];
    uint8_t pmksa_bssid[6];
    uint8_t pmk[32];

    union {
        struct switch_a3_sae_ctx sae;
        struct switch_a3_rom_passhash pbkdf2;

        struct {
            struct switch_a3_sup_ctx sup;
            struct switch_a3_sup_step step;
        } eapol;
    } kex;
    struct switch_a3_pmksa_cache pmksa;
};

static struct {
    uint8_t mfp_attached;
    uint8_t rsnxe_registered;
    struct sec_state *state;
} sec_early;

#define sec_copy        switch_a3_memcpy
#define sec_eq(a, b, n) (switch_a3_memcmp((a), (b), (n)) == 0)
#define sec_le16        switch_a3_rd16
#define sec_put_le16    switch_a3_wr16

_Static_assert(SWITCH_A3_AKM_NONE == 0, "A3 AKM none is zero");
_Static_assert(offsetof(struct sec_state, rsnxe_len) - offsetof(struct sec_state, akm) ==
                       offsetof(struct switch_a3_sec_cfg, rsnxe_len) - offsetof(struct switch_a3_sec_cfg, akm) &&
                   offsetof(struct sec_state, rsnxe) - offsetof(struct sec_state, ssid) ==
                       offsetof(struct switch_a3_sec_cfg, rsnxe) - offsetof(struct switch_a3_sec_cfg, ssid),
               "A3 sec config fields contiguous");
_Static_assert(offsetof(struct sec_state, eapol_tx) == offsetof(struct sec_state, sae_commits_tx) + 12 &&
                   offsetof(struct switch_a3_sec_status, eapol_tx) ==
                       offsetof(struct switch_a3_sec_status, sae_commits_tx) + 12,
               "A3 sec counters contiguous");

static uint32_t sec_now_us(void *wlc)
{
    uint64_t tsf = 0;
    if (wlc && !switch_a3_clock_read(wlc, &tsf))
        return (uint32_t)tsf;
    return 0;
}

static __attribute__((noinline)) void sec_timer(struct sec_state *s, uint32_t ms)
{
    if (s->wlc && s->work_timer) {
        void *wl = *(void **)((uint8_t *)s->wlc + 8);
        if (wl) {
            if (ms)
                switch_a3_wl_add_timer(wl, s->work_timer, ms, 0);
            else
                switch_a3_wl_del_timer(wl, s->work_timer);
        }
    }
}

#define sec_arm_timer(s, ms) sec_timer((s), (ms))
#define sec_stop_timer(s)    sec_timer((s), 0u)

/* wlc_join_attempt arms assoc->timer to 310 ms after switch_a3_auth_tx_hook returns 0. */
static void sec_extend_assoc_timer(struct sec_state *s, void *bsscfg, uint32_t ms)
{
    if (!s->wlc || !bsscfg)
        return;
    void *wl = *(void **)((uint8_t *)s->wlc + 8);
    void *assoc = *(void **)((uint8_t *)bsscfg + 0x114);
    void *timer = assoc ? *(void **)assoc : 0;
    if (!wl || !timer)
        return;
    *((uint8_t *)assoc + 0x1e) = 0;
    switch_a3_wl_del_timer(wl, timer);
    switch_a3_wl_add_timer(wl, timer, ms, 0);
}

static size_t sec_effective_rsn_ie(const struct sec_state *s, uint8_t out[88])
{
    if (!s->configured || !s->rsn_ie_len || s->rsn_ie_len > sizeof s->rsn_ie)
        return 0;
    sec_copy(out, s->rsn_ie, s->rsn_ie_len);
    size_t len = s->rsn_ie_len;
    if (s->use_pmksa && len + 18u <= 88u && (uint32_t)out[1] + 18u <= 255u) {
        if (len == 28u && out[22] == 0u && out[23] == 0u) {
            uint8_t gmc[4];
            sec_copy(gmc, out + 24, 4u);
            out[22] = 1u;
            out[23] = 0u;
            sec_copy(out + 24, s->pmksa_pmkid, 16u);
            sec_copy(out + 40, gmc, 4u);
            len = 44u;
        } else {
            out[len++] = 1u;
            out[len++] = 0u;
            sec_copy(out + len, s->pmksa_pmkid, 16u);
            len += 16u;
        }
        out[1] = (uint8_t)(len - 2u);
    }
    return len;
}

static int sec_h2e_active(const struct sec_state *s)
{
    return s->akm == SWITCH_A3_AKM_SAE && (s->flags & SWITCH_A3_SEC_FLAG_SAE_H2E) != 0;
}

static __attribute__((noinline)) void sec_finish_pbkdf2(struct sec_state *s)
{
    sec_copy(s->pmk, s->kex.pbkdf2.output, 32);
    s->pmk_ready = 1u;
    switch_a3_zero_secret(&s->kex.pbkdf2, sizeof s->kex.pbkdf2);
}

static uint32_t sec_rsnxe_calc(void *ctx, void *calc_data)
{
    (void)ctx;
    (void)calc_data;
    const struct sec_state *s = sec_early.state;
    if (!s || !s->configured || !sec_h2e_active(s))
        return 0;
    return s->rsnxe_len;
}

static int32_t sec_rsnxe_build(void *ctx, void *build_data)
{
    (void)ctx;
    const struct sec_state *s = sec_early.state;
    if (!s || !s->configured || !sec_h2e_active(s) || !s->rsnxe_len)
        return 0;
    uint8_t *buf = *(uint8_t **)((uint8_t *)build_data + 24);
    const uint32_t buf_len = *(const uint32_t *)((const uint8_t *)build_data + 28);
    if (!buf || buf_len < s->rsnxe_len)
        return -14;
    sec_copy(buf, s->rsnxe, s->rsnxe_len);
    return 0;
}

SWITCH_A3_INIT_TEXT int32_t switch_a3_early_attach(void *wlc)
{
    if (!wlc)
        return 0;
    if (switch_a3_mfp_attach(wlc) == 0)
        sec_early.mfp_attached = 1u;
    void *iemi = *(void **)((uint8_t *)wlc + 0x6a4);
    /* wlc_iem_vs_add_build_fn_mft: 0xff places RSNXE after RSN in AssocReq/ReassocReq (tag 244 is unknown to A3). */
    if (iemi && switch_a3_iem_add_build_fn_mft(iemi, 0x05u, 0xffu, (void *)sec_rsnxe_calc, (void *)sec_rsnxe_build,
                                               &sec_early) == 0)
        sec_early.rsnxe_registered = 1u;
    return 0;
}

uint32_t switch_a3_rsn_calc_hook(void *ctx, void *calc_data)
{
    const struct sec_state *s = sec_early.state;
    if (!s || !s->configured || !s->rsn_ie_len)
        return switch_a3_orig_rsn_calc(ctx, calc_data);
    uint8_t buf[88];
    return (uint32_t)sec_effective_rsn_ie(s, buf);
}

int32_t switch_a3_rsn_build_hook(void *ctx, void *build_data)
{
    const struct sec_state *s = sec_early.state;
    if (!s || !s->configured || !s->rsn_ie_len)
        return switch_a3_orig_rsn_build(ctx, build_data);
    uint8_t ie[88];
    const size_t len = sec_effective_rsn_ie(s, ie);
    uint8_t *buf = *(uint8_t **)((uint8_t *)build_data + 24);
    const uint32_t buf_len = *(const uint32_t *)((const uint8_t *)build_data + 28);
    if (!buf || buf_len < len)
        return -14;
    sec_copy(buf, ie, len);
    /* Mirror wlc_akm's build_fn: record the emitted RSN IE pointer in cbparm->ft->assocreq. */
    void *cbparm = *(void **)((uint8_t *)build_data + 0);
    if (cbparm) {
        void *ft = *(void **)((uint8_t *)cbparm + 4);
        if (ft)
            *(void **)((uint8_t *)ft + 24) = buf;
    }
    return 0;
}

int32_t switch_a3_rsn_parse_hook(void *ctx, void *parse_data)
{
    const int32_t rc = switch_a3_orig_rsn_parse(ctx, parse_data);
    const struct sec_state *s = sec_early.state;
    if (rc != 0 || !s || !s->configured || s->akm != SWITCH_A3_AKM_SAE || !parse_data)
        return rc;
    void *pparm = *(void **)((uint8_t *)parse_data + 0);
    const uint8_t *ie = *(const uint8_t *const *)((const uint8_t *)parse_data + 12);
    const uint32_t ie_len = *(const uint32_t *)((const uint8_t *)parse_data + 16);
    if (!pparm || !ie || ie_len < 12u || ie[0] != 0x30u || ie[1] < 10u)
        return rc;
    const size_t total = 2u + ie[1];
    if (total > ie_len)
        return rc;
    const uint16_t pw_cnt = sec_le16(ie + 8);
    size_t off = 10u + 4u * (size_t)pw_cnt;
    if (off + 2u > total)
        return rc;
    const uint16_t akm_cnt = sec_le16(ie + off);
    off += 2u;
    int has_sae = 0;
    for (uint16_t i = 0; i < akm_cnt && off + 4u <= total; ++i, off += 4u) {
        if ((switch_a3_rd32(ie + off) & ~0x10000000u) == 0x08ac0f00u) {
            has_sae = 1;
            break;
        }
    }
    if (!has_sae)
        return rc;
    void *ft = *(void **)((uint8_t *)pparm + 28);
    uint8_t *bi = ft ? *(uint8_t **)((uint8_t *)ft + 0) : 0;
    if (!bi)
        return rc;
    /* ROM wlc_parse_rsn_ie skips SAE AKM 00:0f:ac:08, leaving bi->wpa.auth_count == 0 and failing candidate selection. */
    const uint8_t count = bi[0x8a];
    if (count >= 4u)
        return rc;
    for (uint8_t i = 0; i < count; ++i)
        if (bi[0x8bu + i] == 2u)
            return rc;
    bi[0x8bu + count] = 2u;
    bi[0x8a] = (uint8_t)(count + 1u);
    return rc;
}

__attribute__((noinline)) static void sec_emit_sup_event(const struct sec_state *s, void *bsscfg, const uint8_t peer[6],
                                                         uint32_t status, uint32_t reason)
{
    if (!s->wlc || !bsscfg)
        return;
    const struct switch_a3_sup_ctx *sup = s->sup_active ? &s->kex.eapol.sup : 0;
    struct switch_a3_sup_event ev;
    ev.magic = SWITCH_A3_SUP_EVENT_MAGIC;
    ev.akm = s->akm;
    ev.tsn_disabled_flags = sup ? sup->tsn_disabled_flags : 0u;
    ev.mfp_active = (s->flags & (SWITCH_A3_SEC_FLAG_MFP_CAP | SWITCH_A3_SEC_FLAG_MFP_REQ)) ? 1u : 0u;
    ev.h2e_used = sec_h2e_active(s) ? 1u : 0u;
#if DEVELOPMENT || DEBUG
    if (status) {
        ev.m1_m2_us = ((uint32_t)s->last_fail_stage << 24) | ((uint32_t)s->last_sae_state << 16) |
                      ((uint32_t)(sup ? sup->fail_code : 0u) << 8) | s->sae_retries;
        ev.m2_m3_us = ((uint32_t)s->last_rx_seq << 16) | s->last_rx_status;
        ev.m3_m4_us = (s->sae_commits_tx << 16) | (s->sae_confirms_tx & 0xffffu);
        ev.total_us = (s->eapol_rx << 16) | (s->eapol_tx & 0xffffu);
    } else
#endif
    {
        ev.m1_m2_us = sup ? sup->m1_m2_us : 0u;
        ev.m2_m3_us = sup ? sup->m2_m3_us : 0u;
        ev.m3_m4_us = sup ? sup->m3_m4_us : 0u;
        ev.total_us = sup ? sup->total_us : 0u;
    }
    switch_a3_bss_mac_event(s->wlc, bsscfg, SEC_WLC_E_PSK_SUP, peer, status, reason, s->akm, &ev, (int)sizeof ev);
}

__attribute__((noinline)) static void sec_send_sae_auth(struct sec_state *s, const struct switch_a3_sae_tx *tx)
{
    if (!s->wlc || !s->sae_bsscfg || !tx || !tx->len)
        return;
    uint8_t *bsscfg = s->sae_bsscfg;
    const uint8_t *sa = bsscfg + 0xde;
    uint8_t *pbody = 0;
    void *pkt = switch_a3_frame_get_mgmt(s->wlc, 0xb0u, s->sae_bssid, sa, s->sae_bssid, 6u + tx->len, &pbody);
    if (!pkt || !pbody)
        return;
    sec_put_le16(pbody + 0, 3u);
    sec_put_le16(pbody + 2, tx->seq);
    sec_put_le16(pbody + 4, tx->status);
    sec_copy(pbody + 6, tx->body, tx->len);

    void *qi;
    if (bsscfg[6]) {
        void *wlcif = *(void **)(bsscfg + 12);
        qi = *(void **)((uint8_t *)wlcif + 12);
    } else {
        qi = *(void **)((uint8_t *)s->wlc + 0x5cc);
    }
    switch_a3_queue_80211_frag(s->wlc, pkt, qi, s->sae_scb, bsscfg, s->sae_short_preamble, 0, 0);
    sec_extend_assoc_timer(s, s->sae_bsscfg, SEC_SAE_TIMEOUT_MS + 1000u);
    s->sae_last_tx_us = sec_now_us(s->wlc);
    if (tx->seq == 1u)
        ++s->sae_commits_tx;
    else if (tx->seq == 2u)
        ++s->sae_confirms_tx;
}

static void sec_sae_finish(struct sec_state *s, int ok, uint32_t fail_reason)
{
    void *bsscfg = s->sae_bsscfg;
    uint8_t bssid[6];
    sec_copy(bssid, s->sae_bssid, 6);
    s->sae_running = 0;
    sec_stop_timer(s);
    if (ok) {
        sec_copy(s->pmk, s->kex.sae.pmk, 32);
        s->pmk_ready = 1u;
        switch_a3_pmksa_store(&s->pmksa, bssid, s->kex.sae.pmkid, s->kex.sae.pmk);
        switch_a3_sae_reset(&s->kex.sae);
        if (bsscfg)
            switch_a3_auth_complete(bsscfg, 0u, bssid, 0u, 3u);
    } else {
#if DEVELOPMENT || DEBUG
        s->last_fail_stage = fail_reason == SWITCH_A3_SUP_REASON_TIMEOUT ? 2u : 1u;
        s->last_sae_state = s->kex.sae.state;
#endif
        switch_a3_sae_reset(&s->kex.sae);
        if (bsscfg) {
            sec_emit_sup_event(s, bsscfg, bssid, 1u, fail_reason);
            switch_a3_auth_complete(bsscfg, 1u, bssid, 1u, 3u);
        }
    }
}

static __attribute__((noinline)) int sec_sae_handle_action(struct sec_state *s, enum switch_a3_sae_action act,
                                                           const struct switch_a3_sae_tx *tx)
{
    if (act == SWITCH_A3_SAE_ACT_TX) {
        s->sae_retries = 0;
        sec_send_sae_auth(s, tx);
        if (s->kex.sae.state == SWITCH_A3_SAE_ACCEPTED)
            sec_sae_finish(s, 1, SWITCH_A3_SUP_REASON_OK);
        else
            sec_arm_timer(s, 50u);
    } else if (act == SWITCH_A3_SAE_ACT_MORE) {
        sec_arm_timer(s, SEC_SAE_SLICE_MS);
    } else if (act == SWITCH_A3_SAE_ACT_DONE) {
        sec_sae_finish(s, 1, SWITCH_A3_SUP_REASON_OK);
    } else if (act == SWITCH_A3_SAE_ACT_FAIL) {
        sec_sae_finish(s, 0, s->kex.sae.bad_key ? SWITCH_A3_SUP_REASON_BAD_KEY : SWITCH_A3_SUP_REASON_COMMIT_REJECT);
    } else {
        return 0;
    }
    return 1;
}

static void sec_work_timer_cb(void *arg)
{
    (void)arg;
    struct sec_state *const s = sec_early.state;
    if (!s || !s->configured)
        return;

    if (!s->pmk_ready && (s->akm == SWITCH_A3_AKM_PSK || s->akm == SWITCH_A3_AKM_PSK_SHA256)) {
        if (switch_a3_rom_do_passhash(&s->kex.pbkdf2, SEC_PBKDF2_SLICE_ITERS) <= 0)
            sec_finish_pbkdf2(s);
        else
            sec_arm_timer(s, SEC_SAE_SLICE_MS);
        return;
    }

    if (!s->sae_running)
        return;

    if (!s->sae_assoc_extended) {
        s->sae_assoc_extended = 1u;
        sec_extend_assoc_timer(s, s->sae_bsscfg, SEC_SAE_TIMEOUT_MS + 1000u);
    }

    const uint32_t now_us = sec_now_us(s->wlc);
    uint32_t elapsed_ms;
    if (now_us && s->sae_start_us) {
        elapsed_ms = (now_us - s->sae_start_us) / 1000u;
    } else {
        s->sae_elapsed_ms += 50u;
        elapsed_ms = s->sae_elapsed_ms;
    }
    if (elapsed_ms >= SEC_SAE_TIMEOUT_MS) {
        sec_sae_finish(s, 0, SWITCH_A3_SUP_REASON_TIMEOUT);
        return;
    }

    struct switch_a3_sae_tx tx;
    const enum switch_a3_sae_action act = switch_a3_sae_step(&s->kex.sae, SEC_SAE_SLICE_BITS, &tx);
    if (!sec_sae_handle_action(s, act, &tx)) {
        if (now_us && s->sae_last_tx_us && (uint32_t)(now_us - s->sae_last_tx_us) >= SEC_SAE_RETX_US &&
            s->sae_retries < SEC_SAE_MAX_RETRIES && switch_a3_sae_retransmit(&s->kex.sae, &tx)) {
            ++s->sae_retries;
            sec_send_sae_auth(s, &tx);
        }
        sec_arm_timer(s, 50u);
    }
}

SWITCH_A3_INIT_TEXT void switch_a3_sec_initialize(void *wlc)
{
    if (!wlc)
        return;
    struct sec_state *s = sec_early.state;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return;
        sec_early.state = s;
    }
    s->wlc = wlc;
    if (s->work_timer)
        return;
    void *wl = *(void **)((uint8_t *)wlc + 8);
    if (wl)
        s->work_timer = switch_a3_wl_init_timer(wl, sec_work_timer_cb, s, "switch_sec");
}

/* Clear BSS group keys so wlc_key_insert cannot early-return on a same-GTK rejoin and leave bsscfg->wsec_portopen
 * cleared, which blocks PM-on off-channel excursions. */
static void sec_clear_bss_keys(void *wlc, void *bsscfg)
{
    if (!wlc || !bsscfg)
        return;
    for (unsigned i = 0; i < 4u; ++i) {
        void *key = *(void **)((uint8_t *)bsscfg + 0x6cu + 4u * i);
        if (key && *(const uint32_t *)((const uint8_t *)key + 16) != 0u)
            switch_a3_key_delete(wlc, bsscfg, key);
    }
}

static void sec_clear_session(struct sec_state *s)
{
    sec_stop_timer(s);
    if (s->wlc) {
        void *bsscfg = *(void **)((uint8_t *)s->wlc + 0x26c);
        if (bsscfg && *(void **)bsscfg == s->wlc && !*((const uint8_t *)bsscfg + 6))
            sec_clear_bss_keys(s->wlc, bsscfg);
    }
    switch_a3_zero_secret((uint8_t *)s + offsetof(struct sec_state, configured),
                          offsetof(struct sec_state, pmksa) - offsetof(struct sec_state, configured));
}

void switch_a3_sec_down(void)
{
    struct sec_state *s = sec_early.state;
    if (s)
        sec_clear_session(s);
}

int32_t switch_a3_sec_set(const void *input, uint32_t input_len)
{
    struct sec_state *const s = sec_early.state;
    if (!s)
        return -25;
    if (!input || input_len < sizeof(struct switch_a3_sec_cfg))
        return -14;
    struct switch_a3_sec_cfg cfg;
    sec_copy(&cfg, input, sizeof cfg);
    if (cfg.magic != SWITCH_A3_SEC_CFG_MAGIC || cfg.version != SWITCH_A3_SEC_CFG_VERSION || cfg.size != sizeof cfg)
        return -2;

    if (cfg.op == SWITCH_A3_SEC_OP_CLEAR) {
        sec_clear_session(s);
        return 0;
    }
    if (cfg.op == SWITCH_A3_SEC_OP_CLEAR_PMKSA) {
        switch_a3_pmksa_clear(&s->pmksa);
        return 0;
    }
    if (cfg.op != SWITCH_A3_SEC_OP_CONFIGURE)
        return -2;
    if (cfg.akm != SWITCH_A3_AKM_PSK && cfg.akm != SWITCH_A3_AKM_PSK_SHA256 && cfg.akm != SWITCH_A3_AKM_SAE)
        return -2;
    if (!cfg.ssid_len || cfg.ssid_len > sizeof cfg.ssid || !cfg.key_len || cfg.key_len > sizeof cfg.key ||
        !cfg.rsn_ie_len || cfg.rsn_ie_len > sizeof cfg.rsn_ie || cfg.rsnxe_len > sizeof cfg.rsnxe)
        return -2;
    if ((cfg.flags & SWITCH_A3_SEC_FLAG_PMK_READY) && cfg.key_len != 32u)
        return -2;

    sec_clear_session(s);
    sec_copy(&s->akm, &cfg.akm, 6u);
    sec_copy(s->ssid, cfg.ssid, sizeof cfg - offsetof(struct switch_a3_sec_cfg, ssid));
    s->configured = 1u;

    if (cfg.akm == SWITCH_A3_AKM_PSK || cfg.akm == SWITCH_A3_AKM_PSK_SHA256) {
        if (cfg.flags & SWITCH_A3_SEC_FLAG_PMK_READY) {
            sec_copy(s->pmk, cfg.key, 32);
            s->pmk_ready = 1u;
        } else {
            /* Populate ROM passhash_t directly: ROM init_passhash calls strlen and rejects <8 or 64-byte keys. */
            switch_a3_zero_secret(&s->kex.pbkdf2, sizeof s->kex.pbkdf2);
            s->kex.pbkdf2.count = 1;
            s->kex.pbkdf2.password = s->key;
            s->kex.pbkdf2.passlen = s->key_len;
            s->kex.pbkdf2.ssid = s->ssid;
            s->kex.pbkdf2.ssidlen = s->ssid_len;
            sec_arm_timer(s, SEC_SAE_SLICE_MS);
        }
    }
    switch_a3_zero_secret(&cfg, sizeof cfg);
    return 0;
}

int32_t switch_a3_sec_get(void *output, uint32_t output_len)
{
    if (!output || output_len < sizeof(struct switch_a3_sec_status))
        return -14;
    struct switch_a3_sec_status st;
    switch_a3_memzero(&st, sizeof st);
    st.magic = SWITCH_A3_SEC_CFG_MAGIC;
    st.version = SWITCH_A3_SEC_CFG_VERSION;
    st.size = sizeof st;
    st.mfp_attached = sec_early.mfp_attached;
    st.rsnxe_registered = sec_early.rsnxe_registered;
    const struct sec_state *const s = sec_early.state;
    if (s) {
        st.active_akm = s->akm;
        st.sae_state = s->sae_running ? s->kex.sae.state : 0u;
        uint8_t count = 0;
        for (size_t i = 0; i < SWITCH_A3_SAE_PMKSA_SLOTS; ++i)
            if (s->pmksa.entries[i].valid)
                ++count;
        st.pmksa_count = count;
        st.tsn_disabled_flags = s->sup_active ? s->kex.eapol.sup.tsn_disabled_flags : 0u;
        st.keyed = s->keyed;
        st.h2e_used = sec_h2e_active(s) ? 1u : 0u;
        sec_copy((uint8_t *)&st + offsetof(struct switch_a3_sec_status, sae_commits_tx),
                 (const uint8_t *)s + offsetof(struct sec_state, sae_commits_tx), 16);
    }
    sec_copy(output, &st, sizeof st);
    return 0;
}

void *switch_a3_auth_tx_hook(void *bsscfg, const uint8_t *da, void *bi, void *scb, uint16_t alg, uint16_t seq,
                             uint16_t status, void *key, void *challenge, int short_preamble)
{
    struct sec_state *const s = sec_early.state;
    if (!s || !s->configured || s->akm != SWITCH_A3_AKM_SAE || !bsscfg || !da)
        goto passthrough;

    if (s->sae_running && s->sae_bsscfg == bsscfg && sec_eq(s->sae_bssid, da, 6)) {
        sec_extend_assoc_timer(s, bsscfg, SEC_SAE_TIMEOUT_MS + 1000u);
        s->sae_assoc_extended = 0;
        return 0;
    }

    const struct switch_a3_pmksa_entry *cached = switch_a3_pmksa_find(&s->pmksa, da);
    if (cached && !(s->use_pmksa && sec_eq(s->pmksa_bssid, da, 6))) {
        s->use_pmksa = 1u;
        sec_copy(s->pmksa_bssid, da, 6);
        sec_copy(s->pmksa_pmkid, cached->pmkid, 16);
        sec_copy(s->pmk, cached->pmk, 32);
        s->pmk_ready = 1u;
        alg = 0u;
        goto passthrough;
    }

    switch_a3_memzero(&s->use_pmksa, offsetof(struct sec_state, sae_bsscfg) - offsetof(struct sec_state, use_pmksa));
    s->sae_bsscfg = bsscfg;
    s->sae_scb = scb;
    sec_copy(s->sae_bssid, da, 6);
    s->sae_short_preamble = short_preamble;
    s->sae_start_us = sec_now_us(s->wlc);
    const uint8_t *own_mac = (const uint8_t *)bsscfg + 0xde;
    const uint8_t h2e = (s->flags & SWITCH_A3_SEC_FLAG_SAE_H2E) ? 1u : 0u;
    if (switch_a3_sae_start(&s->kex.sae, own_mac, da, s->ssid, s->ssid_len, s->key, s->key_len, h2e, s->wlc) != 0)
        goto passthrough;
    s->sae_running = 1u;
    sec_arm_timer(s, SEC_SAE_SLICE_MS);
    return 0;
passthrough:
    return switch_a3_orig_sendauth(bsscfg, da, bi, scb, alg, seq, status, key, challenge, short_preamble);
}

int switch_a3_sec_sae_active(void)
{
    const struct sec_state *s = sec_early.state;
    return s && s->sae_running != 0;
}

int switch_a3_sec_rx_auth(void *wlc, const uint8_t *frame, size_t frame_len)
{
    struct sec_state *const s = sec_early.state;
    if (!s || !s->sae_running || wlc != s->wlc || !s->sae_bsscfg || frame_len < 30u)
        return 0;
    const uint16_t fc = sec_le16(frame);
    if ((fc & 0x40fcu) != 0x00b0u)
        return 0;
    const uint8_t *own_mac = (const uint8_t *)s->sae_bsscfg + 0xde;
    if (!sec_eq(frame + 4, own_mac, 6) || !sec_eq(frame + 10, s->sae_bssid, 6))
        return 0;
    const uint8_t *body = frame + 24;
    if (sec_le16(body) != 3u)
        return 0;
    const uint16_t seq = sec_le16(body + 2);
    const uint16_t status = sec_le16(body + 4);
#if DEVELOPMENT || DEBUG
    s->last_rx_seq = seq;
    s->last_rx_status = status;
#endif
    const uint8_t was_h2e = s->kex.sae.h2e;
    struct switch_a3_sae_tx tx;
    const enum switch_a3_sae_action act = switch_a3_sae_rx(&s->kex.sae, seq, status, body + 6, frame_len - 30u, &tx);
    if (was_h2e && !s->kex.sae.h2e) {
        s->flags &= (uint8_t)~SWITCH_A3_SEC_FLAG_SAE_H2E;
        s->sae_retries = 0;
        s->sae_last_tx_us = 0;
    }
    sec_sae_handle_action(s, act, &tx);
    return 1;
}

static __attribute__((noinline)) void sec_ensure_sup_ready(struct sec_state *s, void *bsscfg)
{
    if (s->sup_active)
        return;
    if (!s->pmk_ready && (s->akm == SWITCH_A3_AKM_PSK || s->akm == SWITCH_A3_AKM_PSK_SHA256)) {
        /* ROM do_passhash returns 1 at the block-1 -> block-2 boundary even if >4096 iters were requested. */
        while (switch_a3_rom_do_passhash(&s->kex.pbkdf2, 4096) > 0) {
        }
        sec_finish_pbkdf2(s);
    }
    if (!s->pmk_ready)
        return;
    uint8_t m2_ies[SWITCH_A3_SUP_MAX_IE];
    size_t len = sec_effective_rsn_ie(s, m2_ies);
    if (sec_h2e_active(s) && s->rsnxe_len && len + s->rsnxe_len <= sizeof m2_ies) {
        sec_copy(m2_ies + len, s->rsnxe, s->rsnxe_len);
        len += s->rsnxe_len;
    }
    const uint8_t mfp_active = (s->flags & (SWITCH_A3_SEC_FLAG_MFP_CAP | SWITCH_A3_SEC_FLAG_MFP_REQ)) ? 1u : 0u;
    const uint8_t *spa = (const uint8_t *)bsscfg + 0xde;
    if (switch_a3_sup_init(&s->kex.eapol.sup, s->akm, mfp_active, s->pmk, spa, m2_ies, len, s->wlc) == 0)
        s->sup_active = 1u;
}

static int sec_send_eapol_reply(struct sec_state *s, void *wlc, void *bsscfg, const uint8_t peer_ea[6],
                                const uint8_t *eapol, size_t eapol_len, int exempt_security)
{
    void *pkt = switch_a3_eapol_pktget(wlc, bsscfg, peer_ea, (uint32_t)(14u + eapol_len));
    if (!pkt)
        return 0;
    uint8_t *data = *(uint8_t **)((uint8_t *)pkt + 8);
    sec_copy(data + 14, eapol, eapol_len);
    if (exempt_security) {
        uint32_t *flags = (uint32_t *)((uint8_t *)pkt + 24);
        *flags = (*flags & ~0x30000u) | 0x10000u;
    }
    void *wlcif = *(void **)((uint8_t *)bsscfg + 12);
    switch_a3_sendpkt(wlc, pkt, wlcif);
    ++s->eapol_tx;
    return 1;
}

int switch_a3_eapol_rx_hook(void *wlc, void *scb, void *frminfo)
{
    static const uint8_t llc_eapol[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8e};
    struct sec_state *const s = sec_early.state;
    if (!s || !s->configured || !wlc || !scb || !frminfo)
        goto passthrough;

    void *bsscfg = *(void **)((uint8_t *)scb + 16);
    if (!bsscfg)
        goto passthrough;

    const uint8_t *pbody = *(const uint8_t *const *)((const uint8_t *)frminfo + 4);
    const int32_t body_len = *(const int32_t *)((const uint8_t *)frminfo + 8);
    void *pkt = *(void **)((uint8_t *)frminfo + 20);
    const uint16_t fc = *(const uint16_t *)((const uint8_t *)frminfo + 28);
    if (!pbody || !pkt || body_len <= 12)
        goto passthrough;

    const uint8_t *pkt_data = *(const uint8_t *const *)((const uint8_t *)pkt + 8);
    const uint16_t pkt_len = *(const uint16_t *)((const uint8_t *)pkt + 12);
    const uint16_t pkt_flags = *(const uint16_t *)((const uint8_t *)pkt + 14);
    if (!pkt_data || pbody < pkt_data || (size_t)(pbody - pkt_data) > pkt_len)
        goto passthrough;
    const size_t avail = (size_t)pkt_len - (size_t)(pbody - pkt_data);

    size_t skip = 0;
    if (fc & 0x4000u) {
        if (avail < 4u)
            goto passthrough;
        skip = (pbody[3] & 0x20u) ? 8u : 4u;
    }
    if (avail < skip + 8u || pbody[skip + 6] != 0x88u || pbody[skip + 7] != 0x8eu ||
        !sec_eq(pbody + skip, llc_eapol, 8u))
        goto passthrough;
    /* Split PCIe LFRAGs keep the tail in host DDR; return 0 so wlc_recvdata_ordered pktfetches and re-enters. */
    if ((pkt_flags & 0x2000u) && *(const uint16_t *)((const uint8_t *)pkt + 80) != 0u)
        return 0;
    if (avail < (size_t)body_len || (size_t)body_len < skip + 8u + 99u)
        goto passthrough;

    const uint8_t *eapol = pbody + skip + 8u;
    const size_t eapol_len = (size_t)body_len - skip - 8u;
    if (eapol[1] != 3u)
        goto passthrough;

    ++s->eapol_rx;
    sec_ensure_sup_ready(s, bsscfg);
    if (s->sup_active) {
        const uint8_t *peer_ea = (const uint8_t *)scb + 20;
        struct switch_a3_sup_step *step = &s->kex.eapol.step;
        const int rc = switch_a3_sup_rx(&s->kex.eapol.sup, peer_ea, eapol, eapol_len, sec_now_us(wlc), step);
        if (rc == 0) {
            if (step->reply_len)
                sec_send_eapol_reply(s, wlc, bsscfg, peer_ea, step->reply, step->reply_len, step->exempt_security);
            if (step->has_ptk)
                switch_a3_wpa_plumb_tk(wlc, bsscfg, step->tk, 16u, SEC_CRYPTO_ALGO_AES_CCM, peer_ea);
            if (step->has_gtk) {
                if (!s->keyed)
                    sec_clear_bss_keys(wlc, bsscfg);
                switch_a3_wpa_plumb_gtk(wlc, bsscfg, step->gtk.key, 16u, step->gtk.index, SEC_CRYPTO_ALGO_AES_CCM,
                                        step->gtk.rsc, 1);
            }
            if (step->has_igtk) {
                void *mfp = switch_a3_mfp_handle();
                if (mfp)
                    switch_a3_mfp_igtk_update(mfp, bsscfg, 16, step->igtk.key_id, step->igtk.ipn, step->igtk.key);
            }
            if (step->completed && !s->keyed) {
                s->keyed = 1u;
                sec_emit_sup_event(s, bsscfg, peer_ea, 0u, SWITCH_A3_SUP_REASON_OK);
            }
        } else if (rc == -3 && !s->keyed && !s->sup_failed) {
            s->sup_failed = 1u;
#if DEVELOPMENT || DEBUG
            s->last_fail_stage = 3u;
#endif
            sec_emit_sup_event(s, bsscfg, peer_ea, 1u, SWITCH_A3_SUP_REASON_BAD_KEY);
        }
        switch_a3_zero_secret(step, sizeof *step);
    }
    void *osh = *(void **)((uint8_t *)wlc + 4);
    if (osh && pkt)
        switch_a3_sec_pktfree(osh, pkt, 0);
    return 1;
passthrough:
    return switch_a3_orig_rx_eapol(wlc, scb, frminfo);
}
