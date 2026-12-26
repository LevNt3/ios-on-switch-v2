// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/errno.h>
#include "../../kits/SwitchTime/SwitchTime.h"
#if DEVELOPMENT || DEBUG
#include <IOKit/IOLib.h>
#include "SwitchWLANA3State.h"

namespace switch_a3_host {
SwitchWLANA3Diagnostics gDiagnostics;
}
#endif
#include "SwitchWLANA3Clock.h"
#include "SwitchWLANA3Wire.h"
#include "awdl/awdl_radio.h"

namespace {
#if DEVELOPMENT || DEBUG
bool diagnosticRequest(const SwitchWLANA3Job &job, uint64_t now)
{
    using namespace switch_a3_host;
    const bool stateRequest = job.control.operation == SWITCH_A3_GET_STATE;
    if ((!stateRequest && job.control.operation != SWITCH_A3_GET_CLOCK) || !gInitialized)
        return false;
    const bool fault = stateRequest && !gState.ready && !gDiagnostics.fault_requested &&
                       (gDiagnostics.fault_pending || gState.error || gRetireError || gRecoveryRequired);
    const bool capture = gAttached && gPowered && job.control.session == gSession && job.lifetime == gLifetime &&
                         (fault || (gState.ready && switch_a3_diagnostic_due(gDiagnostics, now)));
    if (capture) {
        ++gDiagnostics.requests;
        gDiagnostics.fault_requested |= fault;
        gDiagnostics.requested_ns = now;
    }
    return capture;
}

void diagnosticFault(const char *which, const switch_a3_fault_record &fault)
{
    if (!fault.sequence)
        return;
    IOLog("SwitchWLAN: A3 diagnostic cause %s: sequence %u reason %u native %d owner %u/%u/%u "
          "observed/deadline/actual %llu/%llu/%llu us channel %#x/%#x\n",
          which, fault.sequence, fault.reason, fault.native_error, fault.session, fault.epoch, fault.config,
          static_cast<unsigned long long>(fault.observed_tsf), static_cast<unsigned long long>(fault.deadline_tsf),
          static_cast<unsigned long long>(fault.actual_tsf), fault.target_chanspec, fault.actual_chanspec);
}

void diagnosticReply(const SwitchWLANA3Job &job, const switch_a3_reply &reply, const void *data, size_t bytes)
{
    using namespace switch_a3_host;
    struct switch_a3_diagnostic snapshot = {};
    const bool valid = switch_a3_diagnostic_decode(data, bytes, reply, snapshot);
    const bool current = gAttached && gPowered && job.control.session == gSession && job.lifetime == gLifetime &&
                         (!gKnownEpoch || static_cast<int32_t>(reply.clock_epoch - gKnownEpoch) >= 0);
    const bool stationActive = gState.ready && !gStationPaused && !gClosing && !gDrainPending;
    const SwitchWLANA3Diagnostics host = gDiagnostics;
    if (!current)
        return;
    if (!valid) {
        IOLog("SwitchWLAN: A3 diagnostic unavailable: session %u epoch %u generation %u, %u bytes\n", reply.session,
              reply.clock_epoch, reply.applied_generation, static_cast<unsigned>(bytes));
        return;
    }
    const uint32_t *c = snapshot.counters;
    IOLog("SwitchWLAN: A3 diagnostic TX: session %u epoch %u config %u revision %u sample %llu us, "
          "ingress %u native %u physical-status %u export-drop %u\n",
          snapshot.session, snapshot.clock_epoch, reply.applied_generation, reply.state_revision,
          static_cast<unsigned long long>(reply.tsf), c[SWITCH_A3_DIAG_TX_INGRESS], c[SWITCH_A3_DIAG_TX_NATIVE],
          c[SWITCH_A3_DIAG_TX_STATUS], c[SWITCH_A3_DIAG_TX_STATUS_EXPORT_DROP]);
    IOLog("SwitchWLAN: A3 diagnostic channel: session %u epoch %u schedule blocks %u "
          "fault %u, PM request %u packet %u physical-ack %u rejected %u status %#x reason %u gate allow %u deny %u; "
          "excursions start %u enter %u return %u\n",
          snapshot.session, snapshot.clock_epoch, c[SWITCH_A3_DIAG_SCHED_BLOCK], c[SWITCH_A3_DIAG_SCHED_FAULT],
          snapshot.pm_requests, snapshot.pm_packets, snapshot.pm_acks, snapshot.pm_failed, snapshot.pm_status,
          snapshot.pm_reason, c[SWITCH_A3_DIAG_GATE_ALLOW], c[SWITCH_A3_DIAG_GATE_DENY],
          c[SWITCH_A3_DIAG_EXCURSION_START], c[SWITCH_A3_DIAG_EXCURSION_ENTER], c[SWITCH_A3_DIAG_EXCURSION_RETURN]);
    const auto &beacon = snapshot.beacon;
    if (stationActive && beacon.chanspec && beacon.radio_tsf && beacon.radio_tsf <= reply.tsf)
        IOLog("SwitchWLAN: A3 AP beacon: session %u epoch %u config %u bssid %02x:%02x:%02x:%02x:%02x:%02x "
              "channel %#x AP %llu RX %llu us\n",
              snapshot.session, snapshot.clock_epoch, reply.applied_generation, beacon.bssid[0], beacon.bssid[1],
              beacon.bssid[2], beacon.bssid[3], beacon.bssid[4], beacon.bssid[5], beacon.chanspec,
              static_cast<unsigned long long>(beacon.ap_tsf), static_cast<unsigned long long>(beacon.radio_tsf));
    if (snapshot.dwell_owner.session && snapshot.dwell_entered && snapshot.dwell_entered <= snapshot.dwell_returned)
        IOLog("SwitchWLAN: A3 observed dwell: session %u epoch %u config %u channel %#x RX-ready %llu "
              "last-before-return %llu us\n",
              snapshot.dwell_owner.session, snapshot.dwell_owner.epoch, snapshot.dwell_owner.generation,
              snapshot.dwell_channel, static_cast<unsigned long long>(snapshot.dwell_entered),
              static_cast<unsigned long long>(snapshot.dwell_returned));
    IOLog("SwitchWLAN: A3 diagnostic RX: session %u epoch %u hook %u header %u phy %u action %u prefix-PSF %u "
          "prefix-MIF %u bssid %u destination %u timestamp %u split %u export %u "
          "drop %u fetch-failed %u; host records %u unready %u invalid %u stale %u unbound %u delivered %u; "
          "TX records %u rejected %u sent %u expired %u cancelled %u failed %u ack-missing %u\n",
          snapshot.session, snapshot.clock_epoch, c[SWITCH_A3_DIAG_RX_HOOK], c[SWITCH_A3_DIAG_RX_HEADER],
          c[SWITCH_A3_DIAG_RX_PHY], c[SWITCH_A3_DIAG_RX_ACTION], c[SWITCH_A3_DIAG_RX_PSF], c[SWITCH_A3_DIAG_RX_MIF],
          c[SWITCH_A3_DIAG_RX_BSSID], c[SWITCH_A3_DIAG_RX_DEST], c[SWITCH_A3_DIAG_RX_MATCH], c[SWITCH_A3_DIAG_RX_SPLIT],
          c[SWITCH_A3_DIAG_RX_EXPORT], c[SWITCH_A3_DIAG_RX_DROP], c[SWITCH_A3_DIAG_RX_FETCH_FAILED], host.rx_records,
          host.rx_unready, host.rx_invalid, host.rx_stale, host.rx_unbound, host.rx_delivered, host.tx_records,
          host.tx_rejected, host.tx_sent, host.tx_expired, host.tx_cancelled, host.tx_failed, host.tx_ack_missing);
    diagnosticFault("first", snapshot.first_fault);
    diagnosticFault("latest", snapshot.latest_fault);
}
#endif

int firmwareError(int status)
{
    switch (status) {
    case 0:
        return 0;
    case -2:
        return -EINVAL;
    case -14:
        return -EMSGSIZE;
    case -16:
        return -EBUSY;
    case -22:
        return -ENOBUFS;
    case -23:
        return -EOPNOTSUPP;
    case -25:
        return -EAGAIN;
    case -27:
        return -ENOMEM;
    case -29:
        return -ERANGE;
    case -35:
        return -ESTALE;
    default:
        return -EIO;
    }
}

bool sampleOf(const switch_a3_reply &reply, uint64_t before, uint64_t after, swlan_awdl_clock_sample &sample)
{
    if (after < before || reply.tsf > INT64_MAX || before > INT64_MAX || after > INT64_MAX ||
        !reply.firmware_generation || after - before >= 2 * (SWITCH_AWDL_CLOCK_UNCERTAINTY_NS - 4000ULL))
        return false;
    const uint64_t span = after - before;
    sample = {reply.tsf, before + span / 2, static_cast<uint32_t>(span / 2 + 4000), reply.clock_epoch};
    return true;
}

bool clockOutlier(const swlan_awdl_clock_sample &previous, const swlan_awdl_clock_sample &sample, bool &forward)
{
    if (!previous.host_ns || previous.epoch != sample.epoch || sample.host_ns <= previous.host_ns)
        return false;
    const uint64_t elapsed = sample.host_ns - previous.host_ns;
    const uint64_t predicted = previous.tsf_us + elapsed / 1000;
    forward = sample.tsf_us > predicted;
    const uint64_t residual = forward ? sample.tsf_us - predicted : predicted - sample.tsf_us;
    const uint64_t tolerance =
        switch_awdl_radio_clock_tolerance_us(previous.uncertainty_ns, sample.uncertainty_ns, elapsed);
    return residual > SWITCH_AWDL_CLOCK_JUMP_US && residual > tolerance;
}

bool clocksAgree(const swlan_awdl_clock_sample &first, const swlan_awdl_clock_sample &second)
{
    if (first.epoch != second.epoch || second.host_ns <= first.host_ns)
        return false;
    const uint64_t elapsed = second.host_ns - first.host_ns;
    const uint64_t predicted = first.tsf_us + elapsed / 1000;
    const uint64_t residual = second.tsf_us > predicted ? second.tsf_us - predicted : predicted - second.tsf_us;
    return residual <= switch_awdl_radio_clock_tolerance_us(first.uncertainty_ns, second.uncertainty_ns, elapsed);
}

struct ExchangeState {
    SwitchWLANA3Job job;
    switch_a3_exchange_done_fn done;
    void *ctx;
    size_t capacity;
    bool diagnostic;
    uint64_t token;
};

ExchangeState gExchange;
uint64_t gExchangeSeq;
uint64_t gActiveExchangeToken;

void onRawControlDone(int error, const void *data, size_t returned, uint64_t beforeNs, uint64_t afterNs, void *ctx)
{
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
    if (!token || token != gActiveExchangeToken)
        return;
    const ExchangeState ex = gExchange;
    gActiveExchangeToken = 0;

    switch_a3_reply reply = {};
    size_t replyBytes = returned;
#if DEVELOPMENT || DEBUG
    if (ex.diagnostic && returned >= sizeof reply && returned <= ex.capacity)
        replyBytes = sizeof reply;
#endif
    const bool decoded = !error && data && switch_a3_reply_decode(data, replyBytes, &ex.job.control, &reply);
    if (!error) {
        if (decoded) {
            error = firmwareError(reply.status);
        } else {
            reply = {};
            error = -EPROTO;
        }
    }
#if DEVELOPMENT || DEBUG
    if (ex.diagnostic && decoded) {
        diagnosticReply(ex.job, reply, static_cast<const uint8_t *>(data) + sizeof reply, returned - sizeof reply);
    }
    if (error) {
        IOLog("SwitchWLAN: A3 control failed: operation %u request %u session %u epoch %u generation %u, result %d "
              "after %llu us (%u reply bytes)\n",
              ex.job.control.operation, ex.job.control.request_id, ex.job.control.session, ex.job.control.clock_epoch,
              ex.job.control.config_generation, error, static_cast<unsigned long long>((afterNs - beforeNs) / 1000),
              static_cast<unsigned>(returned));
    }
#endif
    if (ex.done)
        ex.done(error, reply, beforeNs, afterNs, ex.ctx);
}

struct CalibrateState {
    SwitchWLANA3Job job;
    swlan_awdl_clock_sample previous;
    swlan_awdl_clock_sample sample;
    switch_a3_reply reply;
    swlan_awdl_clock_sample observations[3];
    uint64_t bestSpan;
    uint32_t epoch;
    unsigned sampleIndex;
    unsigned observed;
    int error;
    bool (*current)(uint32_t, uint32_t, uint32_t);
    switch_a3_calibrate_done_fn done;
    void *ctx;
    uint64_t token;
};

CalibrateState gCal;
uint64_t gActiveCalToken;

void calStepSample();

void finishCalibrate(int error)
{
    const auto cb = gCal.done;
    void *const ctx = gCal.ctx;
    const swlan_awdl_clock_sample sample = gCal.sample;
    const switch_a3_reply reply = gCal.reply;
    gActiveCalToken = 0;
    if (cb)
        cb(error, sample, reply, ctx);
}

void onCalAfterResetDone(int error, const switch_a3_reply &reply, uint64_t beforeNs, uint64_t afterNs, void *ctx)
{
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
    if (!token || token != gActiveCalToken)
        return;
    gCal.reply = reply;
    if (!error && !sampleOf(gCal.reply, beforeNs, afterNs, gCal.sample))
        error = -EAGAIN;
    finishCalibrate(error);
}

void onCalResetDone(int error, const switch_a3_reply &reply, uint64_t, uint64_t, void *ctx)
{
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
    if (!token || token != gActiveCalToken)
        return;
    gCal.reply = reply;
    if (error) {
        finishCalibrate(error);
        return;
    }
    if (!gCal.current(gCal.job.control.session, gCal.job.lifetime, 0)) {
        finishCalibrate(-ECANCELED);
        return;
    }
    switch_wlan_a3_exchange_async(gCal.job, onCalAfterResetDone,
                                  reinterpret_cast<void *>(static_cast<uintptr_t>(gCal.token)));
}

void onCalSampleDone(int result, const switch_a3_reply &candidate, uint64_t beforeNs, uint64_t afterNs, void *ctx)
{
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
    if (!token || token != gActiveCalToken)
        return;
    bool skipped = false;
    if (candidate.state_revision) {
        if (gCal.reply.state_revision &&
            static_cast<int32_t>(candidate.state_revision - gCal.reply.state_revision) <= 0) {
            skipped = true;
        } else {
            gCal.reply = candidate;
            if (gCal.epoch != candidate.clock_epoch) {
                gCal.epoch = candidate.clock_epoch;
                gCal.bestSpan = UINT64_MAX;
                gCal.sample = {};
                gCal.observed = 0;
                gCal.error = -EAGAIN;
            }
        }
    }
    if (!skipped) {
        if (result) {
            if (gCal.bestSpan == UINT64_MAX)
                gCal.error = result;
        } else {
            swlan_awdl_clock_sample measured = {};
            if (sampleOf(candidate, beforeNs, afterNs, measured)) {
                gCal.observations[gCal.observed++] = measured;
                if (afterNs - beforeNs < gCal.bestSpan) {
                    gCal.bestSpan = afterNs - beforeNs;
                    gCal.sample = measured;
                    gCal.error = 0;
                }
            }
        }
    }
    ++gCal.sampleIndex;
    if (gCal.sampleIndex < 3) {
        calStepSample();
        return;
    }
    if (gCal.error || gCal.previous.epoch != gCal.sample.epoch || !gCal.previous.host_ns ||
        gCal.sample.host_ns <= gCal.previous.host_ns) {
        finishCalibrate(gCal.error);
        return;
    }
    bool confirmed = false;
    swlan_awdl_clock_sample accepted = {};
    for (unsigned i = 0; i < gCal.observed; ++i) {
        bool forward = false;
        if (!clockOutlier(gCal.previous, gCal.observations[i], forward)) {
            if (!accepted.epoch || gCal.observations[i].uncertainty_ns < accepted.uncertainty_ns)
                accepted = gCal.observations[i];
            continue;
        }
        for (unsigned j = i + 1; j < gCal.observed; ++j) {
            bool nextForward = false;
            if (clockOutlier(gCal.previous, gCal.observations[j], nextForward) && forward == nextForward &&
                clocksAgree(gCal.observations[i], gCal.observations[j]))
                confirmed = true;
        }
    }
    if (!confirmed) {
        gCal.sample = accepted;
        finishCalibrate(accepted.epoch ? 0 : -EAGAIN);
        return;
    }
    if (!gCal.current(gCal.job.control.session, gCal.job.lifetime, gCal.reply.state_revision)) {
        finishCalibrate(-ESTALE);
        return;
    }
    SwitchWLANA3Job reset = gCal.job;
    reset.control.operation = SWITCH_A3_RESET_CLOCK;
    switch_wlan_a3_exchange_async(reset, onCalResetDone, reinterpret_cast<void *>(static_cast<uintptr_t>(gCal.token)));
}

void calStepSample()
{
    if (!gCal.current(gCal.job.control.session, gCal.job.lifetime, 0)) {
        finishCalibrate(-ECANCELED);
        return;
    }
    switch_wlan_a3_exchange_async(gCal.job, onCalSampleDone,
                                  reinterpret_cast<void *>(static_cast<uintptr_t>(gCal.token)));
}

}  // namespace

