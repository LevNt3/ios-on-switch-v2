/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "clock.h"
#include "crypto_rom.h"
#include "mfp.h"
#include "sae.h"
#include "security.h"
#include "supplicant.h"
#include "test_support.h"

SWITCH_A3_CONTROL_RESULTS(8);

static uint8_t fake_wlc[0x700];
static uint8_t fake_osh[16];
static uint8_t fake_wl[16];
static uint8_t fake_bsscfg[0x120];
static uint8_t fake_assoc[0x40];
static uint8_t fake_assoc_timer[16];
static uint8_t fake_scb[0x40];
static uint8_t fake_keys[4][0x40];
static uint8_t fake_pkt[0x60];
static uint8_t fake_frminfo[0x40];
static uint8_t fake_rx_buf[160];

static uint32_t log_key_deletes;
static uint32_t log_passhash_calls;
static uint32_t log_gtk_plumbs;
static uint32_t log_key_deletes_before_gtk;
static uint32_t log_sup_events;
static uint32_t log_last_sup_status;
static uint32_t log_last_sup_reason;
static uint32_t log_assoc_timer_del;
static uint32_t log_assoc_timer_add;
static uint32_t log_assoc_timer_ms;
static void (*saved_work_cb)(void *);
static void *saved_work_arg;
static int stub_sae_start_rc = -1;
static enum switch_a3_sae_action stub_sae_step_act = SWITCH_A3_SAE_ACT_NONE;
static enum switch_a3_sae_action stub_sae_rx_act = SWITCH_A3_SAE_ACT_NONE;
static uint8_t stub_sae_rx_clear_h2e;
static uint8_t stub_sae_rx_bad_key;
static void *log_deleted_keys[8];
static struct switch_a3_sup_step next_sup_step;

#define t_zero switch_test_zero
#define t_copy switch_test_copy

SWITCH_A3_DEFINE_TEST_HEAP(4096)

int switch_a3_clock_read(void *wlc, uint64_t *tsf)
{
    (void)wlc;
    *tsf = 1000u;
    return 0;
}

void switch_a3_zero_secret(void *ptr, size_t len)
{
    t_zero(ptr, len);
}

int32_t switch_a3_mfp_attach(void *wlc)
{
    (void)wlc;
    return 0;
}

void *switch_a3_mfp_handle(void)
{
    return 0;
}

void switch_a3_sae_reset(struct switch_a3_sae_ctx *ctx)
{
    t_zero(ctx, sizeof *ctx);
}

int switch_a3_sae_start(struct switch_a3_sae_ctx *ctx, const uint8_t own_mac[6], const uint8_t peer_mac[6],
                        const uint8_t *ssid, size_t ssid_len, const uint8_t *pass, size_t pass_len, uint8_t h2e,
                        void *rand_ctx)
{
    (void)own_mac;
    (void)peer_mac;
    (void)ssid;
    (void)ssid_len;
    (void)pass;
    (void)pass_len;
    (void)rand_ctx;
    if (stub_sae_start_rc == 0) {
        t_zero(ctx, sizeof *ctx);
        ctx->h2e = h2e;
        ctx->state = SWITCH_A3_SAE_WAIT_PEER_COMMIT;
    }
    return stub_sae_start_rc;
}

enum switch_a3_sae_action switch_a3_sae_step(struct switch_a3_sae_ctx *ctx, uint32_t max_bits,
                                             struct switch_a3_sae_tx *tx)
{
    (void)ctx;
    (void)max_bits;
    (void)tx;
    return stub_sae_step_act;
}

enum switch_a3_sae_action switch_a3_sae_rx(struct switch_a3_sae_ctx *ctx, uint16_t seq, uint16_t status,
                                           const uint8_t *body, size_t body_len, struct switch_a3_sae_tx *tx)
{
    (void)seq;
    (void)status;
    (void)body;
    (void)body_len;
    (void)tx;
    if (stub_sae_rx_clear_h2e)
        ctx->h2e = 0;
    ctx->bad_key = stub_sae_rx_bad_key;
    return stub_sae_rx_act;
}

