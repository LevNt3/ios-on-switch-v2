// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWLANA3State.h"

using namespace switch_a3_host;

namespace switch_a3_host {

void checkStationPauseDone()
{
    if (!gPauseDone)
        return;
    if (!gPauseReady && gAttached && gPowered && !gRecoveryRequired && gSession == gPauseSession)
        return;
    const int error =
        !gAttached || !gPowered || gSession != gPauseSession ? -ENXIO : (gRecoveryRequired ? gState.error : 0);
    const auto cb = gPauseDone;
    void *const ctx = gPauseDoneCtx;
    gPauseDone = nullptr;
    gPauseDoneCtx = nullptr;
    gPauseDeadlineNs = 0;
    armTxExpiry();
    cb(error, ctx);
}

}  // namespace switch_a3_host

namespace {

void resetRateAdaptation()
{
    gDataRateIndex = kDataRateInitial;
    gDataAckStreak = 0;
    gDataMissStreak = 0;
}

void resetTransportQueues()
{
    switch_wlan_a3_exchange_cancel();
    gControlInFlight = false;
    resetScheduleUpdate();
    ++gLifetime;
    gCount = gHead = 0;
    gTxCount = gTxHead = 0;
    resetRateAdaptation();
    gArmedTxExpiryNs = 0;
    memset(gPending, 0, sizeof gPending);
    armTxExpiry();
    gClockQueued = false;
    gVerifyState = false;
    gCancelCount = 0;
    gConfigured = false;
    gRetryAfterNs = 0;
    __atomic_store_n(&gDrainDmaWait, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gDmaBlocked, false, __ATOMIC_RELEASE);
}

}  // namespace

void switch_wlan_a3_radio_attach(const switch_a3_caps *caps, const uint8_t mac[6], int d11n, uint16_t firstRing,
                                 unsigned ringCount)
{
    if (!caps || !mac || caps->magic != SWITCH_A3_CAPS_MAGIC || caps->version != SWITCH_A3_CAPS_VERSION ||
        caps->size != sizeof(*caps) || caps->status != SWITCH_A3_ATTACHED || caps->register_status || firstRing < 2 ||
        ringCount > UINT16_MAX || static_cast<uint32_t>(firstRing) + ringCount > 65536u)
        return;
    gInitialized = true;
#if DEVELOPMENT || DEBUG
    gDiagnostics = {};
#endif
    gStationPaused = gPauseReady = false;
    gScheduleRejected = false;
    gAttached = true;
    gRecoveryRequired = false;
    gPowered = true;
    if (++gSession == 0)
        ++gSession;
    resetTransportQueues();
    gConfiguration = gApplied = gSchedule = gAddressGeneration = gFirmwareGeneration = 0;
    gFirmwareOwnerGeneration = 0;
    gStateRevision = gObservedEpoch = 0;
    gBound = 0;
    gCreditLimit = kRadioCredits;
    gRings = {firstRing, static_cast<uint16_t>(ringCount), SWITCH_A3_MAX_FRAME, 0, kRadioCredits, 0};
    const bool replay = gHaveConfiguration && !gClosing;
    gDrainPending = replay;
    gDrainDeadlineNs = 0;
    armTxExpiry();
    gStopped = false;
    gDrainWaitEvent = false;
    gOwnershipEvent = gDrainEvent = 0;
    gKnownEpoch = 0;
    gClockError = 0;
    gRetireError = 0;
    gState = {};
    gState.version = SWLAN_AWDL_STATE_VERSION;
    gState.generation = gSession;
    gFeatures = caps->features;
    gD11n = d11n;
    memcpy(gMac, mac, sizeof gMac);
    const uint32_t session = gSession;
    checkStationPauseDone();
    if (replay)
        switch_wlan_a3_schedule_work();
    emitRadioEvent(session, SWLAN_AWDL_CONFIG_CHANGED);
}

void switch_wlan_a3_radio_lost(void)
{
    if (!gInitialized)
        return;
    gAttached = false;
    gPowered = false;
    gDrainPending = gDrainWaitEvent = false;
    resetTransportQueues();
    gApplied = gSchedule = gBound = 0;
    gState.ready = 0;
    gState.tx_credits = 0;
    gState.clock = {};
    gState.error = -ENXIO;
    gState.social_channels_valid = 0;
    checkStationPauseDone();
}

