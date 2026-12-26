// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWLANCore.h"
#include <IOKit/IOLib.h>

using namespace swlan::core;

void SwitchWLAN::disassocAsync()
{
    uint8_t scb[12] = {};
    swlan::put32(scb, kReasonLeaving);
    ioctlAsync(0, WLC_DISASSOC, scb, sizeof(scb), 0);
}

void SwitchWLAN::sendSecOpAsync(uint8_t op)
{
    switch_a3_sec_cfg cfg = {};
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof(cfg);
    cfg.op = op;
    setVarAsync(SWITCH_A3_SEC_IOVAR, &cfg, sizeof(cfg));
}

void SwitchWLAN::teardownLinkLocked(bool clearOffloads, bool sendDisassoc)
{
    if (sendDisassoc)
        disassocAsync();
    secured_ = false;
    clearSecuritySessionAsync();
    if (clearOffloads) {
        keepAliveSetAsync(0);
        arpOffloadClearAsync();
        en0OffloadClearAsync();
    }
    __atomic_store_n(&gSwitchWlanInfraFreq, 0u, __ATOMIC_RELEASE);
    switch_bluetooth_awdl_changed();
}

void SwitchWLAN::applyJoinedBssStatus(const swlan_bss &bss, bool notifyLqm)
{
    const uint32_t phyMode = swlan_link_phy_mode(&peer_, bss.freq_mhz);
    *current_ = bss;
    memcpy(status_.bssid, bss.bssid, 6);
    status_.freq_mhz = bss.freq_mhz;
    status_.signal_dbm = bss.signal_dbm;
    if (notifyLqm)
        switch_wlan_net_lqm(bss.signal_dbm);
    status_.bw_mhz = bss.bw_mhz;
    status_.center = bss.center;
    status_.phy_mode = phyMode;
}

void SwitchWLAN::readJoinedBssAsync(IoctlDoneFn done)
{
    uint8_t req[4];
    swlan::put32(req, 1500);
    ioctlAsync(0, WLC_GET_BSS_INFO, req, sizeof(req), 1500, done);
}

void SwitchWLAN::enterStationPause(void (*cb)(SwitchWLAN *self, int err))
{
    if (!cb)
        return;
    if (a3PauseDepth_ > 0) {
        ++a3PauseDepth_;
        cb(this, 0);
        return;
    }
    a3PausePending_ = true;
    a3PauseCb_ = cb;
    switch_wlan_a3_radio_station_prepare_async(
        [](int err, void *ctx) {
            auto *self = static_cast<SwitchWLAN *>(ctx);
            self->a3PausePending_ = false;
            auto done = self->a3PauseCb_;
            self->a3PauseCb_ = nullptr;
            if (!done) {
                if (!err)
                    switch_wlan_a3_radio_station_resume();
                return;
            }
            if (!err)
                ++self->a3PauseDepth_;
            done(self, err);
        },
        this);
}

void SwitchWLAN::leaveStationPause()
{
    if (a3PauseDepth_ && !--a3PauseDepth_)
        switch_wlan_a3_radio_station_resume();
}

void SwitchWLAN::resetStationPause()
{
    a3PauseDepth_ = 0;
    a3PausePending_ = false;
    a3PauseCb_ = nullptr;
}

void SwitchWLAN::startScanAsync(const uint8_t *ssid, size_t ssidLength, const uint16_t *channels, size_t channelCount,
                                uint32_t dwellMs, bool forJoin)
{
    activeScanSsidLen_ = ssid && ssidLength <= 32 ? ssidLength : 0;
    if (activeScanSsidLen_)
        memcpy(activeScanSsid_, ssid, activeScanSsidLen_);
    activeScanChanCount_ =
        channels && channelCount ? (channelCount < kMaxScanChannels ? channelCount : kMaxScanChannels) : 0;
    if (activeScanChanCount_)
        memcpy(activeScanChans_, channels, activeScanChanCount_ * sizeof(activeScanChans_[0]));
    activeScanDwellMs_ = dwellMs;
    scanForJoin_ = forJoin;
    enterStationPause([](SwitchWLAN *s, int err) {
        s->startScanAfterPause(err);
    });
}