int switch_a3_sae_retransmit(struct switch_a3_sae_ctx *ctx, struct switch_a3_sae_tx *tx)
{
    (void)ctx;
    (void)tx;
    return 0;
}

void switch_a3_pmksa_clear(struct switch_a3_pmksa_cache *cache)
{
    t_zero(cache, sizeof *cache);
}

void switch_a3_pmksa_store(struct switch_a3_pmksa_cache *cache, const uint8_t bssid[6], const uint8_t pmkid[16],
                           const uint8_t pmk[32])
{
    (void)cache;
    (void)bssid;
    (void)pmkid;
    (void)pmk;
}

const struct switch_a3_pmksa_entry *switch_a3_pmksa_find(const struct switch_a3_pmksa_cache *cache,
                                                         const uint8_t bssid[6])
{
    (void)cache;
    (void)bssid;
    return 0;
}

int switch_a3_rom_do_passhash(struct switch_a3_rom_passhash *ph, int iters)
{
    (void)iters;
    ++log_passhash_calls;
    if (ph->count > 2)
        return -1;
    if (ph->count == 1) {
        for (unsigned i = 0; i < 20; ++i)
            ph->output[i] = (uint8_t)(0xa0u + i);
        ph->count = 2;
        ph->iters = 0;
        return 1;
    }
    for (unsigned i = 0; i < 20; ++i)
        ph->output[20 + i] = (uint8_t)(0xb4u + i);
    ph->count = 3;
    ph->iters = 0;
    return 0;
}

void switch_a3_sup_wipe(struct switch_a3_sup_ctx *ctx)
{
    t_zero(ctx, sizeof *ctx);
}

int switch_a3_sup_init(struct switch_a3_sup_ctx *ctx, uint8_t akm, uint8_t mfp_active, const uint8_t pmk[32],
                       const uint8_t spa[6], const uint8_t *m2_ies, size_t m2_ies_len, void *rand_ctx)
{
    t_zero(ctx, sizeof *ctx);
    ctx->active = 1;
    ctx->akm = akm;
    ctx->mfp_active = mfp_active;
    (void)pmk;
    (void)spa;
    (void)m2_ies;
    (void)m2_ies_len;
    (void)rand_ctx;
    return 0;
}

int switch_a3_sup_rx(struct switch_a3_sup_ctx *ctx, const uint8_t peer_mac[6], const uint8_t *eapol, size_t eapol_len,
                     uint32_t now_us, struct switch_a3_sup_step *step)
{
    (void)ctx;
    (void)peer_mac;
    (void)eapol;
    (void)eapol_len;
    (void)now_us;
    t_copy(step, &next_sup_step, sizeof *step);
    return 0;
}

int32_t switch_a3_iem_add_build_fn_mft(void *iemi, uint16_t fstbmp, uint8_t tag, void *calc_fn, void *build_fn,
                                       void *ctx)
{
    (void)iemi;
    (void)fstbmp;
    (void)tag;
    (void)calc_fn;
    (void)build_fn;
    (void)ctx;
    return 0;
}

void *switch_a3_wl_init_timer(void *wl, void (*fn)(void *), void *arg, const char *name)
{
    (void)wl;
    (void)name;
    saved_work_cb = fn;
    saved_work_arg = arg;
    return fake_wl;
}

void switch_a3_wl_add_timer(void *wl, void *timer, uint32_t ms, int periodic)
{
    (void)wl;
    (void)periodic;
    if (timer == fake_assoc_timer) {
        ++log_assoc_timer_add;
        log_assoc_timer_ms = ms;
    }
}

int switch_a3_wl_del_timer(void *wl, void *timer)
{
    (void)wl;
    if (timer == fake_assoc_timer)
        ++log_assoc_timer_del;
    return 0;
}

