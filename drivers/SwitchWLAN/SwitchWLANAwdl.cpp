// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <os/log.h>
#include <sys/param.h>  // before sys/mbuf.h for cluster sizes
#include <sys/errno.h>
#include <sys/mbuf.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include "SwitchWLANAwdlInput.h"
#include "SwitchWLANAwdlNeighbor.h"
#include "SwitchWLANAwdlPresence.h"
#include "SwitchWLANAwdlRadio.h"
#include "SwitchWLANNet.h"
#include "SwitchWLANStation.h"
#include "SwitchWLANUserClient.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "firmware/a3/awdl_fullmac_wire.h"
#if DEVELOPMENT || DEBUG
#include "SwitchWLANA3Diagnostic.h"
#endif
#include "awdl/awdl.h"
#include "awdl/awdl_apple80211.h"
#include "awdl/awdl_bcm.h"
#include "awdl/awdl_radio.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

#define SIOCSA80211 0x802869c8UL
#define SIOCGA80211 0xc02869c9UL

namespace {

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    user_addr_t req_data __attribute__((aligned(8)));
};

constexpr uint32_t kEventStageSize = 64 * 1024;
constexpr uint32_t kMaxRequest = 4096;

template <typename F> void radioLocked(F f)
{
    swlan_radio_run(
        [](void *arg) {
            (*static_cast<F *>(arg))();
        },
        &f);
}

int gCapable = -1;  // -1 undecided, 0 off, 1 on
int gRadioOpen;     // 0 not open, 1 open, 2 opening, -1 refused
bool gNetHandlerRegistered;

// Owned by radioLoop (accessed from other threads via radioLocked).
swlan_awdl_caps gCapsStorage;
const struct swlan_awdl_caps *gCaps;
struct awdl_core *gCore;
a80211_awdl gFacade;
awdl_tsf_clock gClock;
switch_awdl_radio_clock gRadioClock;
switch_awdl_radio_clock_request gClockRequest;
swlan_awdl_state gRadioState;
int gRadioError;
unsigned gRadioFaultStreak;
uint64_t gCommittedSinceNs;
bool gRestorePending, gRestoring, gRadioLost;
bool gActivationCommitted;
bool gHasFullmacData, gFullmacDataReady, gFullmacDataEnabled;
#if DEVELOPMENT || DEBUG
unsigned gActivationTransitions;
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
uint32_t gRawPsf, gRawMif, gRawData, gRawRxGated;
#endif
bool gSoft;
bool gFullmacStopPending, gFullmacConfigPending, gFullmacTlvsPending, gFullmacCoexPending, gFullmacResetPeers;
bool gBtActive;
uint32_t gFullmacGeneration, gFullmacAppliedGen;
uint64_t gArmedTimerHostNs = UINT64_MAX;
ifnet_t gIf;
uint8_t gMac[6];
unsigned gUnit;
char gName[16];
bool gCreating, gRxStarted;
bool gAddressChanging;
IOService *gService;

// Lock-free SPSC staging ring (radioLoop -> netLoop) + netLoop work flags.
uint8_t *gEventStageBuf;
volatile uint32_t gEventStageState[2];
a80211_ring gEventStage;
SwitchIO80211UserClient *gReplayClient;
uint32_t gCreatePending, gDownCreatePending, gPeerWorkPending, gDrainPending;
thread_call_t gIfWorkerCall;

constexpr uint32_t kAwdlInputQueueCap = 512u;
constexpr unsigned kAwdlNetEventBatch = 64u;

struct AwdlIfTxState {
    mbuf_t held;
    bool purge;
    uint8_t frame[AWDL_MAX_FRAME];
};

using PeerChange = SwitchWLANAwdlPresence::Change;

struct PeerSlot {
    uint64_t incarnation;
    SwitchWLANAwdlPresence presence;
    SwitchWLANPeerIdentity bufferedFor;
    mbuf_t head, tail;
    unsigned count;
};

PeerSlot gPeers[AWDL_MAX_PEERS];
bool gPeerWork;
uint64_t gRetryPresenceAfter;
mbuf_t gInputHead, gInputTail;
uint32_t gInputCount;

struct Iovar {
    uint32_t generation;
    int32_t ifidx;
    uint8_t get;
    char name[32];
    uint16_t length;
    uint8_t value[512];
};

Iovar gIovars[40];
unsigned gIovarHead, gIovarCount;
bool gIovarInFlight;
Iovar gActiveIovar;

void awdlNetWork(void *);
void awdlIfWorker(thread_call_param_t, thread_call_param_t);
void radioWorkCb(void *);
void timerFired(void *);
void pumpIovars();
void rearm(bool refreshed = false);
void drain();

void ensureNetHandler()
{
    if (!__atomic_exchange_n(&gNetHandlerRegistered, true, __ATOMIC_ACQ_REL)) {
        swlan::net::ensure_net_loop();
        swlan::net::register_awdl_net_handler(awdlNetWork, nullptr);
    }
}

bool scheduleIfWorker()
{
    thread_call_t call = __atomic_load_n(&gIfWorkerCall, __ATOMIC_ACQUIRE);
    if (!call) {
        thread_call_t fresh = thread_call_allocate_with_options(awdlIfWorker, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                                THREAD_CALL_OPTIONS_ONCE);
        if (!fresh) {
            IOLog("SwitchWLAN: AWDL: failed to allocate interface worker\n");
            return false;
        }
        thread_call_t expected = nullptr;
        if (__atomic_compare_exchange_n(&gIfWorkerCall, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            call = fresh;
        } else {
            thread_call_free(fresh);
            call = expected;
        }
    }
    thread_call_enter(call);
    return true;
}

void schedulePeerWork()
{
    __atomic_store_n(&gPeerWorkPending, 1u, __ATOMIC_RELEASE);
    swlan::net::signal_awdl_net();
}

void scheduleDrainIfNeeded()
{
    if (gInputHead) {
        __atomic_store_n(&gDrainPending, 1u, __ATOMIC_RELEASE);
        swlan::net::signal_awdl_net();
    }
}

void markAwdlTxPurge(ifnet_t ifp)
{
    if (ifp) {
        if (auto *tx = static_cast<AwdlIfTxState *>(ifnet_softc(ifp)))
            __atomic_store_n(&tx->purge, true, __ATOMIC_RELEASE);
    }
}

IOLock *gRefuseLock;

IOLock *refuseLock()
{
    return switch_lazy_lock(gRefuseLock);
}

void refuseOnce(const char *reason)
{
    static struct {
        char process[32];
        const char *reason;
    } said[8];

    static unsigned count;
    char process[32] = {};
    proc_selfname(process, sizeof(process));
    IOLock *lock = refuseLock();
    bool shouldLog = true;
    if (lock)
        IOLockLock(lock);
    for (unsigned i = 0; i < count; ++i) {
        if (said[i].reason == reason && !strncmp(said[i].process, process, sizeof(process))) {
            shouldLog = false;
            break;
        }
    }
    if (shouldLog && count < sizeof(said) / sizeof(said[0])) {
        strlcpy(said[count].process, process, sizeof(said[count].process));
        said[count++].reason = reason;
    }
    if (lock)
        IOLockUnlock(lock);
    if (shouldLog)
        IOLog("SwitchWLAN: AWDL: refused for %s: %s\n", process, reason);
}

const uint8_t *airAddress(const uint8_t *address = gMac)
{
    if (!gSoft || !gCaps || gCaps->can_inject)
        return address;
    if (memcmp(address, gCaps->self_mac, 6))
        refuseOnce("awdl0's address stays on awdl0: actframe sends AWDL frames with the station's address");
    return gCaps->self_mac;
}

uint64_t nowTsf()
{
    const uint64_t ns = switch_now_ns();
    if (gCaps && gCaps->has_tsf_clock)
        return switch_awdl_radio_clock_valid(&gRadioClock, ns) ? awdl_tsf_clock_now(&gRadioClock.affine, ns) : 0;
    if (!gClock.valid)
        awdl_tsf_clock_anchor(&gClock, ns / 1000, ns);
    return awdl_tsf_clock_now(&gClock, ns);
}

void cancelArmedTimer()
{
    if (gArmedTimerHostNs != UINT64_MAX) {
        gArmedTimerHostNs = UINT64_MAX;
        swlan_awdl_cancel_timer();
    }
}

void resetActivation(bool clearFullmacGen = false)
{
    gActivationCommitted = false;
    gCommittedSinceNs = 0;
    if (clearFullmacGen)
        gFullmacGeneration = gFullmacAppliedGen = 0;
}

mbuf_t takeInputQueue()
{
    mbuf_t input = gInputHead;
    gInputHead = gInputTail = nullptr;
    gInputCount = 0;
    return input;
}

void armTimer(uint64_t tsf)
{
    const bool radioClock = gCaps && gCaps->has_tsf_clock;
    if (radioClock && !switch_awdl_radio_clock_valid(&gRadioClock, switch_now_ns())) {
        cancelArmedTimer();
        return;
    }
    uint64_t host =
        tsf == UINT64_MAX ? UINT64_MAX : awdl_tsf_clock_host(radioClock ? &gRadioClock.affine : &gClock, tsf);
    if (radioClock) {
        const uint64_t clockDeadline = switch_awdl_radio_clock_deadline(&gRadioClock);
        if (clockDeadline < host)
            host = clockDeadline;
    }
    if (host == UINT64_MAX) {
        cancelArmedTimer();
        return;
    }
    const bool fullmac = gCaps && gCaps->has_fullmac_awdl;
    if (gArmedTimerHostNs != UINT64_MAX && host >= gArmedTimerHostNs &&
        host - gArmedTimerHostNs < (fullmac ? 5000000ULL : 1ULL))
        return;
    gArmedTimerHostNs = host;
    swlan_awdl_arm_timer(host);
}

size_t fillFullmacCfg(uint8_t op, bool resetPeers, switch_a3_awdl_cfg &cfg)
{
    memset(&cfg, 0, offsetof(switch_a3_awdl_cfg, service_tlvs));
    cfg.magic = SWITCH_A3_AWDL_CFG_MAGIC;
    cfg.version = SWITCH_A3_AWDL_CFG_VERSION;
    cfg.op = op;
    cfg.awdl_version = 0x34u;
    cfg.device_class = 2u;
    cfg.ht_streams = 2u;
    cfg.flags = SWITCH_A3_AWDL_CFG_SUPPRESS_KA;
    if (!swlan_awdl_infra_freq())
        cfg.flags |= SWITCH_A3_AWDL_CFG_UNASSOC;
    if (gBtActive)
        cfg.flags |= SWITCH_A3_AWDL_CFG_BT_ACTIVE;
    if (op == SWITCH_A3_AWDL_OP_CONFIGURE && resetPeers)
        cfg.flags |= SWITCH_A3_AWDL_CFG_RESET_PEERS;
    cfg.self_metric = 60u;
    cfg.wake_gpio = 0xffu;
    memcpy(cfg.addr, gMac, 6);
    cfg.country[0] = 'X';
    cfg.country[1] = 'X';
    if (gCore) {
        const awdl_chan *seq = awdl_core_sequence(gCore);
        for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
            cfg.seq[i].number = seq[i].number;
            cfg.seq[i].opclass = seq[i].opclass;
        }
    }
    size_t arpaLen = 0;
    uint8_t hasBloom = 0;
    uint16_t sui = 0;
    const size_t svcLen =
        (gCore && (op == SWITCH_A3_AWDL_OP_CONFIGURE || op == SWITCH_A3_AWDL_OP_UPDATE_TLVS))
            ? switch_awdl_core_pack_fullmac(gCore, cfg.arpa_tlv, sizeof cfg.arpa_tlv, &arpaLen, cfg.service_bloom,
                                            &hasBloom, cfg.service_tlvs, sizeof cfg.service_tlvs, &sui)
            : 0;
    cfg.service_update_indicator = sui;
    if (hasBloom)
        cfg.flags |= SWITCH_A3_AWDL_CFG_HAS_BLOOM;
    if (arpaLen) {
        cfg.flags |= SWITCH_A3_AWDL_CFG_HAS_ARPA;
        cfg.arpa_len = static_cast<uint16_t>(arpaLen);
    }
    cfg.service_len = static_cast<uint16_t>(svcLen);
    const size_t total = offsetof(switch_a3_awdl_cfg, service_tlvs) + svcLen;
    cfg.size = static_cast<uint16_t>(total);
    return total;
}

