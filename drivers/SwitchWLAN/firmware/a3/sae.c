/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "sae.h"
#include "crypto_rom.h"
#include "util.h"

static __attribute__((noinline)) void sae_hmac1(const uint8_t *key, size_t key_len, const uint8_t *data,
                                                size_t data_len, uint8_t out[32])
{
    const uint8_t *parts[1] = {data};
    const size_t lens[1] = {data_len};
    switch_a3_hmac_sha256_vec(key, key_len, parts, lens, 1, out);
}

static __attribute__((noinline)) void sae_ser_pair(uint8_t *dst, const struct switch_a3_u256 *s,
                                                   const struct switch_a3_p256_point *e)
{
    switch_a3_u256_to_be(dst, s);
    switch_a3_u256_to_be(dst + 32, &e->x);
    switch_a3_u256_to_be(dst + 64, &e->y);
}

static __attribute__((noinline)) const uint8_t *sae_find_ext_ie(const uint8_t *buf, size_t len, uint8_t ext_id,
                                                                size_t *out_len)
{
    size_t off = 0;
    while (off + 2u <= len) {
        const uint8_t id = buf[off];
        const uint8_t elen = buf[off + 1u];
        if (off + 2u + elen > len)
            break;
        if (id == 0xffu && elen >= 2u && buf[off + 2u] == ext_id) {
            *out_len = elen - 1u;
            return buf + off + 3u;
        }
        off += 2u + elen;
    }
    return 0;
}

static void sae_order_macs(const uint8_t a[6], const uint8_t b[6], uint8_t out[12])
{
    const int ge = switch_a3_memcmp(a, b, 6) >= 0;
    switch_a3_memcpy(out, ge ? a : b, 6);
    switch_a3_memcpy(out + 6, ge ? b : a, 6);
}

static int sae_u256_ge_2_lt_r(const struct switch_a3_u256 *v)
{
    if (switch_a3_u256_cmp(v, &switch_a3_p256_r) >= 0)
        return 0;
    uint32_t hi = 0;
    for (unsigned i = 1; i < 8; ++i)
        hi |= v->w[i];
    return hi != 0 || v->w[0] >= 2u;
}

static void sae_rand_scalar(void *rand_ctx, struct switch_a3_u256 *out)
{
    uint8_t buf[32];
    for (;;) {
        switch_a3_rom_getrand(rand_ctx, buf, 32);
        switch_a3_u256_from_be(out, buf);
        if (sae_u256_ge_2_lt_r(out))
            break;
    }
    switch_a3_zero_secret(buf, sizeof buf);
}

__attribute__((noinline)) static void sae_build_commit_frame(const struct switch_a3_sae_ctx *ctx,
                                                             struct switch_a3_sae_tx *tx)
{
    size_t pos = 2u;
    switch_a3_wr16(tx->body, SWITCH_A3_SAE_GROUP_P256);
    if (!ctx->h2e && ctx->token_len) {
        switch_a3_memcpy(tx->body + pos, ctx->token, ctx->token_len);
        pos += ctx->token_len;
    }
    sae_ser_pair(tx->body + pos, &ctx->own_scalar, &ctx->own_element);
    pos += 96u;
    if (ctx->h2e && ctx->token_len && pos + 3u + ctx->token_len <= SWITCH_A3_SAE_MAX_FRAME) {
        tx->body[pos++] = 0xffu;
        tx->body[pos++] = (uint8_t)(1u + ctx->token_len);
        tx->body[pos++] = 93u;
        switch_a3_memcpy(tx->body + pos, ctx->token, ctx->token_len);
        pos += ctx->token_len;
    }
    tx->seq = 1;
    tx->status = ctx->h2e ? SWITCH_A3_SAE_STATUS_H2E : SWITCH_A3_SAE_STATUS_OK;
    tx->len = (uint16_t)pos;
}

__attribute__((noinline)) static void sae_compute_confirm_mac(const uint8_t kck[32], const uint8_t sc[2],
                                                              const struct switch_a3_u256 *s1,
                                                              const struct switch_a3_p256_point *e1,
                                                              const struct switch_a3_u256 *s2,
                                                              const struct switch_a3_p256_point *e2, uint8_t out[32])
{
    uint8_t buf[194];
    buf[0] = sc[0];
    buf[1] = sc[1];
    sae_ser_pair(buf + 2, s1, e1);
    sae_ser_pair(buf + 98, s2, e2);
    sae_hmac1(kck, 32, buf, sizeof buf, out);
}

