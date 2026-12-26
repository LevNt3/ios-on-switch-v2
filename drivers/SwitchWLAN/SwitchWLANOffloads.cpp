// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <os/log.h>
#include <string.h>
#include "../SwitchSuspend/SwitchWake.h"
#include "SwitchWLANA3.h"
#include "SwitchWLANAwdlRadio.h"
#include "SwitchWLANCore.h"
#include "SwitchWLANNet.h"
#if DEVELOPMENT || DEBUG
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "firmware/a3/image.h"
#endif

namespace {

using swlan::core::kEventsWanted;
using swlan::core::kStatsMs;
using swlan::core::WLC_GET_BSS_INFO;
#if DEVELOPMENT || DEBUG
using swlan::core::WLC_GET_PM;
#endif
using swlan::core::WLC_GET_RATE;
using swlan::core::WLC_GET_VAR;
using swlan::core::WLC_SET_PM;
using swlan::core::WLC_SET_VAR;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
using swlan::core::kStatsQuietMs;
using swlan::core::kStatsTrickleFrames;
#endif

#if DEVELOPMENT || DEBUG
void appendAt(size_t &at, size_t cap, int k)
{
    if (k > 0)
        at += static_cast<size_t>(k);
    if (at > cap)
        at = cap;
}
#endif

void setAwakeFilters(SwitchWLAN *self, unsigned count, bool enable)
{
    for (unsigned i = 0; i < count; ++i) {
        uint8_t enBuf[SWLAN_PKT_FILTER_ENABLE_SIZE];
        swlan_pkt_filter_enable_encode(enBuf, swlan_pkt_filter_awake_id(i), enable);
        self->setVarAsync("pkt_filter_enable", enBuf, sizeof(enBuf));
    }
}

void applyLinkRate(SwitchWLAN *s, bool ok, const uint8_t *r, size_t n, uint32_t bwMhz, const swlan_peer &ap,
                   bool *outHaveRate, uint32_t *outRateKbps, uint32_t *outBest)
{
    const uint32_t raw = ok && n >= 4 ? swlan::le32(r) : 0u;
    const bool haveRate = raw != 0u && raw <= 20000u;
    const uint32_t rateKbps = haveRate ? raw * 500u : 0u;
    const uint32_t best = swlan_link_best_kbps(&ap, static_cast<uint16_t>(bwMhz));
    s->linkBestKbps_ = best;
    if (haveRate || best) {
        const uint32_t txKbps = haveRate ? rateKbps : best;
        const uint32_t rxKbps = best ? best : rateKbps;
        s->status_.tx_rate_kbps = txKbps;
        s->status_.rx_rate_kbps = rxKbps;
        s->publishRates(txKbps, rxKbps);
    }
    if (s->status_.state == SWLAN_STA_UP)
        switch_wlan_net_lqm(s->status_.signal_dbm);
    if (outHaveRate)
        *outHaveRate = haveRate;
    if (outRateKbps)
        *outRateKbps = rateKbps;
    if (outBest)
        *outBest = best;
}

bool applyStaInfoReply(SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *r, size_t n, bool checkFwZero, swlan_sta &sta)
{
    if (!ok || !r) {
        if (!checkFwZero || fw != 0) {
            s->staRefused_ = true;
            os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: sta_info not available: %s", s->why_);
        }
        return false;
    }
    if (!swlan_sta_parse(r, n, &sta) || !(sta.have & SWLAN_STA_V3)) {
        s->staRefused_ = true;
        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: sta_info version %u length %u (%zu bytes) not understood", sta.ver,
               sta.len, n);
        return false;
    }
    s->telemetry_.sta = sta;
    s->telemetry_.updatedNs = swlan::nowNs();
    s->telemetry_.valid = true;
    const uint32_t txKbps = sta.tx_rate_kbps ? sta.tx_rate_kbps : s->linkBestKbps_;
    const uint32_t rxKbps = sta.rx_rate_kbps ? sta.rx_rate_kbps : s->linkBestKbps_;
    s->status_.tx_rate_kbps = txKbps;
    s->status_.rx_rate_kbps = rxKbps;
    s->publishRates(txKbps, rxKbps);
    switch_wlan_net_lqm(s->status_.signal_dbm);
    return true;
}

void stepArpHostIp(SwitchWLAN *self, uint32_t gen)
{
    if (!self->up_ || !self->arpoeEnabled_ || self->arpApply_.gen != gen ||
        self->arpApply_.index >= self->arpApply_.count)
        return;
    self->setVarAsync(
        "arp_hostip", &self->arpApply_.ips[self->arpApply_.index], 4,
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const uint32_t g = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
            if (s->arpApply_.gen != g)
                return;
            if (!ok) {
                if (fw != -22)
                    IOLog("SwitchWLAN: arp_hostip[%u] refused: %s\n", s->arpApply_.index, s->why_);
                return;
            }
            ++s->arpApply_.index;
            stepArpHostIp(s, g);
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(gen)));
}

void stepPktFilterInit(SwitchWLAN *self, unsigned index)
{
    if (!self->up_)
        return;
    if (index >= SWLAN_PKT_FILTER_AWAKE_COUNT) {
        self->pktFilterReady_ = true;
        IOLog("SwitchWLAN: RX packet filters armed (%u blacklist rules)\n", SWLAN_PKT_FILTER_AWAKE_COUNT);
        return;
    }
    uint8_t addBuf[SWLAN_PKT_FILTER_MAX_BUF];
    uint32_t id = 0;
    const size_t len = swlan_pkt_filter_awake_encode(index, addBuf, sizeof(addBuf), &id);
    if (!len)
        return;
    self->setVarAsync(
        "pkt_filter_add", addBuf, len,
        [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const unsigned idx = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
            const uint32_t fid = swlan_pkt_filter_awake_id(idx);
            if (!ok) {
                IOLog("SwitchWLAN: pkt_filter id %u refused: %s\n", fid, s->why_);
                setAwakeFilters(s, idx, false);
                return;
            }
            uint8_t enBuf[SWLAN_PKT_FILTER_ENABLE_SIZE];
            swlan_pkt_filter_enable_encode(enBuf, fid, true);
            s->setVarAsync(
                "pkt_filter_enable", enBuf, sizeof(enBuf),
                [](SwitchWLAN *w, bool okEn, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg2) {
                    const unsigned idx2 = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg2));
                    if (!okEn) {
                        IOLog("SwitchWLAN: pkt_filter id %u refused: %s\n", swlan_pkt_filter_awake_id(idx2), w->why_);
                        setAwakeFilters(w, idx2, false);
                        return;
                    }
                    stepPktFilterInit(w, idx2 + 1u);
                },
                arg);
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(index)));
}

#if DEVELOPMENT || DEBUG
struct CoexBringUpCtx {
    char text[640];
    size_t at;
    unsigned stage;
    unsigned index;
};

static const uint32_t kCoexParams[] = {27, 41, 50, 51, 66, 68, 84, 95};

void stepCoexBringUp(SwitchWLAN *self, CoexBringUpCtx *c)
{
    if (!c)
        return;
    if (!self->up_) {
        IOFreeData(c, sizeof(*c));
        return;
    }
    if (c->stage == 0) {
        appendAt(c->at, sizeof(c->text), snprintf(c->text, sizeof(c->text), "SwitchWLAN: coex: firmware btc_mode "));
        self->getVarAsync(
            "btc_mode", 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                auto *ctx = static_cast<CoexBringUpCtx *>(arg);
                if (ok && n >= 4)
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "%u", swlan::le32(r)));
                else
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "-"));
                if (ctx->at < sizeof(ctx->text))
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, ", btc_params"));
                ctx->stage = 1;
                ctx->index = 0;
                stepCoexBringUp(s, ctx);
            },
            c);
        return;
    }
    if (c->stage == 1) {
        if (c->index >= sizeof(kCoexParams) / sizeof(kCoexParams[0]) || c->at >= sizeof(c->text)) {
            if (c->at < sizeof(c->text))
                appendAt(c->at, sizeof(c->text), snprintf(c->text + c->at, sizeof(c->text) - c->at, ", btc_flags 0-8"));
            c->stage = 2;
            c->index = 0;
            stepCoexBringUp(self, c);
            return;
        }
        self->getVarU32Async(
            "btc_params", kCoexParams[c->index], 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                auto *ctx = static_cast<CoexBringUpCtx *>(arg);
                const uint32_t param = kCoexParams[ctx->index];
                if (ctx->at < sizeof(ctx->text)) {
                    if (ok && n >= 4)
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, " %u=%#x", param,
                                          swlan::le32(r)));
                    else
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, " %u=-", param));
                }
                ++ctx->index;
                stepCoexBringUp(s, ctx);
            },
            c);
        return;
    }
    if (c->stage == 2) {
        if (c->index > 8 || c->at >= sizeof(c->text)) {
            c->stage = 3;
            stepCoexBringUp(self, c);
            return;
        }
        self->getVarU32Async(
            "btc_flags", c->index, 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                auto *ctx = static_cast<CoexBringUpCtx *>(arg);
                if (ctx->at < sizeof(ctx->text)) {
                    if (ok && n >= 4)
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, " %u", swlan::le32(r)));
                    else
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, " -"));
                }
                ++ctx->index;
                stepCoexBringUp(s, ctx);
            },
            c);
        return;
    }
    self->getVarAsync(
        "btc_dynctl", 64,
        [](SwitchWLAN *, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
            auto *ctx = static_cast<CoexBringUpCtx *>(arg);
            char profile[200] = "";
            if (ok && r)
                swlan_btc_profile_describe(r, n, profile, sizeof(profile));
            if (ctx->at < sizeof(ctx->text))
                appendAt(ctx->at, sizeof(ctx->text),
                         snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "; %s",
                                  profile[0] ? profile : "btcdyn -"));
            const char *nvram = reinterpret_cast<const char *>(switch_wlan_fw_nvram);
            const size_t nvramLength = static_cast<size_t>(switch_wlan_fw_nvram_size);
            uint32_t flags = 0, flags2 = 0, mux = 0;
            const bool haveFlags = swlan_nvram_value(nvram, nvramLength, "boardflags", &flags);
            const bool haveFlags2 = swlan_nvram_value(nvram, nvramLength, "boardflags2", &flags2);
            const bool haveMux = swlan_nvram_value(nvram, nvramLength, "muxenab", &mux);
            if (ctx->at < sizeof(ctx->text)) {
                appendAt(ctx->at, sizeof(ctx->text),
                         snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at,
                                  "; NVRAM boardflags %#x (BTCOEX %u, FEM_BT shared antenna %u) boardflags2 %#x "
                                  "(BT_SHARE_ANT0 %u, BTCLEGACY %u: %s) muxenab %#x (SECI pins %u)",
                                  haveFlags ? flags : 0, (flags & 0x1) ? 1u : 0u, (flags & 0x400000) ? 1u : 0u,
                                  haveFlags2 ? flags2 : 0, (flags2 & 0x800000) ? 1u : 0u, (flags2 & 0x80) ? 1u : 0u,
                                  (flags2 & 0x80) ? "legacy wires" : "GCI/SECI on the die", haveMux ? mux : 0,
                                  (mux & 0x1000) ? 1u : 0u));
            }
            os_log(OS_LOG_DEFAULT, "%s", ctx->text);
            IOFreeData(ctx, sizeof(*ctx));
        },
        c);
}

struct CoexLogCtx {
    uint32_t value;
    unsigned links;
    uint32_t freqMhz;
};

struct LinkLogCtx {
    char text[700];
    size_t at;
    uint32_t bwMhz;
    unsigned step;
    swlan_peer ap;
};

struct LinkQuerySpec {
    const char *name;
    const char *label;
    uint32_t param;
    bool hasParam;
    bool hex;
};

static const LinkQuerySpec kLinkQueries[] = {
    {"nmode", " nmode", 0, false, false},         {"vhtmode", " vhtmode", 0, false, false},
    {"bw_cap", " bw_cap 2.4 GHz", 2, true, true}, {"bw_cap", " 5 GHz", 1, true, true},
    {"txchain", ", chains tx", 0, false, true},   {"rxchain", " rx", 0, false, true},
    {"ampdu", "; A-MPDU", 0, false, false},       {"ampdu_ba_wsize", " window", 0, false, false},
    {"ampdu_mpdu", " mpdu", 0, false, false},     {"amsdu", ", A-MSDU", 0, false, false},
};

