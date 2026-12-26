// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWLANA3State.h"
#include "firmware/a3/awdl_fullmac_wire.h"

namespace switch_a3_host {
bool takeTxReady(uint32_t prevCredits, swlan_tx_ready_fn &fn, void *&ctx)
{
    if (!isFullmacTxReady() || !gState.tx_credits || !gTxReady || (!gEthTxWaiting && prevCredits != 0))
        return false;
    gEthTxWaiting = false;
    fn = gTxReady;
    ctx = gTxReadyContext;
    return true;
}

void armTxExpiry()
{
    uint64_t first = gDrainPending && gDrainDeadlineNs ? gDrainDeadlineNs : UINT64_MAX;
    if (gDrainPending && !gFirmwareOwnerGeneration && gRetryAfterNs && gRetryAfterNs < first)
        first = gRetryAfterNs;
    if (gPauseDone && gPauseDeadlineNs && gPauseDeadlineNs < first)
        first = gPauseDeadlineNs;
    if (gDrainDeadlineNs != kDrainExpired)
        for (const auto &pending : gPending)
            if (pending.id && pending.expires_ns < first)
                first = pending.expires_ns;
    if (first == UINT64_MAX) {
        if (gArmedTxExpiryNs != UINT64_MAX) {
            gArmedTxExpiryNs = UINT64_MAX;
            switch_wlan_a3_cancel_timer();
        }
    } else if (first != gArmedTxExpiryNs) {
        gArmedTxExpiryNs = first;
        switch_wlan_a3_arm_timer(first);
    }
}

void expireTx()
{
    swlan_awdl_event expired[kJobs];
    unsigned count = 0;
    const uint32_t prevCredits = gState.tx_credits;
    gArmedTxExpiryNs = UINT64_MAX;
    const uint64_t now = hostNs();
    const bool active = gAttached && gPowered && !gRecoveryRequired && gFirmwareOwnerGeneration;
    const bool retryDue = gDrainPending && !gFirmwareOwnerGeneration && gRetryAfterNs && gRetryAfterNs <= now;
    if (retryDue)
        gRetryAfterNs = 0;
    bool drain = gDrainPending && gDrainDeadlineNs && gDrainDeadlineNs <= now;
    for (const auto &pending : gPending)
        drain |= pending.id && pending.transport && pending.expires_ns <= now;
    for (auto &pending : gPending) {
        if (!pending.id || pending.expires_ns > now)
            continue;
        if (!pending.notified) {
            // The chip took it and may have sent it: ETIME, unlike ETIMEDOUT, tells the sender not to send it again.
            const uint16_t status = pending.transport ? ETIME : ETIMEDOUT;
            expired[count++] = {SWLAN_AWDL_TXDONE, pending.id, status, 0, gSession, pending.epoch};
        }
        pending.notified = true;
        if (pending.transport && active)
            pending.expires_ns = UINT64_MAX;
        else
            pending = {};
    }
    const bool pauseTimedOut = gPauseDone && gPauseDeadlineNs && gPauseDeadlineNs <= now && !gPauseReady && gAttached &&
                               gPowered && !gRecoveryRequired && gSession == gPauseSession;
    bool reconcile = false;
    if (pauseTimedOut) {
        const uint32_t session = gSession;
        gStationPaused = gPauseReady = false;
        gDrainPending = gDrainWaitEvent = false;
        resetScheduleUpdate();
        gRecoveryRequired = true;
        gCount = gHead = 0;
        gState.ready = 0;
        gState.tx_credits = 0;
        gState.clock = {};
        gState.error = -ETIMEDOUT;
        const auto cb = gPauseDone;
        void *const ctx = gPauseDoneCtx;
        gPauseDone = nullptr;
        gPauseDoneCtx = nullptr;
        gPauseDeadlineNs = 0;
        armTxExpiry();
        for (unsigned i = 0; i < count; ++i)
            switch_wlan_a3_notify(&expired[i]);
        emitRadioEvent(session, SWLAN_AWDL_RECOVERY_REQUIRED, 0, ETIMEDOUT);
        cb(-ETIMEDOUT, ctx);
        return;
    }
    reconcile = drain && active && gDrainDeadlineNs != kDrainExpired;
    if (reconcile) {
        if (gDrainPending)
            gDrainDeadlineNs = kDrainExpired;
        else
            deferDesired(false, gOwnershipEvent);
    } else if (gState.ready) {
        gState.tx_credits = creditRoom();
    }
    armTxExpiry();
    swlan_tx_ready_fn txReady = nullptr;
    void *txReadyContext = nullptr;
    takeTxReady(prevCredits, txReady, txReadyContext);
    for (unsigned i = 0; i < count; ++i)
        switch_wlan_a3_notify(&expired[i]);
    if (txReady)
        txReady(txReadyContext);
    if (reconcile || count || retryDue)
        switch_wlan_a3_schedule_work();
}

void cancelTx(bool retainSubmitted)
{
    for (auto &pending : gPending) {
        if (!pending.id || (retainSubmitted && pending.transport))
            continue;
        if (!pending.notified && !pending.isEth && gCancelCount < kJobs) {
            const uint16_t status = pending.transport ? ETIME : ECANCELED;
            gCancelled[gCancelCount++] = {SWLAN_AWDL_TXDONE, pending.id, status, 0, gSession, pending.epoch};
        }
        pending.notified = true;
        if (!pending.transport)
            pending = {};
    }
    gTxCount = gTxHead = 0;
    gState.tx_credits = 0;
    armTxExpiry();
    __atomic_store_n(&gDmaBlocked, false, __ATOMIC_RELEASE);
}
}  // namespace switch_a3_host