void *switch_a3_frame_get_mgmt(void *wlc, uint16_t fc, const uint8_t *da, const uint8_t *sa, const uint8_t *bssid,
                               uint32_t body_len, uint8_t **pbody)
{
    (void)wlc;
    (void)fc;
    (void)da;
    (void)sa;
    (void)bssid;
    (void)body_len;
    (void)pbody;
    return 0;
}

int switch_a3_queue_80211_frag(void *wlc, void *pkt, void *qi, void *scb, void *bsscfg, int short_preamble, void *key,
                               uint32_t rate)
{
    (void)wlc;
    (void)pkt;
    (void)qi;
    (void)scb;
    (void)bsscfg;
    (void)short_preamble;
    (void)key;
    (void)rate;
    return 0;
}

void *switch_a3_orig_sendauth(void *bsscfg, const uint8_t *da, void *bi, void *scb, uint16_t alg, uint16_t seq,
                              uint16_t status, void *key, void *challenge, int short_preamble)
{
    (void)bsscfg;
    (void)da;
    (void)bi;
    (void)scb;
    (void)alg;
    (void)seq;
    (void)status;
    (void)key;
    (void)challenge;
    (void)short_preamble;
    return 0;
}

void switch_a3_auth_complete(void *bsscfg, uint32_t status, const uint8_t *bssid, uint32_t auth_status,
                             uint32_t auth_type)
{
    (void)bsscfg;
    (void)status;
    (void)bssid;
    (void)auth_status;
    (void)auth_type;
}

int switch_a3_orig_rx_eapol(void *wlc, void *scb, void *frminfo)
{
    (void)wlc;
    (void)scb;
    (void)frminfo;
    return -1;
}

void switch_a3_sec_pktfree(void *osh, void *pkt, int send)
{
    (void)osh;
    (void)pkt;
    (void)send;
}

void *switch_a3_eapol_pktget(void *wlc, void *bsscfg, const uint8_t *ea, uint32_t len)
{
    (void)wlc;
    (void)bsscfg;
    (void)ea;
    (void)len;
    return 0;
}

int switch_a3_sendpkt(void *wlc, void *pkt, void *wlcif)
{
    (void)wlc;
    (void)pkt;
    (void)wlcif;
    return 0;
}

void switch_a3_wpa_plumb_tk(void *wlc, void *bsscfg, const uint8_t *tk, uint32_t tk_len, uint32_t cipher,
                            const uint8_t *ea)
{
    (void)wlc;
    (void)bsscfg;
    (void)tk;
    (void)tk_len;
    (void)cipher;
    (void)ea;
}

int switch_a3_key_delete(void *wlc, void *bsscfg, void *key)
{
    if (wlc == fake_wlc && bsscfg == fake_bsscfg && key) {
        if (log_key_deletes < 8u)
            log_deleted_keys[log_key_deletes] = key;
        ++log_key_deletes;
        *(uint32_t *)((uint8_t *)key + 16) = 0u;
    }
    return 0;
}

int switch_a3_wpa_plumb_gtk(void *wlc, void *bsscfg, const uint8_t *gtk, uint32_t gtk_len, uint32_t key_index,
                            uint32_t cipher, const uint8_t *rsc, int primary)
{
    (void)wlc;
    (void)bsscfg;
    (void)gtk;
    (void)cipher;
    (void)rsc;
    (void)primary;
    log_key_deletes_before_gtk = log_key_deletes;
    ++log_gtk_plumbs;
    if (key_index < 4u) {
        *(uint32_t *)(fake_keys[key_index] + 16) = gtk_len;
        *(void **)(fake_bsscfg + 0x6cu + 4u * key_index) = fake_keys[key_index];
    }
    return 0;
}

int switch_a3_mfp_igtk_update(void *mfp, void *bsscfg, int key_len, uint16_t key_id, const uint8_t ipn[6],
                              const uint8_t key[16])
{
    (void)mfp;
    (void)bsscfg;
    (void)key_len;
    (void)key_id;
    (void)ipn;
    (void)key;
    return 0;
}

