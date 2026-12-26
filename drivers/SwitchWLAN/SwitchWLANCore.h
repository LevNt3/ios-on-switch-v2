// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WLAN_CORE_H
#define SWITCH_WLAN_CORE_H

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <os/log.h>
#include <stdint.h>
#include "../SwitchBluetooth/SwitchCoex.h"
#include "SwitchWLANA3Radio.h"
#include "SwitchWLANAwdlRadio.h"
#include "SwitchWLANCoex.h"
#include "SwitchWLANLink.h"
#include "SwitchWLANOffload.h"
#include "SwitchWLANPrivate.h"
#include "SwitchWLANRecovery.h"
#include "SwitchWLANSecurity.h"
#include "SwitchWLANStation.h"
#include "../../kits/SwitchLock/SwitchWorkSignal.h"
#include "awdl/awdl_bcm.h"
#include "firmware/a3/abi.h"
#include "firmware/a3/awdl_fullmac_wire.h"
#include "firmware/a3/en0_offload_wire.h"
#include "firmware/a3/sec_wire.h"

extern "C" const uint8_t switch_wlan_fw_image[], switch_wlan_fw_nvram[];
extern "C" const uint64_t switch_wlan_fw_image_size, switch_wlan_fw_nvram_size;
extern "C" __attribute__((weak)) void switch_wlan_awdl_set_wake(bool enable, uint8_t gpio, uint8_t pol);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
extern "C" __attribute__((weak)) int switch_wlan_awdl_stat(char *buf, size_t size);
#endif
extern "C" __attribute__((weak)) bool switch_bluetooth_coex(struct switch_coex_bt *state, char *links, size_t size);
extern "C" __attribute__((weak)) void switch_bluetooth_awdl_changed(void);

namespace swlan::core {

constexpr uint32_t kMsiIntid = 131;
constexpr uint32_t kIoctlTimeoutMs = 2000;
constexpr uint32_t kScanTimeoutMs = 15000;
constexpr uint32_t kJoinTimeoutMs = 20000;
constexpr uint32_t kRecheckMs = 50;
constexpr uint32_t kWatchdogMs = 1000;
constexpr uint32_t kActiveWatchdogMs = 5000;
constexpr uint32_t kIdleWatchdogMs = 30000;
constexpr uint32_t kFlowWaitMs = 1000;
constexpr uint32_t kStatsMs = 5000;
constexpr uint32_t kRetryFirstMs = 2000;
constexpr uint32_t kRetryMaxMs = 60000;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
constexpr uint32_t kStatsQuietMs = 60000;
constexpr uint32_t kStatsTrickleFrames = 100;
#endif

constexpr uint32_t WLC_GET_VERSION = 1, WLC_UP = 2, WLC_DOWN = 3, WLC_GET_RATE = 12, WLC_SET_INFRA = 20, WLC_SCAN = 50;
constexpr uint32_t WLC_DISASSOC = 52, WLC_GET_PM = 85, WLC_SET_PM = 86;
constexpr uint32_t WLC_GET_RSSI = 127, WLC_GET_BSS_INFO = 136, WLC_GET_VAR = 262, WLC_SET_VAR = 263;

enum : uint32_t {
    E_SET_SSID = 0,
    E_JOIN = 1,
    E_AUTH = 3,
    E_DEAUTH = 5,
    E_DEAUTH_IND = 6,
    E_ASSOC = 7,
    E_DISASSOC = 11,
    E_DISASSOC_IND = 12,
    E_LINK = 16,
    E_ROAM = 19,
    E_PSK_SUP = 46,
    E_IF = 54,
    E_RSSI = 56,
    E_ESCAN_RESULT = 69,
    E_ACTION_FRAME_RX = 75,
};

constexpr uint32_t kEventsWanted[] = {E_SET_SSID,     E_JOIN, E_AUTH, E_DEAUTH,  E_DEAUTH_IND, E_ASSOC, E_DISASSOC,
                                      E_DISASSOC_IND, E_LINK, E_ROAM, E_PSK_SUP, E_IF,         E_RSSI,  E_ESCAN_RESULT};

constexpr uint32_t kStatusPartial = 8, kLinkUp = 1;
constexpr uint32_t kAesEnabled = 4, kReasonLeaving = 3;
constexpr uint16_t kEthPLinkCtl = 0x886C;

uint64_t scanNowNs();
void printable(const uint8_t *in, size_t length, char *out);
uint32_t channelToMhz(uint32_t channel);
uint8_t mhzToChannel(uint32_t mhz);
int8_t clampDbm(int32_t dbm);
const char *linkDownCause(uint32_t type);
bool parseBss(const uint8_t *b, size_t room, swlan_bss &s, int iotype);
bool isAwdlEvent(uint32_t type);

}  // namespace swlan::core

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs external linkage
class SwitchWLAN : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchWLAN);