static void sae_build_confirm_frame(struct switch_a3_sae_ctx *ctx, struct switch_a3_sae_tx *tx)
{
    if (ctx->send_confirm < 0xffffu)
        ++ctx->send_confirm;
    switch_a3_wr16(tx->body, ctx->send_confirm);
    sae_compute_confirm_mac(ctx->kck, tx->body, &ctx->own_scalar, &ctx->own_element, &ctx->peer_scalar,
                            &ctx->peer_element, tx->body + 2);
    tx->seq = 2;
    tx->status = SWITCH_A3_SAE_STATUS_OK;
    tx->len = 34;
}

static int sae_verify_confirm(const struct switch_a3_sae_ctx *ctx, const uint8_t *body, size_t body_len)
{
    if (body_len < 34)
        return 0;
    uint8_t expected[32];
    sae_compute_confirm_mac(ctx->kck, body, &ctx->peer_scalar, &ctx->peer_element, &ctx->own_scalar, &ctx->own_element,
                            expected);
    const int ok = switch_a3_ct_equal(expected, body + 2, 32);
    switch_a3_zero_secret(expected, sizeof expected);
    return ok;
}

_Static_assert(offsetof(struct switch_a3_sae_ctx, pmk) == offsetof(struct switch_a3_sae_ctx, kck) + 32,
               "SAE kck/pmk contiguous");
_Static_assert(SWITCH_A3_SAE_DERIVE_K_MUL2 == SWITCH_A3_SAE_DERIVE_K_MUL1 + 1 &&
                   SWITCH_A3_SAE_WAIT_PEER_CONFIRM == SWITCH_A3_SAE_DERIVE_K_MUL1 + 2,
               "SAE confirm-eligible states contiguous");

static __attribute__((noinline)) int sae_derive_keys_from_k(struct switch_a3_sae_ctx *ctx,
                                                            const struct switch_a3_p256_point *k_pt)
{
    if (k_pt->infinity)
        return 0;

    struct {
        uint8_t k_be[32];
        uint8_t keyseed[32];
        uint8_t kck_pmk[64];
    } sec;

    uint8_t scalar_sum_be[32];
    switch_a3_memzero(sec.kck_pmk, 32u);
    switch_a3_u256_to_be(sec.k_be, &k_pt->x);

    const int has_rej = ctx->h2e && ctx->peer_rejected_len;
    sae_hmac1(has_rej ? ctx->peer_rejected : sec.kck_pmk, has_rej ? ctx->peer_rejected_len : 32u, sec.k_be,
              sizeof sec.k_be, sec.keyseed);

    struct switch_a3_u256 sum;
    switch_a3_scalar_add(&sum, &ctx->own_scalar, &ctx->peer_scalar);
    switch_a3_u256_to_be(scalar_sum_be, &sum);

    static const char label[] = "SAE KCK and PMK";
    const int err =
        switch_a3_rom_kdf_sha256(sec.keyseed, (int)sizeof sec.keyseed, (const uint8_t *)label, (int)(sizeof label - 1),
                                 scalar_sum_be, (int)sizeof scalar_sum_be, sec.kck_pmk, (int)sizeof sec.kck_pmk);
    if (!err) {
        switch_a3_memcpy(ctx->kck, sec.kck_pmk, sizeof sec.kck_pmk);
        switch_a3_memcpy(ctx->pmkid, scalar_sum_be, 16);
    }
    switch_a3_zero_secret(&sec, sizeof sec);
    return err == 0;
}

static void sae_begin_commit_mul(struct switch_a3_sae_ctx *ctx)
{
    struct switch_a3_u256 mask;
    for (;;) {
        sae_rand_scalar(ctx->rand_ctx, &ctx->sae_rand);
        sae_rand_scalar(ctx->rand_ctx, &mask);
        switch_a3_scalar_add(&ctx->own_scalar, &ctx->sae_rand, &mask);
        if (sae_u256_ge_2_lt_r(&ctx->own_scalar))
            break;
    }
    switch_a3_p256_mul_init(&ctx->mul, &mask, &ctx->pwe);
    switch_a3_zero_secret(&mask, sizeof mask);
    ctx->state = SWITCH_A3_SAE_DERIVE_COMMIT_MUL;
}