void stepLinkLog(SwitchWLAN *self, LinkLogCtx *c)
{
    if (!c)
        return;
    if (!self->up_) {
        IOFreeData(c, sizeof(*c));
        return;
    }
    if (c->step == 0) {
        self->getVarAsync(
            "chanspec", 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                auto *ctx = static_cast<LinkLogCtx *>(arg);
                swlan_chanspec cs = {};
                const bool haveCs =
                    ok && n >= 4 && swlan_chanspec_decode(static_cast<uint16_t>(swlan::le32(r)), s->iotype_, &cs);
                ctx->bwMhz = haveCs ? cs.bw_mhz : 20u;
                if (haveCs) {
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text, sizeof(ctx->text),
                                      "SwitchWLAN: link: %s channel %u, %u MHz (centre %u), ",
                                      cs.five_ghz ? "5 GHz" : "2.4 GHz", cs.control, cs.bw_mhz, cs.center));
                } else {
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text, sizeof(ctx->text), "SwitchWLAN: link: chanspec %s, ", s->why_));
                }
                ctx->step = 1;
                stepLinkLog(s, ctx);
            },
            c);
        return;
    }
    if (c->step == 1) {
        self->ioctlAsync(
            0, WLC_GET_RATE, nullptr, 0, 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                auto *ctx = static_cast<LinkLogCtx *>(arg);
                bool haveRate = false;
                uint32_t rateKbps = 0, best = 0;
                applyLinkRate(s, ok, r, n, ctx->bwMhz, ctx->ap, &haveRate, &rateKbps, &best);
                char peer[120];
                swlan_peer_describe(&ctx->ap, peer, sizeof(peer));
                if (ctx->at < sizeof(ctx->text)) {
                    if (haveRate)
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "rate %u.%u Mb/s",
                                          rateKbps / 1000u, (rateKbps % 1000u) / 100u));
                    else
                        appendAt(ctx->at, sizeof(ctx->text),
                                 snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "rate -"));
                }
                if (ctx->at < sizeof(ctx->text))
                    appendAt(ctx->at, sizeof(ctx->text),
                             snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at,
                                      " (best both ends allow here %u Mb/s); AP: %s; ours:", best / 1000u, peer));
                ctx->step = 2;
                stepLinkLog(s, ctx);
            },
            c);
        return;
    }
    const unsigned qi = c->step - 2u;
    if (qi >= sizeof(kLinkQueries) / sizeof(kLinkQueries[0])) {
        os_log(OS_LOG_DEFAULT, "%s", c->text);
        IOFreeData(c, sizeof(*c));
        return;
    }
    const LinkQuerySpec &q = kLinkQueries[qi];
    const auto cb = [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
        auto *ctx = static_cast<LinkLogCtx *>(arg);
        const LinkQuerySpec &spec = kLinkQueries[ctx->step - 2u];
        if (ctx->at < sizeof(ctx->text)) {
            if (!ok || n < 4) {
                appendAt(ctx->at, sizeof(ctx->text),
                         snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, "%s -", spec.label));
            } else {
                const uint32_t v = swlan::le32(r);
                appendAt(ctx->at, sizeof(ctx->text),
                         snprintf(ctx->text + ctx->at, sizeof(ctx->text) - ctx->at, spec.hex ? "%s %#x" : "%s %u",
                                  spec.label, v));
            }
        }
        ++ctx->step;
        stepLinkLog(s, ctx);
    };
    if (q.hasParam)
        self->getVarU32Async(q.name, q.param, 4, cb, c);
    else
        self->getVarAsync(q.name, 4, cb, c);
}
#endif

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
struct StatsTickCtx {
    SwitchWLAN::Counts now;
    uint32_t windowMs;
    char out[1024];
    size_t at;
    char ampdu[64];
    unsigned step;
};

void finishStatsTick(SwitchWLAN *self, StatsTickCtx *c)
{
    if (self->up_) {
        const SwitchWLAN::Counts &was = self->lastCounts_;
        const SwitchWLAN::Counts &now = c->now;
        char flags[48], bt[200], links[96];
        swlan_bt_flags_describe(self->btFlags_, flags, sizeof(flags));
        switch_coex_bt state;
        if (switch_bluetooth_coex(&state, links, sizeof(links))) {
            switch_coex_describe(&state, bt, sizeof(bt));
            if (c->at < sizeof(c->out))
                appendAt(c->at, sizeof(c->out),
                         snprintf(c->out + c->at, sizeof(c->out) - c->at, "; BT %s, %s; wifid %s", bt, links, flags));
        } else if (c->at < sizeof(c->out)) {
            appendAt(c->at, sizeof(c->out),
                     snprintf(c->out + c->at, sizeof(c->out) - c->at, "; BT %s; wifid %s",
                              self->btPower_ ? "no client" : "off", flags));
        }
        if (c->at < sizeof(c->out))
            switch_wlan_awdl_stat(c->out + c->at, sizeof(c->out) - c->at);
        char data[400];
        const swlan::DataCounters &d = now.data;
        const swlan::DataCounters &e = was.data;
        const uint64_t rxB = d.rxBytes - e.rxBytes;
        const uint64_t txB = d.txBytes - e.txBytes;
        const uint64_t frames = (d.rxFrames - e.rxFrames) + (d.txDone - e.txDone);
        const uint64_t ms = c->windowMs ? c->windowMs : 1u;
        char rxMbps[16], txMbps[16], perMsi[16], bells[16], reads[16];
        swlan_tenths(rxB * 8, ms * 1000, rxMbps, sizeof(rxMbps));
        swlan_tenths(txB * 8, ms * 1000, txMbps, sizeof(txMbps));
        swlan_tenths(frames, now.msis - was.msis, perMsi, sizeof(perMsi));
        swlan_tenths((d.doorbells - e.doorbells) * 100, frames, bells, sizeof(bells));
        swlan_tenths((d.indexReads - e.indexReads) * 100, frames, reads, sizeof(reads));
        snprintf(data, sizeof(data),
                 "SwitchWLAN: data %u ms: rx %s tx %s Mb/s, %s frames/MSI, per 100 frames %s doorbells %s index reads, "
                 "RX %u/%u posted (%llu reposted), TX %u in flight (peak %u of %u, ran out %llu), en0 "
                 "%u starts %u batches, %u input batches, %s",
                 c->windowMs, rxMbps, txMbps, perMsi, bells, reads, d.rxPosted, self->mb_.rxBufferCount(),
                 static_cast<unsigned long long>(d.rxReposted - e.rxReposted), d.txInFlight, d.txPeak,
                 self->mb_.txBufferCount(), static_cast<unsigned long long>(d.txFull - e.txFull),
                 now.net.tx_starts - was.net.tx_starts, now.net.tx_batches - was.net.tx_batches,
                 now.net.rx_batches - was.net.rx_batches, c->ampdu);
        os_log(OS_LOG_DEFAULT, "%s", c->out);
        os_log(OS_LOG_DEFAULT, "%s", data);
        self->lastCounts_ = now;
    }
    self->statsInFlight_ = false;
    IOFreeData(c, sizeof(*c));
}

void stepStatsTick(SwitchWLAN *self, StatsTickCtx *c)
{
    if (!c)
        return;
    if (!self->up_ || self->sleepPhase_ != SwitchWLAN::SleepPhase::kAwake || self->status_.state != SWLAN_STA_UP) {
        self->statsInFlight_ = false;
        IOFreeData(c, sizeof(*c));
        return;
    }
    if (c->step == 0) {
        c->step = 1;
        if (!self->ampduRefused_) {
            static const char kAmpdu[] = "ampdu";
            self->getVarWithAsync(
                "dump", kAmpdu, sizeof(kAmpdu), 1500,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                    auto *ctx = static_cast<StatsTickCtx *>(arg);
                    uint32_t v[4] = {};
                    static const char *const names[4] = {"txampdu", "txmpdu", "rxampdu", "rxmpdu"};
                    bool found = ok && r != nullptr;
                    for (unsigned i = 0; i < 4 && found; ++i)
                        found = swlan_dump_value(reinterpret_cast<const char *>(r), n, names[i], &v[i]);
                    if (!found) {
                        s->ampduRefused_ = true;
                        char snippet[121] = {};
                        const size_t copy = ok && r ? (n < 120 ? n : 120) : 0;
                        for (size_t i = 0; i < copy; ++i)
                            snippet[i] = (r[i] >= 0x20 && r[i] < 0x7F) ? static_cast<char>(r[i]) : ' ';
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: dump ampdu %s: %s",
                               ok ? "has no txampdu/txmpdu/rxampdu/rxmpdu" : "refused", ok ? snippet : s->why_);
                    } else {
                        if (s->ampduHave_) {
                            char tx[16], rx[16];
                            swlan_tenths(v[1] - s->ampdu_[1], v[0] - s->ampdu_[0], tx, sizeof(tx));
                            swlan_tenths(v[3] - s->ampdu_[3], v[2] - s->ampdu_[2], rx, sizeof(rx));
                            snprintf(ctx->ampdu, sizeof(ctx->ampdu), "A-MPDU tx %s rx %s MPDUs", tx, rx);
                        }
                        memcpy(s->ampdu_, v, sizeof(s->ampdu_));
                        s->ampduHave_ = true;
                    }
                    stepStatsTick(s, ctx);
                },
                c);
            return;
        }
    }
    if (c->step == 1) {
        c->step = 2;
        if (!self->staRefused_) {
            self->getVarWithAsync(
                "sta_info", self->status_.bssid, 6, 256,
                [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                    auto *ctx = static_cast<StatsTickCtx *>(arg);
                    swlan_sta sta = {};
                    if (applyStaInfoReply(s, ok, fw, r, n, false, sta)) {
                        char text[200];
                        swlan_sta_describe(&s->staLast_, &sta, text, sizeof(text));
                        if (text[0] && ctx->at < sizeof(ctx->out))
                            appendAt(ctx->at, sizeof(ctx->out),
                                     snprintf(ctx->out + ctx->at, sizeof(ctx->out) - ctx->at, "; %s", text));
                        s->staLast_ = sta;
                    }
                    stepStatsTick(s, ctx);
                },
                c);
            return;
        }
    }
    if (c->step == 2) {
        c->step = 3;
        if (!self->pmDurRefused_) {
            self->getVarAsync(
                "pm_dur", 4,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                    auto *ctx = static_cast<StatsTickCtx *>(arg);
                    if (ok && r && n >= 4) {
                        const uint32_t pm = swlan::le32(r);
                        s->telemetry_.pmDurMs = pm;
                        if (s->pmDurHave_ && ctx->at < sizeof(ctx->out))
                            appendAt(ctx->at, sizeof(ctx->out),
                                     snprintf(ctx->out + ctx->at, sizeof(ctx->out) - ctx->at, "; PS pm_dur %u (+%d ms)",
                                              pm, static_cast<int>(pm - s->pmDurLast_)));
                        s->pmDurLast_ = pm;
                        s->pmDurHave_ = true;
                    } else {
                        s->pmDurRefused_ = true;
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: pm_dur not available: %s", s->why_);
                    }
                    stepStatsTick(s, ctx);
                },
                c);
            return;
        }
    }
    if (c->step == 3) {
        c->step = 4;
        if (!self->btcStatusRefused_) {
            self->getVarAsync(
                "btc_dynctl_status", 16,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                    auto *ctx = static_cast<StatsTickCtx *>(arg);
                    swlan_btc_status btc;
                    if (ok && r && swlan_btc_status_parse(r, n, &btc)) {
                        char text[96];
                        swlan_btc_status_describe(&btc, text, sizeof(text));
                        if (ctx->at < sizeof(ctx->out))
                            appendAt(ctx->at, sizeof(ctx->out),
                                     snprintf(ctx->out + ctx->at, sizeof(ctx->out) - ctx->at, "; %s", text));
                    } else {
                        s->btcStatusRefused_ = true;
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: btc_dynctl_status not available (%zu bytes): %s", n,
                               s->why_);
                    }
                    stepStatsTick(s, ctx);
                },
                c);
            return;
        }
    }
    if (c->step == 4) {
        c->step = 5;
        if (self->capEn0Offload_ && c->at < sizeof(c->out)) {
            self->getVarAsync(
                SWITCH_A3_EN0_IOVAR, sizeof(switch_a3_en0_stats),
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
                    auto *ctx = static_cast<StatsTickCtx *>(arg);
                    if (ok && r && n >= sizeof(switch_a3_en0_stats) && ctx->at < sizeof(ctx->out)) {
                        switch_a3_en0_stats en0 = {};
                        memcpy(&en0, r, sizeof(en0));
                        appendAt(ctx->at, sizeof(ctx->out),
                                 snprintf(ctx->out + ctx->at, sizeof(ctx->out) - ctx->at, "; en0 ndoe=%u ra=%u mdns=%u",
                                          en0.ns_replied, en0.ra_dropped, en0.mdns_dropped));
                    }
                    finishStatsTick(s, ctx);
                },
                c);
            return;
        }
    }
    finishStatsTick(self, c);
}
#endif

}  // namespace

