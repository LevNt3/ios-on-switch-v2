// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WLAN_A3_STATE_H
#define SWITCH_WLAN_A3_STATE_H

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include "../../kits/SwitchTime/SwitchTime.h"
#include "SwitchWLANA3Radio.h"
#include "SwitchWLANA3Wire.h"
#include "SwitchWLANA3Clock.h"
#include "SwitchWLANA3Diagnostic.h"
#include "awdl/awdl.h"
#include "awdl/awdl_bcm.h"

namespace switch_a3_host {
#if DEVELOPMENT || DEBUG
extern SwitchWLANA3Diagnostics gDiagnostics;
#endif
constexpr unsigned kJobs = 32;
constexpr uint32_t kRadioCredits = 16;
constexpr uint32_t kLegacy6Mbps = 12;
constexpr uint32_t kDataRates[] = {12,          24,          48,          0x01010003u, 0x01010004u,
                                   0x01010005u, 0x01010006u, 0x01010007u, 0x0101000bu, 0x0101000cu,
                                   0x0101000du, 0x0101000eu, 0x0101000fu, 0x0181000fu};
constexpr uint8_t kDataRateInitial = 6;
constexpr uint8_t kDataRateMax = 13;
constexpr unsigned kDataRateStepUpAcks = 6;
constexpr unsigned kDataRateStepDownMisses = 4;
constexpr uint64_t kDrainExpired = UINT64_MAX;

struct TxJob {
    uint32_t session, id, lifetime;
    uint16_t bytes;
    uint8_t frame[14 + sizeof(switch_a3_tx_header) + SWITCH_A3_MAX_FRAME];
};

struct PendingTx {
    uint32_t id;
    bool ack, transport, notified, unicastData, isEth;
    uint8_t rateIndex;
    uint64_t expires_ns, submit_deadline_ns;
    uint32_t epoch, schedule;
};

using Job = SwitchWLANA3Job;
extern bool gInitialized;
extern bool gControlInFlight;
extern Job gJobs[kJobs];
extern TxJob gTx[kJobs];
extern PendingTx gPending[kJobs];
extern swlan_awdl_event gCancelled[kJobs];
extern unsigned gCancelCount, gHead, gCount, gTxHead, gTxCount, gDataAckStreak, gDataMissStreak;
extern uint8_t gDataRateIndex;
extern uint64_t gArmedTxExpiryNs;
extern bool gAttached, gClockQueued, gPowered, gRecoveryRequired, gDmaBlocked;
extern bool gDrainDmaWait, gDrainPending, gDrainWaitEvent, gClosing, gHaveConfiguration, gHaveSchedule, gStopped;
extern bool gStationPaused, gPauseReady;
extern switch_a3_station_prepare_done_fn gPauseDone;
extern void *gPauseDoneCtx;
extern uint32_t gPauseSession;
extern uint64_t gPauseDeadlineNs;
extern bool gScheduleUpdatePending, gScheduleWaitEvent, gScheduleRejected;
extern uint32_t gScheduleRequest, gScheduleEvent;
extern bool gVerifyState;
extern uint32_t gOwnershipEvent, gDrainEvent;
extern uint64_t gDrainDeadlineNs, gRetryAfterNs;
extern switch_a3_configuration gDesiredConfiguration;
extern switch_a3_schedule gDesiredSchedule, gAppliedSchedule;
extern uint32_t gSession, gRequest, gConfiguration, gApplied, gFeatures, gSchedule, gAddressGeneration;
extern uint32_t gFirmwareGeneration, gLifetime, gKnownEpoch, gBound, gCreditLimit;
extern uint32_t gFirmwareOwnerGeneration;
extern uint32_t gStateRevision, gObservedEpoch;
extern switch_a3_ring_binding gRings;
extern bool gConfigured;
extern int gClockError, gRetireError, gD11n;
extern uint8_t gMac[6];
extern swlan_awdl_state gState;
extern swlan_rx_fn gRx;
extern void *gRxContext;
extern swlan_eth_rx_fn gEthRx;
extern swlan_rx_loan_fn gEthLoan;
extern void *gEthContext;
extern swlan_awdl_fm_evt_fn gFullmacEvent;
extern void *gFullmacEventContext;
extern swlan_tx_ready_fn gTxReady;
extern void *gTxReadyContext;
extern bool gEthTxWaiting;

inline uint64_t hostNs()
{
    return switch_now_ns();
}

inline bool hasPendingWork()
{
    return gCount || gTxCount || gCancelCount || gDrainPending || gVerifyState || gScheduleUpdatePending;
}

inline void scheduleWorkIfPending()
{
    if (hasPendingWork())
        switch_wlan_a3_schedule_work();
}

inline bool isFullmacTxReady()
{
    return gAttached && gPowered && !gRecoveryRequired && gState.ready && !gScheduleUpdatePending &&
           !gScheduleRejected && !gStationPaused && gKnownEpoch && (gFeatures & SWITCH_A3_FEATURE_FULLMAC_DATA);
}

inline bool isReceiveReady()
{
    return gAttached && gPowered && gState.ready && !gClosing && !gDrainPending && !gRecoveryRequired && gKnownEpoch &&
           gKnownEpoch == gObservedEpoch;
}

unsigned pendingCount();
uint32_t creditRoom();
bool takeTxReady(uint32_t prevCredits, swlan_tx_ready_fn &fn, void *&ctx);
bool observeReply(const switch_a3_reply &reply);
bool stoppedForOwner(const switch_a3_reply &reply, bool directStop = false);
bool applySnapshot(const switch_a3_reply &reply);
void updateCredits(uint32_t credits);
void armTxExpiry();
void expireTx();
void cancelTx(bool retainSubmitted = false);
void checkStationPauseDone();
void resetScheduleUpdate();
void requestScheduleUpdate();
bool queueScheduleUpdate();
bool scheduleGenerationCurrent(uint32_t generation);
bool observeSchedule(const switch_a3_reply &reply);
void finishScheduleUpdate(const Job &job, const switch_a3_reply &reply, int error, uint32_t observedEvent);
void deferDesired(bool waitForOwnership, uint32_t observedEvent);
void emitRadioEvent(uint32_t session, uint32_t type, uint32_t id = 0, uint16_t status = 0, uint64_t tsf = 0);
void work();
int enqueueJob(uint32_t operation, const void *payload, size_t length, bool changes);
int queueControl(uint32_t operation, const void *payload, size_t length, bool changes);
}  // namespace switch_a3_host
#endif