void switch_a3_bss_mac_event(void *wlc, void *bsscfg, uint32_t msg, const void *addr, uint32_t result, uint32_t status,
                             uint32_t auth_type, void *data, int datalen)
{
    (void)wlc;
    (void)bsscfg;
    (void)msg;
    (void)addr;
    (void)auth_type;
    (void)data;
    (void)datalen;
    log_last_sup_status = result;
    log_last_sup_reason = status;
    ++log_sup_events;
}

uint32_t switch_a3_orig_rsn_calc(void *ctx, void *calc_data)
{
    (void)ctx;
    (void)calc_data;
    return 0;
}

int32_t switch_a3_orig_rsn_build(void *ctx, void *build_data)
{
    (void)ctx;
    (void)build_data;
    return 0;
}

int32_t switch_a3_orig_rsn_parse(void *ctx, void *parse_data)
{
    (void)ctx;
    (void)parse_data;
    return 0;
}

static void t_reset_hw(void)
{
    t_zero(fake_wlc, sizeof fake_wlc);
    t_zero(fake_bsscfg, sizeof fake_bsscfg);
    t_zero(fake_assoc, sizeof fake_assoc);
    t_zero(fake_scb, sizeof fake_scb);
    t_zero(fake_keys, sizeof fake_keys);
    t_zero(fake_pkt, sizeof fake_pkt);
    t_zero(fake_frminfo, sizeof fake_frminfo);
    t_zero(fake_rx_buf, sizeof fake_rx_buf);
    t_zero(&next_sup_step, sizeof next_sup_step);

    *(void **)(fake_wlc + 4) = fake_osh;
    *(void **)(fake_wlc + 8) = fake_wl;
    *(void **)(fake_wlc + 0x26c) = fake_bsscfg;
    *(void **)(fake_bsscfg + 0) = fake_wlc;
    *(void **)(fake_bsscfg + 0x114) = fake_assoc;
    *(void **)(fake_assoc + 0) = fake_assoc_timer;
    fake_bsscfg[6] = 0u;
    *(void **)(fake_scb + 16) = fake_bsscfg;

    static const uint8_t llc_eapol[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8e};
    t_copy(fake_rx_buf, llc_eapol, 8u);
    fake_rx_buf[8] = 2u;
    fake_rx_buf[9] = 3u;

    *(uint8_t **)(fake_pkt + 8) = fake_rx_buf;
    *(uint16_t *)(fake_pkt + 12) = 128u;
    *(uint16_t *)(fake_pkt + 14) = 0u;

    *(uint8_t **)(fake_frminfo + 4) = fake_rx_buf;
    *(int32_t *)(fake_frminfo + 8) = 128;
    *(void **)(fake_frminfo + 20) = fake_pkt;
    *(uint16_t *)(fake_frminfo + 28) = 0x0008u;

    log_key_deletes = 0;
    log_passhash_calls = 0;
    log_gtk_plumbs = 0;
    log_key_deletes_before_gtk = 0;
    log_sup_events = 0;
    log_last_sup_status = 0;
    log_last_sup_reason = 0;
    log_assoc_timer_del = 0;
    log_assoc_timer_add = 0;
    log_assoc_timer_ms = 0;
    stub_sae_start_rc = -1;
    stub_sae_step_act = SWITCH_A3_SAE_ACT_NONE;
    stub_sae_rx_act = SWITCH_A3_SAE_ACT_NONE;
    stub_sae_rx_clear_h2e = 0;
    stub_sae_rx_bad_key = 0;
    t_zero(log_deleted_keys, sizeof log_deleted_keys);

    switch_a3_sec_initialize(fake_wlc);
}