void queueFullmac(uint8_t op)
{
    if (!gCaps || !gCaps->has_fullmac_awdl || !gCore)
        return;
    if (op == SWITCH_A3_AWDL_OP_STOP) {
        gFullmacStopPending = true;
        gFullmacConfigPending = false;
        gFullmacTlvsPending = false;
        gFullmacCoexPending = false;
        gFullmacResetPeers = true;
        gFullmacGeneration = gFullmacAppliedGen = 0;
    } else if (op == SWITCH_A3_AWDL_OP_CONFIGURE) {
        gFullmacStopPending = false;
        gFullmacConfigPending = true;
        gFullmacTlvsPending = false;
        gFullmacCoexPending = false;
    } else if (op == SWITCH_A3_AWDL_OP_UPDATE_TLVS) {
        gFullmacTlvsPending = true;
    } else if (op == SWITCH_A3_AWDL_OP_SET_COEX) {
        gFullmacCoexPending = true;
    } else {
        return;
    }
    swlan_awdl_signal_radio();
}

void updateFullmacDataReady()
{
    const bool ready = gIf && gCaps && gCaps->has_fullmac_data && gActivationCommitted && gRadioState.ready &&
                       !gAddressChanging && gCore && awdl_core_running(gCore);
    const bool enabled = gIf && gFacade.enabled != 0;
    const bool prevEnabled = __atomic_exchange_n(&gFullmacDataEnabled, enabled, __ATOMIC_ACQ_REL);
    const bool prevReady = __atomic_exchange_n(&gFullmacDataReady, ready, __ATOMIC_ACQ_REL);
    const bool channelsAllowed =
        !gCaps || !gCaps->requires_radio_ready || !gRadioState.social_channels_valid || gRadioState.social_channels;
    const bool radioActive =
        !gRadioLost && !gRadioError && gRadioOpen == 1 && channelsAllowed &&
        ((gFacade.enabled && !gAddressChanging) || gRxStarted || (gCore && awdl_core_running(gCore)));
    swlan_awdl_set_active(radioActive ? 1 : 0);
    if (gIf && ((ready && !prevReady) || (!enabled && prevEnabled)))
        ifnet_start(gIf);
}

void stopSoftRx()
{
    if (!gSoft)
        return;
    swlan_awdl_chanseq_clear();
    swlan_awdl_rx_stop();
    if (gCaps && gCaps->has_fullmac_awdl)
        swlan_awdl_fullmac_events(nullptr, nullptr);
    if (gCaps && gCaps->has_fullmac_data) {
        swlan_awdl_eth_rx_loan(nullptr, nullptr, nullptr);
        swlan_awdl_tx_ready(nullptr, nullptr);
    }
    gRxStarted = false;
}

void suspendRadio()
{
    queueFullmac(SWITCH_A3_AWDL_OP_STOP);
    resetActivation();
    if (gFacade.core)
        switch_a80211_awdl_suspend(&gFacade);
    if (gCore)
        switch_awdl_core_radio_ready(gCore, 0);
    gRestorePending = gFacade.enabled;
    updateFullmacDataReady();
}

bool radioPending(int error)
{
    return error == -EAGAIN || error == -ENOBUFS || error == -EBUSY || error == -ESTALE || error == -ENXIO;
}

void requestClock()
{
    if (gCaps && gCaps->requires_radio_ready && gRadioState.social_channels_valid && !gRadioState.social_channels)
        return;
    if (gCaps && !gCaps->has_tsf_clock && gRadioState.social_channels_valid)
        return;
    if (!switch_awdl_radio_clock_request_begin(&gClockRequest, 0))
        return;
    const int error = swlan_awdl_clock_request();
    if (error < 0)
        switch_awdl_radio_clock_request_complete(&gClockRequest, error);
}

bool radioChannelsReady()
{
    return !gCaps || !gCaps->requires_radio_ready || (gRadioState.social_channels_valid && gRadioState.social_channels);
}

uint16_t radioInfraFreq()
{
    const uint16_t station = swlan_awdl_infra_freq();
    if (!station || !gCaps || !gCaps->requires_radio_ready || !gRadioState.social_channels_valid)
        return station;
    const uint8_t channel = bcm_chanspec_primary(gRadioState.home_chanspec);
    const uint16_t observed = awdl_chan_freq({channel, awdl_opclass_20mhz(channel)});
    return observed ? observed : station;
}

void refreshRadio()
{
    if (!gCore || !gCaps || (!gCaps->requires_radio_ready && !gCaps->has_tsf_clock))
        return;
    swlan_awdl_state state = {};
    const bool got = swlan_awdl_get_state(&state) >= 0 && state.version == SWLAN_AWDL_STATE_VERSION;
    if (got && !gRadioLost) {
        if (gRadioState.generation && state.generation != gRadioState.generation) {
            suspendRadio();
            switch_awdl_radio_clock_clear(&gRadioClock);
            gRxStarted = false;
            gRadioError = 0;
            gRadioFaultStreak = 0;
            gRadioOpen = 0;
        }
        if (state.error && !radioPending(state.error)) {
            if (!gRadioError) {
                if (gCommittedSinceNs && switch_now_ns() - gCommittedSinceNs >= 10000000000ULL)
                    gRadioFaultStreak = 0;
                ++gRadioFaultStreak;
            }
            gRadioError = state.error;
        } else if (!state.error && gRadioError && (radioPending(gRadioError) || gRadioFaultStreak <= 3)) {
            gRadioError = 0;
        }
        if (radioPending(state.error) && gFacade.enabled)
            gRestorePending = true;
        if (gCaps->has_tsf_clock) {
            const uint32_t oldEpoch = gRadioClock.epoch;
            if (oldEpoch && state.clock.epoch != oldEpoch) {
                if (gCaps->has_fullmac_awdl) {
                    resetActivation(true);
                    switch_awdl_radio_clock_clear(&gRadioClock);
                } else {
                    suspendRadio();
                    switch_awdl_radio_clock_clear(&gRadioClock);
                    gRxStarted = false;
                }
            }
            switch_awdl_radio_clock_update(&gRadioClock, state.clock.tsf_us, state.clock.host_ns,
                                           state.clock.uncertainty_ns, state.clock.epoch, switch_now_ns());
        }
        const uint16_t oldInfra = radioInfraFreq();
        const uint16_t oldSocial = gRadioState.social_channels_valid ? gRadioState.social_channels : 0;
        gRadioState = state;
        if (gCaps->requires_radio_ready) {
            const uint16_t social = state.social_channels_valid ? state.social_channels : 0;
            const uint16_t infra = radioInfraFreq();
            if (social != oldSocial) {
                if (!social) {
                    suspendRadio();
                    if (state.social_channels_valid && gRxStarted)
                        stopSoftRx();
                }
                switch_awdl_core_set_channels(gCore, social, nowTsf());
            }
            if (infra != oldInfra) {
                awdl_core_set_infra(gCore, infra, nowTsf());
                if (gActivationCommitted && gCaps->has_fullmac_awdl && (infra == 0) != (oldInfra == 0))
                    queueFullmac(SWITCH_A3_AWDL_OP_CONFIGURE);
            }
        }
    }
    const bool clockValid = !gCaps->has_tsf_clock || switch_awdl_radio_clock_valid(&gRadioClock, switch_now_ns());
    const bool resources = !gAddressChanging && !gRadioLost && !gRadioError && got && !state.error &&
                           state.generation && radioChannelsReady() &&
                           (!gCaps->requires_radio_ready || (gRxStarted && state.ready && state.applied_generation));
    if (!resources || !awdl_core_running(gCore)) {
        resetActivation(true);
    } else if (clockValid) {
        const bool resync = !gActivationCommitted || gFullmacGeneration != state.generation ||
                            gFullmacAppliedGen != state.applied_generation;
        if (resync) {
            gFullmacGeneration = state.generation;
            gFullmacAppliedGen = state.applied_generation;
            queueFullmac(SWITCH_A3_AWDL_OP_CONFIGURE);
        }
        if (!gActivationCommitted)
            gCommittedSinceNs = switch_now_ns();
        gActivationCommitted = true;
    }
    switch_awdl_core_radio_ready(gCore, resources && clockValid);
    if (gRadioError) {
        if (awdl_core_running(gCore))
            suspendRadio();
        if (gRxStarted)
            stopSoftRx();
    } else if (!clockValid && !gRadioLost && gFacade.enabled) {
        if (awdl_core_running(gCore))
            requestClock();
    }
    updateFullmacDataReady();
}

void rearm(bool refreshed)
{
    if (!refreshed)
        refreshRadio();
    if (gCore && awdl_core_running(gCore)) {
        const bool radioClock = gCaps && gCaps->has_tsf_clock;
        if (radioClock && gFacade.enabled && switch_awdl_radio_clock_try_renew(&gRadioClock, switch_now_ns()))
            requestClock();
        const uint64_t now = nowTsf();
        armTimer(!now && radioClock ? UINT64_MAX : awdl_core_timer(gCore, now));
    } else {
        cancelArmedTimer();
    }
    updateFullmacDataReady();
    switch_a80211_awdl_refresh(&gFacade);
}

void postEvent(uint32_t event, const void *payload, uint32_t length)
{
    if (gReplayClient) {
        swlan::net::awdl_event_hub()->postToClient(gReplayClient, event, gName, payload, length);
        return;
    }
    if (!gEventStage.buf || !__atomic_load_n(&swlan::net::awdl_event_hub()->head, __ATOMIC_ACQUIRE))
        return;
    if (a80211_ring_post(&gEventStage, event, gName, payload, length)) {
        static unsigned said;
        if (__atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 2u)
            IOLog("SwitchWLAN: AWDL: event stage ring full, event %u dropped (%u so far)\n", event,
                  gEventStage.dropped);
        return;
    }
    swlan::net::signal_awdl_net();
}

struct DataTx {
    uint32_t request, order;
    uint16_t token;
};

DataTx gDataTx[32];
uint32_t gDataTxOrder;

int hostTx(void *, const uint8_t *frame, size_t length, uint16_t freq, uint64_t stayUntil, int noAck)
{
    if (gRadioError)
        return -1;
    if (gCaps && gCaps->requires_radio_ready && (!switch_awdl_core_ready(gCore) || !gRadioState.tx_credits))
        return AWDL_TX_BUSY;
    struct swlan_tx_req r = {};
    r.frame = frame;
    r.len = length;
    r.freq_mhz = freq;
    r.rate_mcs = 0xff;
    r.flags = static_cast<uint8_t>((noAck ? SWLAN_TX_NO_ACK : 0u) | SWLAN_TX_ON_CHANNEL_ONLY);
    const uint64_t now = nowTsf();
    if (gCaps && gCaps->has_tsf_clock && !now)
        return AWDL_TX_BUSY;
    const uint64_t dwell = stayUntil > now ? stayUntil - now : 0;
    r.stay_us = static_cast<uint32_t>(dwell > UINT32_MAX ? UINT32_MAX : dwell);
    r.deadline_tsf = stayUntil;
    r.generation = gRadioState.generation;
    r.clock_epoch = gRadioClock.epoch;
    const int result = swlan_awdl_tx(&r);
    uint16_t token = 0;
    if (result > 0 && switch_awdl_data_token(frame, length, &token)) {
        DataTx *slot = gDataTx;
        for (auto &sent : gDataTx) {
            if (!sent.request) {
                slot = &sent;
                break;
            }
            if (static_cast<int32_t>(sent.order - slot->order) < 0)
                slot = &sent;
        }
        *slot = {static_cast<uint32_t>(result), ++gDataTxOrder, token};
    }
    return result == -EAGAIN || result == -ENOBUFS ? AWDL_TX_BUSY
           : result == -ETIMEDOUT                  ? AWDL_TX_LATE
           : result < 0                            ? -1
                                                   : 0;
}