void switch_a3_sae_reset(struct switch_a3_sae_ctx *ctx)
{
    if (ctx)
        switch_a3_zero_secret(ctx, sizeof *ctx);
}

int switch_a3_sae_start(struct switch_a3_sae_ctx *ctx, const uint8_t own_mac[6], const uint8_t peer_mac[6],
                        const uint8_t *ssid, size_t ssid_len, const uint8_t *pass, size_t pass_len, uint8_t h2e,
                        void *rand_ctx)
{
    if (!ctx || !own_mac || !peer_mac || !ssid || !pass || !ssid_len || ssid_len > SWITCH_A3_SAE_MAX_SSID ||
        !pass_len || pass_len > SWITCH_A3_SAE_MAX_PASS)
        return -2;
    switch_a3_sae_reset(ctx);
    ctx->h2e = h2e ? 1u : 0u;
    ctx->ssid_len = (uint8_t)ssid_len;
    ctx->pass_len = (uint8_t)pass_len;
    switch_a3_memcpy(ctx->own_mac, own_mac, 6);
    switch_a3_memcpy(ctx->peer_mac, peer_mac, 6);
    ctx->ssid = ssid;
    ctx->pass = pass;
    ctx->rand_ctx = rand_ctx;
    ctx->hnp_counter = 1;
    ctx->state = ctx->h2e ? SWITCH_A3_SAE_DERIVE_PT : SWITCH_A3_SAE_DERIVE_PWE_HNP;
    return 0;
}

static __attribute__((noinline)) enum switch_a3_sae_action sae_step_pt(struct switch_a3_sae_ctx *ctx)
{
    static const uint8_t info_tpl[25] = "SAE Hash to Element u1 P1";

    struct {
        uint8_t pwd_seed[32];
        uint8_t pwd_val[48];
    } sec;

    uint8_t info[25];
    sae_hmac1(ctx->ssid, ctx->ssid_len, ctx->pass, ctx->pass_len, sec.pwd_seed);

    struct switch_a3_u256 u;
    struct switch_a3_p256_point p[2];
    switch_a3_memcpy(info, info_tpl, sizeof info);
    for (unsigned i = 0; i < 2u; ++i) {
        info[21] = info[24] = (uint8_t)('1' + i);
        switch_a3_hkdf_expand_sha256(sec.pwd_seed, info, sizeof info, sec.pwd_val, sizeof sec.pwd_val);
        switch_a3_u256_reduce_be(&u, sec.pwd_val, sizeof sec.pwd_val, &switch_a3_p256_p);
        switch_a3_p256_sswu(&p[i], &u);
    }

    switch_a3_p256_add(&p[0], &p[0], &p[1]);
    switch_a3_zero_secret(&sec, sizeof sec);
    if (p[0].infinity) {
        ctx->state = SWITCH_A3_SAE_FAILED;
        return SWITCH_A3_SAE_ACT_FAIL;
    }

    sae_order_macs(ctx->own_mac, ctx->peer_mac, info);
    sae_hmac1(sec.pwd_seed, sizeof sec.pwd_seed, info, 12u, sec.pwd_val);

    struct switch_a3_u256 r_minus_1;
    switch_a3_memcpy(&r_minus_1, &switch_a3_p256_r, sizeof r_minus_1);
    --r_minus_1.w[0];
    switch_a3_u256_reduce_be(&u, sec.pwd_val, 32u, &r_minus_1);
    for (unsigned i = 0; i < 8u && !++u.w[i]; ++i) {
    }
    switch_a3_p256_mul_init(&ctx->mul, &u, &p[0]);
    switch_a3_zero_secret(p, sizeof p);
    ctx->state = SWITCH_A3_SAE_DERIVE_PWE_MUL;
    return SWITCH_A3_SAE_ACT_MORE;
}