void SwitchWLAN::btState(uint32_t flags, bool power)
{
    bool changed = false;
    locked([&] {
        changed = flags != btFlags_ || power != btPower_;
        btFlags_ = flags;
        btPower_ = power;
        if (changed) {
            btChanged_ = true;
            triggerDispatch();
        }
    });
    if (!changed)
        return;
    char text[48];
    swlan_bt_flags_describe(flags, text, sizeof(text));
    os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: wifid says Bluetooth %s, %s (flags %#x)", power ? "on" : "off", text,
           flags);
}

void SwitchWLAN::setPowerSave(uint32_t mode)
{
    const bool enabled = mode != 0u;
    locked([&] {
        if (enabled == powerSaveEnabled_)
            return;
        powerSaveEnabled_ = enabled;
        pmChanged_ = true;
        triggerDispatch();
    });
}

void SwitchWLAN::btLinks(unsigned links)
{
    // Lock-free: SwitchBluetooth calls this from its own workloop; never nest workloop gates across drivers.
    const unsigned prev = __atomic_exchange_n(&btLinksAtomic_, links, __ATOMIC_ACQ_REL);
    if (prev == links)
        return;
    __atomic_store_n(&btChangedAtomic_, 1u, __ATOMIC_RELEASE);
    triggerDispatch();
}

void SwitchWLAN::multicast(const uint8_t (*groups)[6], unsigned count, bool all)
{
    if (count > SWLAN_MCAST_MAX) {
        count = 0;
        all = true;
    }
    locked([&] {
        if (count)
            memcpy(mcast_, groups, count * sizeof(mcast_[0]));
        mcastCount_ = count;
        mcastAll_ = all;
        mcastChanged_ = true;
        triggerDispatch();
    });
}

void SwitchWLAN::hostIpv4(const uint32_t *ipsBe, unsigned count)
{
    uint32_t filtered[SWLAN_ARP_HOSTIP_MAX] = {};
    const unsigned n = ipsBe && count ? swlan_arp_filter_ipv4(ipsBe, count, filtered, SWLAN_ARP_HOSTIP_MAX) : 0u;
    locked([&] {
        if (swlan_arp_ipv4_equal(arpIps_, arpIpCount_, filtered, n))
            return;
        if (n)
            memcpy(arpIps_, filtered, n * sizeof(arpIps_[0]));
        arpIpCount_ = n;
        arpChanged_ = true;
        triggerDispatch();
    });
}

void SwitchWLAN::setHostIpv6(const uint8_t (*ips)[16], unsigned count)
{
    uint8_t filtered[SWLAN_ND_HOSTIP_MAX][16] = {};
    unsigned n = 0;
    if (ips) {
        for (unsigned i = 0; i < count && n < SWLAN_ND_HOSTIP_MAX; ++i)
            swlan_nd_ipv6_append(ips[i], filtered, &n, SWLAN_ND_HOSTIP_MAX);
    }
    locked([&] {
        if (swlan_nd_ipv6_equal(hostIpv6_, hostIpv6Count_, filtered, n))
            return;
        if (n)
            memcpy(hostIpv6_, filtered, n * sizeof(hostIpv6_[0]));
        hostIpv6Count_ = n;
        en0OffloadDirty_ = true;
        triggerDispatch();
    });
}

void SwitchWLAN::setWow(bool enabled, uint32_t wakeFlags)
{
    locked([&] {
        wowEnabled_ = enabled;
        wowFlags_ = wakeFlags;
    });
}

void SwitchWLAN::setWowPatterns(const swlan_wow_pattern *patterns, unsigned count)
{
    swlan_wow_pattern next[SWLAN_WOWL_PATTERN_MAX_COUNT] = {};
    unsigned nextCount = 0;
    if (patterns) {
        for (unsigned i = 0; i < count && nextCount < SWLAN_WOWL_PATTERN_MAX_COUNT; ++i) {
            if (patterns[i].len >= 1u && patterns[i].len <= SWLAN_WOWL_PATTERN_MAX_LEN) {
                next[nextCount].len = patterns[i].len;
                memcpy(next[nextCount].bytes, patterns[i].bytes, patterns[i].len);
                ++nextCount;
            }
        }
    }
    locked([&] {
        memset(wowPatterns_, 0, sizeof(wowPatterns_));
        if (nextCount)
            memcpy(wowPatterns_, next, nextCount * sizeof(next[0]));
        wowPatternCount_ = nextCount;
    });
}

void SwitchWLAN::multicastApplyAsync()
{
    uint8_t list[4 + SWLAN_MCAST_MAX * 6];
    const unsigned count = mcastCount_;
    const bool all = mcastAll_;
    if (count)
        memcpy(list + 4, mcast_, static_cast<size_t>(count) * 6);
    mcastChanged_ = false;
    swlan::put32(list, count);
    const uintptr_t packed = (static_cast<uintptr_t>(count) << 1) | (all ? 1u : 0u);
    setVarAsync(
        "mcast_list", list, 4 + static_cast<size_t>(count) * 6,
        [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const auto v = reinterpret_cast<uintptr_t>(arg);
            const unsigned cnt = static_cast<unsigned>(v >> 1);
            bool wantAll = (v & 1u) != 0u;
            if (!ok) {
                IOLog("SwitchWLAN: mcast_list of %u groups refused (%s): every multicast frame passed up\n", cnt,
                      s->why_);
                wantAll = true;
            }
            s->setVarU32Async(
                "allmulti", wantAll ? 1u : 0u,
                [](SwitchWLAN *w, bool okA, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (!okA)
                        IOLog("SwitchWLAN: allmulti refused: %s\n", w->why_);
                });
        },
        reinterpret_cast<void *>(packed));
}

void SwitchWLAN::arpOffloadInitAsync()
{
    arpoeEnabled_ = false;
    ++arpApply_.gen;
    keepAliveActive_ = false;
    wowArpOlSlept_ = false;
    wowPktFilterSlept_ = false;
    wowBcnLiSlept_ = false;
    wowPmSlept_ = false;
    wowKeepAliveSlept_ = false;
    wowKeepAliveMask_ = 0;
    memset(wowTcpka_, 0, sizeof(wowTcpka_));
    wowTcpkaCount_ = 0;
    wowPatternsArmed_ = false;
    setVarU32Async("arpoe", 1u,
                   [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                       if (!ok) {
                           IOLog("SwitchWLAN: ARP offload refused: %s\n", s->why_);
                           return;
                       }
                       s->setVarU32Async(
                           "arp_ol", SWLAN_ARP_OL_AWAKE,
                           [](SwitchWLAN *w, bool okOl, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                               if (!okOl) {
                                   w->setVarU32Async("arpoe", 0u);
                                   IOLog("SwitchWLAN: ARP offload refused: %s\n", w->why_);
                                   return;
                               }
                               w->arpoeEnabled_ = true;
                               IOLog("SwitchWLAN: ARP offload enabled (arp_ol %#x)\n", SWLAN_ARP_OL_AWAKE);
                               w->arpOffloadApplyAsync();
                           });
                   });
}

void SwitchWLAN::arpOffloadApplyAsync()
{
    arpChanged_ = false;
    if (!arpoeEnabled_)
        return;
    const uint32_t gen = ++arpApply_.gen;
    arpApply_.count = arpIpCount_;
    arpApply_.index = 0;
    if (arpApply_.count)
        memcpy(arpApply_.ips, arpIps_, arpApply_.count * sizeof(arpApply_.ips[0]));
    setVarAsync(
        "arp_hostip_clear", nullptr, 0,
        [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const uint32_t g = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
            if (s->arpApply_.gen != g)
                return;
            if (!ok) {
                IOLog("SwitchWLAN: arp_hostip_clear refused: %s\n", s->why_);
                return;
            }
            stepArpHostIp(s, g);
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(gen)));
}

void SwitchWLAN::arpOffloadClearAsync()
{
    ++arpApply_.gen;
    if (!arpoeEnabled_)
        return;
    setVarAsync("arp_hostip_clear", nullptr, 0,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (!ok)
                        IOLog("SwitchWLAN: arp_hostip_clear refused: %s\n", s->why_);
                });
    setVarAsync("arp_table_clear", nullptr, 0,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (!ok)
                        IOLog("SwitchWLAN: arp_table_clear refused: %s\n", s->why_);
                });
}

void SwitchWLAN::en0OffloadSendAsync(const switch_a3_en0_config &cfg, const char *op)
{
    setVarAsync(
        SWITCH_A3_EN0_IOVAR, &cfg, sizeof(cfg),
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            if (!ok && fw != 0 && !s->en0OffloadRefused_) {
                s->en0OffloadRefused_ = true;
                IOLog("SwitchWLAN: %s%s refused: %s\n", SWITCH_A3_EN0_IOVAR, static_cast<const char *>(arg), s->why_);
            }
        },
        const_cast<char *>(op));
}

void SwitchWLAN::en0OffloadApplyAsync()
{
    en0OffloadDirty_ = false;
    if (!capEn0Offload_)
        return;
    switch_a3_en0_config cfg = {};
    if (status_.state == SWLAN_STA_UP) {
        cfg.flags = SWITCH_A3_EN0_OFFLOAD_ALL | (en0WowMode_ ? SWITCH_A3_EN0_OFFLOAD_WOW : 0u);
        cfg.ipv6_count = hostIpv6Count_;
        if (hostIpv6Count_)
            memcpy(cfg.ipv6, hostIpv6_, hostIpv6Count_ * sizeof(cfg.ipv6[0]));
    }
    en0OffloadSendAsync(cfg, "");
}

void SwitchWLAN::en0OffloadClearAsync()
{
    en0WowMode_ = false;
    if (!capEn0Offload_)
        return;
    const switch_a3_en0_config cfg = {};
    en0OffloadSendAsync(cfg, " clear");
}

void SwitchWLAN::pktFilterSetAwakeAsync(bool enable)
{
    setAwakeFilters(this, SWLAN_PKT_FILTER_AWAKE_COUNT, enable);
}

void SwitchWLAN::pktFilterInitAsync()
{
    pktFilterReady_ = false;
    setVarU32Async("pkt_filter_mode", SWLAN_PKT_FILTER_MODE_BLACKLIST,
                   [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                       if (!ok) {
                           IOLog("SwitchWLAN: pkt_filter_mode refused: %s\n", s->why_);
                           return;
                       }
                       stepPktFilterInit(s, 0u);
                   });
}

void SwitchWLAN::pktFilterSuspendAsync()
{
    // Disable blacklist rules before switching to FORWARD_ON_MATCH so wowl_activate preserves bit 0.
    pktFilterSetAwakeAsync(false);
    setVarU32Async("pkt_filter_mode", SWLAN_PKT_FILTER_MODE_WHITELIST);
}

void SwitchWLAN::pktFilterResumeAsync()
{
    setVarU32Async("pkt_filter_mode", SWLAN_PKT_FILTER_MODE_BLACKLIST);
    pktFilterSetAwakeAsync(true);
}

void SwitchWLAN::keepAliveSetAsync(uint32_t periodMs)
{
    if (keepAliveRefused_)
        return;
    if (periodMs == 0u && !keepAliveActive_)
        return;
    uint8_t pkt[SWLAN_MKEEP_ALIVE_SIZE];
    swlan_mkeep_alive_null_encode(pkt, SWLAN_MKEEP_ALIVE_SLOT, periodMs);
    setVarAsync(
        "mkeep_alive", pkt, sizeof(pkt),
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const uint32_t ms = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
            if (!ok) {
                s->keepAliveActive_ = false;
                if (ms != 0u && fw != 0) {
                    s->keepAliveRefused_ = true;
                    IOLog("SwitchWLAN: mkeep_alive (%u ms) refused: %s\n", ms, s->why_);
                }
                return;
            }
            s->keepAliveActive_ = ms != 0u;
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(periodMs)));
}