void SwitchWLAN::startScanAfterPause(int err)
{
    if (err || !up_ || !powerOn_) {
        if (err)
            IOLog("SwitchWLAN: scan postponed: AWDL did not return home\n");
        const bool wasForJoin = scanForJoin_;
        scanForJoin_ = false;
        if (wasForJoin) {
            if (joinFsm_->phase == JoinFsm::Phase::kLookupScan)
                joinAfterLookupScan();
        } else if (events_ && events_->scan_done) {
            events_->scan_done();
        }
        triggerDispatch();
        return;
    }
    scanStationHeld_ = true;
    uint8_t request[72 + 2 * kMaxScanChannels] = {};
    swlan::put32(request + 0, 1);  // BRCMF_ESCAN_REQ_VERSION
    swlan::put16(request + 4, 1);  // WL_ESCAN_ACTION_START
    if (activeScanSsidLen_) {
        swlan::put32(request + 8, static_cast<uint32_t>(activeScanSsidLen_));
        memcpy(request + 12, activeScanSsid_, activeScanSsidLen_);
    }
    memset(request + 44, 0xFF, 6);
    request[50] = 2;  // DOT11_BSSTYPE_ANY
    request[51] = 0;  // active
    const uint32_t activeMs =
        activeScanDwellMs_ ? (activeScanDwellMs_ < 20 ? 20 : (activeScanDwellMs_ > 100 ? 100 : activeScanDwellMs_))
                           : 35;
    swlan::put32(request + 52, 2);
    swlan::put32(request + 56, activeMs);
    swlan::put32(request + 60, 110);
    swlan::put32(request + 64, 0xFFFFFFFF);
    size_t nChans = 0;
    const int d11n = awdlD11n();
    for (size_t i = 0; i < activeScanChanCount_ && nChans < kMaxScanChannels; ++i) {
        if (activeScanChans_[i] > 0xFF)
            continue;
        const uint16_t cs = bcm_chanspec20(static_cast<uint8_t>(activeScanChans_[i]), d11n);
        if (!cs)
            continue;
        bool dup = false;
        for (size_t j = 0; j < nChans && !dup; ++j)
            dup = swlan::le16(request + 72 + 2 * j) == cs;
        if (!dup)
            swlan::put16(request + 72 + 2 * nChans++, cs);
    }
    swlan::put32(request + 68, static_cast<uint32_t>(nChans));
    const size_t reqLen = 72 + 2 * nChans;

    const uint64_t now = scanNowNs();
    const uint64_t maxAgeNs = nChans ? 60000000000ULL : 30000000000ULL;
    unsigned keep = 0;
    for (unsigned i = 0; i < bssCount_; ++i) {
        if (now >= bssSeenNs_[i] && now - bssSeenNs_[i] <= maxAgeNs) {
            if (keep != i) {
                bss_[keep] = bss_[i];
                bssSeenNs_[keep] = bssSeenNs_[i];
            }
            ++keep;
        }
    }
    bssCount_ = keep;
    scanDone_ = false;
    scanning_ = true;
    if (status_.state == SWLAN_STA_IDLE)
        status_.state = SWLAN_STA_SCANNING;
    swlan::put16(request + 6, ++scanSync_);
    scanTimer_->setTimeoutMS(kScanTimeoutMs);
    armWatchdog();

    setVarAsync("escan", request, reqLen,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (ok || !s->scanning_)
                        return;
                    IOLog("SwitchWLAN: scan refused: %s\n", s->why_);
                    s->scanTimer_->cancelTimeout();
                    s->scanning_ = false;
                    s->scanDone_ = true;
                    if (s->status_.state == SWLAN_STA_SCANNING)
                        s->status_.state = SWLAN_STA_IDLE;
                    if (s->scanStationHeld_) {
                        s->scanStationHeld_ = false;
                        s->leaveStationPause();
                    }
                    const bool wasForJoin = s->scanForJoin_;
                    s->scanForJoin_ = false;
                    if (wasForJoin) {
                        if (s->joinFsm_->phase == JoinFsm::Phase::kLookupScan)
                            s->joinAfterLookupScan();
                    } else if (s->events_ && s->events_->scan_done) {
                        s->events_->scan_done();
                    }
                    s->armWatchdog();
                    s->triggerDispatch();
                });
}

void SwitchWLAN::onScanTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || !self->scanning_ || self->sleepPhase_ != SleepPhase::kAwake)
        return;
    self->abortScanAsync(true);
    self->finishScan();
}

void SwitchWLAN::abortScanAsync(bool timedOut)
{
    if (timedOut)
        IOLog("SwitchWLAN: scan: no final escan result in %u ms, aborting it\n", kScanTimeoutMs);
    uint8_t params[68] = {};
    memset(params + 36, 0xFF, 6);
    params[42] = 2;
    swlan::put32(params + 44, 1);
    swlan::put32(params + 48, 0xFFFFFFFF);
    swlan::put32(params + 52, 0xFFFFFFFF);
    swlan::put32(params + 56, 0xFFFFFFFF);
    swlan::put32(params + 60, 1);
    swlan::put16(params + 64, 0xFFFF);
    ioctlAsync(0, WLC_SCAN, params, sizeof(params), 0);
    scanStatus_ = 4;
    scanDone_ = true;
    abortedSync_ = scanSync_;
}

void SwitchWLAN::finishScan()
{
    scanTimer_->cancelTimeout();
    scanning_ = false;
    const unsigned count = bssCount_;
    const uint32_t status = scanStatus_;
    if (status_.state == SWLAN_STA_SCANNING)
        status_.state = SWLAN_STA_IDLE;
    static unsigned logged;
    if (logged++ < 4 || status)
        IOLog("SwitchWLAN: scan: %u networks%s\n", count, status ? " (scan aborted)" : "");
    if (scanStationHeld_) {
        scanStationHeld_ = false;
        leaveStationPause();
    }
    const bool wasForJoin = scanForJoin_;
    scanForJoin_ = false;
    if (wasForJoin) {
        if (joinFsm_->phase == JoinFsm::Phase::kLookupScan)
            joinAfterLookupScan();
    } else {
        if (events_ && events_->scan_done)
            events_->scan_done();
        if (joinFsm_->phase == JoinFsm::Phase::kWaitActiveScan)
            joinBeginAttempt();
    }
    armWatchdog();
    triggerDispatch();
}

void SwitchWLAN::onReadJoinedBssDone(bool ok, const uint8_t *reply, size_t n,
                                     void (*cb)(SwitchWLAN *, bool, const swlan_bss &))
{
    swlan_bss out = {};
    const bool parsed = ok && reply && n > 4 && parseBss(reply + 4, n - 4, out, iotype_);
    peer_ = {};
    if (parsed) {
        const uint32_t ieOffset = swlan::le16(reply + 4 + 116);
        const uint32_t ieLength = swlan::le32(reply + 4 + 120);
        if (4 + ieOffset + ieLength <= n)
            swlan_peer_parse(reply + 4 + ieOffset, ieLength, &peer_);
        keepBss(out, scanNowNs());
    }
    if (cb)
        cb(this, parsed, out);
}