static __attribute__((noinline)) enum switch_a3_sae_action sae_step_hnp(struct switch_a3_sae_ctx *ctx)
{
    static const char label[] = "SAE Hunting and Pecking";

    struct {
        uint8_t pwd_seed[32];
        uint8_t pwd_val[32];
    } sec;

    uint8_t addrs[12], p_be[32];
    sae_order_macs(ctx->own_mac, ctx->peer_mac, addrs);
    switch_a3_u256_to_be(p_be, &switch_a3_p256_p);

    enum switch_a3_sae_action act = SWITCH_A3_SAE_ACT_MORE;
    for (unsigned tries = 0; tries < 4 && ctx->hnp_counter <= 200; ++tries, ++ctx->hnp_counter) {
        const uint8_t ctr = ctx->hnp_counter;
        const uint8_t *parts[2] = {ctx->pass, &ctr};
        const size_t lens[2] = {ctx->pass_len, 1};
        switch_a3_hmac_sha256_vec(addrs, sizeof addrs, parts, lens, 2, sec.pwd_seed);
        if (switch_a3_rom_kdf_sha256(sec.pwd_seed, (int)sizeof sec.pwd_seed, (const uint8_t *)label,
                                     (int)(sizeof label - 1), p_be, (int)sizeof p_be, sec.pwd_val,
                                     (int)sizeof sec.pwd_val)) {
            ctx->state = SWITCH_A3_SAE_FAILED;
            act = SWITCH_A3_SAE_ACT_FAIL;
            break;
        }
        struct switch_a3_p256_point cand;
        switch_a3_u256_from_be(&cand.x, sec.pwd_val);
        if (switch_a3_u256_cmp(&cand.x, &switch_a3_p256_p) < 0 &&
            switch_a3_p256_eval_y(&cand.y, &cand.x, (uint8_t)(sec.pwd_seed[31] & 1u))) {
            cand.infinity = 0;
            switch_a3_memcpy(&ctx->pwe, &cand, sizeof cand);
            sae_begin_commit_mul(ctx);
            break;
        }
    }
    switch_a3_zero_secret(&sec, sizeof sec);
    if (act == SWITCH_A3_SAE_ACT_MORE && ctx->hnp_counter > 200 && ctx->state == SWITCH_A3_SAE_DERIVE_PWE_HNP) {
        ctx->state = SWITCH_A3_SAE_FAILED;
        return SWITCH_A3_SAE_ACT_FAIL;
    }
    return act;
}

__attribute__((noinline)) enum switch_a3_sae_action switch_a3_sae_step(struct switch_a3_sae_ctx *ctx, uint32_t max_bits,
                                                                       struct switch_a3_sae_tx *tx)
{
    if (!ctx || !max_bits)
        return SWITCH_A3_SAE_ACT_FAIL;
    struct switch_a3_p256_point pt;
    switch (ctx->state) {
    case SWITCH_A3_SAE_DERIVE_PT:
        return sae_step_pt(ctx);
    case SWITCH_A3_SAE_DERIVE_PWE_HNP:
        return sae_step_hnp(ctx);
    case SWITCH_A3_SAE_DERIVE_PWE_MUL:
        if (!switch_a3_p256_mul_step(&ctx->mul, max_bits, &ctx->pwe))
            return SWITCH_A3_SAE_ACT_MORE;
        if (ctx->pwe.infinity)
            goto fail;
        sae_begin_commit_mul(ctx);
        return SWITCH_A3_SAE_ACT_MORE;
    case SWITCH_A3_SAE_DERIVE_COMMIT_MUL:
        if (!switch_a3_p256_mul_step(&ctx->mul, max_bits, &pt))
            return SWITCH_A3_SAE_ACT_MORE;
        switch_a3_p256_neg(&ctx->own_element, &pt);
        ctx->state = SWITCH_A3_SAE_WAIT_PEER_COMMIT;
        if (tx)
            sae_build_commit_frame(ctx, tx);
        return SWITCH_A3_SAE_ACT_TX;
    case SWITCH_A3_SAE_DERIVE_K_MUL1:
        if (!switch_a3_p256_mul_step(&ctx->mul, max_bits, &pt))
            return SWITCH_A3_SAE_ACT_MORE;
        {
            struct switch_a3_p256_point sum;
            switch_a3_p256_add(&sum, &pt, &ctx->peer_element);
            if (sum.infinity)
                goto fail;
            switch_a3_p256_mul_init(&ctx->mul, &ctx->sae_rand, &sum);
            ctx->state = SWITCH_A3_SAE_DERIVE_K_MUL2;
        }
        return SWITCH_A3_SAE_ACT_MORE;
    case SWITCH_A3_SAE_DERIVE_K_MUL2:
        if (!switch_a3_p256_mul_step(&ctx->mul, max_bits, &pt))
            return SWITCH_A3_SAE_ACT_MORE;
        switch_a3_zero_secret(&ctx->mul, sizeof ctx->mul);
        if (!sae_derive_keys_from_k(ctx, &pt))
            goto fail;
        ctx->state = SWITCH_A3_SAE_WAIT_PEER_CONFIRM;
        if (tx)
            sae_build_confirm_frame(ctx, tx);
        if (ctx->has_pending_confirm) {
            ctx->has_pending_confirm = 0;
            if (sae_verify_confirm(ctx, ctx->pending_confirm, sizeof ctx->pending_confirm))
                ctx->state = SWITCH_A3_SAE_ACCEPTED;
        }
        return SWITCH_A3_SAE_ACT_TX;
    case SWITCH_A3_SAE_ACCEPTED:
        return SWITCH_A3_SAE_ACT_DONE;
    case SWITCH_A3_SAE_FAILED:
        return SWITCH_A3_SAE_ACT_FAIL;
    default:
        return SWITCH_A3_SAE_ACT_NONE;
    }
fail:
    ctx->state = SWITCH_A3_SAE_FAILED;
    return SWITCH_A3_SAE_ACT_FAIL;
}