void SwitchWLAN::bcnLiInitAsync()
{
    const auto logRefused = [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t,
                               void *arg) {
        if (!ok)
            IOLog("SwitchWLAN: %s refused: %s\n", static_cast<const char *>(arg), s->why_);
    };
    setVarU32Async("bcn_li_bcn", SWLAN_BCN_LI_BCN_AWAKE, logRefused, const_cast<char *>("bcn_li_bcn"));
    setVarU32Async("bcn_li_dtim", SWLAN_BCN_LI_DTIM_AWAKE, logRefused, const_cast<char *>("bcn_li_dtim"));
}

void SwitchWLAN::setEventMaskAsync(bool awdl, IoctlDoneFn done, void *ctx)
{
    uint8_t mask[16] = {};
    for (const uint32_t e : kEventsWanted)
        mask[e / 8] |= static_cast<uint8_t>(1u << (e % 8));
    if (awdl) {
        for (unsigned i = 0; i < bcm_awdl_event_count; ++i)
            mask[bcm_awdl_events[i] / 8] |= static_cast<uint8_t>(1u << (bcm_awdl_events[i] % 8u));
    }
    setVarAsync("event_msgs", mask, sizeof(mask), done, ctx);
}

void SwitchWLAN::setMpcAsync(bool enabled)
{
    setVarU32Async(
        "mpc", enabled ? 1u : 0u,
        [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            if (!ok)
                IOLog("SwitchWLAN: mpc %u refused: %s\n", static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg)),
                      s->why_);
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(enabled ? 1u : 0u)));
}

#if DEVELOPMENT || DEBUG
void SwitchWLAN::coexBringUpAsync()
{
    auto *ctx = static_cast<CoexBringUpCtx *>(IOMallocZeroData(sizeof(CoexBringUpCtx)));
    stepCoexBringUp(this, ctx);
}
#endif

void SwitchWLAN::coexConfigureAsync()
{
    getVarAsync(
        "btc_dynctl", 64, [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
            s->btcProfileHave_ = ok && r && n >= sizeof(s->btcProfile_) && r[0] == 1;
            if (s->btcProfileHave_)
                memcpy(s->btcProfile_, r, sizeof(s->btcProfile_));
            s->btcProfileFlags_ = s->btcProfileHave_ ? s->btcProfile_[1] : -1;
            s->btcProfileRefused_ = false;
            s->getVarAsync(
                "btc_mode", 4,
                [](SwitchWLAN *w, bool okM, int16_t, const uint8_t *rm, size_t nm, uint64_t, uint64_t, void *) {
                    if (okM && rm && nm >= 4)
                        w->btcIdleMode_ = swlan::le32(rm);
                    w->btcMode_ = w->btcIdleMode_;
                    w->btcModeRefused_ = false;
                    os_log(OS_LOG_DEFAULT,
                           "SwitchWLAN: coex: dynamic coexistence (btcdyn flags %d) while Bluetooth has no link, off "
                           "with one%s; idle mode %u",
                           w->btcProfileFlags_, w->btcProfileHave_ ? "" : " (no version 1 profile: left as it is)",
                           w->btcIdleMode_);
                    w->coexModeAsync();
                });
        });
}

void SwitchWLAN::coexModeAsync()
{
    const unsigned links = __atomic_load_n(&btLinksAtomic_, __ATOMIC_ACQUIRE);
    const uint32_t freqMhz = status_.state == SWLAN_STA_UP ? status_.freq_mhz : 0u;
    btChanged_ = false;
    switch_wlan_awdl_bt_active(links != 0u ? 1 : 0);
    const bool tdm = links != 0u && swlan_coex_is_2g(freqMhz);
    if (tdm)
        coexProfileAsync(links, freqMhz);
    const uint32_t want = swlan_coex_mode(links, freqMhz, btcIdleMode_);
    if (!btcModeRefused_ && want != btcMode_) {
#if DEVELOPMENT || DEBUG
        auto *ctx = static_cast<CoexLogCtx *>(IOMallocZeroData(sizeof(CoexLogCtx)));
        if (ctx)
            *ctx = {want, links, freqMhz};
        setVarU32Async(
            "btc_mode", want,
            [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                auto *c = static_cast<CoexLogCtx *>(arg);
                if (!ok) {
                    if (fw != 0)
                        s->btcModeRefused_ = true;
                    if (c) {
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: btc_mode %u refused (%s); left at %u", c->value,
                               s->why_, s->btcMode_);
                        IOFreeData(c, sizeof(*c));
                    }
                    return;
                }
                if (c)
                    s->btcMode_ = c->value;
                s->getVarAsync(
                    "btc_mode", 4,
                    [](SwitchWLAN *, bool okR, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg2) {
                        auto *c2 = static_cast<CoexLogCtx *>(arg2);
                        if (!c2)
                            return;
                        const int readBack = okR && r && n >= 4 ? static_cast<int>(swlan::le32(r)) : -1;
                        os_log(OS_LOG_DEFAULT,
                               "SwitchWLAN: coex: btc_mode %u (%s; firmware reads %d): %u Bluetooth link%s, %u MHz",
                               c2->value, c2->value == SWLAN_BTC_FULL_TDM ? "full TDM" : "the firmware's own", readBack,
                               c2->links, c2->links == 1 ? "" : "s", c2->freqMhz);
                        IOFreeData(c2, sizeof(*c2));
                    },
                    c);
            },
            ctx);
#else
        setVarU32Async(
            "btc_mode", want,
            [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                const uint32_t target = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
                if (!ok) {
                    if (fw != 0) {
                        s->btcModeRefused_ = true;
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: btc_mode %u refused (%s); left at %u", target,
                               s->why_, s->btcMode_);
                    }
                    return;
                }
                s->btcMode_ = target;
            },
            reinterpret_cast<void *>(static_cast<uintptr_t>(want)));
#endif
    }
    if (!tdm)
        coexProfileAsync(links, freqMhz);
}

void SwitchWLAN::coexProfileAsync(unsigned links, uint32_t freqMhz)
{
    uint8_t profile[sizeof(btcProfile_)];
    if (!btcProfileHave_ || btcProfileRefused_ ||
        !swlan_btc_profile_for(btcProfile_, sizeof(btcProfile_), links, freqMhz, profile) ||
        profile[1] == btcProfileFlags_)
        return;
#if DEVELOPMENT || DEBUG
    auto *ctx = static_cast<CoexLogCtx *>(IOMallocZeroData(sizeof(CoexLogCtx)));
    if (ctx)
        *ctx = {profile[1], links, freqMhz};
    setVarAsync(
        "btc_dynctl", profile, sizeof(profile),
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            auto *c = static_cast<CoexLogCtx *>(arg);
            if (!ok) {
                if (fw != 0)
                    s->btcProfileRefused_ = true;
                if (c) {
                    os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: btc_dynctl flags %#x refused (%s); left at %d", c->value,
                           s->why_, s->btcProfileFlags_);
                    IOFreeData(c, sizeof(*c));
                }
                return;
            }
            if (c)
                s->btcProfileFlags_ = static_cast<int>(c->value);
            s->getVarAsync(
                "btc_dynctl", 64,
                [](SwitchWLAN *, bool okR, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg2) {
                    auto *c2 = static_cast<CoexLogCtx *>(arg2);
                    if (!c2)
                        return;
                    const int readBack = okR && r && n >= 2 && r[0] == 1 ? r[1] : -1;
                    os_log(OS_LOG_DEFAULT,
                           "SwitchWLAN: coex: dynamic coexistence %s (btcdyn flags %#x, firmware reads %d): %u "
                           "Bluetooth link%s, %u MHz",
                           c2->value ? "on" : "off", c2->value, readBack, c2->links, c2->links == 1 ? "" : "s",
                           c2->freqMhz);
                    IOFreeData(c2, sizeof(*c2));
                },
                c);
        },
        ctx);
#else
    setVarAsync(
        "btc_dynctl", profile, sizeof(profile),
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
            const uint32_t flags = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
            if (!ok) {
                if (fw != 0) {
                    s->btcProfileRefused_ = true;
                    os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: btc_dynctl flags %#x refused (%s); left at %d", flags,
                           s->why_, s->btcProfileFlags_);
                }
                return;
            }
            s->btcProfileFlags_ = static_cast<int>(flags);
        },
        reinterpret_cast<void *>(static_cast<uintptr_t>(profile[1])));
#endif
}

void SwitchWLAN::coexJoinedAsync()
{
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    staLast_ = {};
    ampduHave_ = false;
    pmDurHave_ = false;
#endif
    telemetry_.valid = false;
    pm_ = SWLAN_PM_OFF;
    sleepRetSet_ = false;
    coexModeAsync();
    coexApplyAsync();
}

void SwitchWLAN::coexApplyAsync()
{
    btChanged_ = false;
    pmChanged_ = false;
    const auto applyPm = [](SwitchWLAN *s) {
        const bool power = s->btPower_;
        const bool ps = s->powerSaveEnabled_;
        const uint32_t want = swlan_station_pm(power, ps, s->sleepRetSet_);
        if (want == s->pm_)
            return;
        const uintptr_t packed = (static_cast<uintptr_t>(want) << 1) | (power ? 1u : 0u);
        s->cmdIntAsync(
            WLC_SET_PM, want,
            [](SwitchWLAN *w, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                const auto v = reinterpret_cast<uintptr_t>(arg);
                const uint32_t target = static_cast<uint32_t>(v >> 1);
                if (!ok) {
                    if (fw != 0)
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: PM %u refused: %s", target, w->why_);
                    return;
                }
                w->pm_ = target;
#if DEVELOPMENT || DEBUG
                w->ioctlAsync(
                    0, WLC_GET_PM, nullptr, 0, 4,
                    [](SwitchWLAN *, bool okR, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg2) {
                        const auto v2 = reinterpret_cast<uintptr_t>(arg2);
                        const uint32_t mode = static_cast<uint32_t>(v2 >> 1);
                        const bool btOn = (v2 & 1u) != 0u;
                        const int readBack = okR && r && n >= 4 ? static_cast<int>(swlan::le32(r)) : -1;
                        const char *reason = "off";
                        if (mode == SWLAN_PM_FAST)
                            reason = btOn ? "Bluetooth on" : "host power save";
                        os_log(OS_LOG_DEFAULT, "SwitchWLAN: coex: PM %u (firmware reads %d): %s", mode, readBack,
                               reason);
                    },
                    arg);
#endif
            },
            reinterpret_cast<void *>(packed));
    };
    if ((btPower_ || powerSaveEnabled_) && !sleepRetSet_ && !sleepRetRefused_) {
        uint8_t ext[SWLAN_PM2_SLEEP_RET_EXT_SIZE];
        swlan_pm2_sleep_ret_ext(ext);
        setVarAsync(
            "pm2_sleep_ret_ext", ext, sizeof(ext),
            [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                if (ok) {
                    s->sleepRetSet_ = true;
                } else if (fw != 0) {
                    s->sleepRetRefused_ = true;
                    os_log(OS_LOG_DEFAULT,
                           "SwitchWLAN: coex: pm2_sleep_ret_ext refused (%s); the station stays at PM 0", s->why_);
                }
                reinterpret_cast<void (*)(SwitchWLAN *)>(arg)(s);
            },
            reinterpret_cast<void *>(+applyPm));
        return;
    }
    applyPm(this);
}

void SwitchWLAN::logLinkAsync()
{
#if DEVELOPMENT || DEBUG
    auto *ctx = static_cast<LinkLogCtx *>(IOMallocZeroData(sizeof(LinkLogCtx)));
    if (!ctx)
        return;
    ctx->ap = peer_;
    stepLinkLog(this, ctx);
#else
    getVarAsync(
        "chanspec", 4, [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
            if (!s->up_)
                return;
            swlan_chanspec cs = {};
            const bool haveCs =
                ok && n >= 4 && swlan_chanspec_decode(static_cast<uint16_t>(swlan::le32(r)), s->iotype_, &cs);
            const uint32_t bwMhz = haveCs ? cs.bw_mhz : 20u;
            s->ioctlAsync(
                0, WLC_GET_RATE, nullptr, 0, 4,
                [](SwitchWLAN *w, bool okR, int16_t, const uint8_t *rr, size_t rn, uint64_t, uint64_t, void *arg) {
                    if (!w->up_)
                        return;
                    const uint32_t bw = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
                    applyLinkRate(w, okR, rr, rn, bw, w->peer_, nullptr, nullptr, nullptr);
                },
                reinterpret_cast<void *>(static_cast<uintptr_t>(bwMhz)));
        });
#endif
}