void switch_wlan_a3_radio_power(bool on)
{
    if (!gInitialized || !gAttached || gRecoveryRequired || gPowered == on)
        return;
    resetScheduleUpdate();
    gPowered = on;
    ++gLifetime;
    gCount = gHead = 0;
    gClockQueued = false;
    gVerifyState = false;
    gState.ready = 0;
    gState.error = 0;
    gRetireError = 0;
    cancelTx();
    gState.clock = {};
    gState.social_channels_valid = 0;
    gApplied = gSchedule = 0;
    gConfigured = false;
    if (on)
        resetRateAdaptation();
    const bool replay = on && (gFirmwareOwnerGeneration || (gHaveConfiguration && !gClosing && !gStationPaused));
    gDrainPending = replay;
    gDrainDeadlineNs = 0;
    gRetryAfterNs = 0;
    armTxExpiry();
    gStopped = false;
    gDrainWaitEvent = false;
    if (on && gFirmwareOwnerGeneration)
        enqueueJob(SWITCH_A3_STOP, nullptr, 0, false);
    const uint32_t session = gSession;
    checkStationPauseDone();
    if (replay)
        switch_wlan_a3_schedule_work();
    if (on) {
        emitRadioEvent(session, SWLAN_AWDL_RADIO_UP);
    } else {
        emitRadioEvent(session, SWLAN_AWDL_RADIO_DOWN);
    }
}

void switch_wlan_a3_radio_station_prepare_async(switch_a3_station_prepare_done_fn done, void *ctx)
{
    if (!done)
        return;
    if (!gInitialized || !gAttached || !gPowered) {
        done(0, ctx);
        return;
    }
    if (gRecoveryRequired) {
        done(gState.error ? gState.error : -ENXIO, ctx);
        return;
    }
    if (!gStationPaused) {
        gStationPaused = true;
        gPauseReady = !gFirmwareOwnerGeneration;
        if (!gPauseReady) {
            if (gState.ready && gHaveSchedule && !gDrainPending)
                requestScheduleUpdate();
            else
                deferDesired(false, gOwnershipEvent);
            switch_wlan_a3_schedule_work();
        }
    }
    if (gPauseReady) {
        done(0, ctx);
        return;
    }
    gPauseDone = done;
    gPauseDoneCtx = ctx;
    gPauseSession = gSession;
    gPauseDeadlineNs = hostNs() + 10000000000ULL;
    armTxExpiry();
}

void switch_wlan_a3_radio_station_resume(void)
{
    if (!gInitialized)
        return;
    const auto home = awdl_chan_of_freq(swlan_awdl_infra_freq());
    const bool paused = gStationPaused;
    gStationPaused = gPauseReady = false;
    gRetryAfterNs = 0;
    const bool current = paused && gAttached && gPowered && !gRecoveryRequired;
    const bool refresh = current && gState.social_channels_valid && !gState.social_channels;
    const bool replay = current && gHaveConfiguration && !gClosing;
    if (refresh)
        gVerifyState = true;
    if (replay) {
        const uint16_t channel = bcm_chanspec20(home.number, gD11n);
        if (channel)
            gDesiredConfiguration.chanspec = channel;
        gDesiredSchedule.infra_chanspec = channel;
        if (gState.ready && gHaveSchedule && !gDrainPending)
            requestScheduleUpdate();
        else
            deferDesired(false, gOwnershipEvent);
    }
    if (replay || refresh)
        switch_wlan_a3_schedule_work();
}

bool switch_wlan_a3_radio_present(void)
{
    return gInitialized && gAttached;
}

bool switch_wlan_a3_radio_caps(swlan_awdl_caps *caps)
{
    if (!caps || !gInitialized || !gAttached)
        return false;
    caps->has_native_awdl = 0;
    caps->soft_trial = 0;
    caps->requires_radio_ready = 1;
    caps->has_fullmac_awdl = (gFeatures & SWITCH_A3_FEATURE_FULLMAC_AWDL) != 0;
    caps->has_fullmac_data = (gFeatures & SWITCH_A3_FEATURE_FULLMAC_DATA) != 0;
    caps->has_tsf_clock = caps->has_fullmac_data ? 0 : 1;
    caps->can_monitor = (gFeatures & SWITCH_A3_FEATURE_RX) != 0;
    caps->can_inject = caps->can_tx_action = (gFeatures & SWITCH_A3_FEATURE_TX) != 0;
    caps->can_scheduled_hops = (gFeatures & SWITCH_A3_FEATURE_SCHEDULE) != 0;
    caps->can_stay_assoc = (gFeatures & SWITCH_A3_FEATURE_COEX) != 0;
    caps->max_inject_len = SWITCH_A3_MAX_FRAME;
    memcpy(caps->self_mac, gMac, sizeof gMac);
    return true;
}

int switch_wlan_a3_radio_state(swlan_awdl_state *state)
{
    if (!state || !gInitialized)
        return -ENXIO;
    *state = gState;
    state->applied_generation = gApplied;
    if (gFeatures & SWITCH_A3_FEATURE_FULLMAC_DATA) {
        if (!gKnownEpoch)
            state->tx_credits = 0;
    } else if (!switch_wlan_a3_clock_valid(state->clock, hostNs())) {
        state->tx_credits = 0;
    }
    return gAttached ? 0 : -ENXIO;
}