void dataTxDone(const swlan_awdl_event &e)
{
    for (auto &sent : gDataTx) {
        if (!sent.request || sent.request != e.id)
            continue;
        const auto outcome = e.status == 0           ? SWITCH_AWDL_TX_ACKED
                             : e.status == EIO       ? SWITCH_AWDL_TX_UNACKED
                             : e.status == ETIMEDOUT ? SWITCH_AWDL_TX_EXPIRED
                             : e.status == ECANCELED ? SWITCH_AWDL_TX_CANCELLED
                                                     : SWITCH_AWDL_TX_FAILED;
        switch_awdl_core_tx_done(gCore, sent.token, outcome, e.tsf, nowTsf());
        sent = {};
        return;
    }
}

void hostSchedule(void *, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchorTsf)
{
    static struct swlan_chan_slot slots[AWDL_SEQ_SLOTS];
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i)
        slots[i] = {awdl_chan_freq(seq[i]), AWDL_EAW_TU * AWDL_TU_US};
    const uint64_t anchor =
        gCaps && !gCaps->has_tsf_clock && gCaps->requires_radio_ready ? gRadioState.clock.tsf_us : anchorTsf;
    const struct swlan_chan_seq s = {anchor, AWDL_EAW_TU * AWDL_TU_US * AWDL_SEQ_SLOTS, AWDL_SEQ_SLOTS,
                                     radioInfraFreq(), slots};
    const int e = swlan_awdl_chanseq_set(&s);
    const bool rejectedUpdate = e == -EINVAL && gCaps && gCaps->requires_radio_ready && gActivationCommitted;
    if (!rejectedUpdate && ((gCaps && gCaps->requires_radio_ready) || e < 0))
        switch_awdl_core_radio_ready(gCore, 0);
    if (e < 0 && !rejectedUpdate) {
        if (radioPending(e)) {
            gRestorePending = true;
            requestClock();
        } else {
            gRadioError = e;
        }
    }
    static unsigned said;
    if (e < 0 && __atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 2u)
        IOLog("SwitchWLAN: AWDL: the radio refused the channel sequence (%d)\n", e);
}

void retryPeerPresence()
{
    if (gRetryPresenceAfter && switch_now_ns() >= gRetryPresenceAfter) {
        gRetryPresenceAfter = 0;
        schedulePeerWork();
    }
}

void hostPeer(void *, const uint8_t address[6], int present, int8_t)
{
    if (present) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            const auto *peer = awdl_core_peer(gCore, i);
            if (peer && !memcmp(peer->addr, address, sizeof peer->addr)) {
                ++gPeers[i].incarnation;
                break;
            }
        }
    }
    gPeerWork = true;
    schedulePeerWork();
}

bool desiredPeer(unsigned index, SwitchWLANPeerIdentity &identity)
{
    const auto *peer = awdl_core_peer(gCore, index);
    if (!peer || !peer->reachable || !awdl_core_running(gCore) || gAddressChanging)
        return false;
    memcpy(identity.address, peer->addr, sizeof identity.address);
    identity.generation = switch_awdl_core_generation(gCore);
    identity.incarnation = gPeers[index].incarnation;
    identity.rssi = peer->rssi;
    return true;
}

void appendInput(mbuf_t &head, mbuf_t &tail, mbuf_t first, mbuf_t last)
{
    if (tail)
        mbuf_setnextpkt(tail, first);
    else
        head = first;
    tail = last;
}

void clearPeerInput(PeerSlot &slot)
{
    if (slot.head)
        mbuf_freem_list(slot.head);
    slot.head = slot.tail = nullptr;
    slot.count = 0;
}

#if DEVELOPMENT || DEBUG
switch_wlan_awdl_input_facts gQueued;

void hostQueued(void *, char *line, size_t size)
{
    switch_wlan_awdl_input_describe(gQueued, line, size);
}
#endif

void hostDeliver(void *, const uint8_t *eth, size_t length)
{
#if DEVELOPMENT || DEBUG
    gQueued = {};
#endif
    if (!gIf || length < ETHER_HDR_LEN)
        return;
    mbuf_t m = switch_wlan_awdl_input_packet(eth, length);
    if (!m) {
        ifnet_stat_increment_in(gIf, 0, 0, 1);
        return;
    }
#if DEVELOPMENT || DEBUG
    if (switch_wlan_awdl_input_traced(eth, length))
        gQueued = switch_wlan_awdl_input_inspect(m);
#endif
    mbuf_pkthdr_setrcvif(m, gIf);
    const auto *source = gPeerWork ? awdl_core_find(gCore, eth + ETHER_ADDR_LEN) : nullptr;
    if (source && source->reachable) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            if (awdl_core_peer(gCore, i) != source)
                continue;
            SwitchWLANPeerIdentity desired = {};
            auto &slot = gPeers[i];
            if (!desiredPeer(i, desired) || slot.presence.ready(desired))
                break;
            if (slot.head && !slot.bufferedFor.same(desired))
                clearPeerInput(slot);
            if (slot.count < 8) {
                slot.bufferedFor = desired;
                appendInput(slot.head, slot.tail, m, m);
                ++slot.count;
            } else {
#if DEVELOPMENT || DEBUG
                gQueued = {};
#endif
                mbuf_freem(m);
                ifnet_stat_increment_in(gIf, 0, 0, 1);
            }
            retryPeerPresence();
            return;
        }
    }
    if (gInputCount >= kAwdlInputQueueCap) {
#if DEVELOPMENT || DEBUG
        gQueued = {};
#endif
        mbuf_freem(m);
        ifnet_stat_increment_in(gIf, 0, 0, 1);
        return;
    }
    appendInput(gInputHead, gInputTail, m, m);
    ++gInputCount;
}

void hostLog(void *, const char *line)
{
    IOLog("SwitchWLAN: %s\n", line);
}

#if DEVELOPMENT || DEBUG
void hostProbe(void *, const char *line)
{
    os_log(OS_LOG_DEFAULT, "SwitchWLAN: %s", line);
}
#endif

int hostIovar(void *, int32_t ifidx, int get, const char *name, const void *buf, size_t length)
{
    if (gRadioLost)
        return -1;
    if (gIovarCount == sizeof gIovars / sizeof gIovars[0] || length > sizeof gIovars[0].value || ifidx < 0 ||
        ifidx > 255) {
        static unsigned said;
        if (__atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 4u) {
            IOLog("SwitchWLAN: AWDL: %s not queued (queue %u, %zu bytes, ifidx %d)\n", name, gIovarCount, length,
                  ifidx);
        }
        return -1;
    }
    Iovar &v = gIovars[(gIovarHead + gIovarCount++) % (sizeof gIovars / sizeof gIovars[0])];
    v.generation = switch_awdl_core_generation(gCore);
    v.ifidx = ifidx;
    v.get = static_cast<uint8_t>(get != 0);
    strlcpy(v.name, name, sizeof v.name);
    v.length = static_cast<uint16_t>(length);
    if (length)
        memcpy(v.value, buf, length);
    swlan_awdl_signal_radio();
    return 0;
}

int hostTxEth(void *, const uint8_t *eth, size_t length)
{
    return swlan_awdl_eth_tx(eth, length);
}

void finishRestore()
{
    refreshRadio();
    if (!gAddressChanging && !gRadioLost && !gRadioError && gFacade.enabled && gRadioOpen == 1) {
        if (!radioChannelsReady() ||
            (gCaps && gCaps->has_tsf_clock && !switch_awdl_radio_clock_valid(&gRadioClock, switch_now_ns()))) {
            requestClock();
        } else {
            gRestorePending = false;
            if (switch_a80211_awdl_resume(&gFacade, nowTsf()))
                gRestorePending = true;
        }
    }
    gRestoring = false;
    rearm();
    pumpIovars();
    scheduleDrainIfNeeded();
}

void onRadioOpenDone(int r, const struct swlan_awdl_caps *caps, void *)
{
    if (r >= 0 && caps) {
        gCapsStorage = *caps;
        gCaps = &gCapsStorage;
        __atomic_store_n(&gHasFullmacData, gCaps->has_fullmac_data != 0, __ATOMIC_RELEASE);
        updateFullmacDataReady();
        gRadioOpen = 1;
    } else {
        IOLog("SwitchWLAN: AWDL: wifip2pd enabled AWDL but the radio did not open for it (%d): AWDL off%s\n", r,
              r == -ENXIO ? " until the next enable" : "");
        const bool pending = radioPending(r);
        if (!pending) {
            gRadioOpen = -1;
            gRestorePending = false;
            gRadioError = r < 0 ? r : -ENXIO;
        } else {
            gRadioOpen = 0;
            gRestorePending = true;
        }
    }
    finishRestore();
}

void onFullmacCfgDone(int fmErr, const void *, size_t, void *ctx)
{
    if (fmErr) {
        static unsigned fmSaid;
        if (__atomic_fetch_add(&fmSaid, 1u, __ATOMIC_RELAXED) < 8u)
            IOLog("SwitchWLAN: AWDL: fullmac op %u failed (%d)\n",
                  static_cast<unsigned>(reinterpret_cast<uintptr_t>(ctx)), fmErr);
    }
    gIovarInFlight = false;
    pumpIovars();
}

void onIovarDone(int e, const void *, size_t, void *)
{
    gIovarInFlight = false;
    int status = swlan_is_fwerr(e) ? swlan_fwerr_code(e) : AWDL_FW_NO_ANSWER;
    if (!e)
        status = 0;
    if (status) {
        static unsigned said;
        if (__atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 24u) {
            IOLog("SwitchWLAN: AWDL: %s (%u bytes, ifidx %d) answered %d %s\n", gActiveIovar.name, gActiveIovar.length,
                  gActiveIovar.ifidx, status, bcme_name(status));
        }
    }
    if (gCore && gActiveIovar.generation == switch_awdl_core_generation(gCore))
        awdl_core_fw_result(gCore, gActiveIovar.name, status, nowTsf());
    rearm();
    pumpIovars();
    scheduleDrainIfNeeded();
}

void pumpIovars()
{
    if (gIovarInFlight)
        return;
    if (gFullmacStopPending || gFullmacConfigPending || gFullmacTlvsPending || gFullmacCoexPending) {
        static switch_a3_awdl_cfg fmCfg;
        uint8_t op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
        bool resetPeers = false;
        if (gFullmacStopPending) {
            op = SWITCH_A3_AWDL_OP_STOP;
            gFullmacStopPending = false;
            gFullmacCoexPending = false;
            gFullmacResetPeers = false;
        } else if (gFullmacConfigPending) {
            op = SWITCH_A3_AWDL_OP_CONFIGURE;
            gFullmacConfigPending = false;
            gFullmacTlvsPending = false;
            gFullmacCoexPending = false;
            resetPeers = gFullmacResetPeers;
            gFullmacResetPeers = false;
        } else if (gFullmacTlvsPending) {
            gFullmacTlvsPending = false;
        } else {
            op = SWITCH_A3_AWDL_OP_SET_COEX;
            gFullmacCoexPending = false;
        }
        const size_t fmLen = fillFullmacCfg(op, resetPeers, fmCfg);
        gIovarInFlight = true;
        swlan_awdl_fullmac_cfg_async(&fmCfg, fmLen, onFullmacCfgDone,
                                     reinterpret_cast<void *>(static_cast<uintptr_t>(op)));
        return;
    }
    while (gIovarCount) {
        const Iovar v = gIovars[gIovarHead];
        gIovarHead = (gIovarHead + 1) % (sizeof gIovars / sizeof gIovars[0]);
        --gIovarCount;
        const bool teardown =
            !v.get &&
            (!strcmp(v.name, "interface_remove") ||
             (!strcmp(v.name, "awdl") && v.length == 4 && !(v.value[0] | v.value[1] | v.value[2] | v.value[3])) ||
             ((!strcmp(v.name, "awdl_if") || !strcmp(v.name, "awdl_if2")) && v.length >= 8 &&
              !(v.value[4] | v.value[5] | v.value[6] | v.value[7])));
        if (!gCore || (v.generation != switch_awdl_core_generation(gCore) && !teardown))
            continue;
        gActiveIovar = v;
        gIovarInFlight = true;
        const size_t replySize = !strcmp(v.name, "interface_create") ? BCM_IFC_V3_LEN : 64u;
        swlan_awdl_var_async(v.get ? 0 : 1, static_cast<uint8_t>(v.ifidx), v.name, v.value, v.length,
                             v.get ? replySize : 0, onIovarDone, nullptr);
        return;
    }
}