void SwitchWLAN::armStatsTimerLocked()
{
    if (statsTimerArmed_ || !statsTimer_ || !up_ || sleepPhase_ != SleepPhase::kAwake ||
        status_.state != SWLAN_STA_UP || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE))
        return;
#if !((DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO)
    if (staRefused_ && pmDurRefused_)
        return;
#endif
    statsTimerArmed_ = true;
    statsTimer_->setTimeoutMS(kStatsMs);
}

void SwitchWLAN::cancelStatsTimerLocked()
{
    statsTimerArmed_ = false;
    if (statsTimer_)
        statsTimer_->cancelTimeout();
}

void SwitchWLAN::onStatsTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self)
        return;
    self->statsTimerArmed_ = false;
    if (!self->up_ || self->sleepPhase_ != SleepPhase::kAwake || self->status_.state != SWLAN_STA_UP ||
        __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    self->armStatsTimerLocked();
#endif
    self->startStatsTick();
}

void SwitchWLAN::startStatsTick()
{
    if (statsInFlight_ || !up_ || status_.state != SWLAN_STA_UP)
        return;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    Counts now = {};
    now.rx = mb_.framesReceived();
    now.tx = mb_.framesSent();
    now.done = mb_.sendsCompleted();
    now.refused = mb_.sendsRefused();
    now.failed = mb_.sendsFailed();
    now.rxGroup = rxGroup_;
    now.rxUnicast = rxUnicast_;
    now.rxBytes = rxBytes_;
    now.txBytes = txBytes_;
    now.msis = interrupts_;
    now.data = mb_.takeCounters();
    switch_wlan_net_counters(&now.net);

    const Counts &was = lastCounts_;
    const uint64_t nowNs = swlan::nowNs();
    if (!statsSinceNs_)
        statsSinceNs_ = nowNs;
    if (now.rx == was.rx && now.tx == was.tx && now.refused == was.refused &&
        now.net.tx_oversize == was.net.tx_oversize) {
        lastCounts_ = now;
        statsSinceNs_ = nowNs;
        return;
    }
    const bool trouble = now.refused != was.refused || now.failed != was.failed ||
                         now.net.tx_oversize != was.net.tx_oversize || now.net.rx_no_mbuf != was.net.rx_no_mbuf ||
                         now.net.rx_input_errors != was.net.rx_input_errors;
    switch_coex_bt btState;
    char btLinks[96];
    bool btLink = false;
    if (switch_bluetooth_coex(&btState, btLinks, sizeof(btLinks))) {
        btLink = btLinks[0] != '0';
        for (const char *c = btLinks; *c && !btLink; ++c)
            btLink = *c == ',';
    }
    const bool trickle = (now.rx - was.rx) + (now.tx - was.tx) < kStatsTrickleFrames && !btLink;
    if (!trouble && trickle && nowNs - statsSinceNs_ < kStatsQuietMs * 1000000ULL)
        return;
    const uint32_t windowMs = static_cast<uint32_t>((nowNs - statsSinceNs_) / 1000000ULL);
    statsSinceNs_ = nowNs;

    auto *ctx = static_cast<StatsTickCtx *>(IOMallocZeroData(sizeof(StatsTickCtx)));
    if (!ctx)
        return;
    ctx->now = now;
    ctx->windowMs = windowMs;
    snprintf(ctx->ampdu, sizeof(ctx->ampdu), "A-MPDU -");
    const int n = snprintf(
        ctx->out, sizeof(ctx->out),
        "SwitchWLAN: stats %u ms: rx %u (en0 %u: unicast %u group %u, %llu KB, no mbuf %u, input refused %u), "
        "tx %u (%llu KB) done %u failed %u refused %u, oversize %u, %llu MSIs, %d dBm",
        windowMs, now.rx - was.rx, now.net.rx_input - was.net.rx_input, now.rxUnicast - was.rxUnicast,
        now.rxGroup - was.rxGroup, static_cast<unsigned long long>((now.rxBytes - was.rxBytes) / 1024),
        now.net.rx_no_mbuf - was.net.rx_no_mbuf, now.net.rx_input_errors - was.net.rx_input_errors, now.tx - was.tx,
        static_cast<unsigned long long>((now.txBytes - was.txBytes) / 1024), now.done - was.done,
        now.failed - was.failed, now.refused - was.refused, now.net.tx_oversize - was.net.tx_oversize,
        static_cast<unsigned long long>(now.msis - was.msis), static_cast<int>(status_.signal_dbm));
    ctx->at = n > 0 ? static_cast<size_t>(n) : 0;
    if (ctx->at < sizeof(ctx->out) && now.failed != was.failed)
        appendAt(ctx->at, sizeof(ctx->out),
                 snprintf(ctx->out + ctx->at, sizeof(ctx->out) - ctx->at, " (status %u)", mb_.lastFailStatus()));
    statsInFlight_ = true;
    stepStatsTick(this, ctx);
#else
    if (staRefused_ && pmDurRefused_)
        return;
    const uint32_t frames = mb_.framesReceived() + mb_.framesSent();
    if (telemetry_.valid && frames == ratesFrames_) {
        cancelStatsTimerLocked();
        return;
    }
    ratesFrames_ = frames;
    statsInFlight_ = true;
    const auto refreshPmDur = [](SwitchWLAN *s) {
        if (s->pmDurRefused_ || !s->up_ || s->sleepPhase_ != SleepPhase::kAwake || s->status_.state != SWLAN_STA_UP) {
            s->statsInFlight_ = false;
            return;
        }
        s->getVarAsync("pm_dur", 4,
                       [](SwitchWLAN *w, bool ok, int16_t fw, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                           w->statsInFlight_ = false;
                           if (ok && r && n >= 4)
                               w->telemetry_.pmDurMs = swlan::le32(r);
                           else if (fw != 0)
                               w->pmDurRefused_ = true;
                       });
    };
    if (staRefused_) {
        refreshPmDur(this);
        return;
    }
    getVarWithAsync(
        "sta_info", status_.bssid, 6, 256,
        [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *r, size_t n, uint64_t, uint64_t, void *arg) {
            swlan_sta sta = {};
            applyStaInfoReply(s, ok, fw, r, n, true, sta);
            reinterpret_cast<void (*)(SwitchWLAN *)>(arg)(s);
        },
        reinterpret_cast<void *>(+refreshPmDur));
#endif
}

void SwitchWLAN::clearAwdlWake()
{
    if (awdlWakeArmed_) {
        const SleepIoctlScope scope(this);
        switch_wlan_awdl_set_wake(false, 0, 0);
        awdlWakeArmed_ = false;
    }
}

void SwitchWLAN::wowPatternsClearAsync()
{
    uint8_t clr[SWLAN_WOWL_PATTERN_CLR_WIRE];
    swlan_wowl_pattern_clr_encode(clr);
    setVarAsync("wowl_pattern", clr, sizeof(clr));
}

bool SwitchWLAN::systemSleep()
{
    bool running = false;
    bool earlyParked = false;
    bool collectKa = false;
    bool wantMka = false;
    uint8_t srcMac[6] = {};
    locked([&] {
        if (!loop_ || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE))
            return;
        if (!bootReadyOnce_) {
            earlyParked = true;
            bootPublishPending_ = false;
            const bool chipLive = up_ && !gone_ && !halted_ && sleepPhase_ != SleepPhase::kParked;
            cancelAllTimersLocked();
            exitCoalesceLocked(false);
            if (chipLive)
                mb_.disableInterrupts();
            disableMsi();
            up_ = false;
            gone_ = false;
            halted_ = false;
            wowArmed_ = false;
            awdlWakeArmed_ = false;
            bootPhase_ = BootPhase::kIdle;
            sleepPhase_ = SleepPhase::kParked;
            syncTxAccept();
            chip_.cancelBoot();
            pcie_.disableBusMaster();
            pcie_.suspendForWow();
            pcie_.moduleResetLow();
            failAllIoctls();
            sleepDone_ = true;
            return;
        }
        running = true;
        const bool canWow =
            up_ && !gone_ && !halted_ && powerOn_ && wowEnabled_ && (status_.state == SWLAN_STA_UP || awdlActive_);
        if (canWow && status_.state == SWLAN_STA_UP) {
            collectKa = true;
            wantMka = !keepAliveRefused_;
            memcpy(srcMac, chipMac_, sizeof(srcMac));
        }
    });
    if (earlyParked) {
        switch_power_journal("SwitchWLAN: sleep: parked during bring-up");
        return false;
    }
    if (!running) {
        switch_power_journal("SwitchWLAN: sleep: not running");
        return false;
    }

    // Collect BSD keepalives outside SwitchWLAN's workloop gate to avoid blocking or inverting locks with BSD.
    swlan_keepalive_frame kaFrames[SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT] = {};
    unsigned kaFrameCount = 0;
    swlan_tcp_keepalive tcpKa[SWLAN_TCPKA_MAX_SESSIONS] = {};
    unsigned tcpKaCount = 0;
    if (collectKa) {
        const unsigned mkaMax = wantMka ? static_cast<unsigned>(SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT) : 0u;
        kaFrameCount = swlan::net::collect_keepalives(srcMac, mkaMax ? kaFrames : nullptr, mkaMax, tcpKa,
                                                      SWLAN_TCPKA_MAX_SESSIONS, &tcpKaCount);
    }

    bool parked = false;
    bool wow = false;
    bool timedOut = false;
    char skipReason[sizeof(wowSkipReason_)] = {};
#if DEVELOPMENT || DEBUG
    uint32_t wowPm = 0;
    int wowSr = -1;
    uint32_t wowPmcsr = 0xFFFFu;
    bool wowPmeAck = false;
#endif
    locked([&] {
        running = loop_ != nullptr && bootReadyOnce_ && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE);
        if (!running)
            return;
        sleepDone_ = false;
        wowSkipReason_[0] = '\0';
        startSleepFsm(kaFrames, kaFrameCount, tcpKa, tcpKaCount, srcMac);
        const uint64_t deadline = switch_deadline_ms(3000);
        while (!sleepDone_ && gate_->commandSleep(&sleepDone_, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
        }
        if (!sleepDone_) {
            timedOut = true;
            parkFinish(false);
        }
        parked = sleepPhase_ == SleepPhase::kParked;
        wow = parked && wowArmed_;
        memcpy(skipReason, wowSkipReason_, sizeof(skipReason));
#if DEVELOPMENT || DEBUG
        wowPm = pm_;
        wowSr = wowSrState_;
        wowPmcsr = pcie_.wowPmcsr();
        wowPmeAck = pcie_.wowPmeAck();
#endif
    });
    if (timedOut) {
        switch_power_journal("SwitchWLAN: sleep: the radio did not park in 3 s; forced park");
    } else if (!running) {
        switch_power_journal("SwitchWLAN: sleep: not running");
    } else if (parked && wow) {
#if DEVELOPMENT || DEBUG
        switch_power_journal(
            "SwitchWLAN: sleep: WoWLAN armed (PH2, PMC 8, pm=%u sr=%d pme_ack=%u pmcsr=%#x), radio parked", wowPm,
            wowSr, wowPmeAck ? 1u : 0u, wowPmcsr);
#else
        switch_power_journal("SwitchWLAN: sleep: WoWLAN armed (PH2, PMC 8), radio parked");
#endif
    } else if (parked && skipReason[0]) {
        switch_power_journal("SwitchWLAN: sleep: chip let go (%s), radio parked", skipReason);
    } else if (parked) {
        switch_power_journal("SwitchWLAN: sleep: chip let go, radio parked");
    } else {
        switch_power_journal("SwitchWLAN: sleep: the radio did not park in 3 s");
    }
    return wow;
}

void SwitchWLAN::systemWake()
{
    locked([&] {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE))
            return;
        if (sleepPhase_ != SleepPhase::kParked && sleepPhase_ != SleepPhase::kArmWow &&
            sleepPhase_ != SleepPhase::kArmWowD3)
            return;
        stepTimer_->cancelTimeout();
        if (sleepPhase_ == SleepPhase::kParked && wowArmed_) {
            startResumeFromWow();
            return;
        }
        sleepPhase_ = SleepPhase::kAwake;
        syncTxAccept();
        sleepDone_ = true;
        wowArmed_ = false;
        gate_->commandWakeup(&sleepDone_);
        if (!bootReadyOnce_) {
            bootStarted_ = true;
            startBringUp();
            return;
        }
        startRecover(true);
    });
}