public:
    using IoctlDoneFn = void (*)(SwitchWLAN *self, bool ok, int16_t fwStatus, const uint8_t *reply, size_t replyLen,
                                 uint64_t beforeNs, uint64_t afterNs, void *ctx);

    static constexpr uint32_t kSigDispatch = 1u << 0;
    static constexpr uint32_t kSigA3Work = 1u << 1;
    static constexpr uint32_t kSigAwdlWork = 1u << 2;

    static constexpr unsigned kIoctlQueueCap = 128u;
    static constexpr size_t kIoctlInlineMax = 128u;
    static constexpr size_t kMaxScanChannels = 36u;
    static constexpr unsigned kBssMax = 64u;

    struct IoctlSlot {
        uint32_t cmd;
        uint8_t ifidx;
        size_t reqLen;
        size_t outLen;
        uint8_t inlineReq[kIoctlInlineMax];
        uint8_t *heapReq;
        IoctlDoneFn done;
        void *ctx;
        uint64_t submittedNs;
    };

    struct JoinParams {
        uint8_t ssid[32];
        size_t ssidLength;
        uint8_t bssid[6];
        bool hasBssid, hasKey, keyIsPmk, hasPrivateMac;
        uint32_t authUpper;
        uint8_t assocFlags;
        uint8_t key[64];
        size_t keyLength;
        uint8_t fallbackPmk[32];
        size_t fallbackPmkLength;
        uint8_t privateMac[6];
    };

    enum MacSource : uint8_t {
        kMacHardware,
        kMacAssocPrivate,
        kMacExplicit,
    };

    struct FwEvent {
        uint32_t type, status, reason, flags;
        uint8_t addr[6];
        bool hasSup;
        switch_a3_sup_event sup;
    };

    enum class BootPhase : uint8_t {
        kIdle,
        kPcie,
        kChipBoot,
        kVer,
        kVersion,
        kCap,
        kRadioInit,
        kCountry,
        kA3Caps,
        kAwdlProbe,
        kRecoverWait,
    };

    enum class SleepPhase : uint8_t {
        kAwake,
        kArmWow,
        kArmWowD3,
        kParked,
        kResumePcie,
        kResumeIovars,
    };

    enum class MacOpPhase : uint8_t {
        kIdle,
        kWaitFlowDel,
        kWaitSetVar,
        kWaitFlowOpen,
    };

    struct MacOp {
        MacOpPhase phase = MacOpPhase::kIdle;
        uint8_t target[6] = {};
        uint8_t bssid[6] = {};
        MacSource source = kMacHardware;
        bool notify = false;
        bool wasUp = false;
        bool rollback = false;
        void (*done)(SwitchWLAN *self, bool ok) = nullptr;
    };

    struct JoinFsm {
        enum class Phase : uint8_t {
            kIdle,
            kWaitA3Pause,
            kWaitActiveScan,
            kLookupScan,
            kDisassocDrain,
            kApplyMac,
            kSecIovars,
            kMfpRetryDisassoc,
            kMfpRetrySet,
            kJoinSent,
            kWaitEvents,
            kReadJoinedBss,
            kOpenFlow,
            kFinalRssi,
            kFailDisassoc,
        };

        Phase phase = Phase::kIdle;
        JoinParams params = {};
        swlan_bss target = {};
        swlan::sec::Plan plan = {};
        char ssidText[33] = {};
        const char *modeDesc = "";
        bool targeted = true;
        bool associated = false;
        bool link = false;
        bool keyed = false;
        bool announced = false;
        bool stationPaused = false;
        uint8_t bssid[6] = {};
        uint64_t deadlineNs = 0;
        int result = SWLAN_RES_FAILED;
        bool okIovars = true;
    };

    struct WowTcpkaSession {
        uint32_t sessId;
        swlan_tcp_keepalive ka;
    };

    struct WowFsm {
        swlan_tcp_keepalive pendingTcp[SWLAN_TCPKA_MAX_SESSIONS] = {};
        unsigned pendingTcpCount = 0;
        unsigned tcpIndex = 0;
        bool tcpRefused = false;
        bool staUp = false;
        bool awdl = false;
        uint32_t wowlMask = 0;
        uint32_t activeSessId = 0;
    };

    struct ArpApplyState {
        uint32_t ips[SWLAN_ARP_HOSTIP_MAX] = {};
        unsigned count = 0;
        unsigned index = 0;
        uint32_t gen = 0;
    };

    struct SleepIoctlScope {
        SwitchWLAN *self;

        explicit SleepIoctlScope(SwitchWLAN *s) : self(s)
        {
            ++self->sleepIoctlDepth_;
        }

        ~SleepIoctlScope()
        {
            --self->sleepIoctlDepth_;
        }

        SleepIoctlScope(const SleepIoctlScope &) = delete;
        SleepIoctlScope &operator=(const SleepIoctlScope &) = delete;
    };

    struct TelemetryCache {
        swlan_sta sta = {};
        uint32_t pmDurMs = 0;
        int32_t noiseDbm = -95;
        uint32_t roamCount = 0;
        uint64_t updatedNs = 0;
        bool valid = false;
    };

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    bool systemSleep();
    void systemWake();
    void systemShutdown();
    void setWow(bool enabled, uint32_t wakeFlags);
    void setWowPatterns(const swlan_wow_pattern *patterns, unsigned count);

    void setEvents(const swlan_events *events);
    int requestScan(const uint8_t *ssid, size_t length, const uint16_t *channels = nullptr, size_t channelCount = 0,
                    uint32_t dwellMs = 0);
    int bssCount();
    int bssGet(int index, swlan_bss *out);
    int currentBss(swlan_bss *out);
    int requestJoin(const swlan_connect_params &params);
    int requestSetMac(const uint8_t mac[6]);
    void supplicantInfo(swlan_supplicant_info *out);
    void requestClearPmksa();
    void requestLeave();
    int requestPower(bool on);
    unsigned txRoom();
    unsigned transmitFrames(swlan_tx_fill_fn fill, void *context, unsigned max);
    void status(swlan_status *out);
    void telemetry(swlan_telemetry *out);

    void setMac(const uint8_t mac[6])
    {
        memcpy(permMac_, mac, 6);
        memcpy(mac_, mac, 6);
        memcpy(chipMac_, mac, 6);
    }

    void btState(uint32_t flags, bool power);
    void setPowerSave(uint32_t mode);
    void btLinks(unsigned links);
    void multicast(const uint8_t (*groups)[6], unsigned count, bool all);
    void hostIpv4(const uint32_t *ipsBe, unsigned count);
    void setHostIpv6(const uint8_t (*ips)[16], unsigned count);

    // AWDL & A3 radioLoop bridge (SwitchWLANAwdlBridge.cpp).
    void runOnRadioLoop(swlan_radio_work_fn fn, void *ctx);
    void registerAwdlHandlers(swlan_radio_work_fn workFn, swlan_radio_work_fn timerFn, void *ctx);
    void signalAwdlRadio();
    void armAwdlTimer(uint64_t deadlineNs);
    void cancelAwdlTimer();
    void scheduleA3Work();
    void armA3Timer(uint64_t deadlineNs);
    void cancelA3Timer();
    void a3ControlAsync(const void *request, size_t length, size_t replyCapacity, switch_a3_control_done_fn done,
                        void *ctx);
    int awdlQuery(const swlan_awdl_caps **caps);
    void awdlOpenAsync(swlan_awdl_open_done_fn done, void *ctx);
    void setAwdlActive(bool active);
    void awdlVarAsync(bool set, uint8_t ifidx, const char *name, const void *in, size_t inLength, size_t outLength,
                      swlan_awdl_var_done_fn done, void *ctx);
    int awdlTransmit(const uint8_t *eth, size_t length);
    int awdlRawTransmit(const uint8_t *frame, size_t length);
    int awdlDirectTransmit(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx);
    unsigned awdlDirectTransmitBatch(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx, unsigned max,
                                     int *lastError);
    int awdlTransportIdle();
    void awdlNotify(const swlan_awdl_event *event);

    int awdlD11n() const
    {
        return iotype_ == SWLAN_IOTYPE_D11N ? 1 : 0;
    }

    void awdlCallbacks(swlan_fw_event_fn events, void *eventsContext, swlan_eth_rx_fn rx, void *rxContext,
                       swlan_evt_fn loss, void *lossContext);

    template <typename F> void locked(F f)
    {
        gate_->runAction(
            [](OSObject *, void *argument, void *, void *, void *) -> IOReturn {
                (*static_cast<F *>(argument))();
                return kIOReturnSuccess;
            },
            &f);
    }

    void triggerDispatch()
    {
        if (signal_)
            signal_->trigger(kSigDispatch);
    }

    // Async firmware ioctl FIFO (radioLoop only).
    bool ioctlAsync(uint8_t ifidx, uint32_t cmd, const void *data, size_t length, size_t outLength,
                    IoctlDoneFn done = nullptr, void *ctx = nullptr);
    bool varAsync(uint8_t ifidx, uint32_t cmd, const char *name, const void *value, size_t length, size_t outLength,
                  IoctlDoneFn done = nullptr, void *ctx = nullptr);
    bool setVarAsync(const char *name, const void *value, size_t length, IoctlDoneFn done = nullptr,
                     void *ctx = nullptr);
    bool setVarU32Async(const char *name, uint32_t value, IoctlDoneFn done = nullptr, void *ctx = nullptr);
    bool getVarAsync(const char *name, size_t outLength, IoctlDoneFn done, void *ctx = nullptr);
    bool getVarWithAsync(const char *name, const void *param, size_t paramLength, size_t outLength, IoctlDoneFn done,
                         void *ctx = nullptr);
    bool getVarU32Async(const char *name, uint32_t param, size_t outLength, IoctlDoneFn done, void *ctx = nullptr);
    bool cmdIntAsync(uint32_t cmd, uint32_t value, IoctlDoneFn done = nullptr, void *ctx = nullptr);
    void pumpIoctl();
    void completeIoctlFromMsi();
    void failAllIoctls();

    // Event source callbacks.
    static void onSignal(void *context, uint32_t bits);
    static void msiFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void onStepTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onIoctlTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onLandingTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onWatchdogTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onStatsTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onScanTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onJoinTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onA3ExpiryTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onAwdlTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onCoalesceTimer(OSObject *owner, IOTimerEventSource *sender);
    static void onBootPublish(thread_call_param_t owner, thread_call_param_t);
    static void msiAckThunk(void *context);

    static void onEvent(void *context, const swlan::Event &event);
    static void onFrame(void *context, const uint8_t *frame, size_t length, uint8_t ifidx, uint8_t kind);
    static bool onFrameLoan(void *context, uint8_t *base, uint32_t offset, size_t length, size_t bufferSize,
                            uint32_t id, uint8_t ifidx, uint8_t kind, swlan::Msgbuf::RxReleaseFn release,
                            void *releaseContext);
    static void onRxFlush(void *context);

    // Boot / recovery / watchdog (SwitchWLAN.cpp).
    void dispatch();
    bool handleBootStep(swlan::StepStatus s, uint32_t waitMs, const char *stage);
    void startBringUp();
    void startRecover(bool afterSleep);
    void stepBoot();
    void bootFail(const char *stage);
    void bootAttachRingsAndMsi();
    void startRadioInit();
    void finishBootSuccess();
    void cancelAllTimersLocked();
    void detachEventSources();
    void releaseResources();
    void disableMsi();
    void attachInterrupt();
    void failChipLocked(bool gone);
    void serviceInterrupt(bool fromMsi);
    void exitCoalesceLocked(bool rearm);
    uint32_t watchdogIntervalMs(bool hadTraffic) const;
    void armWatchdog();
    void watchdog();
    void lost(const char *why);
    void escanResult(const swlan::Event &event);
    void keepBss(const swlan_bss &bss, uint64_t now);
    void setStateLocked(uint32_t state);

    void syncTxAccept()
    {
        __atomic_store_n(&txAcceptAtomic_,
                         (sleepPhase_ == SleepPhase::kAwake && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) &&
                          recovery_.canSubmit(up_, gone_, halted_) && status_.state == SWLAN_STA_UP)
                             ? 1u
                             : 0u,
                         __ATOMIC_RELEASE);
    }

    void publishRates(uint32_t txKbps, uint32_t rxKbps)
    {
        uint32_t tx = txKbps ? txKbps : (rxKbps ? rxKbps : linkBestKbps_);
        uint32_t rx = rxKbps ? rxKbps : (txKbps ? txKbps : linkBestKbps_);
        if (tx <= 24000u && rx >= 65000u && linkBestKbps_ > tx)
            tx = linkBestKbps_;
        const uint32_t maxTx = linkBestKbps_ > tx ? linkBestKbps_ : tx;
        const uint32_t maxRx = linkBestKbps_ > rx ? linkBestKbps_ : rx;
        switch_wlan_net_rates(static_cast<uint64_t>(tx) * 1000u, static_cast<uint64_t>(rx) * 1000u,
                              static_cast<uint64_t>(maxTx) * 1000u, static_cast<uint64_t>(maxRx) * 1000u);
    }

    void handleLinkEvent(const FwEvent &e);

    // Station FSM (SwitchWLANStationFsm.cpp).
    void enterStationPause(void (*cb)(SwitchWLAN *self, int err));
    void leaveStationPause();
    void resetStationPause();
    void startScanAsync(const uint8_t *ssid, size_t ssidLength, const uint16_t *channels, size_t channelCount,
                        uint32_t dwellMs, bool forJoin);
    void startScanAfterPause(int err);
    void abortScanAsync(bool timedOut);
    void finishScan();
    void startJoinAsync(const JoinParams &params);
    void joinBeginAttempt();
    void joinAfterLookupScan();
    void joinProceedAfterDisassoc();
    void joinAfterMac(bool ok);
    void joinSendSecIovars();
    void joinRetryMfpAsync();
    void joinSendJoinCmd();
    void joinStartFlowOpen();
    void joinHandleEvent(const FwEvent &e);
    void joinOnAssociated();
    void joinAfterBssRead(bool ok, const swlan_bss &joined);
    void joinAfterFlowOpen();
    void joinFinish(int result);
    void onFlowStateChanged();
    void startApplyMac(const uint8_t target[6], MacSource source, bool notify, void (*done)(SwitchWLAN *self, bool ok));
    void applyMacStepFlowDeleted();
    void applyMacAfterSetVar(bool ok);
    void applyMacAfterFlowReopen();
    void disassocAsync();
    void sendSecOpAsync(uint8_t op);
    void teardownLinkLocked(bool clearOffloads, bool sendDisassoc);
    void startLeaveAsync();
    void startPowerAsync(bool on);
    void clearSecuritySessionAsync();
    void clearPmksaAsync();
    void linkDown(const FwEvent &e);
    void applyJoinedBssStatus(const swlan_bss &bss, bool notifyLqm);
    void readJoinedBssAsync(IoctlDoneFn done);
    void startRoamReadBss();
    void onReadJoinedBssDone(bool ok, const uint8_t *reply, size_t len,
                             void (*cb)(SwitchWLAN *, bool, const swlan_bss &));

    // Offloads / Coex / Sleep / Stats (SwitchWLANOffloads.cpp).
    void multicastApplyAsync();
    void arpOffloadInitAsync();
    void arpOffloadApplyAsync();
    void arpOffloadClearAsync();
    void en0OffloadSendAsync(const switch_a3_en0_config &cfg, const char *op);
    void en0OffloadApplyAsync();
    void en0OffloadClearAsync();
    void pktFilterSetAwakeAsync(bool enable);
    void pktFilterInitAsync();
    void pktFilterSuspendAsync();
    void pktFilterResumeAsync();
    void keepAliveSetAsync(uint32_t periodMs);
    void bcnLiInitAsync();
    void setEventMaskAsync(bool awdl, IoctlDoneFn done = nullptr, void *ctx = nullptr);
    void setMpcAsync(bool enabled);