int switch_a3_sae_retransmit(struct switch_a3_sae_ctx *ctx, struct switch_a3_sae_tx *tx)
{
    if (!ctx || !tx)
        return 0;
    if (ctx->state == SWITCH_A3_SAE_WAIT_PEER_COMMIT) {
        sae_build_commit_frame(ctx, tx);
        return 1;
    }
    if (ctx->state == SWITCH_A3_SAE_WAIT_PEER_CONFIRM) {
        sae_build_confirm_frame(ctx, tx);
        return 1;
    }
    return 0;
}

__attribute__((noinline)) enum switch_a3_sae_action switch_a3_sae_rx(struct switch_a3_sae_ctx *ctx, uint16_t seq,
                                                                     uint16_t status, const uint8_t *body,
                                                                     size_t body_len, struct switch_a3_sae_tx *tx)
{
    if (!ctx || !body)
        return SWITCH_A3_SAE_ACT_NONE;

    if (seq == 1u && status == SWITCH_A3_SAE_STATUS_ACT_REQ) {
        if (ctx->state != SWITCH_A3_SAE_WAIT_PEER_COMMIT || body_len < 3u ||
            switch_a3_rd16(body) != SWITCH_A3_SAE_GROUP_P256)
            return SWITCH_A3_SAE_ACT_NONE;
        const uint8_t *tok = body + 2;
        size_t tlen = body_len - 2u;
        if (ctx->h2e) {
            const uint8_t *found = sae_find_ext_ie(tok, tlen, 93u, &tlen);
            if (found)
                tok = found;
        }
        if (!tlen || tlen > SWITCH_A3_SAE_MAX_TOKEN)
            goto fail;
        switch_a3_memcpy(ctx->token, tok, tlen);
        ctx->token_len = (uint8_t)tlen;
        if (tx)
            sae_build_commit_frame(ctx, tx);
        return SWITCH_A3_SAE_ACT_TX;
    }

    if (seq == 1u) {
        if (ctx->state != SWITCH_A3_SAE_WAIT_PEER_COMMIT)
            return SWITCH_A3_SAE_ACT_NONE;
        const uint16_t expected_status = ctx->h2e ? SWITCH_A3_SAE_STATUS_H2E : SWITCH_A3_SAE_STATUS_OK;
        if (status != expected_status) {
            if (ctx->h2e && !ctx->h2e_fallback_tried && (status == 37u || status == 1u)) {
                ctx->h2e = 0u;
                ctx->h2e_fallback_tried = 1u;
                ctx->token_len = 0u;
                ctx->peer_rejected_len = 0u;
                ctx->has_pending_confirm = 0u;
                ctx->hnp_counter = 1u;
                ctx->state = SWITCH_A3_SAE_DERIVE_PWE_HNP;
                return SWITCH_A3_SAE_ACT_MORE;
            }
            goto fail_commit;
        }
        if (body_len < 98u || switch_a3_rd16(body) != SWITCH_A3_SAE_GROUP_P256)
            goto fail_commit;
        struct switch_a3_u256 ps;
        struct switch_a3_p256_point pe;
        switch_a3_u256_from_be(&ps, body + 2);
        switch_a3_u256_from_be(&pe.x, body + 34);
        switch_a3_u256_from_be(&pe.y, body + 66);
        pe.infinity = 0;
        if (!sae_u256_ge_2_lt_r(&ps) || !switch_a3_p256_on_curve(&pe))
            goto fail_commit;
        /* Silently drop reflected Commit frames. */
        if (switch_a3_u256_cmp(&ps, &ctx->own_scalar) == 0 && switch_a3_u256_cmp(&pe.x, &ctx->own_element.x) == 0 &&
            switch_a3_u256_cmp(&pe.y, &ctx->own_element.y) == 0)
            return SWITCH_A3_SAE_ACT_NONE;
        switch_a3_memcpy(&ctx->peer_scalar, &ps, sizeof ps);
        switch_a3_memcpy(&ctx->peer_element, &pe, sizeof pe);
        if (ctx->h2e && body_len > 98u) {
            ctx->peer_rejected_len = 0;
            size_t rlen = 0;
            const uint8_t *rej = sae_find_ext_ie(body + 98, body_len - 98u, 92u, &rlen);
            if (rej && rlen >= 2u && !(rlen & 1u) && rlen <= SWITCH_A3_SAE_MAX_REJECTED) {
                switch_a3_memcpy(ctx->peer_rejected, rej, rlen);
                ctx->peer_rejected_len = (uint8_t)rlen;
            }
        }
        switch_a3_p256_mul_init(&ctx->mul, &ctx->peer_scalar, &ctx->pwe);
        ctx->state = SWITCH_A3_SAE_DERIVE_K_MUL1;
        return SWITCH_A3_SAE_ACT_MORE;
    }

    if (seq == 2u) {
        if ((unsigned)(ctx->state - SWITCH_A3_SAE_DERIVE_K_MUL1) > 2u)
            return SWITCH_A3_SAE_ACT_NONE;
        if (status != SWITCH_A3_SAE_STATUS_OK || body_len < 34u) {
            ctx->bad_key = (status != SWITCH_A3_SAE_STATUS_OK) ? 1u : 0u;
            goto fail;
        }
        if (ctx->state != SWITCH_A3_SAE_WAIT_PEER_CONFIRM) {
            switch_a3_memcpy(ctx->pending_confirm, body, 34);
            ctx->has_pending_confirm = 1;
            return SWITCH_A3_SAE_ACT_NONE;
        }
        if (!sae_verify_confirm(ctx, body, body_len)) {
            ctx->bad_key = 1u;
            goto fail;
        }
        ctx->state = SWITCH_A3_SAE_ACCEPTED;
        return SWITCH_A3_SAE_ACT_DONE;
    }

    return SWITCH_A3_SAE_ACT_NONE;
fail_commit:
    ctx->bad_key = 0u;
fail:
    ctx->state = SWITCH_A3_SAE_FAILED;
    return SWITCH_A3_SAE_ACT_FAIL;
}