static void t_configure_psk(void)
{
    struct switch_a3_sec_cfg cfg;
    t_zero(&cfg, sizeof cfg);
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof cfg;
    cfg.op = SWITCH_A3_SEC_OP_CONFIGURE;
    cfg.akm = SWITCH_A3_AKM_PSK;
    cfg.flags = SWITCH_A3_SEC_FLAG_PMK_READY;
    cfg.ssid_len = 4u;
    cfg.ssid[0] = 't';
    cfg.key_len = 32u;
    cfg.key[0] = 0x42u;
    cfg.rsn_ie_len = 22u;
    cfg.rsn_ie[0] = 48u;
    cfg.rsn_ie[1] = 20u;
    switch_a3_sec_set(&cfg, sizeof cfg);
}

static uint32_t test_clear_session_deletes_nonzero_bss_keys_only(void)
{
    /* Early attach runs before sec_initialize allocates state; hooks must be NULL-safe. */
    static uint8_t fake_iemi[16];
    *(void **)(fake_wlc + 0x6a4) = fake_iemi;
    SWITCH_REQUIRE(switch_a3_early_attach(fake_wlc) == 0);
    SWITCH_REQUIRE(switch_a3_sec_sae_active() == 0);
    SWITCH_REQUIRE(switch_a3_rsn_calc_hook(0, 0) == 0);
    struct switch_a3_sec_status pre_st;
    SWITCH_REQUIRE(switch_a3_sec_get(&pre_st, sizeof pre_st) == 0 && pre_st.mfp_attached == 1u &&
                   pre_st.rsnxe_registered == 1u && pre_st.active_akm == 0u);
    switch_a3_sec_down();

    t_reset_hw();
    *(uint32_t *)(fake_keys[1] + 16) = 16u;
    *(uint32_t *)(fake_keys[2] + 16) = 0u;
    *(uint32_t *)(fake_keys[3] + 16) = 16u;
    *(void **)(fake_bsscfg + 0x6cu + 4u * 1u) = fake_keys[1];
    *(void **)(fake_bsscfg + 0x6cu + 4u * 2u) = fake_keys[2];
    *(void **)(fake_bsscfg + 0x6cu + 4u * 3u) = fake_keys[3];

    struct switch_a3_sec_cfg cfg;
    t_zero(&cfg, sizeof cfg);
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof cfg;
    cfg.op = SWITCH_A3_SEC_OP_CLEAR;
    SWITCH_REQUIRE(switch_a3_sec_set(&cfg, sizeof cfg) == 0);
    SWITCH_REQUIRE(log_key_deletes == 2u);
    SWITCH_REQUIRE(log_deleted_keys[0] == fake_keys[1] && log_deleted_keys[1] == fake_keys[3]);
    SWITCH_REQUIRE(*(uint32_t *)(fake_keys[1] + 16) == 0u && *(uint32_t *)(fake_keys[3] + 16) == 0u);
    return 0;
}

static uint32_t test_initial_gtk_clears_stale_group_keys_before_plumb(void)
{
    t_reset_hw();
    t_configure_psk();
    log_key_deletes = 0;

    *(uint32_t *)(fake_keys[1] + 16) = 16u;
    *(void **)(fake_bsscfg + 0x6cu + 4u * 1u) = fake_keys[1];

    t_zero(&next_sup_step, sizeof next_sup_step);
    next_sup_step.has_ptk = 1u;
    next_sup_step.has_gtk = 1u;
    next_sup_step.gtk.index = 1u;
    next_sup_step.completed = 1u;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    SWITCH_REQUIRE(log_gtk_plumbs == 1u);
    SWITCH_REQUIRE(log_key_deletes == 1u && log_key_deletes_before_gtk == 1u);
    SWITCH_REQUIRE(log_sup_events == 1u);
    SWITCH_REQUIRE(*(uint32_t *)(fake_keys[1] + 16) == 16u);
    return 0;
}

static uint32_t test_live_gtk_rekey_preserves_existing_keys(void)
{
    t_reset_hw();
    t_configure_psk();
    t_zero(&next_sup_step, sizeof next_sup_step);
    next_sup_step.has_gtk = 1u;
    next_sup_step.gtk.index = 1u;
    next_sup_step.completed = 1u;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);

    log_key_deletes = 0;
    log_gtk_plumbs = 0;
    t_zero(&next_sup_step, sizeof next_sup_step);
    next_sup_step.has_gtk = 1u;
    next_sup_step.gtk.index = 2u;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    SWITCH_REQUIRE(log_gtk_plumbs == 1u);
    SWITCH_REQUIRE(log_key_deletes == 0u);
    return 0;
}