void radioWorkCb(void *)
{
    if (!gAddressChanging && !gRestoring && gRestorePending && gFacade.enabled && !gRadioLost && !gRadioError) {
        if (gRadioOpen == 0) {
            gRadioOpen = 2;
            gRestoring = true;
            swlan_awdl_open_async(onRadioOpenDone, nullptr);
        } else if (gRadioOpen == 1) {
            gRestoring = true;
            finishRestore();
        } else if (gRadioOpen < 0) {
            gRestorePending = false;
            gRadioError = -ENXIO;
            rearm();
        }
    }
    pumpIovars();
}

void deliverPackets(ifnet_t ifp, mbuf_t input)
{
    struct ifnet_stat_increment_param inc = {};
    for (mbuf_t m = input; m; m = mbuf_nextpkt(m)) {
        const size_t length = mbuf_pkthdr_len(m);
        bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
        mbuf_pkthdr_setheader(m, mbuf_data(m));
        mbuf_adj(m, ETHER_HDR_LEN);
        ++inc.packets_in;
        inc.bytes_in += static_cast<uint32_t>(length);
    }
    (void)ifnet_input(ifp, input, &inc);
}

void drain()
{
    mbuf_t input = nullptr;
    ifnet_t ifp = nullptr;
    bool retained = false;
    radioLocked([&] {
        input = takeInputQueue();
        ifp = gIf;
        retained = input && ifp && !ifnet_reference(ifp);
    });
    if (retained) {
        deliverPackets(ifp, input);
        ifnet_release(ifp);
    } else if (input) {
        mbuf_freem_list(input);
    }
}

bool otherRoute(unsigned index, const SwitchWLANPeerIdentity &peer)
{
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        const auto &p = gPeers[i].presence;
        if (i != index && p.installedRoute && !memcmp(p.installed.address, peer.address, sizeof peer.address))
            return true;
    }
    return false;
}

void deferredPeerWork()
{
    ifnet_t ifp = nullptr;
    radioLocked([&] {
        if (gIf && !ifnet_reference(gIf))
            ifp = gIf;
    });
    if (!ifp)
        return;

    bool failed = false;
    const PeerChange passes[] = {PeerChange::Remove, PeerChange::Add};
    for (PeerChange pass : passes) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            PeerChange change = PeerChange::None;
            SwitchWLANPeerIdentity request = {};
            bool sameIf = true;
            radioLocked([&] {
                if (gIf != ifp) {
                    sameIf = false;
                    return;
                }
                auto &slot = gPeers[i];
                SwitchWLANPeerIdentity desired = {};
                const auto *want = desiredPeer(i, desired) ? &desired : nullptr;
                if (slot.head && (!want || !slot.bufferedFor.same(desired)))
                    clearPeerInput(slot);
                const auto c = slot.presence.change(want);
                if (c != pass || (c == PeerChange::Add && otherRoute(i, desired)))
                    return;
                change = c;
                request = c == PeerChange::Add ? desired : slot.presence.installed;
            });
            if (!sameIf)
                break;
            if (change == PeerChange::None)
                continue;

            uint32_t flags = 0;
            const int error =
                switch_wlan_awdl_neighbor_update(ifp, request.address, change == PeerChange::Add, request.rssi, &flags);

            radioLocked([&] {
                if (gIf != ifp) {
                    sameIf = false;
                    return;
                }
                if (error && change == PeerChange::Add) {
                    if (!failed && !gRetryPresenceAfter)
                        IOLog("SwitchWLAN: AWDL neighbor add failed (%d)\n", error);
                    failed = true;
                    return;
                }
                if (error) {
                    const uint8_t *a = request.address;
                    IOLog(
                        "SwitchWLAN: AWDL neighbor remove failed (%d): %02x:%02x:%02x:%02x:%02x:%02x route flags %#x\n",
                        error, a[0], a[1], a[2], a[3], a[4], a[5], flags);
                }
                auto &slot = gPeers[i];
                SwitchWLANPeerIdentity desired = {};
                const auto *want = desiredPeer(i, desired) ? &desired : nullptr;
                const int publish = slot.presence.complete(change, request, want);
                if (publish)
                    a80211_awdl_peer(&gFacade, request.address, publish > 0, request.rssi);
                if (want && slot.presence.ready(desired) && slot.head && slot.bufferedFor.same(desired)) {
                    appendInput(gInputHead, gInputTail, slot.head, slot.tail);
                    gInputCount += slot.count;
                    slot.head = slot.tail = nullptr;
                    slot.count = 0;
                }
            });
            if (!sameIf)
                break;
        }
    }

    bool needMore = false;
    radioLocked([&] {
        if (ifp != gIf)
            return;
        gPeerWork = false;
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            SwitchWLANPeerIdentity desired = {};
            if (gPeers[i].presence.change(desiredPeer(i, desired) ? &desired : nullptr) != PeerChange::None) {
                gPeerWork = true;
                break;
            }
        }
        if (failed)
            gRetryPresenceAfter = switch_now_ns() + 1000000000ULL;
        else if (gPeerWork)
            needMore = true;
        else
            gRetryPresenceAfter = 0;
    });
    ifnet_release(ifp);
    if (needMore)
        schedulePeerWork();
    drain();
}

bool statsLine()
{
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    static uint64_t last;
    const uint64_t ns = switch_now_ns();
    if (ns - last < 60000000000ULL || !gCore)
        return false;
    last = ns;
    const awdl_stats *st = awdl_core_stats(gCore);
    os_log(
        OS_LOG_DEFAULT,
        "SwitchWLAN: AWDL stats: ifidx %d, fw events %u (unknown %u), AWs %u, frames %u parsed %u bad %u, fw role %d "
        "(%u), peers +%u -%u, syncs %u, iovars %u refused %u skipped %u, data rx %u tx %u drop %u bad %u refused %u "
        "not-AWDL %u, sent PSF %u MIF %u, sync error %d us, resyncs %u",
        awdl_core_fw_ifidx(gCore), st->fw_events, st->fw_unknown, st->aws, st->fw_frames, st->af_rx, st->af_bad,
        st->fw_role, st->roles, st->peer_adds, st->peer_dels, st->syncs_pushed, st->iovars, st->iovar_refused,
        st->iovar_skipped, st->data_rx, st->data_tx, st->data_drop, st->data_bad, st->tx_refused, st->data_not_awdl,
        st->psf_tx, st->mif_tx, st->last_sync_error_us, st->resyncs);
    return gCaps && gCaps->has_fullmac_awdl && gActivationCommitted;
#else
    return false;
#endif
}

void timerFired(void *)
{
    gArmedTimerHostNs = UINT64_MAX;
    refreshRadio();
    if (gCore && switch_awdl_core_ready(gCore))
        awdl_core_set_infra(gCore, radioInfraFreq(), nowTsf());
    rearm(true);
    const bool logFullmac = statsLine();
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    if (logFullmac) {
        swlan_awdl_fullmac_status_async(
            [](int err, const void *reply, size_t len, void *) {
                if (err || !reply || len < sizeof(switch_a3_awdl_status))
                    return;
                switch_a3_awdl_status fm = {};
                memcpy(&fm, reply, sizeof fm);
                if (fm.magic == SWITCH_A3_AWDL_CFG_MAGIC) {
                    os_log(OS_LOG_DEFAULT,
                           "SwitchWLAN: AWDL fullmac: active %u role %u peers %u psf %u mif %u rx %u filt %u fwd %u "
                           "resyncs %u",
                           fm.active, fm.role, fm.peer_count, fm.psf_tx, fm.mif_tx, fm.af_rx, fm.af_filtered,
                           fm.af_forwarded, fm.resyncs);
                }
            },
            nullptr);
    }
#else
    (void)logFullmac;
#endif
    scheduleDrainIfNeeded();
}

void radioRx(void *, const uint8_t *frame, size_t length, const struct swlan_rx_meta *meta)
{
    if (meta && (meta->flags & SWLAN_RX_FCS_PRESENT)) {
        if (length < 4)
            return;
        length -= 4;
    }
    const bool stamped = gCaps && gCaps->has_tsf_clock;
    auto stampedReady = [&]() {
        return gActivationCommitted && gRxStarted && gRadioState.ready && meta && meta->tsf &&
               meta->generation == gRadioState.generation && meta->clock_epoch == gRadioState.clock.epoch &&
               meta->applied_generation == gRadioState.applied_generation;
    };
    const bool fastAdmitted = stamped && stampedReady();
    if (!fastAdmitted)
        refreshRadio();
    const bool admitted = fastAdmitted || (stamped ? stampedReady() : gCore && switch_awdl_core_ready(gCore));
    if (gCore && admitted) {
        const bool action = length >= 24 && (frame[0] & 0xfc) == 0xd0;
        const uint32_t parsed = action ? awdl_core_stats(gCore)->af_rx : 0;
        const struct awdl_rx_meta m = {meta && meta->tsf ? meta->tsf : nowTsf(),
                                       meta ? meta->freq_mhz : static_cast<uint16_t>(0),
                                       meta ? meta->rssi_dbm : static_cast<int8_t>(-90)};
#if defined(SWITCH_IPSW_KIND_24B119)
        const bool service = awdl_core_rx(gCore, frame, length, &m);
        if (service && __atomic_load_n(&swlan::net::awdl_event_hub()->head, __ATOMIC_ACQUIRE)) {
            static uint8_t event[A80211_RING_MAX_PAYLOAD];
            const auto size = switch_a80211_awdl_action_rx(event, sizeof event, frame, length, &m);
            if (size)
                postEvent(A80211_M_AWDL_ACTION_FRAME_RX, event, static_cast<uint32_t>(size));
        }
#else
        awdl_core_rx(gCore, frame, length, &m);
#endif
        if (action && awdl_core_stats(gCore)->af_rx != parsed) {
            retryPeerPresence();
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
            if (length > 30) {
                gRawPsf += frame[30] == AWDL_SUBTYPE_PSF;
                gRawMif += frame[30] == AWDL_SUBTYPE_MIF;
            }
#endif
        }
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
        gRawData += length >= 24 && (frame[0] & 0x0c) == 8;
#endif
        if (action || !gCaps || !gCaps->has_fullmac_awdl)
            rearm(true);
    }
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    else if (stamped) {
        ++gRawRxGated;
    }
#endif
    scheduleDrainIfNeeded();
}

void fullmacEvent(void *, const void *raw, size_t length)
{
    if (!raw || length != sizeof(switch_a3_awdl_event))
        return;
    switch_a3_awdl_event ev = {};
    memcpy(&ev, raw, sizeof ev);
    if (ev.magic != SWITCH_A3_AWDL_EVENT_MAGIC || ev.version != SWITCH_A3_AWDL_EVENT_VERSION || ev.size != sizeof ev)
        return;
    if (gCore && awdl_core_running(gCore) && !gAddressChanging) {
        const uint64_t now = nowTsf();
        if (ev.type == SWITCH_A3_AWDL_EVT_PEER_UP || ev.type == SWITCH_A3_AWDL_EVT_PEER_DOWN) {
            switch_awdl_core_fw_peer(gCore, ev.addr, ev.type == SWITCH_A3_AWDL_EVT_PEER_UP, ev.rssi, ev.awdl_version,
                                     ev.device_class, ev.hostname, now);
            retryPeerPresence();
        } else if (ev.type == SWITCH_A3_AWDL_EVT_ROLE_CHANGED) {
            const enum awdl_role role = ev.role == 2u   ? AWDL_ROLE_FOLLOWER
                                        : ev.role == 1u ? AWDL_ROLE_ROOT
                                                        : AWDL_ROLE_OFF;
            switch_awdl_core_fw_role(gCore, role, ev.root, ev.parent, ev.root_metric, ev.root_counter, ev.hops);
        }
        rearm();
    }
    scheduleDrainIfNeeded();
}