using namespace switch_a3_host;

namespace {

void writeTxEthHdr(uint8_t *dst, uint32_t reqId)
{
    static const uint8_t marker[6] = SWITCH_A3_TX_MARKER_BYTES;
    memcpy(dst, marker, sizeof marker);
    dst[6] = 0x02;
    dst[7] = 0x57;
    memcpy(dst + 8, &reqId, sizeof reqId);
    dst[12] = 0x88;
    dst[13] = 0xb5;
}

}  // namespace

int switch_wlan_a3_radio_tx(const swlan_tx_req *request)
{
    if (!request || !request->frame || request->len < 24 || request->len > SWITCH_A3_MAX_FRAME)
        return -EMSGSIZE;
    if (!gInitialized)
        return -ENXIO;
    if (request->rate_mcs != 0xff || ((request->flags & SWLAN_TX_NO_ACK) && !(request->frame[4] & 1)))
        return -EOPNOTSUPP;
    if (request->flags & ~(SWLAN_TX_NO_ACK | SWLAN_TX_ON_CHANNEL_ONLY))
        return -EINVAL;
    switch_a3_tx_header header = {};
    const uint64_t now = hostNs();
    const uint16_t chanspec =
        request->freq_mhz ? bcm_chanspec20(awdl_chan_of_freq(request->freq_mhz).number, gD11n) : 0;
    if (request->freq_mhz && !chanspec)
        return -EINVAL;
    if (!gAttached || !gPowered || !gState.ready || gScheduleUpdatePending || gScheduleRejected || gStationPaused ||
        !switch_wlan_a3_clock_valid(gState.clock, now) || request->generation != gSession ||
        request->clock_epoch != gState.clock.epoch)
        return -EAGAIN;
    unsigned pendingIndex = 0;
    while (pendingIndex < kJobs && gPending[pendingIndex].id)
        ++pendingIndex;
    if (!gState.tx_credits || gTxCount == kJobs || pendingIndex == kJobs)
        return -ENOBUFS;
    header.magic = SWITCH_A3_TX_MAGIC;
    header.version = SWITCH_A3_WIRE_VERSION;
    header.header_bytes = sizeof header;
    header.total_bytes = static_cast<uint32_t>(sizeof header + request->len);
    header.session = gSession;
    header.clock_epoch = gState.clock.epoch;
    header.schedule_generation = gSchedule;
    header.request_id = (++gRequest & INT32_MAX);
    if (!header.request_id)
        header.request_id = (++gRequest & INT32_MAX);
    header.firmware_generation = gFirmwareGeneration;
    const bool unicastData = (request->frame[0] & 0x0c) == 8 && !(request->frame[4] & 1);
    const uint8_t rateIndex = unicastData ? gDataRateIndex : 0;
    header.frame_bytes = static_cast<uint16_t>(request->len);
    header.chanspec = chanspec;
    header.flags = request->flags | SWITCH_A3_TX_ON_CHANNEL_ONLY;
    header.rate = unicastData ? kDataRates[rateIndex] : kLegacy6Mbps;
    const uint64_t nowTsf = gState.clock.tsf_us + (now - gState.clock.host_ns) / 1000;
    header.expiry_tsf = nowTsf + 1000000;
    if (request->deadline_tsf && request->deadline_tsf < header.expiry_tsf)
        header.expiry_tsf = request->deadline_tsf;
    if (header.expiry_tsf <= nowTsf)
        return -ETIMEDOUT;
    --gState.tx_credits;
    TxJob &job = gTx[(gTxHead + gTxCount++) % kJobs];
    job.session = gSession;
    job.lifetime = gLifetime;
    job.id = header.request_id;
    job.bytes = static_cast<uint16_t>(14 + header.total_bytes);
    writeTxEthHdr(job.frame, header.request_id);
    memcpy(job.frame + 14, &header, sizeof header);
    memcpy(job.frame + 14 + sizeof header, request->frame, request->len);
    const uint64_t expires = now + (header.expiry_tsf - nowTsf) * 1000;
    gPending[pendingIndex] = {header.request_id,
                              !(request->flags & SWLAN_TX_NO_ACK) && !(request->frame[4] & 1),
                              false,
                              false,
                              unicastData,
                              false,
                              rateIndex,
                              expires,
                              expires,
                              gState.clock.epoch,
                              gSchedule};
    armTxExpiry();
    switch_wlan_a3_schedule_work();
    return static_cast<int>(header.request_id);
}