static uint32_t test_down_and_rejoin_clears_stale_same_gtk(void)
{
    t_reset_hw();
    t_configure_psk();
    t_zero(&next_sup_step, sizeof next_sup_step);
    next_sup_step.has_gtk = 1u;
    next_sup_step.gtk.index = 1u;
    next_sup_step.completed = 1u;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    SWITCH_REQUIRE(*(uint32_t *)(fake_keys[1] + 16) == 16u);

    log_key_deletes = 0;
    switch_a3_sec_down();
    SWITCH_REQUIRE(log_key_deletes == 1u);
    SWITCH_REQUIRE(*(uint32_t *)(fake_keys[1] + 16) == 0u);

    t_configure_psk();
    log_key_deletes = 0;
    log_gtk_plumbs = 0;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    SWITCH_REQUIRE(log_gtk_plumbs == 1u && *(uint32_t *)(fake_keys[1] + 16) == 16u);
    return 0;
}

static uint32_t test_rsn_parse_hook_injects_sae_auth(void)
{
    t_reset_hw();
    static const uint8_t pure_sae_rsn[] = {
        0x30, 20,   0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00,
        0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x08, 0xcc, 0x00,
    };
    static const uint8_t psk_only_rsn[] = {
        0x30, 20,   0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00,
        0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x00,
    };
    uint8_t bi[0x98], ft[8], pparm[36], pdata[32];
    t_zero(bi, sizeof bi);
    t_zero(ft, sizeof ft);
    t_zero(pparm, sizeof pparm);
    t_zero(pdata, sizeof pdata);
    *(void **)(ft + 0) = bi;
    *(void **)(pparm + 28) = ft;
    *(void **)(pdata + 0) = pparm;
    *(const uint8_t **)(pdata + 12) = pure_sae_rsn;
    *(uint32_t *)(pdata + 16) = sizeof pure_sae_rsn;

    /* Unconfigured or PSK sessions must not modify bi->wpa.auth. */
    SWITCH_REQUIRE(switch_a3_rsn_parse_hook(0, pdata) == 0 && bi[0x8a] == 0u);
    t_configure_psk();
    SWITCH_REQUIRE(switch_a3_rsn_parse_hook(0, pdata) == 0 && bi[0x8a] == 0u);

    /* SAE session injects WPA2_AUTH_PSK (2) for pure WPA3-SAE RSN IEs. */
    struct switch_a3_sec_cfg cfg;
    t_zero(&cfg, sizeof cfg);
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof cfg;
    cfg.op = SWITCH_A3_SEC_OP_CONFIGURE;
    cfg.akm = SWITCH_A3_AKM_SAE;
    cfg.ssid_len = 4u;
    cfg.ssid[0] = 'z';
    cfg.key_len = 8u;
    cfg.key[0] = 'p';
    cfg.rsn_ie_len = sizeof pure_sae_rsn;
    t_copy(cfg.rsn_ie, pure_sae_rsn, sizeof pure_sae_rsn);
    SWITCH_REQUIRE(switch_a3_sec_set(&cfg, sizeof cfg) == 0);

    SWITCH_REQUIRE(switch_a3_rsn_parse_hook(0, pdata) == 0);
    SWITCH_REQUIRE(bi[0x8a] == 1u && bi[0x8b] == 2u);

    /* Calling again on a transition AP that already has auth 2 must not duplicate it. */
    SWITCH_REQUIRE(switch_a3_rsn_parse_hook(0, pdata) == 0);
    SWITCH_REQUIRE(bi[0x8a] == 1u && bi[0x8b] == 2u);

    /* PSK-only RSN IE must not be touched even during an SAE session. */
    t_zero(bi, sizeof bi);
    *(const uint8_t **)(pdata + 12) = psk_only_rsn;
    *(uint32_t *)(pdata + 16) = sizeof psk_only_rsn;
    SWITCH_REQUIRE(switch_a3_rsn_parse_hook(0, pdata) == 0 && bi[0x8a] == 0u);
    return 0;
}