bool switch_wlan_a3_clock_valid(const swlan_awdl_clock_sample &sample, uint64_t now_ns)
{
    return sample.epoch && sample.host_ns && sample.uncertainty_ns < SWITCH_AWDL_CLOCK_UNCERTAINTY_NS &&
           now_ns >= sample.host_ns &&
           now_ns - sample.host_ns <
               (SWITCH_AWDL_CLOCK_UNCERTAINTY_NS - sample.uncertainty_ns) * 1000000ULL / SWITCH_AWDL_CLOCK_DRIFT_PPM;
}

int switch_wlan_a3_firmware_error(int status)
{
    return firmwareError(status);
}

void switch_wlan_a3_exchange_cancel(void)
{
    gActiveExchangeToken = 0;
    gActiveCalToken = 0;
}

void switch_wlan_a3_exchange_async(const SwitchWLANA3Job &job, switch_a3_exchange_done_fn done, void *ctx)
{
    const uint64_t token = ++gExchangeSeq;
    gExchange = {};
    gExchange.job = job;
    gExchange.done = done;
    gExchange.ctx = ctx;
    gExchange.token = token;
#if DEVELOPMENT || DEBUG
    gExchange.diagnostic = diagnosticRequest(job, switch_now_ns());
    gExchange.capacity =
        gExchange.diagnostic ? sizeof(switch_a3_reply) + sizeof(struct switch_a3_diagnostic) : sizeof(switch_a3_reply);
#else
    gExchange.diagnostic = false;
    gExchange.capacity = sizeof(switch_a3_reply);
#endif
    gActiveExchangeToken = token;
    switch_wlan_a3_control_async(&gExchange.job, gExchange.job.control.total_bytes, gExchange.capacity,
                                 onRawControlDone, reinterpret_cast<void *>(static_cast<uintptr_t>(token)));
}

void switch_wlan_a3_calibrate_async(SwitchWLANA3Job job, const swlan_awdl_clock_sample &previous,
                                    bool (*current)(uint32_t, uint32_t, uint32_t), switch_a3_calibrate_done_fn done,
                                    void *ctx)
{
    job.control.clock_epoch = 0;
    const uint64_t token = ++gExchangeSeq;
    gCal = {};
    gCal.job = job;
    gCal.previous = previous;
    gCal.bestSpan = UINT64_MAX;
    gCal.error = -EAGAIN;
    gCal.current = current;
    gCal.done = done;
    gCal.ctx = ctx;
    gCal.token = token;
    gActiveCalToken = token;
    calStepSample();
}