void SwitchWLAN::startApplyMac(const uint8_t target[6], MacSource source, bool notify,
                               void (*done)(SwitchWLAN *self, bool ok))
{
    if (!memcmp(chipMac_, target, 6)) {
        memcpy(mac_, target, 6);
        memcpy(status_.mac, target, 6);
        macSource_ = source;
        if (notify && events_ && events_->mac_changed)
            events_->mac_changed(target);
        if (done)
            done(this, true);
        return;
    }
    macOp_ = {};
    memcpy(macOp_.target, target, 6);
    macOp_.source = source;
    macOp_.notify = notify;
    macOp_.done = done;
    macOp_.wasUp = status_.state == SWLAN_STA_UP;
    memcpy(macOp_.bssid, status_.bssid, 6);
    if (macOp_.wasUp) {
        status_.state = SWLAN_STA_ASSOC;
        syncTxAccept();
    }
    if (recovery_.canSubmit(up_, gone_, halted_) && mb_.flow() != swlan::Msgbuf::FLOW_CLOSED &&
        mb_.flow() != swlan::Msgbuf::FLOW_REFUSED && mb_.flowDeleteSubmit()) {
        macOp_.phase = MacOpPhase::kWaitFlowDel;
        joinTimer_->setTimeoutMS(kFlowWaitMs);
        return;
    }
    applyMacStepFlowDeleted();
}

void SwitchWLAN::applyMacStepFlowDeleted()
{
    macOp_.phase = MacOpPhase::kWaitSetVar;
    clearPmksaAsync();
    setVarAsync("cur_etheraddr", macOp_.target, 6,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (s->macOp_.phase == MacOpPhase::kWaitSetVar)
                        s->applyMacAfterSetVar(ok);
                });
}

void SwitchWLAN::applyMacAfterSetVar(bool ok)
{
    if (!ok) {
        IOLog("SwitchWLAN: cur_etheraddr %02x:%02x:%02x:%02x:%02x:%02x refused: %s\n", macOp_.target[0],
              macOp_.target[1], macOp_.target[2], macOp_.target[3], macOp_.target[4], macOp_.target[5], why_);
        macOp_.rollback = true;
        memcpy(mac_, chipMac_, 6);
        memcpy(status_.mac, chipMac_, 6);
        if (!memcmp(chipMac_, permMac_, 6))
            macSource_ = kMacHardware;
    } else {
        memcpy(chipMac_, macOp_.target, 6);
        arpOffloadClearAsync();
        memcpy(mac_, macOp_.target, 6);
        memcpy(status_.mac, macOp_.target, 6);
        macSource_ = macOp_.source;
        const bool isPerm = memcmp(macOp_.target, permMac_, 6) == 0;
        IOLog("SwitchWLAN: station MAC %02x:%02x:%02x:%02x:%02x:%02x (%s)\n", macOp_.target[0], macOp_.target[1],
              macOp_.target[2], macOp_.target[3], macOp_.target[4], macOp_.target[5], isPerm ? "hardware" : "private");
    }
    if (macOp_.wasUp && recovery_.canSubmit(up_, gone_, halted_)) {
        if (mb_.flow() == swlan::Msgbuf::FLOW_CLOSED || mb_.flow() == swlan::Msgbuf::FLOW_REFUSED)
            mb_.flowCreateSubmit(macOp_.bssid, mac_);
        if (mb_.flow() == swlan::Msgbuf::FLOW_PENDING) {
            macOp_.phase = MacOpPhase::kWaitFlowOpen;
            joinTimer_->setTimeoutMS(kFlowWaitMs);
            return;
        }
    }
    applyMacAfterFlowReopen();
}

void SwitchWLAN::applyMacAfterFlowReopen()
{
    const MacOp op = macOp_;
    macOp_ = {};
    if (op.wasUp) {
        if (!op.rollback)
            arpOffloadApplyAsync();
        status_.state = SWLAN_STA_UP;
        syncTxAccept();
        if (events_ && events_->tx_ready)
            events_->tx_ready();
    }
    if (op.notify && events_ && events_->mac_changed)
        events_->mac_changed(op.rollback ? chipMac_ : op.target);
    if (op.done)
        op.done(this, !op.rollback);
}

void SwitchWLAN::startJoinAsync(const JoinParams &params)
{
    *joinFsm_ = {};
    joinFsm_->params = params;
    printable(params.ssid, params.ssidLength, joinFsm_->ssidText);
    joinFsm_->targeted = true;
    joinFsm_->phase = JoinFsm::Phase::kWaitA3Pause;
    armWatchdog();
    enterStationPause([](SwitchWLAN *s, int err) {
        if (s->joinFsm_->phase != JoinFsm::Phase::kWaitA3Pause)
            return;
        if (err) {
            s->status_.result = SWLAN_RES_FAILED;
            memset(&s->joinFsm_->params, 0, sizeof(s->joinFsm_->params));
            s->joinFsm_->phase = JoinFsm::Phase::kIdle;
            if (s->events_ && s->events_->connect_done)
                s->events_->connect_done(SWLAN_RES_FAILED);
            s->armWatchdog();
            s->triggerDispatch();
            return;
        }
        s->joinFsm_->stationPaused = true;
        if (s->scanning_) {
            s->joinFsm_->phase = JoinFsm::Phase::kWaitActiveScan;
            return;
        }
        const char *with = "";
        if (s->joinFsm_->params.hasKey)
            with = s->joinFsm_->params.keyIsPmk ? " with the PMK wifid gave" : " with a passphrase";
        IOLog("SwitchWLAN: joining '%s'%s\n", s->joinFsm_->ssidText, with);
        s->joinBeginAttempt();
    });
}

namespace {

bool lookupTargetBss(const swlan_bss *bss, unsigned count, const SwitchWLAN::JoinParams &p, swlan_bss &out)
{
    int best = -1;
    for (unsigned i = 0; i < count; ++i) {
        const swlan_bss &b = bss[i];
        if (b.ssid_len != p.ssidLength || memcmp(b.ssid, p.ssid, p.ssidLength))
            continue;
        if (p.hasBssid && memcmp(b.bssid, p.bssid, 6))
            continue;
        if (best < 0 || b.signal_dbm > bss[best].signal_dbm)
            best = static_cast<int>(i);
    }
    if (best < 0)
        return false;
    out = bss[best];
    return true;
}

}  // namespace