void fwEvent(void *, const struct swlan_fw_event *e, const uint8_t *data, size_t length)
{
    if (gCore && awdl_core_running(gCore)) {
        const struct awdl_fw_event fe = {
            e->type,  e->status,   e->reason, {e->addr[0], e->addr[1], e->addr[2], e->addr[3], e->addr[4], e->addr[5]},
            e->ifidx, e->bsscfgidx};
        awdl_core_fw_event(gCore, &fe, data, length, nowTsf());
        rearm();
    }
    scheduleDrainIfNeeded();
}

void ethRx(void *, const uint8_t *frame, size_t length)
{
    if (gCore && awdl_core_running(gCore))
        awdl_core_rx_eth(gCore, frame, length, nowTsf());
    scheduleDrainIfNeeded();
}

void ethRxDirect(void *, const uint8_t *eth, size_t length)
{
    if (gCore && awdl_core_running(gCore) && !gAddressChanging)
        hostDeliver(nullptr, eth, length);
    scheduleDrainIfNeeded();
}

bool hostDeliverLoan(void *, uint8_t *base, uint32_t offset, size_t length, size_t bufferSize, uint32_t id,
                     swlan_rx_release_fn release, void *releaseContext)
{
    if (length < ETHER_HDR_LEN)
        return false;
    ifnet_t ifp = (!gPeerWork && !gAddressChanging && gCore && awdl_core_running(gCore)) ? gIf : nullptr;
    if (!ifp || gInputCount >= kAwdlInputQueueCap)
        return false;
    mbuf_t m = swlan::net::attachRxLoan(base, offset, length, bufferSize, id, release, releaseContext);
    if (!m)
        return false;
    mbuf_pkthdr_setrcvif(m, ifp);
    appendInput(gInputHead, gInputTail, m, m);
    ++gInputCount;
    scheduleDrainIfNeeded();
    return true;
}

void onAwdlTxReady(void *)
{
    // Called under radioLocked (SwitchWLAN::gate_), which serializes gIf teardown before ifnet_detach; ifnet_start
    // only takes the leaf if_start_lock spin-mutex and wakes ifnet_start_awdl0 (IFEF_TXSTART never re-enters).
    if (gIf && __atomic_load_n(&gFullmacDataReady, __ATOMIC_ACQUIRE))
        ifnet_start(gIf);
}

void radioEvent(void *, const struct swlan_awdl_event *e)
{
    if (e->generation && (e->type == SWLAN_AWDL_RADIO_DOWN || e->type == SWLAN_AWDL_RADIO_UP ||
                          e->type == SWLAN_AWDL_RECOVERY_REQUIRED)) {
        swlan_awdl_state state = {};
        if (!swlan_awdl_get_state(&state) && state.generation != e->generation)
            return;
    }
    if (e->type == SWLAN_AWDL_CHIP_LOST || e->type == SWLAN_AWDL_RADIO_DOWN ||
        e->type == SWLAN_AWDL_RECOVERY_REQUIRED) {
        IOLog("SwitchWLAN: AWDL: the radio was lost; requested AWDL state retained for recovery\n");
        gRadioLost = true;
        gIovarHead = gIovarCount = 0;
        gIovarInFlight = false;
        suspendRadio();
        switch_awdl_radio_clock_clear(&gRadioClock);
        gClockRequest = {};
        gRadioError = 0;
        gRadioFaultStreak = 0;
        gRxStarted = false;
        gRadioOpen = 0;
        gRestoring = false;
        rearm(false);
    } else {
        const bool powered = e->type == SWLAN_AWDL_RADIO_UP;
        if (powered) {
            gRadioLost = false;
            gRadioError = 0;
            gRadioFaultStreak = 0;
        }
        const bool stateEvent = powered || e->type == SWLAN_AWDL_CONFIG_CHANGED || e->type == SWLAN_AWDL_CLOCK_CHANGED;
        if (gRadioLost && stateEvent) {
            if (gCaps && gCaps->requires_radio_ready && (!e->generation || e->generation == gRadioState.generation))
                return;
            gRadioLost = false;
        } else if (e->generation && gRadioState.generation && e->generation != gRadioState.generation && !stateEvent) {
            return;
        }
        if (e->type == SWLAN_AWDL_CLOCK_CHANGED)
            switch_awdl_radio_clock_request_complete(&gClockRequest, e->status);
        else if (stateEvent || e->type == SWLAN_AWDL_TXDONE || e->type == SWLAN_AWDL_TX_CREDIT)
            gClockRequest.blocked = 0;
        const uint32_t credits = gRadioState.tx_credits, applied = gRadioState.applied_generation;
        refreshRadio();
        const bool reopened =
            stateEvent && gRadioState.tx_credits && (!credits || applied != gRadioState.applied_generation);
        if (e->type == SWLAN_AWDL_TXDONE && gCore)
            dataTxDone(*e);
        if (reopened || e->type == SWLAN_AWDL_TXDONE || e->type == SWLAN_AWDL_TX_CREDIT)
            if (gCore && (!gCaps || !gCaps->has_tsf_clock || !e->clock_epoch || e->clock_epoch == gRadioClock.epoch))
                switch_awdl_core_tx_ready(gCore, nowTsf());
        if (stateEvent && gRestorePending && gFacade.enabled && !gRadioError)
            swlan_awdl_signal_radio();
        rearm(true);
    }
    scheduleDrainIfNeeded();
}

int opStart(void *)
{
    if (gAddressChanging) {
        gRestorePending = true;
        return EINPROGRESS;
    }
    if (gRadioOpen < 0)
        return ENXIO;
    const int registered = swlan_awdl_events(radioEvent, nullptr);
    if (registered < 0)
        return -registered;
    if (gRadioLost || gRadioOpen != 1) {
        gRestorePending = true;
        if (!gRadioLost && gRadioOpen == 0)
            swlan_awdl_signal_radio();
        return EINPROGRESS;
    }
    refreshRadio();
    if (gRadioError)
        return gRadioError < 0 ? -gRadioError : gRadioError;
    if (!radioChannelsReady() ||
        (gCaps && gCaps->has_tsf_clock && !switch_awdl_radio_clock_valid(&gRadioClock, switch_now_ns()))) {
        gRestorePending = true;
        requestClock();
        return EINPROGRESS;
    }
    if (gCaps && gCaps->requires_radio_ready)
        switch_awdl_core_radio_ready(gCore, 0);
    else
        switch_awdl_core_radio_ready(gCore, 1);
    awdl_core_set_infra(gCore, radioInfraFreq(), nowTsf());
    if (!gRxStarted && !gSoft) {
        int e = swlan_awdl_fw_events(fwEvent, nullptr);
        if (e >= 0)
            e = swlan_awdl_eth_rx(ethRx, nullptr);
        if (e < 0) {
            IOLog("SwitchWLAN: AWDL: the radio would not deliver the firmware's AWDL events and frames (%d): off\n", e);
            return ENXIO;
        }
        swlan_awdl_events(radioEvent, nullptr);
        gRxStarted = true;
    }
    if (!gRxStarted) {
        int e = swlan_awdl_events(radioEvent, nullptr);
        if (e >= 0)
            e = swlan_awdl_rx_filter(gMac, awdl_bssid, 0);
        if (e >= 0)
            e = swlan_awdl_rx_start(radioRx, nullptr);
        if (e >= 0 && gCaps && gCaps->has_fullmac_awdl)
            e = swlan_awdl_fullmac_events(fullmacEvent, nullptr);
        if (e >= 0 && gCaps && gCaps->has_fullmac_data)
            e = swlan_awdl_eth_rx_loan(ethRxDirect, hostDeliverLoan, nullptr);
        if (e >= 0 && gCaps && gCaps->has_fullmac_data)
            e = swlan_awdl_tx_ready(onAwdlTxReady, nullptr);
        if (e < 0) {
            IOLog("SwitchWLAN: AWDL: the radio refused receive configuration (%d): AWDL off\n", e);
            const bool pending = radioPending(e);
            if (pending)
                gRestorePending = true;
            else
                gRadioError = e;
            switch_awdl_core_radio_ready(gCore, 0);
            return pending ? EINPROGRESS : -e;
        }
        gRxStarted = true;
    }
    updateFullmacDataReady();
    return 0;
}

int opActive(void *)
{
    return gCaps && (gCaps->requires_radio_ready || gCaps->has_tsf_clock) ? gActivationCommitted
                                                                          : gCore && switch_awdl_core_ready(gCore);
}

void opStop(void *)
{
    resetActivation();
    gRestorePending = false;
    gRadioError = 0;
    gRadioFaultStreak = 0;
    queueFullmac(SWITCH_A3_AWDL_OP_STOP);
    cancelArmedTimer();
    stopSoftRx();
    markAwdlTxPurge(gIf);
    updateFullmacDataReady();
}

void opPost(void *, uint32_t event, const void *payload, uint32_t length)
{
#if DEVELOPMENT || DEBUG
    if (event == A80211_M_AWDL_SYNC_STATE_CHANGED && gActivationTransitions < 32) {
        ++gActivationTransitions;
        const bool active = switch_a80211_awdl_active(&gFacade);
        const char *reason = "resources-pending";
        if (active)
            reason = "committed";
        else if (!gFacade.enabled)
            reason = "disabled";
        else if (gRadioLost)
            reason = "radio-lost";
        else if (gAddressChanging)
            reason = "address-change";
        else if (gRadioError)
            reason = "radio-error";
        else if (!gCore || !awdl_core_running(gCore))
            reason = "core-stopped";
        IOLog("SwitchWLAN: AWDL activation: active=%d desired=%d committed=%d data_ready=%d "
              "session=%u epoch=%u applied=%u reason=%s status=%d transition=%u\n",
              active, gFacade.enabled, opActive(nullptr), gCore && switch_awdl_core_ready(gCore),
              gRadioState.generation, gRadioClock.epoch, gRadioState.applied_generation, reason, gRadioError,
              gActivationTransitions);
    }
#endif
    postEvent(event, payload, length);
}