namespace {
struct EthBatchCtx {
    swlan_tx_batch_next_fn next;
    void *ctx;
    uint32_t lastSession;
    uint32_t lastPendingId;
    unsigned filled;
    int error;
};

size_t fillEthBatchEnvelope(void *rawCtx, uint8_t *dst, size_t room)
{
    auto *f = static_cast<EthBatchCtx *>(rawCtx);
    constexpr size_t kEnvelopeHdr = 14 + sizeof(switch_a3_tx_header);
    if (room < kEnvelopeHdr + 14) {
        f->error = -EMSGSIZE;
        return 0;
    }
    const size_t maxPayload = SWITCH_A3_MAX_FRAME - 26u;
    const size_t payloadRoom = room - kEnvelopeHdr < maxPayload ? room - kEnvelopeHdr : maxPayload;

    if (!isFullmacTxReady()) {
        gEthTxWaiting = true;
        f->error = -EAGAIN;
        return 0;
    }
    unsigned slot = 0;
    while (slot < kJobs && gPending[slot].id)
        ++slot;
    if (!gState.tx_credits || slot == kJobs) {
        gEthTxWaiting = true;
        f->error = -ENOBUFS;
        return 0;
    }
    uint32_t requestId = (++gRequest & INT32_MAX);
    if (!requestId)
        requestId = (++gRequest & INT32_MAX);
    --gState.tx_credits;
    gPending[slot] = {requestId, false, true, true, false, true, 0, UINT64_MAX, UINT64_MAX, gKnownEpoch, gSchedule};
    const uint32_t session = gSession;
    const uint32_t fwGen = gFirmwareGeneration;

    const size_t ethLen = f->next(f->ctx, dst + kEnvelopeHdr, payloadRoom);
    if (!ethLen || ethLen < 14 || ethLen > payloadRoom) {
        if (gSession == session && gPending[slot].id == requestId && gPending[slot].isEth) {
            gPending[slot] = {};
            if (gState.ready)
                gState.tx_credits = creditRoom();
        }
        if (ethLen)
            f->error = -EMSGSIZE;
        return 0;
    }

    writeTxEthHdr(dst, requestId);
    switch_a3_tx_header header = {};
    header.magic = SWITCH_A3_TX_MAGIC;
    header.version = SWITCH_A3_WIRE_VERSION;
    header.header_bytes = sizeof header;
    header.total_bytes = static_cast<uint32_t>(sizeof header + ethLen);
    header.session = session;
    header.clock_epoch = 0;
    header.schedule_generation = 0;
    header.request_id = requestId;
    header.frame_bytes = static_cast<uint16_t>(ethLen);
    header.chanspec = 0;
    header.flags = SWITCH_A3_TX_ETHERNET | SWITCH_A3_TX_RELATIVE_TTL | SWITCH_A3_TX_ON_CHANNEL_ONLY;
    header.rate = 0;
    header.earliest_tsf = 0;
    header.expiry_tsf = 1000000u;
    header.firmware_generation = fwGen;
    memcpy(dst + 14, &header, sizeof header);

    f->lastSession = session;
    f->lastPendingId = requestId;
    ++f->filled;
    return kEnvelopeHdr + ethLen;
}

void rollbackLastEthPending(const EthBatchCtx &fill)
{
    if (!fill.lastPendingId)
        return;
    if (gSession == fill.lastSession) {
        for (auto &pending : gPending) {
            if (pending.id == fill.lastPendingId && pending.isEth) {
                pending = {};
                if (gState.ready)
                    gState.tx_credits = creditRoom();
                break;
            }
        }
    }
}
}  // namespace