void SwitchWLAN::systemShutdown()
{
    if (__atomic_exchange_n(&shutdownDone_, 1u, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&stopping_, 1u, __ATOMIC_RELEASE);
    auto quiesce = [&] {
        bootPublishPending_ = false;
        const bool chipLive = up_ && !gone_ && !halted_ && sleepPhase_ != SleepPhase::kParked;
        cancelAllTimersLocked();
        exitCoalesceLocked(false);
        if (chipLive)
            mb_.disableInterrupts();
        disableMsi();
        up_ = false;
        wowArmed_ = false;
        awdlWakeArmed_ = false;
        bootPhase_ = BootPhase::kIdle;
        sleepPhase_ = SleepPhase::kParked;
        syncTxAccept();
        chip_.cancelBoot();
        pcie_.disableBusMaster();
        pcie_.suspendForWow();
        pcie_.moduleResetLow();
        failAllIoctls();
        sleepDone_ = true;
        if (gate_)
            gate_->commandWakeup(&sleepDone_);
    };
    if (loop_ && gate_ && gate_->getWorkLoop() == loop_)
        locked(quiesce);
    else
        quiesce();
    if (bootPublishCall_)
        thread_call_cancel(bootPublishCall_);
}

void SwitchWLAN::cancelStationOpsForSleep()
{
    if (scanning_) {
        scanning_ = false;
        scanDone_ = true;
        if (status_.state == SWLAN_STA_SCANNING)
            status_.state = SWLAN_STA_IDLE;
        if (scanStationHeld_) {
            scanStationHeld_ = false;
            leaveStationPause();
        }
        const bool wasForJoin = scanForJoin_;
        scanForJoin_ = false;
        if (!wasForJoin && events_ && events_->scan_done)
            events_->scan_done();
    }
    if (joinFsm_->phase != JoinFsm::Phase::kIdle) {
        const bool heldPause = joinFsm_->stationPaused;
        memset(&joinFsm_->params, 0, sizeof(joinFsm_->params));
        memset(&joinFsm_->plan, 0, sizeof(joinFsm_->plan));
        joinFsm_->phase = JoinFsm::Phase::kIdle;
        joinFsm_->stationPaused = false;
        if (heldPause)
            leaveStationPause();
        if (status_.state != SWLAN_STA_UP && status_.state != SWLAN_STA_OFF)
            setStateLocked(SWLAN_STA_IDLE);
        status_.result = SWLAN_RES_FAILED;
        if (events_ && events_->connect_done)
            events_->connect_done(SWLAN_RES_FAILED);
    }
    if (macOp_.phase != MacOpPhase::kIdle || macOpStandalone_) {
        const bool standalone = macOpStandalone_;
        if (macOp_.phase != MacOpPhase::kIdle) {
            memcpy(mac_, chipMac_, 6);
            memcpy(status_.mac, chipMac_, 6);
            if (macOp_.wasUp && status_.state == SWLAN_STA_ASSOC)
                setStateLocked(SWLAN_STA_UP);
        }
        macOp_ = {};
        macOpStandalone_ = false;
        if (standalone)
            leaveStationPause();
    }
    if (a3PausePending_) {
        a3PausePending_ = false;
        a3PauseCb_ = nullptr;
    }
}

void SwitchWLAN::startSleepFsm(const swlan_keepalive_frame *kaFrames, unsigned kaFrameCount,
                               const swlan_tcp_keepalive *tcpKa, unsigned tcpKaCount, const uint8_t srcMac[6])
{
    stepTimer_->cancelTimeout();
    watchdogTimer_->cancelTimeout();
    cancelStatsTimerLocked();
    scanTimer_->cancelTimeout();
    joinTimer_->cancelTimeout();
    landingTimer_->cancelTimeout();
    a3ExpiryTimer_->cancelTimeout();
    awdlTimer_->cancelTimeout();
    cancelStationOpsForSleep();
    exitCoalesceLocked(true);

    const bool canWow =
        up_ && !gone_ && !halted_ && powerOn_ && wowEnabled_ && (status_.state == SWLAN_STA_UP || awdlActive_);
    if (!canWow) {
        snprintf(wowSkipReason_, sizeof(wowSkipReason_), "ineligible up=%u gone=%u halt=%u pwr=%u wow=%u st=%u awdl=%u",
                 up_ ? 1u : 0u, gone_ ? 1u : 0u, halted_ ? 1u : 0u, powerOn_ ? 1u : 0u, wowEnabled_ ? 1u : 0u,
                 static_cast<unsigned>(status_.state), awdlActive_ ? 1u : 0u);
        parkFinish(false);
        return;
    }

    sleepPhase_ = SleepPhase::kArmWow;
    syncTxAccept();
    const SleepIoctlScope sleepScope(this);
    *wowFsm_ = {};
    wowFsm_->staUp = status_.state == SWLAN_STA_UP;
    wowFsm_->awdl = awdlActive_;
    wowFsm_->wowlMask = swlan_wowl_mask(wowFlags_, wowFsm_->staUp && secured_);

    wowPatternsClearAsync();
    wowPatternsArmed_ = false;
    const unsigned patCount =
        wowPatternCount_ < SWLAN_WOWL_PATTERN_MAX_COUNT ? wowPatternCount_ : SWLAN_WOWL_PATTERN_MAX_COUNT;
    for (unsigned i = 0; i < patCount; ++i) {
        uint8_t wire[SWLAN_WOWL_PATTERN_MAX_WIRE];
        const size_t wireLen =
            swlan_wowl_pattern_add_encode(i + 1u, 0u, wowPatterns_[i].bytes, wowPatterns_[i].len, wire, sizeof(wire));
        if (!wireLen)
            continue;
        const uintptr_t tag = (static_cast<uintptr_t>(i + 1u) << 16) | static_cast<uintptr_t>(wowPatterns_[i].len);
        setVarAsync(
            "wowl_pattern", wire, wireLen,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                if (s->sleepPhase_ != SleepPhase::kArmWow)
                    return;
                if (ok) {
                    s->wowPatternsArmed_ = true;
                    s->wowFsm_->wowlMask |= SWLAN_WOWL_NET;
                } else {
                    const auto t = reinterpret_cast<uintptr_t>(arg);
                    IOLog("SwitchWLAN: wowl_pattern[%u] (%u B) refused: %s\n", static_cast<unsigned>(t >> 16),
                          static_cast<unsigned>(t & 0xFFFFu), s->why_);
                }
            },
            reinterpret_cast<void *>(tag));
    }

    wowArpOlSlept_ = false;
    wowPktFilterSlept_ = false;
    wowBcnLiSlept_ = false;
    wowPmSlept_ = false;
    wowKeepAliveSlept_ = false;
    wowKeepAliveMask_ = 0;
    memset(wowTcpka_, 0, sizeof(wowTcpka_));
    wowTcpkaCount_ = 0;
#if DEVELOPMENT || DEBUG
    wowPmDurValid_ = false;
#endif

    if (arpoeEnabled_) {
        setVarU32Async("arp_ol", SWLAN_ARP_OL_WOW,
                       [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                           if (ok && s->sleepPhase_ == SleepPhase::kArmWow)
                               s->wowArpOlSlept_ = true;
                       });
    }
    if (wowFsm_->staUp && capEn0Offload_) {
        en0WowMode_ = true;
        en0OffloadApplyAsync();
    }
    if (pktFilterReady_) {
        pktFilterSuspendAsync();
        wowPktFilterSlept_ = true;
    }
    if (wowFsm_->staUp) {
        // Drop from PM_FAST (2-5 s tail) to PM_MAX so the radio sleeps immediately between DTIM beacons during SC7.
        cmdIntAsync(WLC_SET_PM, SWLAN_PM_MAX,
                    [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                        if (s->sleepPhase_ != SleepPhase::kArmWow)
                            return;
                        if (ok) {
                            s->wowPmSlept_ = true;
                            s->pm_ = SWLAN_PM_MAX;
                        } else {
                            IOLog("SwitchWLAN: WLC_SET_PM %u refused: %s\n", SWLAN_PM_MAX, s->why_);
                        }
                    });
        setVarU32Async("bcn_li_dtim", SWLAN_BCN_LI_DTIM_WOW,
                       [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                           if (ok && s->sleepPhase_ == SleepPhase::kArmWow)
                               s->wowBcnLiSlept_ = true;
                       });

        const bool macMatches = srcMac && memcmp(chipMac_, srcMac, 6) == 0;
        const unsigned tcpCopy =
            macMatches && tcpKa ? (tcpKaCount < SWLAN_TCPKA_MAX_SESSIONS ? tcpKaCount : SWLAN_TCPKA_MAX_SESSIONS) : 0u;
        if (tcpCopy)
            memcpy(wowFsm_->pendingTcp, tcpKa, tcpCopy * sizeof(tcpKa[0]));
        wowFsm_->pendingTcpCount = tcpCopy;
        if (!keepAliveRefused_ && macMatches && kaFrames) {
            for (unsigned i = 0; i < kaFrameCount && i < SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT; ++i) {
                const auto slot = static_cast<uint8_t>(SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST + i);
                const uint32_t periodMs =
                    kaFrames[i].interval_sec ? static_cast<uint32_t>(kaFrames[i].interval_sec) * 1000u : 1000u;
                uint8_t buf[SWLAN_MKEEP_ALIVE_MAX_BUF];
                const size_t len = swlan_mkeep_alive_frame_encode(buf, sizeof(buf), slot, periodMs, kaFrames[i].eth,
                                                                  kaFrames[i].length);
                if (!len)
                    continue;
                const uintptr_t tag = (static_cast<uintptr_t>(slot) << 24) |
                                      (static_cast<uintptr_t>(kaFrames[i].length & 0xFFu) << 16) |
                                      static_cast<uintptr_t>(periodMs & 0xFFFFu);
                setVarAsync(
                    "mkeep_alive", buf, len,
                    [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                        if (s->sleepPhase_ != SleepPhase::kArmWow)
                            return;
                        const auto t = reinterpret_cast<uintptr_t>(arg);
                        const auto sl = static_cast<uint8_t>(t >> 24);
                        if (ok)
                            s->wowKeepAliveMask_ |= static_cast<uint8_t>(1u << sl);
                        else
                            IOLog("SwitchWLAN: mkeep_alive slot %u (%u B) refused: %s\n", sl,
                                  static_cast<unsigned>((t >> 16) & 0xFFu), s->why_);
                    },
                    reinterpret_cast<void *>(tag));
            }
        }
    }
    armWowStepTcpka();
}

void SwitchWLAN::armWowStepTcpka()
{
    if (sleepPhase_ != SleepPhase::kArmWow)
        return;
    const SleepIoctlScope sleepScope(this);
    while (wowFsm_->tcpIndex < wowFsm_->pendingTcpCount && wowTcpkaCount_ < SWLAN_TCPKA_MAX_SESSIONS &&
           !wowFsm_->tcpRefused) {
        uint8_t addWire[SWLAN_TCPKA_CONN_ADD_SIZE];
        if (!swlan_tcpka_conn_add_encode(&wowFsm_->pendingTcp[wowFsm_->tcpIndex], addWire, sizeof(addWire))) {
            ++wowFsm_->tcpIndex;
            continue;
        }
        getVarWithAsync(
            "tcpka_conn_add", addWire, sizeof(addWire), 4,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                if (s->sleepPhase_ != SleepPhase::kArmWow)
                    return;
                const SleepIoctlScope scope(s);
                if (!ok || !r || n < 4) {
                    s->wowFsm_->tcpRefused = true;
                    IOLog("SwitchWLAN: tcpka_conn_add refused: %s\n", s->why_);
                    s->armWowFinalize();
                    return;
                }
                const uint32_t sessId = swlan::le32(r);
                if (sessId == 0u || sessId > SWLAN_TCPKA_MAX_SESSIONS) {
                    s->wowFsm_->tcpRefused = true;
                    IOLog("SwitchWLAN: tcpka_conn_add bad session id %u\n", sessId);
                    s->armWowFinalize();
                    return;
                }
                s->wowFsm_->activeSessId = sessId;
                uint8_t enWire[SWLAN_TCPKA_CONN_ENABLE_SIZE];
                const size_t enLen = swlan_tcpka_conn_enable_encode(sessId, true, enWire, sizeof(enWire));
                if (!enLen) {
                    s->setVarU32Async("tcpka_conn_del", sessId);
                    s->wowFsm_->tcpRefused = true;
                    s->armWowFinalize();
                    return;
                }
                s->getVarWithAsync(
                    "tcpka_conn_enable", enWire, enLen, SWLAN_TCPKA_CONN_ENABLE_SIZE,
                    [](SwitchWLAN *w, bool okEn, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                        if (w->sleepPhase_ != SleepPhase::kArmWow)
                            return;
                        const SleepIoctlScope scope2(w);
                        const uint32_t sid = w->wowFsm_->activeSessId;
                        if (!okEn) {
                            w->setVarU32Async("tcpka_conn_del", sid);
                            w->wowFsm_->tcpRefused = true;
                            IOLog("SwitchWLAN: tcpka_conn_enable(%u) refused: %s\n", sid, w->why_);
                            w->armWowFinalize();
                            return;
                        }
                        w->wowTcpka_[w->wowTcpkaCount_].sessId = sid;
                        w->wowTcpka_[w->wowTcpkaCount_].ka = w->wowFsm_->pendingTcp[w->wowFsm_->tcpIndex];
                        ++w->wowTcpkaCount_;
                        ++w->wowFsm_->tcpIndex;
                        w->armWowStepTcpka();
                    });
            });
        return;
    }
    armWowFinalize();
}