static void t_configure_sae(uint8_t flags)
{
    struct switch_a3_sec_cfg cfg;
    t_zero(&cfg, sizeof cfg);
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof cfg;
    cfg.op = SWITCH_A3_SEC_OP_CONFIGURE;
    cfg.akm = SWITCH_A3_AKM_SAE;
    cfg.flags = flags;
    cfg.ssid_len = 4u;
    cfg.ssid[0] = 'z';
    cfg.key_len = 8u;
    cfg.key[0] = 'p';
    cfg.rsn_ie_len = 22u;
    cfg.rsn_ie[0] = 48u;
    cfg.rsn_ie[1] = 20u;
    switch_a3_sec_set(&cfg, sizeof cfg);
}

static uint32_t test_sae_extends_assoc_timer_and_clears_retry(void)
{
    t_reset_hw();
    t_configure_sae(SWITCH_A3_SEC_FLAG_SAE_H2E);
    stub_sae_start_rc = 0;
    stub_sae_step_act = SWITCH_A3_SAE_ACT_MORE;
    static const uint8_t ap[6] = {0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    fake_assoc[0x1e] = 3u;
    SWITCH_REQUIRE(switch_a3_auth_tx_hook(fake_bsscfg, ap, 0, fake_scb, 0, 1, 0, 0, 0, 0) == 0);
    SWITCH_REQUIRE(saved_work_cb != 0);
    saved_work_cb(saved_work_arg);
    SWITCH_REQUIRE(log_assoc_timer_del == 1u && log_assoc_timer_add == 1u && log_assoc_timer_ms == 5000u);
    SWITCH_REQUIRE(fake_assoc[0x1e] == 0u);
    return 0;
}

static uint32_t test_sae_commit_vs_confirm_reason_and_h2e_fallback(void)
{
    t_reset_hw();
    t_configure_sae(SWITCH_A3_SEC_FLAG_SAE_H2E);
    stub_sae_start_rc = 0;
    static const uint8_t sta[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t ap[6] = {0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    t_copy(fake_bsscfg + 0xde, sta, 6);
    SWITCH_REQUIRE(switch_a3_auth_tx_hook(fake_bsscfg, ap, 0, fake_scb, 0, 1, 0, 0, 0, 0) == 0);

    uint8_t auth[36];
    t_zero(auth, sizeof auth);
    auth[0] = 0xb0u;
    t_copy(auth + 4, sta, 6);
    t_copy(auth + 10, ap, 6);
    auth[24] = 3u;
    auth[26] = 1u;

    /* H2E -> HnP fallback clears h2e_used in sec_status. */
    stub_sae_rx_clear_h2e = 1u;
    stub_sae_rx_act = SWITCH_A3_SAE_ACT_MORE;
    SWITCH_REQUIRE(switch_a3_sec_rx_auth(fake_wlc, auth, sizeof auth) == 1);
    struct switch_a3_sec_status st;
    SWITCH_REQUIRE(switch_a3_sec_get(&st, sizeof st) == 0 && st.h2e_used == 0u);

    /* Commit failure (bad_key == 0) reports COMMIT_REJECT, not BAD_KEY. */
    stub_sae_rx_clear_h2e = 0u;
    stub_sae_rx_bad_key = 0u;
    stub_sae_rx_act = SWITCH_A3_SAE_ACT_FAIL;
    SWITCH_REQUIRE(switch_a3_sec_rx_auth(fake_wlc, auth, sizeof auth) == 1);
    SWITCH_REQUIRE(log_sup_events == 1u && log_last_sup_status == 1u &&
                   log_last_sup_reason == SWITCH_A3_SUP_REASON_COMMIT_REJECT);

    /* Confirm failure (bad_key == 1) reports BAD_KEY. */
    SWITCH_REQUIRE(switch_a3_auth_tx_hook(fake_bsscfg, ap, 0, fake_scb, 0, 1, 0, 0, 0, 0) == 0);
    stub_sae_rx_bad_key = 1u;
    stub_sae_rx_act = SWITCH_A3_SAE_ACT_FAIL;
    SWITCH_REQUIRE(switch_a3_sec_rx_auth(fake_wlc, auth, sizeof auth) == 1);
    SWITCH_REQUIRE(log_sup_events == 2u && log_last_sup_status == 1u &&
                   log_last_sup_reason == SWITCH_A3_SUP_REASON_BAD_KEY);
    return 0;
}

static uint32_t test_clear_session_resets_counters(void)
{
    t_reset_hw();
    t_configure_psk();
    t_zero(&next_sup_step, sizeof next_sup_step);
    next_sup_step.completed = 1u;
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    struct switch_a3_sec_status st;
    SWITCH_REQUIRE(switch_a3_sec_get(&st, sizeof st) == 0 && st.eapol_rx == 1u);

    struct switch_a3_sec_cfg clr;
    t_zero(&clr, sizeof clr);
    clr.magic = SWITCH_A3_SEC_CFG_MAGIC;
    clr.version = SWITCH_A3_SEC_CFG_VERSION;
    clr.size = sizeof clr;
    clr.op = SWITCH_A3_SEC_OP_CLEAR;
    SWITCH_REQUIRE(switch_a3_sec_set(&clr, sizeof clr) == 0);
    SWITCH_REQUIRE(switch_a3_sec_get(&st, sizeof st) == 0 && st.eapol_rx == 0u && st.eapol_tx == 0u &&
                   st.sae_commits_tx == 0u && st.sae_confirms_tx == 0u);

    /* Non-PMK-ready PSK finishes both ROM passhash blocks in sec_ensure_sup_ready on EAPOL M1. */
    struct switch_a3_sec_cfg pass_cfg;
    t_zero(&pass_cfg, sizeof pass_cfg);
    pass_cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    pass_cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    pass_cfg.size = sizeof pass_cfg;
    pass_cfg.op = SWITCH_A3_SEC_OP_CONFIGURE;
    pass_cfg.akm = SWITCH_A3_AKM_PSK;
    pass_cfg.ssid_len = 4u;
    pass_cfg.ssid[0] = 't';
    pass_cfg.key_len = 8u;
    pass_cfg.key[0] = 'p';
    pass_cfg.rsn_ie_len = 22u;
    pass_cfg.rsn_ie[0] = 48u;
    pass_cfg.rsn_ie[1] = 20u;
    log_passhash_calls = 0;
    SWITCH_REQUIRE(switch_a3_sec_set(&pass_cfg, sizeof pass_cfg) == 0);
    SWITCH_REQUIRE(switch_a3_eapol_rx_hook(fake_wlc, fake_scb, fake_frminfo) == 1);
    SWITCH_REQUIRE(log_passhash_calls == 2u);
    return 0;
}

void switch_control_test_run(void)
{
    switch_control_test_results[0] = test_clear_session_deletes_nonzero_bss_keys_only();
    switch_control_test_results[1] = test_initial_gtk_clears_stale_group_keys_before_plumb();
    switch_control_test_results[2] = test_live_gtk_rekey_preserves_existing_keys();
    switch_control_test_results[3] = test_down_and_rejoin_clears_stale_same_gtk();
    switch_control_test_results[4] = test_rsn_parse_hook_injects_sae_auth();
    switch_control_test_results[5] = test_sae_extends_assoc_timer_and_clears_retry();
    switch_control_test_results[6] = test_sae_commit_vs_confirm_reason_and_h2e_fallback();
    switch_control_test_results[7] = test_clear_session_resets_counters();
    switch_control_test_done = 0x53574133u;
}