void opLog(void *, const char *line)
{
    IOLog("SwitchWLAN: %s\n", line);
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
extern "C" int switch_wlan_awdl_stat(char *buf, size_t size)
{
    if (!__atomic_load_n(&gCore, __ATOMIC_ACQUIRE))
        return 0;
    int n = 0;
    radioLocked([&] {
        if (gCore && awdl_core_running(gCore)) {
            const awdl_stats *st = awdl_core_stats(gCore);
            const enum awdl_role role = awdl_core_role(gCore);
            const char *roleName = role == AWDL_ROLE_FOLLOWER ? "follower" : "off";
            if (role == AWDL_ROLE_ROOT)
                roleName = "root";
            unsigned live = 0;
            for (unsigned index = 0; index < AWDL_MAX_PEERS; ++index) {
                const awdl_peer *peer = awdl_core_peer(gCore, index);
                live += peer && peer->reachable;
            }
            n = snprintf(buf, size, "; AWDL %s %u/16 away, peers %u af_rx %u bad %u PSF %u MIF %u data %u gated %u",
                         roleName, awdl_slots_away(awdl_core_sequence(gCore), radioInfraFreq()), live, st->af_rx,
                         st->af_bad, gRawPsf, gRawMif, gRawData, gRawRxGated);
        }
    });
    return n < 0 ? 0 : n;
}
#endif

constexpr unsigned kAwdlTxBatch = 32;
constexpr unsigned kAwdlTxMaxBatches = 4;
constexpr unsigned kAwdlSoftTxLimit = 32;

struct BatchTxCtx {
    mbuf_t frames[kAwdlTxBatch];
    unsigned queued;
    unsigned cursor;
    mbuf_t sent[kAwdlTxBatch];
    unsigned sentCount;
    mbuf_t dropped[kAwdlTxBatch];
    unsigned droppedCount;
};

size_t dequeueEthFrame(void *raw, uint8_t *dst, size_t room)
{
    auto *c = static_cast<BatchTxCtx *>(raw);
    while (c->cursor < c->queued) {
        mbuf_t m = c->frames[c->cursor++];
        const size_t length = mbuf_pkthdr_len(m);
        if (length < ETHER_HDR_LEN || length > 1514 || length > room || mbuf_copydata(m, 0, length, dst)) {
            c->dropped[c->droppedCount++] = m;
            continue;
        }
        c->sent[c->sentCount++] = m;
        return length;
    }
    return 0;
}

void finishBatchTx(ifnet_t ifp, AwdlIfTxState *tx, const BatchTxCtx &c, unsigned posted)
{
    uint32_t okPackets = 0;
    uint32_t okBytes = 0;
    uint32_t errPackets = c.droppedCount;
    mbuf_t heldHead = nullptr;
    mbuf_t heldTail = nullptr;
    const auto hold = [&](mbuf_t m) {
        mbuf_setnextpkt(m, nullptr);
        if (heldTail)
            mbuf_setnextpkt(heldTail, m);
        else
            heldHead = m;
        heldTail = m;
    };
    for (unsigned i = 0; i < c.sentCount; ++i) {
        mbuf_t m = c.sent[i];
        if (i < posted) {
            bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
            ++okPackets;
            okBytes += static_cast<uint32_t>(mbuf_pkthdr_len(m));
            mbuf_freem(m);
        } else {
            hold(m);
        }
    }
    for (unsigned i = c.cursor; i < c.queued; ++i)
        hold(c.frames[i]);
    for (unsigned i = 0; i < c.droppedCount; ++i) {
        bpf_tap_out(ifp, DLT_EN10MB, c.dropped[i], nullptr, 0);
        mbuf_freem(c.dropped[i]);
    }
    if (okPackets || errPackets)
        ifnet_stat_increment_out(ifp, okPackets, okBytes, errPackets);
    if (heldHead) {
        if (tx) {
            mbuf_setnextpkt(heldTail, tx->held);
            tx->held = heldHead;
        } else {
            mbuf_freem_list(heldHead);
        }
    }
}

void freeHeld(AwdlIfTxState *tx)
{
    if (tx && tx->held) {
        mbuf_freem_list(tx->held);
        tx->held = nullptr;
    }
}

void ifStart(ifnet_t ifp)
{
    auto *tx = static_cast<AwdlIfTxState *>(ifnet_softc(ifp));
    if (tx && __atomic_exchange_n(&tx->purge, false, __ATOMIC_ACQ_REL))
        freeHeld(tx);
    if (__atomic_load_n(&gHasFullmacData, __ATOMIC_ACQUIRE)) {
        if (ifp != __atomic_load_n(&gIf, __ATOMIC_ACQUIRE)) {
            freeHeld(tx);
            return;
        }
        if (!__atomic_load_n(&gFullmacDataReady, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&gFullmacDataEnabled, __ATOMIC_ACQUIRE)) {
                if (tx && tx->held) {
                    uint32_t heldErrs = 0;
                    for (mbuf_t m = tx->held; m; m = mbuf_nextpkt(m)) {
                        bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
                        ++heldErrs;
                    }
                    ifnet_stat_increment_out(ifp, 0, 0, heldErrs);
                    freeHeld(tx);
                }
                mbuf_t m = nullptr;
                unsigned purged = 0;
                while (purged < kAwdlTxBatch * kAwdlTxMaxBatches && !ifnet_dequeue(ifp, &m) && m) {
                    bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
                    ifnet_stat_increment_out(ifp, 0, 0, 1);
                    mbuf_freem(m);
                    ++purged;
                }
                if (purged == kAwdlTxBatch * kAwdlTxMaxBatches)
                    ifnet_start(ifp);
            }
            return;
        }
        for (unsigned batch = 0; batch < kAwdlTxMaxBatches; ++batch) {
            BatchTxCtx ctx = {};
            while (tx && tx->held && ctx.queued < kAwdlTxBatch) {
                mbuf_t m = tx->held;
                tx->held = mbuf_nextpkt(m);
                mbuf_setnextpkt(m, nullptr);
                ctx.frames[ctx.queued++] = m;
            }
            bool queueEmpty = false;
            while (ctx.queued < kAwdlTxBatch) {
                mbuf_t m = nullptr;
                if (ifnet_dequeue(ifp, &m) || !m) {
                    queueEmpty = true;
                    break;
                }
                mbuf_setnextpkt(m, nullptr);
                ctx.frames[ctx.queued++] = m;
            }
            if (!ctx.queued)
                break;
            const unsigned sent = swlan_awdl_tx_eth_batch(dequeueEthFrame, &ctx, kAwdlTxBatch);
            finishBatchTx(ifp, tx, ctx, sent);
            if ((tx && tx->held) || !__atomic_load_n(&gFullmacDataReady, __ATOMIC_ACQUIRE))
                break;
            if (queueEmpty)
                break;
            if (batch + 1u == kAwdlTxMaxBatches)
                ifnet_start(ifp);
        }
        return;
    }
    if (!tx)
        return;
    mbuf_t m = nullptr;
    unsigned sentCount = 0;
    while (sentCount < kAwdlSoftTxLimit && !ifnet_dequeue(ifp, &m) && m) {
        bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
        const size_t length = mbuf_pkthdr_len(m);
        const bool copied =
            length >= ETHER_HDR_LEN && length <= sizeof(tx->frame) - 64 && !mbuf_copydata(m, 0, length, tx->frame);
        int r = -1;
        if (copied) {
            radioLocked([&] {
                if (!gActivationCommitted || !gRadioState.ready)
                    refreshRadio();
                if (ifp == gIf && !gAddressChanging && gCore) {
                    r = awdl_core_output(gCore, tx->frame, length, nowTsf());
                    rearm(true);
                }
            });
        }
        if (r)
            ifnet_stat_increment_out(ifp, 0, 0, 1);
        else
            ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(length), 0);
        mbuf_freem(m);
        ++sentCount;
    }
    if (sentCount == kAwdlSoftTxLimit)
        ifnet_start(ifp);
}

int awdlRequest(ifnet_t ifp, bool set, apple80211req &rq)
{
    if (rq.req_len > kMaxRequest || (set && rq.req_len && !rq.req_data))
        return EINVAL;
    const uint32_t capacity = rq.req_len;
    uint8_t *data = capacity ? static_cast<uint8_t *>(IOMallocZeroData(capacity)) : nullptr;
    if (capacity && !data)
        return ENOMEM;
    int e = 0;
    if (set && capacity && rq.req_data)
        e = copyin(rq.req_data, data, capacity);
    if (!e && set && rq.req_type == A80211_IOC_AWDL_SYNC_ENABLED) {
        a80211_awdl_sync_enabled request = {};
        if (capacity != sizeof request) {
            e = EINVAL;
        } else {
            memcpy(&request, data, sizeof request);
            if (request.version != 1 || request.enabled > 1)
                e = EINVAL;
        }
    }
    uint32_t length = set ? capacity : 0;
    if (!e) {
        radioLocked([&] {
            if (ifp != gIf) {
                e = ENXIO;
                return;
            }
            if (set && (rq.req_type == A80211_IOC_AWDL_SYNC_ENABLED || rq.req_type == A80211_IOC_VIRTUAL_IF_STATE ||
                        rq.req_type == A80211_IOC_AWDL_PEER_SERVICE_REQUEST ||
                        rq.req_type == A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION))
                gClockRequest.blocked = 0;
            if (!set)
                refreshRadio();
            e = a80211_awdl_request(&gFacade, static_cast<int>(set), rq.req_type, &rq.req_val, data, &length, capacity,
                                    nowTsf());
            if (!e && set && rq.req_type == A80211_IOC_AWDL_PEER_SERVICE_REQUEST &&
                (gActivationCommitted || gFullmacAppliedGen != 0))
                queueFullmac(SWITCH_A3_AWDL_OP_UPDATE_TLVS);
            if (!e && set && !gFacade.enabled &&
                (rq.req_type == A80211_IOC_AWDL_SYNC_ENABLED || rq.req_type == A80211_IOC_VIRTUAL_IF_STATE)) {
                gRadioError = 0;
                gRadioFaultStreak = 0;
                gRestorePending = false;
            }
            rearm();
            scheduleDrainIfNeeded();
        });
    }
    if (!e && !set && length && rq.req_data)
        e = copyout(data, rq.req_data, length);
    if (!e && !set)
        rq.req_len = length;
    if (data)
        IOFreeData(data, capacity);
    return e;
}

errno_t answerMedia(void *arg, int status)
{
    struct ifmediareq64 *m = static_cast<struct ifmediareq64 *>(arg);
    static const int media = IFM_IEEE80211 | IFM_AUTO;
    m->ifm_current = media;
    m->ifm_mask = 0;
    m->ifm_status = status;
    m->ifm_active = media;
    if (m->ifmu_ulist && m->ifm_count > 0 && copyout(&media, m->ifmu_ulist, sizeof media))
        return EFAULT;
    m->ifm_count = 1;
    return 0;
}

errno_t changeAddress(ifnet_t ifp, const uint8_t *mac)
{
    errno_t error = 0;
    bool changed = false;
    bool filterQueued = false;
    mbuf_t oldInput = nullptr;
    radioLocked([&] {
        changed = memcmp(mac, gMac, ETHER_ADDR_LEN) != 0;
        if (ifp != gIf) {
            error = ENXIO;
        } else if (gAddressChanging) {
            error = EBUSY;
        } else if (changed) {
            if (!gSoft && gCore && awdl_core_running(gCore)) {
                refuseOnce("awdl0's address changes only while AWDL is off");
                error = EBUSY;
            } else {
                filterQueued = gRxStarted && !gRadioLost;
                const int filter = filterQueued ? swlan_awdl_rx_filter(mac, awdl_bssid, 0) : 0;
                if (filter < 0) {
                    error = -filter;
                } else {
                    gAddressChanging = true;
                    gActivationCommitted = false;
                    gFullmacConfigPending = false;
                    gFullmacTlvsPending = false;
                    gFullmacResetPeers = true;
                    gFullmacGeneration = gFullmacAppliedGen = 0;
                    gClockRequest.blocked = 0;
                    if (gCore) {
                        switch_awdl_core_radio_ready(gCore, 0);
                        awdl_core_set_addr(gCore, airAddress(mac));
                    }
                    oldInput = takeInputQueue();
                    updateFullmacDataReady();
                    switch_a80211_awdl_refresh(&gFacade);
                }
            }
        }
    });
    if (error || !changed)
        return error;

    if (oldInput)
        mbuf_freem_list(oldInput);
    markAwdlTxPurge(ifp);
    ifnet_purge(ifp);
    // XNU posts link-address events from this call; they must be free to re-enter the driver.
    error = ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);

    radioLocked([&] {
        gAddressChanging = false;
        if (gIf == ifp) {
            if (!error) {
                memcpy(gMac, mac, ETHER_ADDR_LEN);
                if (gFacade.enabled && !filterQueued)
                    queueFullmac(SWITCH_A3_AWDL_OP_CONFIGURE);
            } else {
                if (gCore)
                    awdl_core_set_addr(gCore, airAddress());
                if (filterQueued && swlan_awdl_rx_filter(gMac, awdl_bssid, 0) < 0) {
                    gRxStarted = false;
                    suspendRadio();
                }
            }
            if (gRestorePending && gFacade.enabled && !gRadioLost && !gRadioError)
                swlan_awdl_signal_radio();
            rearm();
            scheduleDrainIfNeeded();
        }
    });
    return error;
}

errno_t ifIoctl(ifnet_t ifp, unsigned long cmd, void *arg)
{
    switch (cmd) {
    case SIOCGA80211:
    case SIOCSA80211:
        return awdlRequest(ifp, cmd == SIOCSA80211, *static_cast<apple80211req *>(arg));
    case SIOCGIFMEDIA64: {
        bool ready = false;
        radioLocked([&] {
            refreshRadio();
            ready = ifp == gIf && switch_a80211_awdl_active(&gFacade);
        });
        return answerMedia(arg, IFM_AVALID | (ready ? IFM_ACTIVE : 0u));
    }
    case SIOCSIFLLADDR: {
        const struct ifreq *ifr = static_cast<const struct ifreq *>(arg);
        if (ifr->ifr_addr.sa_len != ETHER_ADDR_LEN)
            return EINVAL;
        const uint8_t *mac = reinterpret_cast<const uint8_t *>(ifr->ifr_addr.sa_data);
        static const uint8_t zero[6] = {};
        if ((mac[0] & 1u) || !memcmp(mac, zero, sizeof zero))
            return EINVAL;
        return changeAddress(ifp, mac);
    }
    case SIOCSIFMTU: {
        const int mtu = static_cast<const struct ifreq *>(arg)->ifr_mtu;
        if (mtu <= 0 || mtu > (gSoft ? 1500 : SWITCH_AWDL_MTU))
            return EINVAL;
        return ifnet_set_mtu(ifp, static_cast<uint32_t>(mtu));
    }
    case SIOCSIFFLAGS:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
    case SIOCSIFMEDIA:
        return 0;
    default: {
        static unsigned said;
        if (__atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 8u)
            IOLog("SwitchWLAN: AWDL: %s request %lx not handled\n", gName, cmd);
        return EOPNOTSUPP;
    }
    }
}