unsigned switch_wlan_a3_radio_tx_eth_batch(swlan_tx_batch_next_fn next, void *context, unsigned max)
{
    if (!next || !max)
        return 0;

    struct Args {
        swlan_tx_batch_next_fn next;
        void *context;
        unsigned max;
        unsigned sent;
    } args = {next, context, max, 0};

    swlan_radio_run(
        [](void *raw) {
            auto *a = static_cast<Args *>(raw);
            if (!gInitialized)
                return;
            EthBatchCtx fill = {a->next, a->context, 0, 0, 0, 0};
            int dmaError = 0;
            const unsigned sent = switch_wlan_a3_dma_tx_direct_batch(fillEthBatchEnvelope, &fill, a->max, &dmaError);
            if (sent < fill.filled)
                rollbackLastEthPending(fill);
            a->sent = sent;
        },
        &args);
    return args.sent;
}

int switch_wlan_a3_radio_tx_eth(swlan_tx_copy_fn copyPayload, void *context, size_t length)
{
    if (!copyPayload || length < 14 || length + 26u > SWITCH_A3_MAX_FRAME)
        return -EMSGSIZE;

    struct Args {
        swlan_tx_copy_fn copyPayload;
        void *context;
        size_t length;
        int result;
    } args = {copyPayload, context, length, -ENXIO};

    swlan_radio_run(
        [](void *raw) {
            auto *a = static_cast<Args *>(raw);
            if (!gInitialized) {
                a->result = -ENXIO;
                return;
            }
            struct SingleCtx {
                swlan_tx_copy_fn copy;
                void *ctx;
                size_t len;
                bool failed;
            } single = {a->copyPayload, a->context, a->length, false};
            const auto nextOne = [](void *rawSingle, uint8_t *dst, size_t room) -> size_t {
                auto *s = static_cast<SingleCtx *>(rawSingle);
                if (s->len > room)
                    return 0;
                if (s->copy(s->ctx, dst, s->len) != s->len) {
                    s->failed = true;
                    return 0;
                }
                return s->len;
            };
            EthBatchCtx fill = {nextOne, &single, 0, 0, 0, 0};
            int dmaError = 0;
            const unsigned sent = switch_wlan_a3_dma_tx_direct_batch(fillEthBatchEnvelope, &fill, 1, &dmaError);
            if (sent < fill.filled)
                rollbackLastEthPending(fill);
            if (sent)
                a->result = 0;
            else if (single.failed)
                a->result = -EIO;
            else
                a->result = fill.error ? fill.error : (dmaError ? dmaError : -EAGAIN);
        },
        &args);
    return args.result;
}

bool switch_wlan_a3_radio_tx_allowed(const uint8_t *envelope, size_t length)
{
    if (!gInitialized)
        return false;
    switch_a3_tx_header header = {};
    bool valid = gAttached && gPowered && !gRecoveryRequired && gState.ready && !gScheduleUpdatePending &&
                 !gScheduleRejected && !gStationPaused && switch_wlan_a3_clock_valid(gState.clock, hostNs()) &&
                 switch_a3_tx_decode(envelope, length, gSession, gState.clock.epoch, &header) &&
                 header.schedule_generation == gSchedule;
    if (valid) {
        valid = false;
        for (const auto &pending : gPending)
            valid |= pending.id == header.request_id && pending.transport && !pending.notified &&
                     pending.epoch == header.clock_epoch && pending.schedule == header.schedule_generation;
    }
    return valid;
}