void SwitchWLAN::joinBeginAttempt()
{
    const JoinParams &p = joinFsm_->params;
    if (lookupTargetBss(bss_, bssCount_, p, joinFsm_->target)) {
        joinAfterLookupScan();
        return;
    }
    joinFsm_->phase = JoinFsm::Phase::kLookupScan;
    startScanAsync(p.ssid, p.ssidLength, nullptr, 0, 0, true);
}

void SwitchWLAN::joinAfterLookupScan()
{
    const JoinParams &p = joinFsm_->params;
    if (!lookupTargetBss(bss_, bssCount_, p, joinFsm_->target)) {
        IOLog("SwitchWLAN: join '%s': not in range\n", joinFsm_->ssidText);
        joinFinish(SWLAN_RES_NOT_FOUND);
        return;
    }
    const swlan::sec::JoinInput secIn = {
        joinFsm_->target.ie,
        joinFsm_->target.ie_len,
        joinFsm_->target.caps,
        p.authUpper,
        p.assocFlags,
        p.hasKey ? p.key : nullptr,
        p.hasKey ? p.keyLength : 0,
        p.keyIsPmk,
        p.fallbackPmkLength ? p.fallbackPmk : nullptr,
        p.fallbackPmkLength,
    };
    const char *whySec = nullptr;
    const swlan::sec::Status secStatus = swlan::sec::selectSecurity(secIn, joinFsm_->plan, &whySec);
    if (secStatus == swlan::sec::Status::kUnsupported) {
        IOLog("SwitchWLAN: join '%s': %s\n", joinFsm_->ssidText, whySec ? whySec : "unsupported security");
        joinFinish(SWLAN_RES_UNSUPPORTED);
        return;
    }
    if (secStatus == swlan::sec::Status::kBadKey) {
        if (whySec)
            IOLog("SwitchWLAN: join '%s': %s\n", joinFsm_->ssidText, whySec);
        joinFinish(SWLAN_RES_BAD_KEY);
        return;
    }
    joinFsm_->modeDesc = swlan::sec::describePlan(joinFsm_->plan);

    const bool wasAssociated = status_.state == SWLAN_STA_UP || status_.state == SWLAN_STA_ASSOC ||
                               status_.state == SWLAN_STA_KEYS || status_.state == SWLAN_STA_AUTH;
    if (wasAssociated) {
        setStateLocked(SWLAN_STA_IDLE);
        secured_ = false;
        clearSecuritySessionAsync();
        keepAliveSetAsync(0);
        __atomic_store_n(&gSwitchWlanInfraFreq, 0u, __ATOMIC_RELEASE);
        disassocAsync();
        joinFsm_->phase = JoinFsm::Phase::kDisassocDrain;
        joinTimer_->setTimeoutMS(400);
        return;
    }
    en0OffloadClearAsync();
    joinProceedAfterDisassoc();
}

void SwitchWLAN::joinProceedAfterDisassoc()
{
    const JoinParams &p = joinFsm_->params;
    uint8_t desiredMac[6];
    MacSource nextSource = kMacHardware;
    if (p.hasPrivateMac) {
        memcpy(desiredMac, p.privateMac, 6);
        nextSource = memcmp(desiredMac, permMac_, 6) == 0 ? kMacHardware : kMacAssocPrivate;
    } else if (macSource_ == kMacAssocPrivate) {
        memcpy(desiredMac, permMac_, 6);
        nextSource = kMacHardware;
    } else {
        memcpy(desiredMac, mac_, 6);
        nextSource = macSource_;
    }
    joinFsm_->phase = JoinFsm::Phase::kApplyMac;
    startApplyMac(desiredMac, nextSource, true, [](SwitchWLAN *s, bool ok) {
        if (s->joinFsm_->phase == JoinFsm::Phase::kApplyMac)
            s->joinAfterMac(ok);
    });
}

void SwitchWLAN::joinAfterMac(bool ok)
{
    if (!ok) {
        joinFinish(SWLAN_RES_FAILED);
        return;
    }
    const JoinParams &p = joinFsm_->params;
    const swlan::sec::Plan &plan = joinFsm_->plan;
    secured_ = plan.secured;
    status_.state = SWLAN_STA_AUTH;
    memcpy(status_.bssid, joinFsm_->target.bssid, 6);
    memcpy(status_.ssid, p.ssid, p.ssidLength);
    status_.ssid_len = static_cast<uint8_t>(p.ssidLength);
    status_.freq_mhz = joinFsm_->target.freq_mhz;
    status_.signal_dbm = joinFsm_->target.signal_dbm;
    status_.bw_mhz = joinFsm_->target.bw_mhz;
    status_.center = joinFsm_->target.center;
    supInfo_ = {};
    supInfo_.auth_upper = plan.authUpper;
    supInfo_.mfp_active = plan.mfpMode ? 1u : 0u;
    supInfo_.h2e_used = (plan.flags & SWITCH_A3_SEC_FLAG_SAE_H2E) ? 1u : 0u;
    supInfo_.rsn_ie_len = plan.rsnIeLen;
    memcpy(supInfo_.rsn_ie, plan.rsnIe, plan.rsnIeLen);
    supInfo_.rsnxe_len = plan.rsnXeLen;
    if (plan.rsnXeLen)
        memcpy(supInfo_.rsnxe, plan.rsnXe, plan.rsnXeLen);
    joinSendSecIovars();
}