#if DEVELOPMENT || DEBUG
    void coexBringUpAsync();
#endif
    void coexConfigureAsync();
    void coexModeAsync();
    void coexProfileAsync(unsigned links, uint32_t freqMhz);
    void coexJoinedAsync();
    void coexApplyAsync();
    void logLinkAsync();
    void armStatsTimerLocked();
    void cancelStatsTimerLocked();
    void startStatsTick();
    void clearAwdlWake();
    void startSleepFsm(const swlan_keepalive_frame *kaFrames, unsigned kaFrameCount, const swlan_tcp_keepalive *tcpKa,
                       unsigned tcpKaCount, const uint8_t srcMac[6]);
    void cancelStationOpsForSleep();
    void wowPatternsClearAsync();
    void armWowStepTcpka();
    void armWowFinalize();
    void onWowD3Acked();
    void parkFinish(bool wow);
    void fallbackWowResume(const char *why);
    void startResumeFromWow();
    void stepResumeFromWowPcie();
    void resumeWowFinishIovars();
    void offloadsResumeFromWowAsync();
    void awdlEvent(const swlan::Event &event);
    void startAwdlProbeAsync();
    void stepAwdlProbe();

    IOWorkLoop *loop_ = nullptr;
    IOCommandGate *gate_ = nullptr;
    SwitchWorkSignal *signal_ = nullptr;
    IOInterruptEventSource *msi_ = nullptr;
    IOTimerEventSource *stepTimer_ = nullptr;
    IOTimerEventSource *ioctlTimer_ = nullptr;
    IOTimerEventSource *landingTimer_ = nullptr;
    IOTimerEventSource *coalesceTimer_ = nullptr;
    IOTimerEventSource *watchdogTimer_ = nullptr;
    IOTimerEventSource *statsTimer_ = nullptr;
    IOTimerEventSource *scanTimer_ = nullptr;
    IOTimerEventSource *joinTimer_ = nullptr;
    IOTimerEventSource *a3ExpiryTimer_ = nullptr;
    IOTimerEventSource *awdlTimer_ = nullptr;
    thread_call_t bootPublishCall_ = nullptr;
    uint32_t stopping_ = 0;
    uint32_t shutdownDone_ = 0;
    bool bootPublishPending_ = false;
    bool bootPublishAwdlReady_ = false;
    uint8_t bootPublishMac_[6] = {};
    uint64_t bootPublishMsis_ = 0;
    bool msiEnabled_ = false;
    bool msiCoalescing_ = false;
    uint64_t burstWindowNs_ = 0;
    uint32_t burstFrames_ = 0;

    swlan::TegraPcie pcie_;
    swlan::TegraPcie::Endpoint ep_ = {};
    swlan::TegraPcie::Endpoint bootEp_ = {};
    swlan::Chip chip_;
    swlan::Msgbuf mb_;
    swlan::SwitchRadioRecovery recovery_;

    IoctlSlot *ioctlQueue_ = nullptr;
    unsigned ioctlHead_ = 0, ioctlCount_ = 0;
    IoctlSlot activeIoctl_ = {};
    bool ioctlInFlight_ = false;
    bool ioctlRecheck_ = false;
    bool ioctlPumping_ = false;
    bool ioctlActiveWasCancel_ = false;

    BootPhase bootPhase_ = BootPhase::kIdle;
    bool bootIsRecovery_ = false;
    bool bootAfterSleep_ = false;
    uint32_t retryBackoffMs_ = swlan::core::kRetryFirstMs;
    bool bootStarted_ = false;
    bool bootReadyOnce_ = false;

    SleepPhase sleepPhase_ = SleepPhase::kAwake;
    unsigned sleepIoctlDepth_ = 0;
    bool sleepDone_ = true;
    bool sleptRecover_ = false;
    bool wowEnabled_ = true;
    uint32_t wowFlags_ = SWLAN_WOWL_DEFAULT_MASK;
    swlan_wow_pattern wowPatterns_[SWLAN_WOWL_PATTERN_MAX_COUNT] = {};
    unsigned wowPatternCount_ = 0;
    bool wowPatternsArmed_ = false;
    bool wowArmed_ = false;
    bool awdlWakeArmed_ = false;
    char wowSkipReason_[96] = {};
    WowFsm *wowFsm_ = nullptr;

    bool up_ = false, gone_ = false, halted_ = false, netStarted_ = false;
    uint32_t txAcceptAtomic_ = 0;
    uint32_t linkBestKbps_ = 0;
    uint8_t permMac_[6] = {}, mac_[6] = {}, chipMac_[6] = {};
    MacSource macSource_ = kMacHardware;
    uint64_t interrupts_ = 0;
    char why_[512] = {};
    const swlan_events *events_ = nullptr;

    // Station requests & state.
    bool scanRequested_ = false, joinRequested_ = false, leaveRequested_ = false, powerRequested_ = false;
    bool clearPmksaRequested_ = false, macRequested_ = false;
    bool leaveInProgress_ = false, powerInProgress_ = false, macOpStandalone_ = false;
    bool pendingPowerOn_ = true;
    uint8_t requestedMac_[6] = {};
    bool powerOn_ = true;
    uint8_t scanSsid_[32] = {};
    size_t scanSsidLength_ = 0;
    uint16_t scanChannels_[kMaxScanChannels] = {};
    size_t scanChannelCount_ = 0;
    uint32_t scanDwellMs_ = 0;
    uint8_t activeScanSsid_[32] = {};
    size_t activeScanSsidLen_ = 0;
    uint16_t activeScanChans_[kMaxScanChannels] = {};
    size_t activeScanChanCount_ = 0;
    uint32_t activeScanDwellMs_ = 0;
    JoinParams joinReq_ = {}, last_ = {};
    bool haveLast_ = false;
    JoinFsm *joinFsm_ = nullptr;
    MacOp macOp_ = {};

    unsigned a3PauseDepth_ = 0;
    bool a3PausePending_ = false;
    void (*a3PauseCb_)(SwitchWLAN *self, int err) = nullptr;

    swlan_status status_ = {};
    swlan_supplicant_info supInfo_ = {};
    bool scanning_ = false, scanDone_ = false, scanStationHeld_ = false, scanForJoin_ = false;
    uint32_t scanStatus_ = 0;
    uint16_t scanSync_ = 0x5357, abortedSync_ = 0;

    swlan_bss *bss_ = nullptr;
    swlan_bss *current_ = nullptr;
    uint64_t *bssSeenNs_ = nullptr;
    unsigned bssCount_ = 0;

    uint32_t rxToStack_ = 0, losses_ = 0, recoveries_ = 0;
    uint32_t rxGroup_ = 0, rxUnicast_ = 0;
    uint64_t rxBytes_ = 0, txBytes_ = 0;
    int iotype_ = SWLAN_IOTYPE_D11AC;
    swlan_peer peer_ = {};
    bool secured_ = false;

    // Coexistence & power save.
    uint32_t btFlags_ = 0;
    bool btPower_ = true, btChanged_ = false;
    bool powerSaveEnabled_ = true, pmChanged_ = false;
    unsigned btLinksAtomic_ = 0;
    uint32_t btChangedAtomic_ = 0;
    uint32_t pm_ = 0;
    bool sleepRetSet_ = false, sleepRetRefused_ = false;
    uint32_t btcIdleMode_ = SWLAN_BTC_HYBRID, btcMode_ = 0;
    bool btcModeRefused_ = false;
    uint8_t btcProfile_[50] = {};
    bool btcProfileHave_ = false, btcProfileRefused_ = false;
    int btcProfileFlags_ = -1;

    // Offloads.
    uint8_t mcast_[SWLAN_MCAST_MAX][6] = {};
    unsigned mcastCount_ = 0;
    bool mcastAll_ = false, mcastChanged_ = false;
    uint32_t arpIps_[SWLAN_ARP_HOSTIP_MAX] = {};
    unsigned arpIpCount_ = 0;
    bool arpChanged_ = false;
    bool arpoeEnabled_ = false;
    ArpApplyState arpApply_ = {};
    bool capEn0Offload_ = false;
    bool en0OffloadRefused_ = false;
    uint8_t hostIpv6_[SWLAN_ND_HOSTIP_MAX][16] = {};
    unsigned hostIpv6Count_ = 0;
    bool en0OffloadDirty_ = false;
    bool en0WowMode_ = false;
    bool pktFilterReady_ = false;
    bool keepAliveRefused_ = false;
    bool keepAliveActive_ = false;
    bool wowArpOlSlept_ = false;
    bool wowPktFilterSlept_ = false;
    bool wowBcnLiSlept_ = false;
    bool wowPmSlept_ = false;
    bool wowKeepAliveSlept_ = false;
    bool srBootOk_ = false;
    bool srRefused_ = false;
    uint8_t wowKeepAliveMask_ = 0;
    WowTcpkaSession wowTcpka_[SWLAN_TCPKA_MAX_SESSIONS] = {};
    unsigned wowTcpkaCount_ = 0;