static void switch_wlan_a3_state_event(const uint8_t *frame, size_t length)
{
    switch_a3_reply state = {};
    if (length != sizeof state)
        return;
    memcpy(&state, frame, sizeof state);
    if (!switch_a3_state_valid(state, length) || state.request_id || !state.session || state.status)
        return;
    const uint32_t prevCredits = gState.tx_credits;
    if (!gAttached || !gPowered || gRecoveryRequired || state.session != gSession ||
        (gKnownEpoch && static_cast<int32_t>(state.clock_epoch - gKnownEpoch) < 0) ||
        (state.state == SWITCH_A3_RUNNING && state.applied_generation != gConfiguration &&
         !scheduleGenerationCurrent(state.applied_generation)) ||
        !observeReply(state))
        return;
    ++gOwnershipEvent;
    observeSchedule(state);
    if (gDrainPending && !state.fault_status && stoppedForOwner(state)) {
        applySnapshot(state);
        gVerifyState = false;
        switch_wlan_a3_schedule_work();
        return;
    }
    const bool running = state.state == SWITCH_A3_RUNNING && !state.fault_status && state.legal_social_channels &&
                         state.clock_epoch == gKnownEpoch &&
                         (state.features & SWITCH_A3_FEATURE_REQUIRED) == SWITCH_A3_FEATURE_REQUIRED;
    const bool verify = !running || !gState.ready;
    const bool scheduleWake = gScheduleUpdatePending;
    if (verify) {
#if DEVELOPMENT || DEBUG
        if (!gClosing && (state.fault_status || state.state == SWITCH_A3_FAULTED || state.clock_epoch != gKnownEpoch ||
                          (state.features & SWITCH_A3_FEATURE_REQUIRED) != SWITCH_A3_FEATURE_REQUIRED))
            gDiagnostics.fault_pending = true;
#endif
        if (gApplied && (state.state_generation == gApplied ||
                         (gScheduleUpdatePending && state.state_generation == gScheduleRequest)))
            gState.ready = gState.tx_credits = 0;
        gVerifyState = true;
    } else {
        updateCredits(state.tx_credits);
    }
    swlan_tx_ready_fn txReady = nullptr;
    void *txReadyContext = nullptr;
    takeTxReady(prevCredits, txReady, txReadyContext);
    if (verify || scheduleWake)
        switch_wlan_a3_schedule_work();
    else
        emitRadioEvent(state.session, SWLAN_AWDL_CONFIG_CHANGED, 0, 0, state.tsf);
    if (txReady)
        txReady(txReadyContext);
}

bool switch_wlan_a3_radio_rx_eth_loan(uint8_t *base, uint32_t offset, size_t length, size_t bufferSize, uint32_t id,
                                      swlan_rx_release_fn release, void *releaseContext)
{
    if (!base || !release || !gInitialized || length < sizeof(switch_a3_raw_rx) + 14 || offset > bufferSize ||
        length > bufferSize - offset)
        return false;
    const uint8_t *frame = base + offset;
    uint32_t magic = 0;
    uint16_t flags = 0;
    memcpy(&magic, frame, sizeof magic);
    memcpy(&flags, frame + offsetof(switch_a3_raw_rx, flags), sizeof flags);
    if (magic != SWITCH_A3_RAW_RX_MAGIC || !(flags & SWITCH_A3_RX_ETHERNET))
        return false;
    switch_a3_raw_rx header = {};
    size_t frameLength = 0;
    const bool receiveReady = isReceiveReady();
    const bool decoded = receiveReady &&
                         switch_a3_rx_decode(frame, length, gSession, gKnownEpoch, gApplied, &header, &frameLength) &&
                         (header.flags & SWITCH_A3_RX_ETHERNET);
    const swlan_rx_loan_fn loan = decoded ? gEthLoan : nullptr;
    void *ctx = gEthContext;
    if (!loan)
        return false;
#if DEVELOPMENT || DEBUG
    ++gDiagnostics.rx_records;
    ++gDiagnostics.rx_delivered;
#endif
    if (loan(ctx, base, offset + static_cast<uint32_t>(sizeof header), frameLength, bufferSize, id, release,
             releaseContext))
        return true;
#if DEVELOPMENT || DEBUG
    --gDiagnostics.rx_records;
    --gDiagnostics.rx_delivered;
#endif
    return false;
}