void SwitchWLAN::joinSendSecIovars()
{
    const JoinParams &p = joinFsm_->params;
    const swlan::sec::Plan &plan = joinFsm_->plan;
    joinFsm_->phase = JoinFsm::Phase::kSecIovars;
    joinFsm_->okIovars = true;

    switch_a3_sec_cfg cfg = {};
    swlan::sec::fillSecCfg(plan, p.ssid, p.ssidLength, p.bssid, p.hasBssid, cfg);
    setVarAsync(SWITCH_A3_SEC_IOVAR, &cfg, sizeof(cfg),
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (s->joinFsm_->phase != JoinFsm::Phase::kSecIovars)
                        return;
                    if (!ok) {
                        IOLog("SwitchWLAN: join '%s': %s refused: %s\n", s->joinFsm_->ssidText, SWITCH_A3_SEC_IOVAR,
                              s->why_);
                        s->joinFsm_->okIovars = false;
                    }
                });
    memset(&cfg, 0, sizeof(cfg));

    const auto trackOk = [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
        if (!ok)
            s->joinFsm_->okIovars = false;
    };
    setVarU32Async("wsec", secured_ ? kAesEnabled : 0u, trackOk);
    setVarU32Async("wpa_auth", plan.wpaAuth, trackOk);
    setVarU32Async("auth", 0u, trackOk);
    setVarU32Async("mfp", plan.mfpMode,
                   [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                       if (s->joinFsm_->phase != JoinFsm::Phase::kSecIovars)
                           return;
                       if (!s->joinFsm_->okIovars) {
                           s->joinFinish(SWLAN_RES_FAILED);
                           return;
                       }
                       if (ok) {
                           s->joinSendJoinCmd();
                           return;
                       }
                       s->disassocAsync();
                       s->joinFsm_->phase = JoinFsm::Phase::kMfpRetryDisassoc;
                       s->joinTimer_->setTimeoutMS(200);
                   });
}

void SwitchWLAN::joinRetryMfpAsync()
{
    joinFsm_->phase = JoinFsm::Phase::kMfpRetrySet;
    setVarU32Async("mfp", joinFsm_->plan.mfpMode,
                   [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                       if (s->joinFsm_->phase != JoinFsm::Phase::kMfpRetrySet)
                           return;
                       if (!ok && s->joinFsm_->plan.mfpMode) {
                           IOLog("SwitchWLAN: join '%s': mfp %u refused: %s\n", s->joinFsm_->ssidText,
                                 s->joinFsm_->plan.mfpMode, s->why_);
                           s->joinFinish(SWLAN_RES_UNSUPPORTED);
                           return;
                       }
                       s->joinSendJoinCmd();
                   });
}

void SwitchWLAN::joinStartFlowOpen()
{
    joinFsm_->phase = JoinFsm::Phase::kOpenFlow;
    cmdIntAsync(WLC_SET_PM, 0);
    if (mb_.flow() == swlan::Msgbuf::FLOW_CLOSED || mb_.flow() == swlan::Msgbuf::FLOW_REFUSED)
        mb_.flowCreateSubmit(status_.bssid, mac_);
    if (mb_.flow() == swlan::Msgbuf::FLOW_PENDING)
        joinTimer_->setTimeoutMS(kFlowWaitMs);
    else
        joinAfterFlowOpen();
}

void SwitchWLAN::joinSendJoinCmd()
{
    const JoinParams &p = joinFsm_->params;
    const int d11n = awdlD11n();
    uint16_t chanspecs[4] = {};
    unsigned chanCount = 0;
    if (joinFsm_->targeted) {
        const auto addChan = [&](uint32_t freqMhz) {
            const uint8_t ch = mhzToChannel(freqMhz);
            const uint16_t cs = ch ? bcm_chanspec20(ch, d11n) : 0;
            if (!cs || chanCount >= 4)
                return;
            for (unsigned i = 0; i < chanCount; ++i)
                if (chanspecs[i] == cs)
                    return;
            chanspecs[chanCount++] = cs;
        };
        addChan(joinFsm_->target.freq_mhz);
        if (!p.hasBssid) {
            for (unsigned i = 0; i < bssCount_ && chanCount < 4; ++i) {
                const swlan_bss &b = bss_[i];
                if (b.ssid_len == p.ssidLength && !memcmp(b.ssid, p.ssid, p.ssidLength))
                    addChan(b.freq_mhz);
            }
        }
    }
    uint8_t joinParams[80] = {};
    swlan::put32(joinParams, static_cast<uint32_t>(p.ssidLength));
    memcpy(joinParams + 4, p.ssid, p.ssidLength);
    joinParams[36] = 0xFF;
    size_t joinLen = 68;
    if (chanCount) {
        swlan::put32(joinParams + 40, 3);
        swlan::put32(joinParams + 44, 80);
        swlan::put32(joinParams + 48, 150);
        swlan::put32(joinParams + 52, 0xFFFFFFFF);
        if (p.hasBssid)
            memcpy(joinParams + 56, p.bssid, 6);
        else
            memset(joinParams + 56, 0xFF, 6);
        swlan::put32(joinParams + 64, chanCount);
        for (unsigned i = 0; i < chanCount; ++i)
            swlan::put16(joinParams + 68 + static_cast<ptrdiff_t>(2) * i, chanspecs[i]);
        joinLen = (68 + static_cast<size_t>(2) * chanCount + 3) & ~static_cast<size_t>(3);
    } else {
        for (int i = 0; i < 4; ++i)
            swlan::put32(joinParams + 40 + static_cast<ptrdiff_t>(4) * i, 0xFFFFFFFF);
        if (p.hasBssid)
            memcpy(joinParams + 56, p.bssid, 6);
        else
            memset(joinParams + 56, 0xFF, 6);
    }
    memset(&joinFsm_->plan, 0, sizeof(joinFsm_->plan));
    joinFsm_->associated = false;
    joinFsm_->link = false;
    joinFsm_->keyed = !secured_;
    joinFsm_->announced = false;
    memset(joinFsm_->bssid, 0, sizeof(joinFsm_->bssid));
    joinFsm_->phase = JoinFsm::Phase::kWaitEvents;
    joinFsm_->deadlineNs = swlan::nowNs() + kJoinTimeoutMs * 1000000ULL;
    joinTimer_->setTimeoutMS(kJoinTimeoutMs);

    setVarAsync("join", joinParams, joinLen,
                [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (ok || s->joinFsm_->phase != JoinFsm::Phase::kWaitEvents)
                        return;
                    IOLog("SwitchWLAN: join '%s' (%s) not started: %s\n", s->joinFsm_->ssidText, s->joinFsm_->modeDesc,
                          s->why_);
                    s->joinFinish(SWLAN_RES_FAILED);
                });
}