#if DEVELOPMENT || DEBUG
    uint32_t wowPmDurBefore_ = 0;
    bool wowPmDurValid_ = false;
    int wowSrState_ = -1;
#endif

    // Stats & Telemetry cache.
    TelemetryCache telemetry_ = {};
    bool staRefused_ = false;
    bool pmDurRefused_ = false;
    bool statsInFlight_ = false;
    bool statsTimerArmed_ = false;
    uint32_t ratesFrames_ = 0;
    uint32_t watchdogFrames_ = 0;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    struct Counts {
        uint32_t rx, tx, done, refused, failed, rxGroup, rxUnicast;
        uint64_t msis, rxBytes, txBytes;
        swlan_net_counters net;
        swlan::DataCounters data;
    } lastCounts_ = {};

    uint64_t statsSinceNs_ = 0;
    uint32_t pmDurLast_ = 0;
    bool pmDurHave_ = false, btcStatusRefused_ = false;
    uint32_t ampdu_[4] = {};
    bool ampduHave_ = false, ampduRefused_ = false;
    swlan_sta staLast_ = {};
#endif

    // AWDL bridge.
    bool capAwdl_ = false, capRead_ = false, awdlOpen_ = false, awdlActive_ = false;
    bool awdlMpcChanged_ = false, awdlEventMaskChanged_ = false;
    int awdlIfidx_ = -1, awdlBssidx_ = -1;
    bool awdlStrayFrameSaid_ = false;
    uint32_t awdlRxDropped_ = 0, awdlEventsIn_ = 0;
    swlan_fw_event_fn awdlEventFn_ = nullptr;
    void *awdlEventCtx_ = nullptr;
    swlan_eth_rx_fn awdlRxFn_ = nullptr;
    void *awdlRxCtx_ = nullptr;
    swlan_evt_fn awdlLossFn_ = nullptr;
    void *awdlLossCtx_ = nullptr;
    swlan_radio_work_fn awdlWorkFn_ = nullptr;
    swlan_radio_work_fn awdlTimerFn_ = nullptr;
    void *awdlHandlerCtx_ = nullptr;
    unsigned awdlProbeIdx_ = 0;
    bool awdlProbeStarted_ = false;
    bool awdlProbeControlsValid_ = true;
    bool radioInitBasicOk_ = true;
    uint8_t radioTuneMask_ = 0;
    uint8_t *nvramBuf_ = nullptr;
    size_t nvramLen_ = 0;
};

static_assert(sizeof(SwitchWLAN) <= 12288, "SwitchWLAN fits well under kalloc_type 16 KiB cap");

extern SwitchWLAN *gSwitchWlanDriver;
extern uint32_t gSwitchWlanInfraFreq;
extern uint8_t gSwitchWlanAwdlActive;
extern bcm_awdl_probe gSwitchWlanAwdlProbe;

#endif