void ifDetached(ifnet_t ifp)
{
    if (auto *tx = static_cast<AwdlIfTxState *>(ifnet_softc(ifp))) {
        if (tx->held)
            mbuf_freem_list(tx->held);
        IOFree(tx, sizeof(*tx));
    }
    ifnet_release(ifp);
}

void ifEventStub(ifnet_t, const struct kev_msg *)
{}

int awdlIoucGet(void *, int32_t type, int32_t *val, void *out, uint32_t *len, uint32_t capacity)
{
    int e = ENXIO;
    radioLocked([&] {
        refreshRadio();
        e = a80211_awdl_request(&gFacade, 0, type, val, out, len, capacity, nowTsf());
    });
    return e;
}

void onMonitorStart(void *, SwitchIO80211UserClient *client)
{
    swlan::net::awdl_event_hub()->postToClient(client, A80211_M_AWDL_SYNC_STATE_CHANGED, gName, nullptr, 0);
    radioLocked([&] {
        gReplayClient = client;
        if (switch_a80211_awdl_active(&gFacade)) {
            for (unsigned index = 0; index < AWDL_MAX_PEERS; ++index) {
                SwitchWLANPeerIdentity current = {};
                if (desiredPeer(index, current) && gPeers[index].presence.ready(current))
                    a80211_awdl_peer(&gFacade, current.address, 1, current.rssi);
            }
        }
        gReplayClient = nullptr;
    });
}

}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs external linkage
class SwitchAwdlInterface : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchAwdlInterface);

public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE
    {
        if (type != 0)
            return kIOReturnBadArgument;
#if defined(SWITCH_A80211_AWDL_CLIENT_ENTITLEMENT)
        if (!IOTaskHasEntitlement(task, SWITCH_A80211_AWDL_CLIENT_ENTITLEMENT) &&
            !IOTaskHasEntitlement(task, "com.apple.wifi.manager-access") &&
            IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
#endif
        return SwitchIO80211UserClient::openClient(this, swlan::net::awdl_event_hub(), task, security, type, properties,
                                                   handler);
    }
};

OSDefineMetaClassAndStructors(SwitchAwdlInterface, IOService);

namespace {

void publishService()
{
    char name[16] = {};
    unsigned unit = 0;
    uint8_t mac[6] = {};
    ifnet_t expectedIf = nullptr;
    radioLocked([&] {
        expectedIf = gIf;
        unit = gUnit;
        memcpy(mac, gMac, sizeof(mac));
        strlcpy(name, gName, sizeof(name));
    });
    if (!expectedIf)
        return;
    SwitchAwdlInterface *s = OSTypeAlloc(SwitchAwdlInterface);
    IOService *platform = IOService::getPlatform();
    if (!s || !platform || !s->init()) {
        OSSafeReleaseNULL(s);
        IOLog("SwitchWLAN: AWDL: no registry entry for %s\n", name);
        return;
    }
    s->setName(name);
    s->setProperty("IOInterfaceName", name);
    s->setProperty("BSD Name", name);
    s->setProperty("IOInterfaceNamePrefix", "awdl");
    s->setProperty("IO80211InterfaceRole", SWITCH_A80211_AWDL_ROLE);
    s->setProperty("IO80211VirtualInterfaceRole", SWITCH_A80211_AWDL_VIRTUAL_ROLE);
#if defined(SWITCH_A80211_AWDL_CLIENT_PROCESS)
    if (!s->setProperty("NativeSandboxGrantProcess", SWITCH_A80211_AWDL_CLIENT_PROCESS)) {
        s->release();
        IOLog("SwitchWLAN: AWDL: could not set client access policy for %s\n", name);
        return;
    }
#endif
    auto setU32 = [&](const char *key, uint32_t value) {
        if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(value), 32)) {
            s->setProperty(key, n);
            n->release();
        }
    };
    setU32("IOInterfaceUnit", unit);
    setU32("IOInterfaceType", IFT_ETHER);
    if (OSData *macData = OSData::withBytes(mac, 6)) {
        s->setProperty("IOMACAddress", macData);
        macData->release();
    }
    if (!s->attach(platform)) {
        s->release();
        IOLog("SwitchWLAN: AWDL: registry entry for %s did not attach\n", name);
        return;
    }
    if (!s->start(platform)) {
        s->detach(platform);
        s->release();
        IOLog("SwitchWLAN: AWDL: registry entry for %s did not start\n", name);
        return;
    }
    bool published = false;
    radioLocked([&] {
        if (gIf == expectedIf && !gService) {
            s->retain();
            gService = s;
            published = true;
        }
    });
    if (!published) {
        s->terminate();
        s->release();
        return;
    }
    s->registerService();
    s->release();
}

bool attachAwdlIfnet(struct ifnet_init_eparams &p, const char *logName, uint32_t mtu, uint16_t ifFlags,
                     uint64_t baudrate, const uint8_t *lladdr, ifnet_t &outIfp)
{
    p.ver = IFNET_INIT_CURRENT_VERSION;
    p.len = sizeof p;
    p.name = "awdl";
    p.family = IFNET_FAMILY_ETHERNET;
    p.subfamily = IFNET_SUBFAMILY_WIFI;
    p.type = IFT_ETHER;
    p.demux = ether_demux;
    p.add_proto = ether_add_proto;
    p.del_proto = ether_del_proto;
    p.check_multi = ether_check_multi;
    p.framer = ether_frameout;
    p.event = ifEventStub;
    p.detach = ifDetached;
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    p.broadcast_addr = bcast;
    p.broadcast_len = 6;
    ifnet_t ifp = nullptr;
    errno_t e = ifnet_allocate_extended(&p, &ifp);
    if (e || !ifp) {
        IOLog("SwitchWLAN: AWDL: %s allocation failed (%d)\n", logName, e);
        return false;
    }
    ifnet_set_mtu(ifp, mtu);
    ifnet_set_flags(ifp, ifFlags, 0xffff);
    if (baudrate)
        ifnet_set_baudrate(ifp, baudrate);
    ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
    ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
    ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL);
    e = ifnet_attach(ifp, nullptr);
    if (e) {
        IOLog("SwitchWLAN: AWDL: %s attach failed (%d)\n", logName, e);
        ifnet_release(ifp);
        return false;
    }
    ifnet_set_lladdr(ifp, lladdr, 6);
    bpf_attach(ifp, DLT_EN10MB, ETHER_HDR_LEN, nullptr, nullptr);
    outIfp = ifp;
    return true;
}

void createInterface()
{
    unsigned unit = 0;
    uint8_t mac[6] = {};
    bool soft = false;
    char name[16] = {};
    radioLocked([&] {
        unit = gUnit;
        memcpy(mac, gMac, sizeof(mac));
        soft = gSoft;
        strlcpy(name, gName, sizeof(name));
    });
    auto *txState = static_cast<AwdlIfTxState *>(IOMallocZero(sizeof(AwdlIfTxState)));
    if (!txState) {
        IOLog("SwitchWLAN: AWDL: %s tx state allocation failed\n", name);
        radioLocked([&] {
            gCreating = false;
        });
        return;
    }
    struct ifnet_init_eparams p = {};
    p.flags = IFNET_INIT_NX_NOAUTO;
    p.unit = unit;
    p.sndq_maxlen = 256;
    p.start = ifStart;
    p.ioctl = ifIoctl;
    p.softc = txState;
    ifnet_t ifp = nullptr;
    if (!attachAwdlIfnet(p, name, soft ? 1500u : SWITCH_AWDL_MTU, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST,
                         300000000ULL, mac, ifp)) {
        IOFree(txState, sizeof(*txState));
        radioLocked([&] {
            gCreating = false;
        });
        return;
    }
    ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
    radioLocked([&] {
        __atomic_store_n(&gIf, ifp, __ATOMIC_RELEASE);
        gCreating = false;
        updateFullmacDataReady();
    });
    publishService();
    IOLog("SwitchWLAN: AWDL: %s created (%02x:%02x:%02x:%02x:%02x:%02x)\n", name, mac[0], mac[1], mac[2], mac[3],
          mac[4], mac[5]);
}

static_assert(A80211_IFF_BROADCAST == IFF_BROADCAST && A80211_IFF_SIMPLEX == IFF_SIMPLEX &&
              A80211_IFF_MULTICAST == IFF_MULTICAST && A80211_IFM_AVALID == IFM_AVALID);

errno_t downOutput(ifnet_t ifp, mbuf_t m)
{
    ifnet_stat_increment_out(ifp, 0, 0, 1);
    mbuf_freem(m);
    return ENETDOWN;
}