void SwitchWLAN::joinHandleEvent(const FwEvent &e)
{
    if (joinFsm_->phase == JoinFsm::Phase::kDisassocDrain) {
        if (e.type == E_LINK && !(e.flags & kLinkUp)) {
            joinTimer_->cancelTimeout();
            arpOffloadClearAsync();
            en0OffloadClearAsync();
            joinProceedAfterDisassoc();
        }
        return;
    }
    if (joinFsm_->phase == JoinFsm::Phase::kMfpRetryDisassoc) {
        if (e.type == E_LINK && !(e.flags & kLinkUp)) {
            joinTimer_->cancelTimeout();
            joinRetryMfpAsync();
        }
        return;
    }
    if (joinFsm_->phase != JoinFsm::Phase::kWaitEvents && joinFsm_->phase != JoinFsm::Phase::kReadJoinedBss)
        return;
    const bool hasAddr =
        (static_cast<unsigned>(e.addr[0]) | e.addr[1] | e.addr[2] | e.addr[3] | e.addr[4] | e.addr[5]) != 0;
    switch (e.type) {
    case E_SET_SSID:
        if (e.status) {
            static const char *const failures[] = {"", "failed", "timed out", "no such network", "aborted"};
            IOLog("SwitchWLAN: join '%s' %s (status %u)\n", joinFsm_->ssidText,
                  e.status < 5 ? failures[e.status] : "failed", e.status);
            const int res =
                e.status == 3 ? SWLAN_RES_NOT_FOUND : (e.status == 2 ? SWLAN_RES_TIMEOUT : SWLAN_RES_FAILED);
            joinFinish(res);
            return;
        }
        joinFsm_->associated = true;
        if (hasAddr)
            memcpy(joinFsm_->bssid, e.addr, 6);
        break;
    case E_ASSOC:
        if (!e.status && hasAddr)
            memcpy(joinFsm_->bssid, e.addr, 6);
        break;
    case E_LINK:
        joinFsm_->link = (e.flags & kLinkUp) != 0u;
        if (joinFsm_->link && hasAddr)
            memcpy(joinFsm_->bssid, e.addr, 6);
        break;
    case E_PSK_SUP:
        if (!secured_)
            break;
        if (e.status == 0) {
            joinFsm_->keyed = true;
            if (e.hasSup) {
                supInfo_.tsn_disabled_flags = e.sup.tsn_disabled_flags;
                supInfo_.mfp_active = e.sup.mfp_active;
                supInfo_.h2e_used = e.sup.h2e_used;
                supInfo_.m1_m2_us = e.sup.m1_m2_us;
                supInfo_.m2_m3_us = e.sup.m2_m3_us;
                supInfo_.m3_m4_us = e.sup.m3_m4_us;
                supInfo_.total_us = e.sup.total_us;
            }
        } else {
            IOLog("SwitchWLAN: join '%s' (%s): supplicant failed (status %u reason %u)\n", joinFsm_->ssidText,
                  joinFsm_->modeDesc, e.status, e.reason);
            joinFinish(e.reason == SWITCH_A3_SUP_REASON_BAD_KEY ? SWLAN_RES_BAD_KEY : SWLAN_RES_FAILED);
            return;
        }
        break;
    case E_DEAUTH:
    case E_DEAUTH_IND:
    case E_DISASSOC:
    case E_DISASSOC_IND:
        if (secured_ && joinFsm_->associated && !joinFsm_->keyed) {
            IOLog("SwitchWLAN: join '%s': key handshake refused, wrong password? (reason %u)\n", joinFsm_->ssidText,
                  e.reason);
            joinFinish(SWLAN_RES_BAD_KEY);
            return;
        }
        IOLog("SwitchWLAN: join '%s': sent away by the access point (reason %u)\n", joinFsm_->ssidText, e.reason);
        joinFinish(SWLAN_RES_REJECTED);
        return;
    default:
        return;
    }

    if (joinFsm_->associated && joinFsm_->link && !joinFsm_->announced &&
        joinFsm_->phase == JoinFsm::Phase::kWaitEvents) {
        joinOnAssociated();
    } else if (joinFsm_->associated && joinFsm_->link && joinFsm_->keyed && joinFsm_->announced &&
               joinFsm_->phase == JoinFsm::Phase::kWaitEvents) {
        joinStartFlowOpen();
    }
}

void SwitchWLAN::joinOnAssociated()
{
    joinFsm_->announced = true;
    joinFsm_->phase = JoinFsm::Phase::kReadJoinedBss;
    readJoinedBssAsync([](SwitchWLAN *s, bool ok, int16_t, const uint8_t *reply, size_t n, uint64_t, uint64_t, void *) {
        if (s->joinFsm_->phase != JoinFsm::Phase::kReadJoinedBss)
            return;
        s->onReadJoinedBssDone(ok, reply, n, [](SwitchWLAN *w, bool parsed, const swlan_bss &bss) {
            w->joinAfterBssRead(parsed, bss);
        });
    });
}