bool switch_wlan_a3_radio_frame(const uint8_t *frame, size_t length)
{
    if (!frame || length < 4 || !gInitialized)
        return false;
    uint32_t magic = 0;
    memcpy(&magic, frame, sizeof magic);
    if (magic == SWITCH_A3_STATE_MAGIC) {
        switch_wlan_a3_state_event(frame, length);
        return true;
    }
    if (magic == SWITCH_A3_AWDL_EVENT_MAGIC) {
        if (length != sizeof(switch_a3_awdl_event))
            return true;
        switch_a3_awdl_event ev = {};
        memcpy(&ev, frame, sizeof ev);
        if (ev.version != SWITCH_A3_AWDL_EVENT_VERSION || ev.size != sizeof ev)
            return true;
        const swlan_awdl_fm_evt_fn cb = gAttached ? gFullmacEvent : nullptr;
        void *ctx = gFullmacEventContext;
        if (cb)
            cb(ctx, &ev, sizeof ev);
        return true;
    }
    if (magic != SWITCH_A3_RAW_RX_MAGIC && magic != SWITCH_A3_TX_STATUS_MAGIC)
        return false;
    switch_a3_raw_rx header = {};
    size_t frameLength = 0;
    const bool receiveReady = isReceiveReady();
#if DEVELOPMENT || DEBUG
    if (magic == SWITCH_A3_RAW_RX_MAGIC) {
        ++gDiagnostics.rx_records;
        if (!receiveReady)
            ++gDiagnostics.rx_unready;
    } else {
        ++gDiagnostics.tx_records;
    }
#endif
    if (receiveReady && magic == SWITCH_A3_RAW_RX_MAGIC &&
        switch_a3_rx_decode(frame, length, gSession, gKnownEpoch, gApplied, &header, &frameLength)) {
        if (header.flags & SWITCH_A3_RX_ETHERNET) {
            const swlan_eth_rx_fn ethReceive = gAttached ? gEthRx : nullptr;
            void *context = gEthContext;
#if DEVELOPMENT || DEBUG
            if (ethReceive)
                ++gDiagnostics.rx_delivered;
            else
                ++gDiagnostics.rx_unbound;
#endif
            if (ethReceive)
                ethReceive(context, frame + sizeof header, frameLength);
            return true;
        }
        swlan_rx_meta meta = {};
        meta.tsf = header.tsf;
        const uint8_t channel = bcm_chanspec_primary(header.chanspec);
        meta.freq_mhz = awdl_chan_freq(awdl_chan{channel, awdl_opclass_20mhz(channel)});
        meta.rssi_dbm = header.rssi;
        meta.flags = SWLAN_RX_FCS_OK;
        meta.generation = gSession;
        meta.clock_epoch = header.clock_epoch;
        meta.applied_generation = header.config_generation;
        const swlan_rx_fn receive = gAttached && meta.freq_mhz ? gRx : nullptr;
        void *context = gRxContext;
#if DEVELOPMENT || DEBUG
        if (receive)
            ++gDiagnostics.rx_delivered;
        else
            ++gDiagnostics.rx_unbound;
#endif
        if (receive)
            receive(context, frame + sizeof header, frameLength, &meta);
        return true;
    }
#if DEVELOPMENT || DEBUG
    if (magic == SWITCH_A3_RAW_RX_MAGIC && receiveReady) {
        if (switch_a3_rx_decode(frame, length, header.session, header.clock_epoch, header.config_generation, &header,
                                &frameLength))
            ++gDiagnostics.rx_stale;
        else
            ++gDiagnostics.rx_invalid;
    }
#endif
    const uint32_t prevCredits = gState.tx_credits;
    switch_a3_tx_status status = {};
    bool valid = false, report = false, isEth = false;
    uint16_t result = 0;
    if (gAttached && magic == SWITCH_A3_TX_STATUS_MAGIC && length == sizeof(switch_a3_tx_status)) {
        uint32_t reqId = 0;
        memcpy(&reqId, frame + offsetof(switch_a3_tx_status, request_id), sizeof reqId);
        for (auto &pending : gPending) {
            if (!pending.id || !pending.transport || pending.id != reqId)
                continue;
            const bool matched =
                (pending.isEth && switch_a3_tx_status_decode(frame, length, gSession, 0, 0, &status)) ||
                switch_a3_tx_status_decode(frame, length, gSession, pending.epoch, pending.schedule, &status);
            if (!matched)
                continue;
            isEth = pending.isEth;
            const bool acked = (status.flags & (SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED)) ==
                               (SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
            result = status.status == SWITCH_A3_TX_SENT        ? (pending.ack && !acked ? EIO : 0)
                     : status.status == SWITCH_A3_TX_EXPIRED   ? ETIMEDOUT
                     : status.status == SWITCH_A3_TX_CANCELLED ? ECANCELED
                                                               : EPROTO;
            if (!isEth && pending.unicastData && status.status == SWITCH_A3_TX_SENT) {
                if (acked) {
                    gDataMissStreak = 0;
                    if (gDataRateIndex < kDataRateMax && ++gDataAckStreak >= kDataRateStepUpAcks) {
                        ++gDataRateIndex;
                        gDataAckStreak = 0;
                    }
                } else if (pending.ack) {
                    gDataAckStreak = 0;
                    if (pending.rateIndex == gDataRateIndex && ++gDataMissStreak >= kDataRateStepDownMisses) {
                        if (gDataRateIndex > 0)
                            --gDataRateIndex;
                        gDataMissStreak = 0;
                    }
                }
            }
#if DEVELOPMENT || DEBUG
            gDiagnostics.tx_last_id = status.request_id;
            gDiagnostics.tx_last_status = static_cast<uint16_t>(status.status);
            gDiagnostics.tx_last_flags = status.flags;
            gDiagnostics.tx_last_tsf = status.tsf;
            gDiagnostics.tx_sent += status.status == SWITCH_A3_TX_SENT;
            gDiagnostics.tx_expired += status.status == SWITCH_A3_TX_EXPIRED;
            gDiagnostics.tx_cancelled += status.status == SWITCH_A3_TX_CANCELLED;
            gDiagnostics.tx_failed += status.status == SWITCH_A3_TX_FAILED;
            gDiagnostics.tx_ack_missing += status.status == SWITCH_A3_TX_SENT && result != 0;
#endif
            report = !pending.notified && !isEth;
            pending = {};
            ++gOwnershipEvent;
            if (gState.ready)
                gState.tx_credits = creditRoom();
            if (!isEth)
                armTxExpiry();
            valid = true;
            break;
        }
    }
#if DEVELOPMENT || DEBUG
    if (magic == SWITCH_A3_TX_STATUS_MAGIC && !valid)
        ++gDiagnostics.tx_rejected;
#endif
    swlan_tx_ready_fn txReady = nullptr;
    void *txReadyContext = nullptr;
    if (valid)
        takeTxReady(prevCredits, txReady, txReadyContext);
    const bool wakeWorker = valid && hasPendingWork();
    if (valid) {
        if (report)
            emitRadioEvent(status.session, SWLAN_AWDL_TXDONE, status.request_id, result,
                           (status.flags & SWITCH_A3_TX_TSF_VALID) ? status.tsf : 0);
        else if (!isEth)
            emitRadioEvent(status.session, SWLAN_AWDL_TX_CREDIT);
        if (txReady)
            txReady(txReadyContext);
        if (wakeWorker)
            switch_wlan_a3_schedule_work();
    }
    return true;
}

void switch_wlan_a3_radio_dma_ready(void)
{
    const bool transmit = __atomic_exchange_n(&gDmaBlocked, false, __ATOMIC_ACQ_REL);
    const bool drain = __atomic_exchange_n(&gDrainDmaWait, false, __ATOMIC_ACQ_REL);
    if (transmit || drain)
        switch_wlan_a3_schedule_work();
}

void switch_wlan_a3_radio_tx_wake(void)
{
    if (!gInitialized)
        return;
    const swlan_tx_ready_fn txReady = isFullmacTxReady() && gState.tx_credits > 0 ? gTxReady : nullptr;
    void *txReadyContext = gTxReadyContext;
    if (txReady) {
        gEthTxWaiting = false;
        txReady(txReadyContext);
    }
}