errno_t downIoctl(ifnet_t, unsigned long cmd, void *arg)
{
    switch (cmd) {
    case SIOCGIFMEDIA64:
        return answerMedia(arg, a80211_awdl_down_media_status());
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

void createDownInterface()
{
    uint8_t station[6] = {};
    ifnet_t en0 = nullptr;
    errno_t e = ifnet_find_by_name("en0", &en0);
    if (!e) {
        e = ifnet_lladdr_copy_bytes(en0, station, sizeof station);
        ifnet_release(en0);
    }
    struct a80211_awdl_down_if d;
    if (e || a80211_awdl_down_if(station, &d)) {
        IOLog("SwitchWLAN: AWDL: awdl0 not made: no station address (%d)\n", e);
        return;
    }
    struct ifnet_init_eparams p = {};
    p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    p.output = downOutput;
    p.ioctl = downIoctl;
    ifnet_t ifp = nullptr;
    if (!attachAwdlIfnet(p, "awdl0", d.mtu, d.if_flags, 0, d.lladdr, ifp))
        return;
    IOLog("SwitchWLAN: AWDL: awdl0 present and down (%02x:%02x:%02x:%02x:%02x:%02x): this radio cannot run AWDL\n",
          d.lladdr[0], d.lladdr[1], d.lladdr[2], d.lladdr[3], d.lladdr[4], d.lladdr[5]);
}

void awdlIfWorker(thread_call_param_t, thread_call_param_t)
{
    for (;;) {
        const bool doCreate = __atomic_exchange_n(&gCreatePending, 0u, __ATOMIC_ACQ_REL) != 0u;
        const bool doDown = __atomic_exchange_n(&gDownCreatePending, 0u, __ATOMIC_ACQ_REL) != 0u;
        if (!doCreate && !doDown)
            break;
        if (doCreate)
            createInterface();
        if (doDown)
            createDownInterface();
    }
}

void awdlNetWork(void *)
{
    if (gEventStage.buf) {
        static uint8_t payload[A80211_RING_MAX_PAYLOAD];
        uint32_t ev = 0, len = 0;
        char ifname[16] = {};
        unsigned taken = 0;
        while (taken < kAwdlNetEventBatch &&
               a80211_ring_take(&gEventStage, &ev, ifname, payload, &len, sizeof(payload)) == 1) {
            swlan::net::awdl_event_hub()->broadcast(ev, ifname, len ? payload : nullptr, len);
            ++taken;
        }
        if (taken == kAwdlNetEventBatch)
            swlan::net::signal_awdl_net();
    }
    if (__atomic_exchange_n(&gPeerWorkPending, 0u, __ATOMIC_ACQ_REL))
        deferredPeerWork();
    if (__atomic_exchange_n(&gDrainPending, 0u, __ATOMIC_ACQ_REL))
        drain();
}

void scheduleDownInterface()
{
    ensureNetHandler();
    __atomic_store_n(&gDownCreatePending, 1u, __ATOMIC_RELEASE);
    (void)scheduleIfWorker();
}

bool allocateStack(awdl_core *&outCore)
{
    outCore = static_cast<awdl_core *>(IOMallocZero(awdl_core_size()));
    if (!outCore)
        return false;
    gEventStageBuf = static_cast<uint8_t *>(IOMallocZeroData(kEventStageSize));
    if (!gEventStageBuf) {
        IOFree(outCore, awdl_core_size());
        outCore = nullptr;
        gCore = nullptr;
        return false;
    }
    a80211_ring_init(&gEventStage, gEventStageBuf, kEventStageSize, gEventStageState);
    ensureNetHandler();
    auto *hub = swlan::net::awdl_event_hub();
    hub->passthroughGet = awdlIoucGet;
    hub->onMonitorStart = onMonitorStart;
    hub->ctx = nullptr;
    hub->logTag = "awdl0";
    swlan_awdl_register_radio_handlers(radioWorkCb, timerFired, nullptr);
    return true;
}

void startStack(const awdl_radio_verdict &v, const struct swlan_awdl_caps *caps, awdl_core *core)
{
    radioLocked([&] {
        gActivationCommitted = false;
#if DEVELOPMENT || DEBUG
        gActivationTransitions = 0;
#endif
        gClockRequest = {};
        gCapsStorage = *caps;
        gCaps = &gCapsStorage;
        __atomic_store_n(&gHasFullmacData, gCaps->has_fullmac_data != 0, __ATOMIC_RELEASE);
        updateFullmacDataReady();
        gSoft = v.mode == AWDL_RADIO_SOFT;
        memcpy(gMac, gCaps->self_mac, 6);
        awdl_config cfg;
        awdl_config_default(&cfg, gMac);
        cfg.backend = gSoft ? AWDL_BACKEND_SOFT : AWDL_BACKEND_NATIVE;
        cfg.offload_af = gSoft && gCaps->has_fullmac_awdl ? 1 : 0;
        cfg.offload_data = gSoft && gCaps->has_fullmac_data ? 1 : 0;
        cfg.fw_api = static_cast<uint8_t>(v.api);
        cfg.fw_absent = bcm_probe_absent(gCaps->probe);
        awdl_host host = {};
        host.tx = hostTx;
        host.schedule = hostSchedule;
        host.peer = hostPeer;
        host.deliver = hostDeliver;
        host.log = hostLog;
        host.iovar = hostIovar;
        host.tx_eth = hostTxEth;
#if DEVELOPMENT || DEBUG
        host.probe = hostProbe;
        host.queued = hostQueued;
#endif
        awdl_core_init(core, &host, &cfg);
        if (gCaps->requires_radio_ready)
            switch_awdl_core_set_channels(core, 0, 0);
        __atomic_store_n(&gCore, core, __ATOMIC_RELEASE);
    });
    if (v.trial) {
        IOLog("SwitchWLAN: AWDL: soft backend trial (switch-awdl-soft=%u) on a radio without %s: action frames out "
              "through actframe, in through WLC_E_ACTION_FRAME_RX%s; AWDL data cannot leave this radio\n",
              caps->soft_trial, v.off == AWDL_OFF_NO_API ? "firmware AWDL" : "a soft backend's needs",
              caps->soft_trial >= 2 ? " and monitor mode" : "");
        return;
    }
    IOLog("SwitchWLAN: AWDL: available, %s backend (native %u, %s; monitor %u, inject %u, action frames %u, hops %u, "
          "mchan %u)\n",
          gSoft ? "soft" : "firmware", caps->has_native_awdl, bcm_awdl_api_name(v.api), caps->can_monitor,
          caps->can_inject, caps->can_tx_action, caps->can_scheduled_hops, caps->can_stay_assoc);
}

}  // namespace

extern "C" void switch_wlan_awdl_set_wake(bool enable, uint8_t gpio, uint8_t pol)
{
    if (!__atomic_load_n(&gCore, __ATOMIC_ACQUIRE))
        return;
    radioLocked([&] {
        if (!gCaps || !gCaps->has_fullmac_awdl || !gCore || !awdl_core_running(gCore))
            return;
        switch_a3_awdl_cfg cfg = {};
        cfg.magic = SWITCH_A3_AWDL_CFG_MAGIC;
        cfg.version = SWITCH_A3_AWDL_CFG_VERSION;
        cfg.size = static_cast<uint16_t>(offsetof(switch_a3_awdl_cfg, service_tlvs));
        cfg.op = SWITCH_A3_AWDL_OP_SET_WAKE;
        cfg.flags = enable ? SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL : 0u;
        cfg.wake_gpio = gpio;
        cfg.wake_gpiopol = pol;
        swlan_awdl_fullmac_cfg_async(&cfg, offsetof(switch_a3_awdl_cfg, service_tlvs), nullptr, nullptr);
    });
}

extern "C" int switch_wlan_awdl_capable(void)
{
    const int cached = __atomic_load_n(&gCapable, __ATOMIC_ACQUIRE);
    if (cached >= 0)
        return cached;
    static unsigned deciding;
    if (__atomic_exchange_n(&deciding, 1u, __ATOMIC_ACQ_REL))
        return 0;
    if (__atomic_load_n(&gCapable, __ATOMIC_ACQUIRE) < 0) {
        int verdict = -1;
        const struct swlan_awdl_caps *capsPtr = nullptr;
        const int e = swlan_awdl_query(&capsPtr);
        swlan_awdl_caps capsCopy = {};
        const struct swlan_awdl_caps *caps = nullptr;
        if (capsPtr) {
            capsCopy = *capsPtr;
            caps = &capsCopy;
        }
        const awdl_radio_verdict v = awdl_radio_verdict_of(
            e == 0 && !caps ? -ENODEV : e,
            static_cast<int>((caps != nullptr) && caps->abi_version == SWLAN_AWDL_ABI_VERSION),
            static_cast<int>((caps != nullptr) && caps->has_native_awdl != 0u),
            static_cast<int>((caps != nullptr) && caps->can_monitor != 0u),
            static_cast<int>((caps != nullptr) && caps->can_inject != 0u),
            static_cast<int>((caps != nullptr) && caps->can_tx_action != 0u),
            static_cast<int>((caps != nullptr) && caps->soft_trial != 0u), caps ? caps->probe : nullptr);
        awdl_core *core = nullptr;
        if (v.mode == AWDL_RADIO_UNDECIDED) {
        } else if (v.mode != AWDL_RADIO_OFF && caps && !allocateStack(core)) {
            IOLog("SwitchWLAN: AWDL: no memory for the stack: off\n");
            verdict = 0;
        } else if (v.mode != AWDL_RADIO_OFF && caps) {
            startStack(v, caps, core);
            verdict = 1;
        } else if (v.off == AWDL_OFF_NO_RADIO || !caps) {
            IOLog("SwitchWLAN: AWDL: the radio has no AWDL (%d): off\n", e);
            verdict = 0;
        } else if (v.off == AWDL_OFF_ABI) {
            IOLog("SwitchWLAN: AWDL: radio ABI %u, the stack speaks %u: off\n", caps->abi_version,
                  SWLAN_AWDL_ABI_VERSION);
            verdict = 0;
        } else if (v.off == AWDL_OFF_NO_BACKEND) {
            IOLog("SwitchWLAN: AWDL: radio native=%u monitor=%u inject=%u action frames=%u: neither backend can run: "
                  "off\n",
                  caps->has_native_awdl, caps->can_monitor, caps->can_inject, caps->can_tx_action);
            verdict = 0;
        } else {
            IOLog(
                "SwitchWLAN: AWDL: the firmware lists awdl but has neither interface_create v3 nor awdl_if (%s): off\n",
                caps->probe ? "AWDL probe lines" : "probe did not run");
            verdict = 0;
        }
        if (verdict >= 0)
            __atomic_store_n(&gCapable, verdict, __ATOMIC_RELEASE);
        if (verdict == 0)
            scheduleDownInterface();
    }
    const int finalCap = __atomic_load_n(&gCapable, __ATOMIC_ACQUIRE);
    __atomic_store_n(&deciding, 0u, __ATOMIC_RELEASE);
    return finalCap > 0 ? 1 : 0;
}

extern "C" int switch_wlan_awdl_vif_create(void *payload, size_t length)
{
    if (length < sizeof(a80211_virt_if_create))
        return EINVAL;
    a80211_virt_if_create *r = static_cast<a80211_virt_if_create *>(payload);
    if (r->role != A80211_VIF_ROLE_AWDL || switch_wlan_awdl_capable() != 1)
        return EOPNOTSUPP;
    if (r->mac[0] & 1u)
        return EINVAL;
    bool needCreate = false;
    radioLocked([&] {
        if (!gIf && !gCreating) {
            gUnit = r->unit < 8 ? r->unit : 0;
            snprintf(gName, sizeof gName, "awdl%u", gUnit);
            static const uint8_t zero[6] = {};
            if (memcmp(r->mac, zero, 6))
                memcpy(gMac, r->mac, 6);
            awdl_core_set_addr(gCore, airAddress());
            uint8_t caps[12] = {0x4c, 0x46, 0x0a, 0, 0x01};
            const a80211_awdl_ops ops = {nullptr, opStart, opStop, opPost, opLog, opActive};
            gActivationCommitted = false;
            a80211_awdl_init(&gFacade, gCore, &ops, gName, "en0", caps);
            gCreating = true;
            needCreate = true;
        }
        memset(r->bsd_name, 0, sizeof r->bsd_name);
        strlcpy(r->bsd_name, gName, sizeof r->bsd_name);
    });
    if (needCreate) {
        __atomic_store_n(&gCreatePending, 1u, __ATOMIC_RELEASE);
        if (!scheduleIfWorker()) {
            __atomic_store_n(&gCreatePending, 0u, __ATOMIC_RELEASE);
            radioLocked([&] {
                gCreating = false;
            });
            return ENOMEM;
        }
    }
    return 0;
}

extern "C" int switch_wlan_awdl_vif_delete(const void *payload, size_t length)
{
    if (length < sizeof(a80211_virt_if_delete) || __atomic_load_n(&gCapable, __ATOMIC_ACQUIRE) != 1)
        return EOPNOTSUPP;
    const a80211_virt_if_delete *d = static_cast<const a80211_virt_if_delete *>(payload);
    ifnet_t ifp = nullptr;
    mbuf_t oldInput = nullptr;
    IOService *s = nullptr;
    char name[16] = {};
    int err = 0;
    radioLocked([&] {
        if (!gIf || strncmp(d->name, gName, sizeof d->name)) {
            err = ENXIO;
            return;
        }
        strlcpy(name, gName, sizeof(name));
        awdl_core_stop(gCore);
        opStop(nullptr);
        gFacade.enabled = 0;
        rearm();
        ifp = gIf;
        __atomic_store_n(&gIf, nullptr, __ATOMIC_RELEASE);
        updateFullmacDataReady();
        for (auto &slot : gPeers) {
            clearPeerInput(slot);
            slot.presence = {};
        }
        oldInput = takeInputQueue();
        gPeerWork = false;
        gRetryPresenceAfter = 0;
        s = gService;
        gService = nullptr;
    });
    if (err)
        return err;
    if (oldInput)
        mbuf_freem_list(oldInput);
    if (s) {
        s->terminate();
        s->release();
    }
    markAwdlTxPurge(ifp);
    ifnet_purge(ifp);
    ifnet_detach(ifp);
    IOLog("SwitchWLAN: AWDL: %s deleted\n", name);
    return 0;
}

extern "C" void switch_wlan_awdl_bt_active(int active)
{
    const bool want = active != 0;
    if (gBtActive == want)
        return;
    gBtActive = want;
    if (gCaps && gCaps->has_fullmac_awdl && gCore && awdl_core_running(gCore))
        queueFullmac(SWITCH_A3_AWDL_OP_SET_COEX);
}

#if defined(SWITCH_IPSW_KIND_24B119)
extern "C" int switch_wlan_awdl_vif_state(const void *payload, size_t length)
{
    if (!__atomic_load_n(&gCore, __ATOMIC_ACQUIRE))
        return ENXIO;
    int status = ENXIO;
    radioLocked([&] {
        status = gIf ? switch_a80211_awdl_parent_state(&gFacade, payload, length) : ENXIO;
    });
    return status;
}
#endif