void SwitchWLAN::joinAfterBssRead(bool ok, const swlan_bss &readBss)
{
    swlan_bss joined = ok ? readBss : joinFsm_->target;
    if (!ok) {
        IOLog("SwitchWLAN: join '%s': the joined access point's record is unreadable: %s\n", joinFsm_->ssidText, why_);
        if (static_cast<unsigned>(joinFsm_->bssid[0]) | joinFsm_->bssid[1] | joinFsm_->bssid[2] | joinFsm_->bssid[3] |
            joinFsm_->bssid[4] | joinFsm_->bssid[5]) {
            memcpy(joined.bssid, joinFsm_->bssid, 6);
        }
        swlan_peer_parse(joined.ie, joined.ie_len, &peer_);
    }
    applyJoinedBssStatus(joined, false);
    memcpy(status_.ssid, joinFsm_->params.ssid, joinFsm_->params.ssidLength);
    status_.ssid_len = static_cast<uint8_t>(joinFsm_->params.ssidLength);
    status_.tx_rate_kbps = status_.rx_rate_kbps = 0;
    status_.state = secured_ && !joinFsm_->keyed ? SWLAN_STA_KEYS : SWLAN_STA_ASSOC;
    if (events_ && events_->associated)
        events_->associated();

    if (joinFsm_->keyed)
        joinStartFlowOpen();
    else
        joinFsm_->phase = JoinFsm::Phase::kWaitEvents;
}

void SwitchWLAN::joinAfterFlowOpen()
{
    if (mb_.flow() != swlan::Msgbuf::FLOW_OPEN) {
        IOLog("SwitchWLAN: TX flow ring %s (status %u)\n",
              mb_.flow() == swlan::Msgbuf::FLOW_REFUSED ? "refused" : "not created in time", mb_.flowStatus());
    }
    joinFsm_->phase = JoinFsm::Phase::kFinalRssi;
    uint8_t scb[12] = {};
    ioctlAsync(0, WLC_GET_RSSI, scb, sizeof(scb), 4,
               [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *reply, size_t n, uint64_t, uint64_t, void *) {
                   if (s->joinFsm_->phase != JoinFsm::Phase::kFinalRssi)
                       return;
                   if (ok && reply && n >= 4) {
                       const int32_t r = static_cast<int32_t>(swlan::le32(reply));
                       s->status_.signal_dbm = s->current_->signal_dbm = clampDbm(r);
                   }
                   const uint32_t mhz = s->status_.freq_mhz;
                   const int32_t rssi = s->status_.signal_dbm;
                   s->status_.state = SWLAN_STA_UP;
                   s->syncTxAccept();
                   switch_wlan_net_lqm(rssi);
                   s->last_ = s->joinFsm_->params;
                   s->haveLast_ = true;
                   __atomic_store_n(&gSwitchWlanInfraFreq, mhz, __ATOMIC_RELEASE);
                   switch_bluetooth_awdl_changed();
                   IOLog("SwitchWLAN: joined '%s' (%s) at %u MHz, %d dBm\n", s->joinFsm_->ssidText,
                         s->joinFsm_->modeDesc, mhz, rssi);
                   s->coexJoinedAsync();
                   s->arpOffloadApplyAsync();
                   s->en0OffloadApplyAsync();
                   s->keepAliveSetAsync(SWLAN_MKEEP_ALIVE_PERIOD_MS);
                   s->logLinkAsync();
                   if (s->events_ && s->events_->tx_ready)
                       s->events_->tx_ready();
                   s->armStatsTimerLocked();
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
                   s->statsSinceNs_ = swlan::nowNs();
#endif
                   s->joinFinish(SWLAN_RES_OK);
               });
}

void SwitchWLAN::joinFinish(int result)
{
    joinTimer_->cancelTimeout();
    if ((result == SWLAN_RES_NOT_FOUND || result == SWLAN_RES_FAILED) && joinFsm_->targeted && up_ && powerOn_) {
        joinFsm_->targeted = false;
        joinBeginAttempt();
        return;
    }
    if (result != SWLAN_RES_OK) {
        teardownLinkLocked(false, true);
        if (status_.state != SWLAN_STA_OFF)
            setStateLocked(SWLAN_STA_IDLE);
        else
            status_.phy_mode = 0;
        coexModeAsync();
    }
    status_.result = result;
    const bool releasePause = joinFsm_->stationPaused;
    memset(&joinFsm_->params, 0, sizeof(joinFsm_->params));
    memset(&joinFsm_->plan, 0, sizeof(joinFsm_->plan));
    joinFsm_->phase = JoinFsm::Phase::kIdle;
    joinFsm_->stationPaused = false;
    if (releasePause)
        leaveStationPause();
    if (events_ && events_->connect_done)
        events_->connect_done(result);
    armWatchdog();
    triggerDispatch();
}

void SwitchWLAN::onFlowStateChanged()
{
    if (macOp_.phase == MacOpPhase::kWaitFlowDel && mb_.flow() != swlan::Msgbuf::FLOW_DELETING) {
        joinTimer_->cancelTimeout();
        applyMacStepFlowDeleted();
        return;
    }
    if (macOp_.phase == MacOpPhase::kWaitFlowOpen && mb_.flow() != swlan::Msgbuf::FLOW_PENDING) {
        joinTimer_->cancelTimeout();
        applyMacAfterFlowReopen();
        return;
    }
    if (joinFsm_->phase == JoinFsm::Phase::kOpenFlow && mb_.flow() != swlan::Msgbuf::FLOW_PENDING) {
        joinTimer_->cancelTimeout();
        joinAfterFlowOpen();
    }
}