void switch_a3_pmksa_clear(struct switch_a3_pmksa_cache *cache)
{
    if (cache)
        switch_a3_zero_secret(cache, sizeof *cache);
}

const struct switch_a3_pmksa_entry *switch_a3_pmksa_find(const struct switch_a3_pmksa_cache *cache,
                                                         const uint8_t bssid[6])
{
    if (!cache || !bssid)
        return 0;
    for (size_t i = 0; i < SWITCH_A3_SAE_PMKSA_SLOTS; ++i) {
        if (cache->entries[i].valid && switch_a3_memcmp(cache->entries[i].bssid, bssid, 6) == 0)
            return &cache->entries[i];
    }
    return 0;
}

void switch_a3_pmksa_store(struct switch_a3_pmksa_cache *cache, const uint8_t bssid[6], const uint8_t pmkid[16],
                           const uint8_t pmk[32])
{
    if (!cache || !bssid || !pmkid || !pmk)
        return;
    const struct switch_a3_pmksa_entry *found = switch_a3_pmksa_find(cache, bssid);
    const size_t next = cache->next_slot % SWITCH_A3_SAE_PMKSA_SLOTS;
    const size_t slot = found ? (size_t)(found - cache->entries) : next;
    struct switch_a3_pmksa_entry *e = &cache->entries[slot];
    e->valid = 1;
    switch_a3_memcpy(e->bssid, bssid, 6);
    switch_a3_memcpy(e->pmkid, pmkid, 16);
    switch_a3_memcpy(e->pmk, pmk, 32);
    if (slot == next)
        cache->next_slot = (uint8_t)((cache->next_slot + 1u) % SWITCH_A3_SAE_PMKSA_SLOTS);
}