void SwitchWLAN::armWowFinalize()
{
    if (sleepPhase_ != SleepPhase::kArmWow)
        return;
    const SleepIoctlScope sleepScope(this);
    if (wowTcpkaCount_ > 0)
        wowFsm_->wowlMask |= SWLAN_WOWL_TCPKEEP_DATA | SWLAN_WOWL_TCPKEEP_TIME;
    setVarU32Async(
        "wowl", wowFsm_->wowlMask,
        [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
            if (s->sleepPhase_ != SleepPhase::kArmWow)
                return;
            if (!ok) {
                snprintf(s->wowSkipReason_, sizeof(s->wowSkipReason_), "wowl %#x refused: %s", s->wowFsm_->wowlMask,
                         s->why_);
                s->parkFinish(false);
                return;
            }
            const SleepIoctlScope scope(s);
            const auto logWowRefused = [](SwitchWLAN *w, bool okVar, int16_t, const uint8_t *, size_t, uint64_t,
                                          uint64_t, void *arg) {
                if (!okVar)
                    IOLog("SwitchWLAN: %s refused: %s\n", static_cast<const char *>(arg), w->why_);
            };
            if (s->wowFsm_->staUp && s->keepAliveActive_ && !s->keepAliveRefused_) {
                // Pause the 30 s null keepalive while TCP/mkeep_alive offloads keep the association alive;
                // otherwise relax it to 110 s so the radio wakes far less often during SC7.
                const uint32_t period =
                    (s->wowTcpkaCount_ > 0u || s->wowKeepAliveMask_ != 0u) ? 0u : SWLAN_MKEEP_ALIVE_WOW_PERIOD_MS;
                uint8_t pkt[SWLAN_MKEEP_ALIVE_SIZE];
                swlan_mkeep_alive_null_encode(pkt, SWLAN_MKEEP_ALIVE_SLOT, period);
                s->setVarAsync(
                    "mkeep_alive", pkt, sizeof(pkt),
                    [](SwitchWLAN *w, bool okKa, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                        if (okKa && w->sleepPhase_ == SleepPhase::kArmWow)
                            w->wowKeepAliveSlept_ = true;
                    });
            }
            s->setVarU32Async("wowl_gpio", 0u, logWowRefused, const_cast<char *>("wowl_gpio"));
            // wowl_gpiopol=0 sets idle LOW and wake HIGH, matching Tegra PMC wake event 8 (PH2 active-high).
            s->setVarU32Async("wowl_gpiopol", 0u, logWowRefused, const_cast<char *>("wowl_gpiopol"));
            if (!s->srBootOk_ && !s->srRefused_)
                s->setVarU32Async("sr_enable", 1u, logWowRefused, const_cast<char *>("sr_enable"));
            if (s->wowFsm_->awdl) {
                switch_wlan_awdl_set_wake(true, 0, 0);
                s->awdlWakeArmed_ = true;
            }
#if DEVELOPMENT || DEBUG
            if (s->wowFsm_->staUp && !s->pmDurRefused_) {
                s->getVarAsync(
                    "pm_dur", 4,
                    [](SwitchWLAN *w, bool okPm, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                        if (okPm && r && n >= 4 && w->sleepPhase_ == SleepPhase::kArmWow) {
                            w->wowPmDurBefore_ = swlan::le32(r);
                            w->wowPmDurValid_ = true;
                        }
                    });
            }
#endif
            s->setVarU32Async(
                "wowl_activate", 1u,
                [](SwitchWLAN *w, bool okAct, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (w->sleepPhase_ != SleepPhase::kArmWow)
                        return;
                    if (!okAct) {
                        snprintf(w->wowSkipReason_, sizeof(w->wowSkipReason_), "wowl_activate refused: %s", w->why_);
                        w->clearAwdlWake();
                        w->parkFinish(false);
                        return;
                    }
                    w->sleepPhase_ = SleepPhase::kArmWowD3;
                    if (!w->mb_.informD3()) {
                        w->onWowD3Acked();
                        return;
                    }
                    w->stepTimer_->setTimeoutMS(200);
                });
        });
}

void SwitchWLAN::onWowD3Acked()
{
    if (sleepPhase_ != SleepPhase::kArmWowD3)
        return;
    stepTimer_->cancelTimeout();
    if (mb_.dsState() != swlan::Msgbuf::DS_D3_ACKED) {
        snprintf(wowSkipReason_, sizeof(wowSkipReason_), "D3 ack failed (ds=%u)", static_cast<unsigned>(mb_.dsState()));
        clearAwdlWake();
        parkFinish(false);
        return;
    }
    mb_.disableInterrupts();
    disableMsi();
    pcie_.suspendForWow();
    parkFinish(true);
}

void SwitchWLAN::parkFinish(bool wow)
{
    stepTimer_->cancelTimeout();
    ioctlTimer_->cancelTimeout();
    a3ExpiryTimer_->cancelTimeout();
    awdlTimer_->cancelTimeout();
    landingTimer_->cancelTimeout();
    exitCoalesceLocked(false);
    wowArmed_ = wow;
    if (!wow) {
        clearAwdlWake();
        wowPmSlept_ = false;
        wowKeepAliveSlept_ = false;
#if DEVELOPMENT || DEBUG
        wowPmDurValid_ = false;
#endif
        const bool chipLive = up_ && !gone_ && !halted_;
        if (chipLive)
            mb_.disableInterrupts();
        disableMsi();
        sleepPhase_ = SleepPhase::kParked;
        syncTxAccept();
        if (up_)
            lost("system sleep");
        else
            failAllIoctls();
        chip_.cancelBoot();
        pcie_.disableBusMaster();
        pcie_.suspendForWow();
        pcie_.moduleResetLow();
        bootPhase_ = BootPhase::kIdle;
    } else {
        sleepPhase_ = SleepPhase::kParked;
        syncTxAccept();
        failAllIoctls();
    }
    sleepDone_ = true;
    gate_->commandWakeup(&sleepDone_);
}

void SwitchWLAN::fallbackWowResume(const char *why)
{
    if (sleepPhase_ == SleepPhase::kResumeIovars && up_ && !gone_ && !halted_)
        mb_.disableInterrupts();
    wowArmed_ = false;
    awdlWakeArmed_ = false;
    // Run lost() before entering kAwake so it cleans up station/AWDL/offload state without arming kRecoverWait.
    if (up_)
        lost(why);
    else
        failAllIoctls();
    sleepPhase_ = SleepPhase::kAwake;
    syncTxAccept();
    startRecover(true);
}

void SwitchWLAN::startResumeFromWow()
{
    sleepPhase_ = SleepPhase::kResumePcie;
    bootEp_ = {};
    uint32_t waitMs = 0;
    const swlan::StepStatus st = pcie_.startBringUp(bootEp_, why_, sizeof(why_), waitMs, true);
    if (st == swlan::StepStatus::kWaitMs) {
        stepTimer_->setTimeoutMS(waitMs);
        return;
    }
    if (st == swlan::StepStatus::kFailed) {
        IOLog("SwitchWLAN: WoW resume fell back to cold bring-up: %s\n", why_);
        fallbackWowResume("WoW resume PCIe start failed");
        return;
    }
    stepResumeFromWowPcie();
}

void SwitchWLAN::stepResumeFromWowPcie()
{
    if (sleepPhase_ != SleepPhase::kResumePcie)
        return;
    uint32_t waitMs = 0;
    if (bootEp_.vendor == 0) {
        const swlan::StepStatus st = pcie_.step(bootEp_, why_, sizeof(why_), waitMs);
        if (st == swlan::StepStatus::kWaitMs) {
            stepTimer_->setTimeoutMS(waitMs);
            return;
        }
        if (st == swlan::StepStatus::kFailed) {
            IOLog("SwitchWLAN: WoW resume fell back to cold bring-up: %s\n", why_);
            fallbackWowResume("WoW resume PCIe link failed");
            return;
        }
    }
    if (bootEp_.bar0 != ep_.bar0 || bootEp_.bar2 != ep_.bar2) {
        IOLog("SwitchWLAN: WoW resume BARs moved (%#x/%#x); falling back to cold bring-up\n", bootEp_.bar0,
              bootEp_.bar2);
        fallbackWowResume("WoW resume BARs moved");
        return;
    }
    const uint32_t flags = chip_.liveFlags();
    if (flags == 0xFFFFFFFF || (flags & swlan::Chip::kSharedDied) || !pcie_.endpointDecodes()) {
        IOLog("SwitchWLAN: WoW resume chip state lost (flags %#x); falling back to cold bring-up\n", flags);
        fallbackWowResume("WoW resume chip state lost");
        return;
    }
    if (!pcie_.msiEnable(mb_.msiPA(), why_, sizeof(why_))) {
        IOLog("SwitchWLAN: WoW resume MSI failed: %s\n", why_);
        fallbackWowResume("WoW resume MSI failed");
        return;
    }
    attachInterrupt();
    // Endpoint reset/D3 exit resets BAR0's backplane window register; drop the host cache before the first BAR0 write.
    chip_.invalidateWindow();
    mb_.enableInterrupts();
    mb_.informD0();
    sleepPhase_ = SleepPhase::kResumeIovars;
    clearAwdlWake();
    resumeWowFinishIovars();
}

void SwitchWLAN::resumeWowFinishIovars()
{
    const SleepIoctlScope sleepScope(this);
    getVarAsync(
        "wowl_wakeind", 8, [](SwitchWLAN *, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
            if (ok && r && n >= 8) {
                switch_power_journal("SwitchWLAN: WoW wake: pci=%#x ucode=%#x", swlan::le32(r), swlan::le32(r + 4));
            }
        });
    setVarU32Async(
        "wowl_clear", 1u, [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
            if (s->sleepPhase_ != SleepPhase::kResumeIovars)
                return;
            if (!ok) {
                IOLog("SwitchWLAN: WoW resume wowl_clear failed: %s\n", s->why_);
                s->fallbackWowResume("WoW resume wowl_clear failed");
                return;
            }
            {
                const SleepIoctlScope scope(s);
#if DEVELOPMENT || DEBUG
                if (s->wowPmDurValid_ && !s->pmDurRefused_) {
                    const uint32_t before = s->wowPmDurBefore_;
                    s->wowPmDurValid_ = false;
                    s->getVarAsync(
                        "pm_dur", 4,
                        [](SwitchWLAN *, bool okPm, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t,
                           void *arg) {
                            if (okPm && r && n >= 4) {
                                const uint32_t beforeMs = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
                                const uint32_t afterMs = swlan::le32(r);
                                switch_power_journal("SwitchWLAN: WoW pm_dur delta=%u ms (before=%u after=%u)",
                                                     afterMs - beforeMs, beforeMs, afterMs);
                            }
                        },
                        reinterpret_cast<void *>(static_cast<uintptr_t>(before)));
                }
#endif
                if (s->wowPatternsArmed_) {
                    s->wowPatternsClearAsync();
                    s->wowPatternsArmed_ = false;
                }
                s->offloadsResumeFromWowAsync();
                if (s->status_.state == SWLAN_STA_UP) {
                    s->readJoinedBssAsync(
                        [](SwitchWLAN *w, bool okB, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                            w->onReadJoinedBssDone(okB, r, n, [](SwitchWLAN *x, bool parsed, const swlan_bss &joined) {
                                if (!parsed)
                                    return;
                                x->applyJoinedBssStatus(joined, true);
                                __atomic_store_n(&gSwitchWlanInfraFreq, joined.freq_mhz, __ATOMIC_RELEASE);
                                switch_bluetooth_awdl_changed();
                            });
                        });
                }
                s->coexModeAsync();
            }
            s->wowArmed_ = false;
            s->sleepPhase_ = SleepPhase::kAwake;
            s->syncTxAccept();
            s->armWatchdog();
            if (s->status_.state == SWLAN_STA_UP) {
                s->armStatsTimerLocked();
                if (s->events_ && s->events_->tx_ready)
                    s->events_->tx_ready();
            }
            if (s->awdlOpen_) {
                s->scheduleA3Work();
                s->signalAwdlRadio();
            }
            s->triggerDispatch();
        });
}