void SwitchWLAN::onJoinTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || self->sleepPhase_ != SleepPhase::kAwake)
        return;
    if (self->macOp_.phase == MacOpPhase::kWaitFlowDel) {
        self->applyMacStepFlowDeleted();
        return;
    }
    if (self->macOp_.phase == MacOpPhase::kWaitFlowOpen) {
        self->applyMacAfterFlowReopen();
        return;
    }
    switch (self->joinFsm_->phase) {
    case JoinFsm::Phase::kDisassocDrain:
        self->arpOffloadClearAsync();
        self->en0OffloadClearAsync();
        self->joinProceedAfterDisassoc();
        return;
    case JoinFsm::Phase::kMfpRetryDisassoc:
        self->joinRetryMfpAsync();
        return;
    case JoinFsm::Phase::kOpenFlow:
        self->joinAfterFlowOpen();
        return;
    case JoinFsm::Phase::kWaitEvents:
    case JoinFsm::Phase::kReadJoinedBss:
        if (self->secured_ && self->joinFsm_->associated && !self->joinFsm_->keyed) {
            IOLog("SwitchWLAN: join '%s' (%s): key handshake timed out, wrong password?\n", self->joinFsm_->ssidText,
                  self->joinFsm_->modeDesc);
            self->joinFinish(SWLAN_RES_BAD_KEY);
        } else {
            IOLog("SwitchWLAN: join '%s' (%s) timed out (associated %d, link %d, keyed %d)\n", self->joinFsm_->ssidText,
                  self->joinFsm_->modeDesc, static_cast<int>(self->joinFsm_->associated),
                  static_cast<int>(self->joinFsm_->link), static_cast<int>(self->joinFsm_->keyed));
            self->joinFinish(SWLAN_RES_TIMEOUT);
        }
        return;
    default:
        return;
    }
}

void SwitchWLAN::clearSecuritySessionAsync()
{
    sendSecOpAsync(SWITCH_A3_SEC_OP_CLEAR);
    supInfo_ = {};
}

void SwitchWLAN::clearPmksaAsync()
{
    sendSecOpAsync(SWITCH_A3_SEC_OP_CLEAR_PMKSA);
}

void SwitchWLAN::startLeaveAsync()
{
    leaveInProgress_ = true;
    enterStationPause([](SwitchWLAN *s, int err) {
        if (!err && s->up_) {
            s->cancelStatsTimerLocked();
            s->teardownLinkLocked(true, true);
            if (s->status_.state != SWLAN_STA_OFF)
                s->setStateLocked(SWLAN_STA_IDLE);
            else
                s->status_.phy_mode = 0;
            s->coexModeAsync();
            s->leaveStationPause();
        }
        s->leaveInProgress_ = false;
        s->triggerDispatch();
    });
}

void SwitchWLAN::startPowerAsync(bool on)
{
    powerInProgress_ = true;
    if (!on) {
        enterStationPause([](SwitchWLAN *s, int err) {
            s->cancelStatsTimerLocked();
            if (s->scanStationHeld_) {
                s->abortScanAsync(false);
                s->finishScan();
            }
            s->teardownLinkLocked(true, !err);
            switch_wlan_a3_radio_power(false);
            if (!err)
                s->leaveStationPause();
            else
                s->resetStationPause();
            s->cmdIntAsync(WLC_DOWN, 1);
            s->powerOn_ = false;
            s->status_.power = 0;
            s->setStateLocked(SWLAN_STA_OFF);
            s->leaveRequested_ = false;
            s->powerInProgress_ = false;
            s->triggerDispatch();
        });
        return;
    }
    cmdIntAsync(WLC_UP, 1, [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
        if (ok)
            switch_wlan_a3_radio_power(true);
        s->powerOn_ = true;
        s->status_.power = 1;
        s->setStateLocked(SWLAN_STA_IDLE);
        s->powerInProgress_ = false;
        s->triggerDispatch();
    });
}

void SwitchWLAN::linkDown(const FwEvent &e)
{
    const char *what = linkDownCause(e.type);
    char counts[200];
    snprintf(counts, sizeof(counts), "rx %u (to en0 %u), tx %u done %u refused %u, MSIs %llu, losses %u recovered %u%s",
             mb_.framesReceived(), rxToStack_, mb_.framesSent(), mb_.sendsCompleted(), mb_.sendsRefused(),
             static_cast<unsigned long long>(interrupts_), losses_, recoveries_, awdlOpen_ ? ", AWDL open" : "");
    IOLog("SwitchWLAN: link lost: %s, reason %u (status %u, flags %#x); %s\n", what, e.reason, e.status, e.flags,
          counts);
    cancelStatsTimerLocked();
    secured_ = false;
    if (sleepPhase_ == SleepPhase::kArmWow || sleepPhase_ == SleepPhase::kArmWowD3) {
        setStateLocked(SWLAN_STA_IDLE);
        __atomic_store_n(&gSwitchWlanInfraFreq, 0u, __ATOMIC_RELEASE);
        switch_bluetooth_awdl_changed();
        if (events_ && events_->link_lost)
            events_->link_lost(static_cast<int>(e.reason));
        parkFinish(false);
        return;
    }
    teardownLinkLocked(true, false);
    setStateLocked(SWLAN_STA_IDLE);
    coexModeAsync();
    if (events_ && events_->link_lost)
        events_->link_lost(static_cast<int>(e.reason));
    armWatchdog();
}

void SwitchWLAN::startRoamReadBss()
{
    readJoinedBssAsync([](SwitchWLAN *s, bool ok, int16_t, const uint8_t *reply, size_t n, uint64_t, uint64_t, void *) {
        s->onReadJoinedBssDone(ok, reply, n, [](SwitchWLAN *w, bool parsed, const swlan_bss &roamed) {
            if (parsed && w->status_.state == SWLAN_STA_UP) {
                w->applyJoinedBssStatus(roamed, true);
                ++w->telemetry_.roamCount;
                __atomic_store_n(&gSwitchWlanInfraFreq, roamed.freq_mhz, __ATOMIC_RELEASE);
                switch_bluetooth_awdl_changed();
                w->coexModeAsync();
                w->armStatsTimerLocked();
                IOLog("SwitchWLAN: roamed to %02x:%02x:%02x:%02x:%02x:%02x at %u MHz, %d dBm\n", roamed.bssid[0],
                      roamed.bssid[1], roamed.bssid[2], roamed.bssid[3], roamed.bssid[4], roamed.bssid[5],
                      roamed.freq_mhz, roamed.signal_dbm);
                if (w->events_ && w->events_->roamed)
                    w->events_->roamed();
            }
            w->en0OffloadClearAsync();
            w->en0OffloadApplyAsync();
        });
    });
}