void SwitchWLAN::offloadsResumeFromWowAsync()
{
    if (wowTcpkaCount_) {
        getVarAsync("tcpka_wake_cause", SWLAN_TCPKA_WAKE_CAUSE_SIZE,
                    [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                        uint32_t wakeSessId = 0, wakeCause = 0;
                        if (ok && r && swlan_tcpka_wake_cause_decode(r, n, &wakeSessId, &wakeCause) &&
                            wakeCause != SWLAN_TCPKA_WAKE_NONE) {
                            IOLog("SwitchWLAN: tcpka wake sess=%u cause=%#x\n", wakeSessId, wakeCause);
                            if (wakeCause == SWLAN_TCPKA_WAKE_TIMEOUT) {
                                for (unsigned i = 0; i < s->wowTcpkaCount_; ++i) {
                                    if (s->wowTcpka_[i].sessId == wakeSessId) {
                                        const int err = swlan::net::notify_tcp_keepalive_timeout(s->wowTcpka_[i].ka);
                                        if (err)
                                            IOLog("SwitchWLAN: tcpka timeout notify failed (%d)\n", err);
                                        break;
                                    }
                                }
                            }
                        }
                        for (unsigned i = 0; i < s->wowTcpkaCount_; ++i)
                            s->setVarU32Async("tcpka_conn_del", s->wowTcpka_[i].sessId);
                        memset(s->wowTcpka_, 0, sizeof(s->wowTcpka_));
                        s->wowTcpkaCount_ = 0;
                    });
    }
    if (wowKeepAliveMask_) {
        for (uint8_t slot = SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST;
             slot < SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST + SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT; ++slot) {
            if (!(wowKeepAliveMask_ & static_cast<uint8_t>(1u << slot)))
                continue;
            uint8_t pkt[SWLAN_MKEEP_ALIVE_SIZE];
            swlan_mkeep_alive_null_encode(pkt, slot, 0u);
            setVarAsync("mkeep_alive", pkt, sizeof(pkt));
        }
        wowKeepAliveMask_ = 0;
    }
    if (wowKeepAliveSlept_) {
        wowKeepAliveSlept_ = false;
        if (status_.state == SWLAN_STA_UP)
            keepAliveSetAsync(SWLAN_MKEEP_ALIVE_PERIOD_MS);
    }
    if (wowBcnLiSlept_) {
        setVarU32Async("bcn_li_dtim", SWLAN_BCN_LI_DTIM_AWAKE);
        wowBcnLiSlept_ = false;
    }
    if (wowPmSlept_) {
        wowPmSlept_ = false;
        coexApplyAsync();
    }
    if (wowPktFilterSlept_) {
        pktFilterResumeAsync();
        wowPktFilterSlept_ = false;
    }
    if (en0WowMode_) {
        en0WowMode_ = false;
        en0OffloadApplyAsync();
    }
    if (wowArpOlSlept_) {
        setVarU32Async("arp_ol", SWLAN_ARP_OL_AWAKE);
        wowArpOlSlept_ = false;
    }
}

void SwitchWLAN::awdlEvent(const swlan::Event &event)
{
    ++awdlEventsIn_;
    if (event.type == swlan::core::E_IF && event.length >= 5) {
        const uint8_t ifidx = event.data[0];
        const uint8_t opcode = event.data[1];
        if (opcode == 1 && ifidx) {
            if (awdlIfidx_ >= 0 && awdlIfidx_ != ifidx)
                mb_.awdlClose();
            awdlIfidx_ = ifidx;
            awdlBssidx_ = event.data[3];
        } else if (opcode == 2 && static_cast<int>(ifidx) == awdlIfidx_) {
            awdlIfidx_ = awdlBssidx_ = -1;
            mb_.awdlClose();
        }
        const char *change = opcode == 2 ? "removed" : "changed";
        if (opcode == 1)
            change = "added";
        IOLog("SwitchWLAN: AWDL: firmware interface %u %s (bsscfg %u, role %u)\n", ifidx, change, event.data[3],
              event.data[4]);
    }
    if (!awdlEventFn_)
        return;
    swlan_fw_event e = {event.type, event.status, event.reason, {}, event.ifidx, event.bsscfgidx};
    memcpy(e.addr, event.addr, 6);
    awdlEventFn_(awdlEventCtx_, &e, event.data, event.length);
}

void SwitchWLAN::startAwdlProbeAsync()
{
    if (awdlProbeStarted_) {
        finishBootSuccess();
        return;
    }
    awdlProbeStarted_ = true;
    awdlProbeIdx_ = 0;
    awdlProbeControlsValid_ = true;
#if DEVELOPMENT || DEBUG
    const uint32_t backend = switch_boot_u32("switch-wlan-backend", 3u);
    if (backend) {
        const uint32_t address = switch_wlan_a3_state_address(backend >= 3);
        if (switch_a3_state_range_valid(address, chip_.ramBase(), chip_.ramSize())) {
            switch_a3_caps caps = {};
            auto *words = reinterpret_cast<uint32_t *>(&caps);
            for (unsigned index = 0; index < sizeof caps / sizeof *words; ++index)
                words[index] = chip_.tcm().r32(address + index * sizeof *words);
            if (caps.magic == SWITCH_A3_CAPS_MAGIC && caps.version == SWITCH_A3_CAPS_VERSION &&
                caps.size == sizeof caps)
                IOLog("SwitchWLAN: A3 reserved state at %#x: status %u registration %d, heap %#x..%#x, "
                      "detail %#x/%#x/%#x\n",
                      address, caps.status, caps.register_status, caps.heap_begin, caps.heap_end, caps.reserved[0],
                      caps.reserved[1], caps.reserved[2]);
        }
    }
    os_log(OS_LOG_DEFAULT, "SwitchWLAN: AWDL probe: %u variables, GET only", static_cast<unsigned>(BCM_PROBE_COUNT));
    static const char kCtrlVer[] = "ver";
    static const char kCtrlMiss[] = "switch_probe_missing";
    ioctlAsync(0, WLC_GET_VAR, kCtrlVer, sizeof(kCtrlVer), 96,
               [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *r, size_t got, uint64_t, uint64_t, void *) {
                   const bool echo =
                       ok && r &&
                       switch_awdl_reply_is_echo(reinterpret_cast<const uint8_t *>(kCtrlVer), sizeof(kCtrlVer), r, got);
                   const bool valid = ok && !echo && got > 1 && r && r[0];
                   s->awdlProbeControlsValid_ &= valid;
                   os_log(OS_LOG_DEFAULT, "SwitchWLAN: AWDL probe control: %s: %d, %u bytes%s, %s", kCtrlVer,
                          static_cast<int>(fw), static_cast<unsigned>(got), echo ? " (request echo)" : "",
                          valid ? "valid" : "invalid");
                   s->ioctlAsync(0, WLC_GET_VAR, kCtrlMiss, sizeof(kCtrlMiss), 96,
                                 [](SwitchWLAN *w, bool ok2, int16_t fw2, const uint8_t *r2, size_t got2, uint64_t,
                                    uint64_t, void *) {
                                     const bool echo2 =
                                         ok2 && r2 &&
                                         switch_awdl_reply_is_echo(reinterpret_cast<const uint8_t *>(kCtrlMiss),
                                                                   sizeof(kCtrlMiss), r2, got2);
                                     const bool valid2 = !ok2 && (fw2 == BCME_UNSUPPORTED || fw2 == BCME_NOTFOUND);
                                     w->awdlProbeControlsValid_ &= valid2;
                                     os_log(OS_LOG_DEFAULT, "SwitchWLAN: AWDL probe control: %s: %d, %u bytes%s, %s",
                                            kCtrlMiss, static_cast<int>(fw2), static_cast<unsigned>(got2),
                                            echo2 ? " (request echo)" : "", valid2 ? "valid" : "invalid");
                                     w->stepAwdlProbe();
                                 });
               });
#else
    stepAwdlProbe();
#endif
}

void SwitchWLAN::stepAwdlProbe()
{
    if (bootPhase_ != BootPhase::kAwdlProbe)
        return;
    while (awdlProbeIdx_ < BCM_PROBE_COUNT) {
        const unsigned i = awdlProbeIdx_;
        bcm_probe_record(&gSwitchWlanAwdlProbe, i, BCM_PROBE_NO_ANSWER, nullptr, 0);
#if !DEVELOPMENT && !DEBUG
        if (i != BCM_PROBE_INTERFACE_CREATE && i != BCM_PROBE_AWDL_IF && i != BCM_PROBE_AWDL_IF2) {
            ++awdlProbeIdx_;
            continue;
        }
#endif
        uint8_t request[64];
        const size_t n = bcm_probe_request(i, request, sizeof(request));
        if (!n) {
            ++awdlProbeIdx_;
            continue;
        }
        ioctlAsync(
            0, WLC_GET_VAR, request, n, switch_awdl_probe_reply_size(i),
            [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *reply, size_t got, uint64_t, uint64_t, void *) {
                if (s->bootPhase_ != BootPhase::kAwdlProbe)
                    return;
                const unsigned idx = s->awdlProbeIdx_;
                uint8_t req[64];
                const size_t rn = bcm_probe_request(idx, req, sizeof(req));
                const bool echo = ok && reply && switch_awdl_reply_is_echo(req, rn, reply, got);
                int status = fw ? fw : BCM_PROBE_NO_ANSWER;
                if (ok && !echo)
                    status = 0;
#if DEVELOPMENT || DEBUG
                if (!s->awdlProbeControlsValid_)
                    status = BCM_PROBE_NO_ANSWER;
#endif
                bcm_probe_record(&gSwitchWlanAwdlProbe, idx, status, status == 0 ? reply : nullptr,
                                 status == 0 ? got : 0);
#if DEVELOPMENT || DEBUG
                char hex[3 * 16 + 1] = {};
                for (size_t k = 0; ok && reply && k < got && k < 16; ++k)
                    snprintf(hex + 3 * k, 4, " %02x", reply[k]);
                os_log(OS_LOG_DEFAULT, "SwitchWLAN: AWDL probe: %s: %d %s, %u bytes%s%s", bcm_probe_names[idx], status,
                       bcme_name(status), static_cast<unsigned>(ok ? got : 0), hex, echo ? " (request echo)" : "");
#endif
                ++s->awdlProbeIdx_;
                s->stepAwdlProbe();
            });
        return;
    }
    __atomic_store_n(&gSwitchWlanAwdlProbe.done, 1, __ATOMIC_RELEASE);
#if DEVELOPMENT || DEBUG
    const enum bcm_awdl_api api = bcm_awdl_api_of(&gSwitchWlanAwdlProbe);
    os_log(OS_LOG_DEFAULT,
           "SwitchWLAN: AWDL probe: API %s (interface_create version %u, awdl_if %s, slot_bss %s, awdl_chan_seq %s, "
           "mchan %s); %u of %u variables present",
           bcm_awdl_api_name(api), static_cast<unsigned>(gSwitchWlanAwdlProbe.ifc_version),
           bcm_probe_has(&gSwitchWlanAwdlProbe, BCM_PROBE_AWDL_IF) ? "yes" : "no",
           bcm_probe_has(&gSwitchWlanAwdlProbe, BCM_PROBE_SLOT_BSS) ? "yes" : "no",
           bcm_probe_has(&gSwitchWlanAwdlProbe, BCM_PROBE_AWDL_CHAN_SEQ) ? "yes" : "no",
           bcm_probe_has(&gSwitchWlanAwdlProbe, BCM_PROBE_MCHAN) ? "yes" : "no",
           static_cast<unsigned>(BCM_PROBE_COUNT - __builtin_popcount(bcm_probe_absent(&gSwitchWlanAwdlProbe))),
           static_cast<unsigned>(BCM_PROBE_COUNT));
#endif
    finishBootSuccess();
}
