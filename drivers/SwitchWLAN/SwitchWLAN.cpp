// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWLANCore.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <sys/errno.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../../kits/SwitchMath/SwitchMath.h"
#include "SwitchWLANNet.h"
#include "firmware/a3/wire.h"

using namespace swlan::core;

OSDefineMetaClassAndStructors(SwitchWLAN, IOService);

SwitchWLAN *gSwitchWlanDriver;
uint32_t gSwitchWlanInfraFreq;
uint8_t gSwitchWlanAwdlActive;
bcm_awdl_probe gSwitchWlanAwdlProbe;

extern "C" __attribute__((weak)) void switch_wlan_awdl_set_wake(bool, uint8_t, uint8_t)
{}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
// NOLINTNEXTLINE(misc-const-correctness,readability-non-const-parameter): strong definition writes buf
extern "C" __attribute__((weak)) int switch_wlan_awdl_stat(char *buf, size_t size)
{
    (void)buf;
    (void)size;
    return 0;
}
#endif

// NOLINTNEXTLINE(misc-const-correctness): strong definition in SwitchBluetooth.cpp fills state
extern "C" __attribute__((weak)) bool switch_bluetooth_coex(struct switch_coex_bt *state, char *links, size_t size)
{
    (void)state;
    if (size)
        links[0] = 0;
    return false;
}

extern "C" __attribute__((weak)) void switch_bluetooth_awdl_changed(void)
{}

namespace swlan::core {

uint64_t scanNowNs()
{
#ifdef SWITCH_IPSW_KIND_24B119
    return switch_abs_to_ns(mach_continuous_time());
#else
    return swlan::nowNs();
#endif
}

void printable(const uint8_t *in, size_t length, char *out)
{
    size_t i = 0;
    for (; i < length && i < 32; ++i)
        out[i] = (in[i] >= 0x20 && in[i] < 0x7F) ? static_cast<char>(in[i]) : '?';
    out[i] = 0;
}

uint32_t channelToMhz(uint32_t channel)
{
    if (channel == 14)
        return 2484;
    return channel <= 14 ? 2407 + 5 * channel : 5000 + 5 * channel;
}

uint8_t mhzToChannel(uint32_t mhz)
{
    if (mhz == 2484)
        return 14;
    if (mhz >= 2412 && mhz <= 2472 && !((mhz - 2407) % 5))
        return static_cast<uint8_t>((mhz - 2407) / 5);
    if (mhz >= 5180 && mhz <= 5885 && !((mhz - 5000) % 5))
        return static_cast<uint8_t>((mhz - 5000) / 5);
    return 0;
}

int8_t clampDbm(int32_t dbm)
{
    return static_cast<int8_t>(switch_clamp_i64(dbm, -128, 0));
}

const char *linkDownCause(uint32_t type)
{
    switch (type) {
    case E_DEAUTH_IND:
        return "deauthenticated by the access point";
    case E_DISASSOC_IND:
        return "disassociated by the access point";
    case E_DEAUTH:
        return "deauthentication sent";
    case E_DISASSOC:
        return "disassociation sent";
    default:
        return "link down";
    }
}

bool parseBss(const uint8_t *b, size_t room, swlan_bss &s, int iotype)
{
    if (room < 124)
        return false;
    const uint32_t length = swlan::le32(b + 4);
    if (length < 124 || length > room)
        return false;
    memset(&s, 0, sizeof(s));
    memcpy(s.bssid, b + 8, 6);
    s.beacon_int = swlan::le16(b + 14);
    s.caps = swlan::le16(b + 16);
    s.ssid_len = b[18] > 32 ? 32 : b[18];
    memcpy(s.ssid, b + 19, s.ssid_len);
    const uint32_t channel = b[88] ? b[88] : (swlan::le16(b + 72) & 0xFF);
    s.freq_mhz = channelToMhz(channel);
    swlan_chanspec cs;
    if (swlan_chanspec_decode(swlan::le16(b + 72), iotype, &cs)) {
        s.bw_mhz = cs.bw_mhz;
        s.center = cs.center;
    }
    const int16_t rssi = static_cast<int16_t>(swlan::le16(b + 78));
    s.signal_dbm = clampDbm(rssi);
    const uint32_t ieOffset = swlan::le16(b + 116);
    const uint32_t ieLength = swlan::le32(b + 120);
    if (ieOffset + ieLength <= length)
        s.ie_len = swlan::sec::copyCompleteIes(s.ie, sizeof(s.ie), b + ieOffset, ieLength);
    return true;
}

bool isAwdlEvent(uint32_t type)
{
    return (type >= 96 && type <= 98) || (type >= 111 && type <= 120) || type == BCM_E_ACTION_FRAME_COMPLETE ||
           type == BCM_E_ACTION_FRAME_OFF_CHAN_COMPLETE;
}

}  // namespace swlan::core

namespace {

struct TimerSpec {
    IOTimerEventSource *SwitchWLAN::*slot;
    IOTimerEventSource::Action action;
};

constexpr TimerSpec kTimers[] = {
    {&SwitchWLAN::stepTimer_, &SwitchWLAN::onStepTimer},
    {&SwitchWLAN::ioctlTimer_, &SwitchWLAN::onIoctlTimer},
    {&SwitchWLAN::landingTimer_, &SwitchWLAN::onLandingTimer},
    {&SwitchWLAN::coalesceTimer_, &SwitchWLAN::onCoalesceTimer},
    {&SwitchWLAN::watchdogTimer_, &SwitchWLAN::onWatchdogTimer},
    {&SwitchWLAN::statsTimer_, &SwitchWLAN::onStatsTimer},
    {&SwitchWLAN::scanTimer_, &SwitchWLAN::onScanTimer},
    {&SwitchWLAN::joinTimer_, &SwitchWLAN::onJoinTimer},
    {&SwitchWLAN::a3ExpiryTimer_, &SwitchWLAN::onA3ExpiryTimer},
    {&SwitchWLAN::awdlTimer_, &SwitchWLAN::onAwdlTimer},
};

template <typename T> void freeBuf(T *&p, size_t bytes)
{
    if (p) {
        IOFree(p, bytes);
        p = nullptr;
    }
}

}  // namespace

bool SwitchWLAN::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    __atomic_store_n(&stopping_, 0u, __ATOMIC_RELEASE);
    bss_ = static_cast<swlan_bss *>(IOMallocZero(kBssMax * sizeof(swlan_bss)));
    current_ = static_cast<swlan_bss *>(IOMallocZero(sizeof(swlan_bss)));
    bssSeenNs_ = static_cast<uint64_t *>(IOMallocZero(kBssMax * sizeof(uint64_t)));
    ioctlQueue_ = static_cast<IoctlSlot *>(IOMallocZero(kIoctlQueueCap * sizeof(IoctlSlot)));
    joinFsm_ = static_cast<JoinFsm *>(IOMallocZero(sizeof(JoinFsm)));
    wowFsm_ = static_cast<WowFsm *>(IOMallocZero(sizeof(WowFsm)));
    nvramBuf_ = static_cast<uint8_t *>(IOMallocZero(4096));
    if (!bss_ || !current_ || !bssSeenNs_ || !ioctlQueue_ || !joinFsm_ || !wowFsm_ || !nvramBuf_) {
        IOLog("SwitchWLAN: no memory for driver state\n");
        releaseResources();
        return false;
    }
    bootPublishCall_ = thread_call_allocate_with_options(&SwitchWLAN::onBootPublish, this, THREAD_CALL_PRIORITY_KERNEL,
                                                         THREAD_CALL_OPTIONS_ONCE);
    loop_ = IOWorkLoop::workLoop();
    gate_ = loop_ ? IOCommandGate::commandGate(this) : nullptr;
    signal_ = loop_ ? SwitchWorkSignal::withHandler(this, &SwitchWLAN::onSignal, this) : nullptr;
    bool ok = bootPublishCall_ && gate_ && signal_ && loop_->addEventSource(gate_) == kIOReturnSuccess &&
              loop_->addEventSource(signal_) == kIOReturnSuccess;
    for (const TimerSpec &t : kTimers) {
        IOTimerEventSource *es = loop_ ? IOTimerEventSource::timerEventSource(this, t.action) : nullptr;
        this->*t.slot = es;
        ok = ok && es && loop_->addEventSource(es) == kIOReturnSuccess;
    }
    if (!ok) {
        IOLog("SwitchWLAN: work loop setup failed\n");
        detachEventSources();
        releaseResources();
        return false;
    }
    status_.state = SWLAN_STA_OFF;
    status_.power = 1;
    memcpy(status_.mac, mac_, 6);
    memcpy(status_.perm_mac, permMac_, 6);
    bootPhase_ = BootPhase::kPcie;
    signal_->trigger(kSigDispatch);
    return true;
}

void SwitchWLAN::cancelAllTimersLocked()
{
    statsTimerArmed_ = false;
    for (const TimerSpec &t : kTimers) {
        if (IOTimerEventSource *es = this->*t.slot)
            es->cancelTimeout();
    }
}

void SwitchWLAN::detachEventSources()
{
    if (!loop_)
        return;
    const auto detach = [&](IOEventSource *es) {
        if (es && es->getWorkLoop() == loop_)
            loop_->removeEventSource(es);
    };
    detach(msi_);
    detach(signal_);
    for (const TimerSpec &t : kTimers)
        detach(this->*t.slot);
    detach(gate_);
}

void SwitchWLAN::releaseResources()
{
    if (bootPublishCall_) {
        thread_call_cancel_wait(bootPublishCall_);
        thread_call_free(bootPublishCall_);
        bootPublishCall_ = nullptr;
    }
    OSSafeReleaseNULL(msi_);
    OSSafeReleaseNULL(signal_);
    for (const TimerSpec &t : kTimers)
        OSSafeReleaseNULL(this->*t.slot);
    OSSafeReleaseNULL(gate_);
    OSSafeReleaseNULL(loop_);
    mb_.detach();
    chip_.cancelBoot();
    if (activeIoctl_.heapReq) {
        IOFreeData(activeIoctl_.heapReq, activeIoctl_.reqLen);
        activeIoctl_.heapReq = nullptr;
    }
    if (ioctlQueue_) {
        for (unsigned i = 0; i < kIoctlQueueCap; ++i) {
            if (ioctlQueue_[i].heapReq) {
                IOFreeData(ioctlQueue_[i].heapReq, ioctlQueue_[i].reqLen);
                ioctlQueue_[i].heapReq = nullptr;
            }
        }
        freeBuf(ioctlQueue_, kIoctlQueueCap * sizeof(IoctlSlot));
    }
    ioctlHead_ = 0;
    ioctlCount_ = 0;
    ioctlInFlight_ = false;
    freeBuf(bss_, kBssMax * sizeof(swlan_bss));
    freeBuf(current_, sizeof(swlan_bss));
    freeBuf(bssSeenNs_, kBssMax * sizeof(uint64_t));
    freeBuf(joinFsm_, sizeof(JoinFsm));
    freeBuf(wowFsm_, sizeof(WowFsm));
    freeBuf(nvramBuf_, 4096);
}

void SwitchWLAN::stop(IOService *provider)
{
    __atomic_store_n(&stopping_, 1u, __ATOMIC_RELEASE);
    SwitchWLAN *expected = this;
    __atomic_compare_exchange_n(&gSwitchWlanDriver, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (loop_ && gate_ && gate_->getWorkLoop() == loop_) {
        locked([&] {
            bootPublishPending_ = false;
            up_ = false;
            bootPhase_ = BootPhase::kIdle;
            syncTxAccept();
            disableMsi();
            cancelAllTimersLocked();
            failAllIoctls();
            sleepDone_ = true;
            gate_->commandWakeup(&sleepDone_);
        });
    } else {
        disableMsi();
        cancelAllTimersLocked();
    }
    // Wait outside locked() so an in-flight onBootPublish() calling switch_wlan_set_events() cannot deadlock.
    if (bootPublishCall_)
        thread_call_cancel_wait(bootPublishCall_);
    detachEventSources();
    IOService::stop(provider);
}

void SwitchWLAN::free()
{
    __atomic_store_n(&stopping_, 1u, __ATOMIC_RELEASE);
    SwitchWLAN *expected = this;
    __atomic_compare_exchange_n(&gSwitchWlanDriver, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    detachEventSources();
    releaseResources();
    IOService::free();
}

void SwitchWLAN::onBootPublish(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchWLAN *>(owner);
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    uint8_t mac[6] = {};
    IOWorkLoop *loop = nullptr;
    uint64_t msis = 0;
    bool awdlReady = false;
    bool run = false;
    self->locked([&] {
        if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) || !self->bootPublishPending_)
            return;
        self->bootPublishPending_ = false;
        memcpy(mac, self->bootPublishMac_, sizeof(mac));
        loop = self->loop_;
        msis = self->bootPublishMsis_;
        awdlReady = self->bootPublishAwdlReady_;
        run = loop != nullptr;
    });
    if (!run || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    switch_wlan_net_start(self, loop, mac);
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    if (awdlReady)
        switch_wlan_awdl_capable();
    IOLog("SwitchWLAN: en0 ready, %u MSIs so far\n", static_cast<unsigned>(msis));
}

void SwitchWLAN::setStateLocked(uint32_t state)
{
    status_.state = state;
    if (state < SWLAN_STA_ASSOC) {
        status_.phy_mode = 0;
        linkBestKbps_ = 0;
    }
    syncTxAccept();
}

void SwitchWLAN::onSignal(void *context, uint32_t bits)
{
    auto *self = static_cast<SwitchWLAN *>(context);
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    if (bits & kSigDispatch)
        self->dispatch();
    if (self->sleepPhase_ != SleepPhase::kAwake)
        return;
    if (bits & kSigA3Work)
        switch_wlan_a3_radio_work();
    if ((bits & kSigAwdlWork) && self->awdlWorkFn_)
        self->awdlWorkFn_(self->awdlHandlerCtx_);
}

bool SwitchWLAN::ioctlAsync(uint8_t ifidx, uint32_t cmd, const void *data, size_t length, size_t outLength,
                            IoctlDoneFn done, void *ctx)
{
    const bool sleepAllowed =
        sleepPhase_ == SleepPhase::kAwake ||
        (sleepIoctlDepth_ > 0u && (sleepPhase_ == SleepPhase::kArmWow || sleepPhase_ == SleepPhase::kArmWowD3 ||
                                   sleepPhase_ == SleepPhase::kResumeIovars));
    if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) || !sleepAllowed || !recovery_.canSubmit(up_, gone_, halted_) ||
        ioctlCount_ >= kIoctlQueueCap || length > 1518) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
            snprintf(why_, sizeof(why_), "driver stopping");
        } else if (!sleepAllowed) {
            snprintf(why_, sizeof(why_), "chip sleeping");
        } else if (!recovery_.canSubmit(up_, gone_, halted_)) {
            const char *state = halted_ ? "firmware halted" : recovery_.requested() ? "recovery pending" : "not up";
            if (gone_)
                state = "gone from the bus";
            snprintf(why_, sizeof(why_), "chip %s", state);
        } else {
            snprintf(why_, sizeof(why_), "ioctl queue full (%u) or oversize (%zu)", ioctlCount_, length);
        }
        if (done) {
            const uint64_t now = swlan::nowNs();
            done(this, false, 0, nullptr, 0, now, now, ctx);
        }
        return false;
    }
    IoctlSlot &slot = ioctlQueue_[(ioctlHead_ + ioctlCount_) % kIoctlQueueCap];
    slot = {};
    slot.cmd = cmd;
    slot.ifidx = ifidx;
    slot.reqLen = length;
    slot.outLen = outLength;
    slot.done = done;
    slot.ctx = ctx;
    if (length) {
        if (length <= kIoctlInlineMax) {
            memcpy(slot.inlineReq, data, length);
        } else {
            slot.heapReq = static_cast<uint8_t *>(IOMallocData(length));
            if (!slot.heapReq) {
                snprintf(why_, sizeof(why_), "no memory for %zu-byte ioctl", length);
                if (done) {
                    const uint64_t now = swlan::nowNs();
                    done(this, false, 0, nullptr, 0, now, now, ctx);
                }
                return false;
            }
            memcpy(slot.heapReq, data, length);
        }
    }
    ++ioctlCount_;
    if (!ioctlInFlight_ && !ioctlPumping_)
        pumpIoctl();
    return true;
}

bool SwitchWLAN::varAsync(uint8_t ifidx, uint32_t cmd, const char *name, const void *value, size_t length,
                          size_t outLength, IoctlDoneFn done, void *ctx)
{
    uint8_t request[1518];
    const size_t nameLength = strlen(name) + 1;
    if (nameLength + length > sizeof(request)) {
        if (done) {
            const uint64_t now = swlan::nowNs();
            done(this, false, 0, nullptr, 0, now, now, ctx);
        }
        return false;
    }
    memcpy(request, name, nameLength);
    if (length && value)
        memcpy(request + nameLength, value, length);
    return ioctlAsync(ifidx, cmd, request, nameLength + length, outLength, done, ctx);
}

bool SwitchWLAN::setVarAsync(const char *name, const void *value, size_t length, IoctlDoneFn done, void *ctx)
{
    return varAsync(0, WLC_SET_VAR, name, value, length, 0, done, ctx);
}

bool SwitchWLAN::setVarU32Async(const char *name, uint32_t value, IoctlDoneFn done, void *ctx)
{
    uint8_t le[4];
    swlan::put32(le, value);
    return varAsync(0, WLC_SET_VAR, name, le, sizeof(le), 0, done, ctx);
}

bool SwitchWLAN::getVarAsync(const char *name, size_t outLength, IoctlDoneFn done, void *ctx)
{
    return ioctlAsync(0, WLC_GET_VAR, name, strlen(name) + 1, outLength, done, ctx);
}

bool SwitchWLAN::getVarWithAsync(const char *name, const void *param, size_t paramLength, size_t outLength,
                                 IoctlDoneFn done, void *ctx)
{
    return varAsync(0, WLC_GET_VAR, name, param, paramLength, outLength, done, ctx);
}

bool SwitchWLAN::getVarU32Async(const char *name, uint32_t param, size_t outLength, IoctlDoneFn done, void *ctx)
{
    uint8_t le[4];
    swlan::put32(le, param);
    return varAsync(0, WLC_GET_VAR, name, le, sizeof(le), outLength, done, ctx);
}

bool SwitchWLAN::cmdIntAsync(uint32_t cmd, uint32_t value, IoctlDoneFn done, void *ctx)
{
    uint8_t le[4];
    swlan::put32(le, value);
    return ioctlAsync(0, cmd, le, sizeof(le), 0, done, ctx);
}

void SwitchWLAN::pumpIoctl()
{
    if (ioctlPumping_)
        return;
    ioctlPumping_ = true;
    while (!ioctlInFlight_ && ioctlCount_) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) || sleepPhase_ == SleepPhase::kParked ||
            sleepPhase_ == SleepPhase::kResumePcie || !recovery_.canSubmit(up_, gone_, halted_)) {
            ioctlPumping_ = false;
            failAllIoctls();
            return;
        }
        activeIoctl_ = ioctlQueue_[ioctlHead_];
        ioctlQueue_[ioctlHead_] = {};
        ioctlHead_ = (ioctlHead_ + 1) % kIoctlQueueCap;
        --ioctlCount_;
        const uint8_t *req = activeIoctl_.heapReq ? activeIoctl_.heapReq : activeIoctl_.inlineReq;
        exitCoalesceLocked(true);
        activeIoctl_.submittedNs = swlan::nowNs();
        const bool ok = mb_.ioctlSubmit(activeIoctl_.cmd, activeIoctl_.ifidx, activeIoctl_.reqLen ? req : nullptr,
                                        activeIoctl_.reqLen, activeIoctl_.outLen, why_, sizeof(why_));
        if (activeIoctl_.heapReq) {
            IOFreeData(activeIoctl_.heapReq, activeIoctl_.reqLen);
            activeIoctl_.heapReq = nullptr;
        }
        if (!ok) {
            IoctlDoneFn cb = activeIoctl_.done;
            void *cbCtx = activeIoctl_.ctx;
            const uint64_t before = activeIoctl_.submittedNs;
            activeIoctl_ = {};
            if (cb)
                cb(this, false, 0, nullptr, 0, before, swlan::nowNs(), cbCtx);
            continue;
        }
        ioctlInFlight_ = true;
        ioctlRecheck_ = false;
        ioctlTimer_->setTimeoutMS(kIoctlTimeoutMs);
    }
    ioctlPumping_ = false;
}

void SwitchWLAN::completeIoctlFromMsi()
{
    if (!ioctlInFlight_ || !mb_.replyReady())
        return;
    ioctlTimer_->cancelTimeout();
    ioctlInFlight_ = false;
    ioctlRecheck_ = false;
    const IoctlSlot completed = activeIoctl_;
    activeIoctl_ = {};
    const uint64_t afterNs = swlan::nowNs();
    const int16_t fwStatus = mb_.replyStatus();
    const size_t rawLen = mb_.replyLength();
    const size_t replyLen = rawLen < completed.outLen ? rawLen : completed.outLen;
    const uint8_t *replyData = replyLen ? mb_.replyData() : nullptr;
    mb_.consumeReply();
    const bool ok = fwStatus == 0;
    if (!ok)
        snprintf(why_, sizeof(why_), "ioctl %u: firmware error %d", completed.cmd, fwStatus);
    ioctlPumping_ = true;
    if (completed.done)
        completed.done(this, ok, fwStatus, ok ? replyData : nullptr, ok ? replyLen : 0, completed.submittedNs, afterNs,
                       completed.ctx);
    ioctlPumping_ = false;
    pumpIoctl();
}

void SwitchWLAN::failAllIoctls()
{
    ioctlTimer_->cancelTimeout();
    const bool wasPumping = ioctlPumping_;
    ioctlPumping_ = true;
    if (ioctlInFlight_) {
        ioctlInFlight_ = false;
        ioctlRecheck_ = false;
        const IoctlSlot aborted = activeIoctl_;
        activeIoctl_ = {};
        if (aborted.done)
            aborted.done(this, false, 0, nullptr, 0, aborted.submittedNs, swlan::nowNs(), aborted.ctx);
    }
    while (ioctlCount_) {
        IoctlSlot slot = ioctlQueue_[ioctlHead_];
        ioctlQueue_[ioctlHead_] = {};
        ioctlHead_ = (ioctlHead_ + 1) % kIoctlQueueCap;
        --ioctlCount_;
        if (slot.heapReq) {
            IOFreeData(slot.heapReq, slot.reqLen);
            slot.heapReq = nullptr;
        }
        if (slot.done) {
            const uint64_t now = swlan::nowNs();
            slot.done(this, false, 0, nullptr, 0, now, now, slot.ctx);
        }
    }
    ioctlPumping_ = wasPumping;
}

void SwitchWLAN::onIoctlTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || !self->ioctlInFlight_ || self->sleepPhase_ == SleepPhase::kParked ||
        __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    if (self->mb_.replyReady()) {
        self->completeIoctlFromMsi();
        return;
    }
    uint32_t mailboxInt = 0, mailboxMask = 0;
    const bool mailboxAvailable = self->recovery_.canService(self->up_, self->gone_, self->halted_);
    if (mailboxAvailable && (self->mb_.chipSignalling(&mailboxInt, &mailboxMask) || self->pcie_.msiPending())) {
        if (!self->ioctlRecheck_) {
            self->ioctlRecheck_ = true;
            self->ioctlTimer_->setTimeoutMS(kRecheckMs);
            return;
        }
        char gic[160];
        char state[200];
        switch_interrupt_describe(kMsiIntid, gic, sizeof(gic));
        self->pcie_.describe(state, sizeof(state));
        panic("SwitchWLAN: chip interrupt not delivered: mailbox int %08x mask %08x, %u MSIs so far; %s; GIC %s",
              mailboxInt, mailboxMask, static_cast<unsigned>(self->interrupts_), state, gic);
    }
    char console[200];
    char mailbox[96];
    if (mailboxAvailable) {
        snprintf(mailbox, sizeof mailbox, "int %08x mask %08x", mailboxInt, mailboxMask);
        self->chip_.consoleTail(console, sizeof(console));
    } else {
        snprintf(mailbox, sizeof mailbox, "unavailable (chip %s)",
                 self->gone_     ? "gone"
                 : self->halted_ ? "halted"
                                 : "not up");
        snprintf(console, sizeof console, "unavailable");
    }
    snprintf(self->why_, sizeof(self->why_), "no answer to ioctl %u after %llu ms (mailbox %s, %u MSIs); console: %s",
             self->activeIoctl_.cmd,
             static_cast<unsigned long long>((swlan::nowNs() - self->activeIoctl_.submittedNs) / 1000000), mailbox,
             static_cast<unsigned>(self->interrupts_), console);
    self->recovery_.request();
    self->failAllIoctls();
    self->triggerDispatch();
}

void SwitchWLAN::msiAckThunk(void *context)
{
    static_cast<SwitchWLAN *>(context)->pcie_.msiTake();
}

void SwitchWLAN::exitCoalesceLocked(bool rearm)
{
    const bool was = msiCoalescing_;
    msiCoalescing_ = false;
    burstFrames_ = 0;
    burstWindowNs_ = 0;
    if (coalesceTimer_)
        coalesceTimer_->cancelTimeout();
    if (was && rearm && recovery_.canService(up_, gone_, halted_))
        mb_.rearmInterrupts();
}

void SwitchWLAN::failChipLocked(bool gone)
{
    if (gone)
        gone_ = true;
    else
        halted_ = true;
    syncTxAccept();
    failAllIoctls();
    triggerDispatch();
}

void SwitchWLAN::serviceInterrupt(bool fromMsi)
{
    if (fromMsi) {
        ++interrupts_;
        if (sleepPhase_ == SleepPhase::kParked || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
            !recovery_.canService(up_, gone_, halted_)) {
            if (sleepPhase_ != SleepPhase::kParked)
                pcie_.msiTake();
            return;
        }
    } else if (!msiCoalescing_ || sleepPhase_ == SleepPhase::kParked || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
               !recovery_.canService(up_, gone_, halted_)) {
        msiCoalescing_ = false;
        return;
    }
    if (msiCoalescing_) {
        coalesceTimer_->cancelTimeout();
        msiCoalescing_ = false;
    }
    const swlan::Msgbuf::Flow prevFlow = mb_.flow();
    const swlan::Msgbuf::DsState prevDs = mb_.dsState();
    bool halted = false;
    const uint32_t status = mb_.service(&halted, false, fromMsi ? &SwitchWLAN::msiAckThunk : nullptr, this);
    if (mb_.landingPending())
        landingTimer_->setTimeoutUS(50);
    switch_wlan_a3_radio_dma_ready();
    if (status == 0xFFFFFFFF) {
        failChipLocked(true);
    } else if (halted) {
        failChipLocked(false);
    } else {
        if (mb_.replyReady()) {
            completeIoctlFromMsi();
            if (sleepPhase_ == SleepPhase::kParked)
                return;
        }
        if (mb_.flow() != prevFlow)
            onFlowStateChanged();
        if (prevDs != swlan::Msgbuf::DS_D3_ACKED && mb_.dsState() == swlan::Msgbuf::DS_D3_ACKED) {
            onWowD3Acked();
            if (sleepPhase_ == SleepPhase::kParked)
                return;
        }
    }
    if (const swlan_events *events = events_) {
        if (mb_.txResume() && events->tx_ready)
            events->tx_ready();
    }
    if (status != 0xFFFFFFFF && !halted && mb_.awdlTxResume())
        switch_wlan_a3_radio_tx_wake();
    if (status == 0xFFFFFFFF || halted || mb_.dsState() == swlan::Msgbuf::DS_D3_ACKED)
        return;

    const uint64_t now = swlan::nowNs();
    const uint32_t drained = mb_.lastDrainFrames();
    if (!fromMsi && drained < 3u) {
        burstWindowNs_ = now;
        burstFrames_ = drained;
    } else if (!burstWindowNs_ || now - burstWindowNs_ >= 1000000ULL) {
        burstWindowNs_ = now;
        burstFrames_ = drained;
    } else {
        burstFrames_ += drained;
    }
    uint32_t holdoffUs = 0;
    if (recovery_.canService(up_, gone_, halted_) && !mb_.ioctlPending() && !mb_.landingPending() &&
        mb_.dsState() == swlan::Msgbuf::DS_AWAKE) {
        if (drained >= 12u || burstFrames_ >= 12u)
            holdoffUs = 750u;
        else if (drained >= 3u || burstFrames_ >= 4u)
            holdoffUs = 400u;
    }
    if (holdoffUs) {
        msiCoalescing_ = true;
        coalesceTimer_->setTimeoutUS(holdoffUs);
    } else {
        mb_.rearmInterrupts();
    }
}

void SwitchWLAN::msiFired(OSObject *owner, IOInterruptEventSource *, int)
{
    if (auto *self = OSDynamicCast(SwitchWLAN, owner))
        self->serviceInterrupt(true);
}

void SwitchWLAN::onCoalesceTimer(OSObject *owner, IOTimerEventSource *)
{
    if (auto *self = OSDynamicCast(SwitchWLAN, owner))
        self->serviceInterrupt(false);
}

void SwitchWLAN::onLandingTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || self->sleepPhase_ == SleepPhase::kParked || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) ||
        !self->recovery_.canService(self->up_, self->gone_, self->halted_))
        return;
    const swlan::Msgbuf::Flow prevFlow = self->mb_.flow();
    self->mb_.drainPending();
    if (self->mb_.busLost()) {
        self->failChipLocked(true);
        return;
    }
    if (self->mb_.landingPending())
        self->landingTimer_->setTimeoutUS(50);
    switch_wlan_a3_radio_dma_ready();
    if (self->mb_.replyReady()) {
        self->completeIoctlFromMsi();
        if (self->sleepPhase_ == SleepPhase::kParked)
            return;
    }
    if (self->mb_.flow() != prevFlow)
        self->onFlowStateChanged();
    if (const swlan_events *events = self->events_) {
        if (self->mb_.txResume() && events->tx_ready)
            events->tx_ready();
    }
    if (self->mb_.awdlTxResume())
        switch_wlan_a3_radio_tx_wake();
}

void SwitchWLAN::disableMsi()
{
    exitCoalesceLocked(false);
    if (msi_ && msiEnabled_) {
        msi_->disable();
        msiEnabled_ = false;
    }
}

void SwitchWLAN::attachInterrupt()
{
    if (msi_) {
        if (!msiEnabled_) {
            msi_->enable();
            msiEnabled_ = true;
        }
        return;
    }
    IOService *nub = switch_interrupt_nub(kMsiIntid, false);
    msi_ = nub ? IOInterruptEventSource::interruptEventSource(this, &SwitchWLAN::msiFired, nub, 0) : nullptr;
    if (!msi_ || loop_->addEventSource(msi_) != kIOReturnSuccess) {
        char gic[160];
        switch_interrupt_describe(kMsiIntid, gic, sizeof(gic));
        panic("SwitchWLAN: cannot attach the PCIe MSI interrupt (INTID %u, nub %p): %s", kMsiIntid, nub, gic);
    }
    msi_->enable();
    msiEnabled_ = true;
}

void SwitchWLAN::onEvent(void *context, const swlan::Event &event)
{
    auto *self = static_cast<SwitchWLAN *>(context);
    const bool otherIf =
        event.type == E_IF && ((event.ifidx != 0u) || (event.bsscfgidx != 0u) ||
                               (event.length >= 5 && ((event.data[0] != 0u) || (event.data[3] != 0u))));
    bool awdlFrame = false;
    if (event.type == E_ACTION_FRAME_RX && self->awdlOpen_) {
        const bool onAwdl = ((event.ifidx != 0u) && event.ifidx == self->awdlIfidx_) ||
                            ((event.bsscfgidx != 0u) && event.bsscfgidx == self->awdlBssidx_);
        bcm_rx_frame meta;
        const uint8_t *body = nullptr;
        size_t n = 0;
        const bool isAwdl = bcm_awdl_rx_af(event.data, event.length, &meta, &body, &n) == 0;
        awdlFrame = onAwdl || isAwdl;
        if (isAwdl && !onAwdl && !self->awdlStrayFrameSaid_) {
            self->awdlStrayFrameSaid_ = true;
            IOLog("SwitchWLAN: AWDL: AWDL action frames arrive with ifidx %u bsscfg %u (the AWDL interface: ifidx %d "
                  "bsscfg %d): taken by their content\n",
                  event.ifidx, event.bsscfgidx, self->awdlIfidx_, self->awdlBssidx_);
        }
    }
    if (self->awdlOpen_ && (isAwdlEvent(event.type) || otherIf || awdlFrame)) {
        self->awdlEvent(event);
        return;
    }
    switch (event.type) {
    case E_ESCAN_RESULT:
        self->escanResult(event);
        break;
    case E_RSSI:
        if (event.length >= 4) {
            const int32_t rssi = static_cast<int32_t>(swlan::be32(event.data));
            const int8_t clamped = clampDbm(rssi);
            self->status_.signal_dbm = clamped;
            if (self->current_)
                self->current_->signal_dbm = clamped;
            if (self->status_.state == SWLAN_STA_UP)
                switch_wlan_net_lqm(clamped);
        }
        break;
    case E_SET_SSID:
    case E_JOIN:
    case E_AUTH:
    case E_DEAUTH:
    case E_DEAUTH_IND:
    case E_ASSOC:
    case E_DISASSOC:
    case E_DISASSOC_IND:
    case E_LINK:
    case E_ROAM:
    case E_PSK_SUP: {
        FwEvent e = {event.type, event.status, event.reason, event.flags, {}, false, {}};
        memcpy(e.addr, event.addr, 6);
        if (event.type == E_PSK_SUP && event.length >= sizeof(switch_a3_sup_event)) {
            memcpy(&e.sup, event.data, sizeof(switch_a3_sup_event));
            e.hasSup = e.sup.magic == SWITCH_A3_SUP_EVENT_MAGIC;
        }
        self->handleLinkEvent(e);
        break;
    }
    default:
        break;
    }
}

void SwitchWLAN::onFrame(void *context, const uint8_t *frame, size_t length, uint8_t ifidx, uint8_t kind)
{
    auto *self = static_cast<SwitchWLAN *>(context);
    if (kind == BCM_MSGBUF_RX_FRAME_802_11) {
        if (switch_wlan_a3_radio_frame(frame, length))
            return;
        ++self->awdlRxDropped_;
        return;
    }
    if (ifidx) {
        if (self->awdlOpen_ && self->awdlRxFn_ && static_cast<int>(ifidx) == self->awdlIfidx_) {
            self->awdlRxFn_(self->awdlRxCtx_, frame, length);
        } else {
            ++self->awdlRxDropped_;
        }
        return;
    }
    if (swlan::sec::isEapol(frame, length) || switch_be16(frame + 12) == kEthPLinkCtl)
        return;
    if (self->status_.state == SWLAN_STA_UP && self->events_ && self->events_->rx) {
        ++self->rxToStack_;
        ++(frame[0] & 1 ? self->rxGroup_ : self->rxUnicast_);
        self->rxBytes_ += length;
        self->events_->rx(frame, length);
    }
}

bool SwitchWLAN::onFrameLoan(void *context, uint8_t *base, uint32_t offset, size_t length, size_t bufferSize,
                             uint32_t id, uint8_t ifidx, uint8_t kind, swlan::Msgbuf::RxReleaseFn release,
                             void *releaseContext)
{
    if (kind == BCM_MSGBUF_RX_FRAME_802_11)
        return switch_wlan_a3_radio_rx_eth_loan(base, offset, length, bufferSize, id, release, releaseContext);
    auto *self = static_cast<SwitchWLAN *>(context);
    if (ifidx != 0)
        return false;
    const uint8_t *frame = base + offset;
    if (swlan::sec::isEapol(frame, length) || switch_be16(frame + 12) == kEthPLinkCtl)
        return false;
    if (self->status_.state != SWLAN_STA_UP || !self->events_ || !self->events_->rx_loan)
        return false;
    if (!self->events_->rx_loan(base, offset, length, bufferSize, id, release, releaseContext))
        return false;
    ++self->rxToStack_;
    ++(frame[0] & 1 ? self->rxGroup_ : self->rxUnicast_);
    self->rxBytes_ += length;
    return true;
}

void SwitchWLAN::onRxFlush(void *context)
{
    auto *self = static_cast<SwitchWLAN *>(context);
    if (!self->statsTimerArmed_ && self->status_.state == SWLAN_STA_UP)
        self->armStatsTimerLocked();
    if (const swlan_events *events = self->events_) {
        if (events->rx_flush)
            events->rx_flush();
    }
}

void SwitchWLAN::escanResult(const swlan::Event &event)
{
    const uint8_t *data = event.data;
    const uint64_t now = scanNowNs();
    if (event.length >= 10 && abortedSync_ && abortedSync_ != scanSync_ && swlan::le16(data + 8) == abortedSync_)
        return;
    if (event.length >= 12) {
        const unsigned count = swlan::le16(data + 10);
        uint32_t at = 12;
        for (unsigned i = 0; i < count && at < event.length; ++i) {
            swlan_bss s;
            if (!parseBss(data + at, event.length - at, s, iotype_))
                break;
            keepBss(s, now);
            at += swlan::le32(data + at + 4);
        }
    }
    if (event.status != kStatusPartial) {
        scanStatus_ = event.status;
        scanDone_ = true;
        if (scanning_)
            finishScan();
    }
}

void SwitchWLAN::keepBss(const swlan_bss &s, uint64_t now)
{
    unsigned k = 0;
    while (k < bssCount_ && memcmp(bss_[k].bssid, s.bssid, 6))
        ++k;
    if (k == bssCount_ && bssCount_ < kBssMax) {
        ++bssCount_;
    } else if (k == bssCount_) {
        k = 0;
        for (unsigned i = 1; i < kBssMax; ++i) {
            if (bss_[i].signal_dbm < bss_[k].signal_dbm)
                k = i;
        }
        if (bss_[k].signal_dbm >= s.signal_dbm)
            return;
    } else if (bss_[k].signal_dbm > s.signal_dbm && now - bssSeenNs_[k] <= 1000000000ULL) {
        return;
    }
    bss_[k] = s;
    bssSeenNs_[k] = now;
}

bool SwitchWLAN::handleBootStep(swlan::StepStatus s, uint32_t waitMs, const char *stage)
{
    if (s == swlan::StepStatus::kWaitMs) {
        stepTimer_->setTimeoutMS(waitMs);
        return false;
    }
    if (s == swlan::StepStatus::kFailed) {
        bootFail(stage);
        return false;
    }
    return true;
}

void SwitchWLAN::startBringUp()
{
    IOLog("SwitchWLAN: starting, bringing up PCIe port 1\n");
    bootIsRecovery_ = false;
    bootAfterSleep_ = false;
    bootPhase_ = BootPhase::kPcie;
    bootEp_ = {};
    uint32_t waitMs = 0;
    if (handleBootStep(pcie_.startBringUp(bootEp_, why_, sizeof(why_), waitMs), waitMs, "PCIe"))
        stepBoot();
}

void SwitchWLAN::startRecover(bool afterSleep)
{
    up_ = false;
    syncTxAccept();
    failAllIoctls();
    disableMsi();
    bootIsRecovery_ = true;
    bootAfterSleep_ = afterSleep;
    bootPhase_ = BootPhase::kPcie;
    bootEp_ = {};
    uint32_t waitMs = 0;
    const auto s = afterSleep ? pcie_.startBringUp(bootEp_, why_, sizeof(why_), waitMs)
                              : pcie_.startRestart(bootEp_, why_, sizeof(why_), waitMs);
    if (handleBootStep(s, waitMs, "PCIe"))
        stepBoot();
}

void SwitchWLAN::bootFail(const char *stage)
{
    stepTimer_->cancelTimeout();
    failAllIoctls();
    if (!bootIsRecovery_) {
        bootPhase_ = BootPhase::kIdle;
        IOLog("SwitchWLAN: stopped at %s: %s\n", stage, why_);
        return;
    }
    disableMsi();
    if (bootAfterSleep_)
        sleptRecover_ = true;
    IOLog("SwitchWLAN: recovery failed (%s): %s; next try in %u s\n", stage, why_, retryBackoffMs_ / 1000);
    bootPhase_ = BootPhase::kRecoverWait;
    stepTimer_->setTimeoutMS(retryBackoffMs_);
    retryBackoffMs_ = retryBackoffMs_ * 2 > kRetryMaxMs ? kRetryMaxMs : retryBackoffMs_ * 2;
}

void SwitchWLAN::stepBoot()
{
    if (sleepPhase_ != SleepPhase::kAwake)
        return;
    if (bootPhase_ == BootPhase::kRecoverWait) {
        const bool afterSleep = sleptRecover_;
        sleptRecover_ = false;
        startRecover(afterSleep);
        return;
    }
    if (bootPhase_ == BootPhase::kPcie) {
        uint32_t waitMs = 0;
        if (bootEp_.vendor == 0 && !handleBootStep(pcie_.step(bootEp_, why_, sizeof(why_), waitMs), waitMs, "PCIe"))
            return;
        if (!bootIsRecovery_) {
            IOLog("SwitchWLAN: PCIe link up on port 1 (Gen%u x%u, MPS %u MRRS %u%s%s): %04x:%04x, BAR0 %#x BAR2 %#x\n",
                  bootEp_.linkSpeed, bootEp_.linkWidth, bootEp_.mpsBytes, bootEp_.mrrsBytes,
                  bootEp_.relaxedOrdering ? " RO" : "", bootEp_.extTag ? " ExtTag" : "", bootEp_.vendor, bootEp_.device,
                  bootEp_.bar0, bootEp_.bar2);
            if (bootEp_.vendor != 0x14E4 || bootEp_.device != 0x43EC) {
                snprintf(why_, sizeof(why_), "endpoint %04x:%04x is not the BCM4356 (14e4:43ec)", bootEp_.vendor,
                         bootEp_.device);
                bootFail("PCIe");
                return;
            }
            ep_ = bootEp_;
        } else if (bootEp_.bar0 != ep_.bar0 || bootEp_.bar2 != ep_.bar2) {
            snprintf(why_, sizeof(why_), "BARs moved to %#x and %#x", bootEp_.bar0, bootEp_.bar2);
            bootFail("PCIe");
            return;
        }
        if (!chip_.attach(&pcie_, ep_.bar0, ep_.bar2, why_, sizeof(why_))) {
            bootFail("chip");
            return;
        }
        nvramLen_ = swlan::nvramConvert(switch_wlan_fw_nvram, switch_wlan_fw_nvram_size, nvramBuf_, 4096);
        if (!nvramLen_) {
            snprintf(why_, sizeof(why_), "NVRAM (%llu bytes of text) does not convert", switch_wlan_fw_nvram_size);
            bootFail("firmware");
            return;
        }
        bootPhase_ = BootPhase::kChipBoot;
        if (handleBootStep(chip_.startBoot(switch_wlan_fw_image, switch_wlan_fw_image_size, nvramBuf_, nvramLen_, why_,
                                           sizeof(why_), waitMs),
                           waitMs, "firmware"))
            bootAttachRingsAndMsi();
        return;
    }
    if (bootPhase_ == BootPhase::kChipBoot) {
        uint32_t waitMs = 0;
        if (handleBootStep(chip_.stepBoot(why_, sizeof(why_), waitMs), waitMs, "firmware"))
            bootAttachRingsAndMsi();
    }
}

void SwitchWLAN::bootAttachRingsAndMsi()
{
    mb_.setRxLoanHandler(&SwitchWLAN::onFrameLoan);
    mb_.setRxFlushHandler(&SwitchWLAN::onRxFlush);
    if (!mb_.attach(&chip_, &SwitchWLAN::onEvent, &SwitchWLAN::onFrame, this, why_, sizeof(why_))) {
        bootFail("rings");
        return;
    }
    char layout[200];
    mb_.describe(layout, sizeof(layout));
    IOLog("SwitchWLAN: msgbuf: %s\n", layout);
    if (!pcie_.msiEnable(mb_.msiPA(), why_, sizeof(why_))) {
        bootFail("MSI");
        return;
    }
    attachInterrupt();
    gone_ = halted_ = false;
    recovery_.reset();
    up_ = true;
    mb_.enableInterrupts();
    bootPhase_ = BootPhase::kVer;
    getVarAsync(
        "ver", 255, [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *reply, size_t n, uint64_t, uint64_t, void *) {
            if (self->bootPhase_ != BootPhase::kVer)
                return;
            if (!ok) {
                self->bootFail("ioctl ver");
                return;
            }
            char ver[256] = {};
            const size_t len = n < sizeof(ver) - 1 ? n : sizeof(ver) - 1;
            for (size_t i = 0; i < len; ++i) {
                if (!reply[i] || reply[i] == '\n')
                    break;
                ver[i] = (reply[i] >= 0x20 && reply[i] < 0x7F) ? static_cast<char>(reply[i]) : '?';
            }
            IOLog("SwitchWLAN: firmware: %s (%llu MSIs so far)\n", ver,
                  static_cast<unsigned long long>(self->interrupts_));
            self->bootPhase_ = BootPhase::kVersion;
            self->ioctlAsync(
                0, WLC_GET_VERSION, nullptr, 0, 4,
                [](SwitchWLAN *s, bool okV, int16_t, const uint8_t *r, size_t rn, uint64_t, uint64_t, void *) {
                    if (s->bootPhase_ != BootPhase::kVersion)
                        return;
                    if (okV && rn >= 4)
                        s->iotype_ = swlan::le32(r) == SWLAN_IOTYPE_D11N ? SWLAN_IOTYPE_D11N : SWLAN_IOTYPE_D11AC;
                    s->capEn0Offload_ = false;
                    s->en0OffloadRefused_ = false;
                    s->en0WowMode_ = false;
                    s->bootPhase_ = BootPhase::kCap;
                    s->getVarAsync(
                        "cap", 767,
                        [](SwitchWLAN *w, bool okC, int16_t, const uint8_t *cr, size_t cn, uint64_t, uint64_t, void *) {
                            if (w->bootPhase_ != BootPhase::kCap)
                                return;
                            if (okC) {
                                char cap[768] = {};
                                const size_t clen = cn < sizeof(cap) - 1 ? cn : sizeof(cap) - 1;
                                for (size_t i = 0; i < clen; ++i) {
                                    if (!cr[i])
                                        break;
                                    cap[i] = (cr[i] >= 0x20 && cr[i] < 0x7F) ? static_cast<char>(cr[i]) : ' ';
                                }
                                IOLog("SwitchWLAN: firmware capabilities: %s\n", cap);
                                w->capAwdl_ = swlan_cap_has(cr, cn, "awdl");
                                __atomic_store_n(&w->capRead_, true, __ATOMIC_RELEASE);
                            } else {
                                IOLog("SwitchWLAN: firmware capabilities not read: %s\n", w->why_);
                            }
                            w->startRadioInit();
                        });
                });
        });
}

void SwitchWLAN::startRadioInit()
{
    bootPhase_ = BootPhase::kRadioInit;
    radioInitBasicOk_ = true;
    const auto trackRequired = [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t,
                                  void *) {
        if (!ok)
            self->radioInitBasicOk_ = false;
    };
    const uint8_t joinPref[8] = {4, 2, 8, 1, 1, 2, 0, 0};
    radioTuneMask_ = 0;
    const auto trackTune = [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t,
                              void *arg) {
        if (ok)
            self->radioTuneMask_ |= static_cast<uint8_t>(reinterpret_cast<uintptr_t>(arg));
    };

    struct {
        uint32_t rate_limit_msec;
        uint8_t num_levels;
        int8_t levels[8];
        uint8_t pad[3];
    } rssiEvt = {1000, 4, {-85, -75, -65, -55, 0, 0, 0, 0}, {0, 0, 0}};

    setVarAsync("cur_etheraddr", mac_, 6, trackRequired);
    setEventMaskAsync(awdlOpen_, trackRequired);
    cmdIntAsync(WLC_SET_INFRA, 1, trackRequired);
    cmdIntAsync(WLC_SET_PM, 0,
                [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                    if (self->bootPhase_ != BootPhase::kRadioInit)
                        return;
                    if (!ok || !self->radioInitBasicOk_) {
                        self->bootFail("radio setup");
                        return;
                    }
                    memcpy(self->chipMac_, self->mac_, 6);
                });
    if (awdlActive_)
        setMpcAsync(false);
    setVarU32Async("roam_off", 1u);
    setVarAsync("rssi_event", &rssiEvt, sizeof(rssiEvt));
    multicastApplyAsync();
    arpOffloadInitAsync();
    pktFilterInitAsync();
    setVarAsync("join_pref", joinPref, sizeof(joinPref));
    setVarU32Async("wme_apsd", 0u, trackTune, reinterpret_cast<void *>(uintptr_t{1u << 0}));
    setVarU32Async("ampdu_rx_factor", 3u, trackTune, reinterpret_cast<void *>(uintptr_t{1u << 1}));
    srBootOk_ = false;
    srRefused_ = false;
#if DEVELOPMENT || DEBUG
    wowSrState_ = -1;
#endif
    setVarU32Async("sr_enable", 1u,
                   [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                       self->srBootOk_ = ok;
                       if (!ok) {
                           self->srRefused_ = true;
                           IOLog("SwitchWLAN: sr_enable=1 before WLC_UP refused: %s\n", self->why_);
                       }
                   });
    cmdIntAsync(WLC_UP, 1, [](SwitchWLAN *self, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
        if (self->bootPhase_ != BootPhase::kRadioInit)
            return;
        if (!ok) {
            self->bootFail("radio setup");
            return;
        }
        const uint8_t m = self->radioTuneMask_;
        IOLog("SwitchWLAN: radio tuning: wme_apsd=0(%s) ampdu_rx_factor=3(%s) sr_enable=1(%s)\n",
              (m & (1u << 0)) ? "ok" : "no", (m & (1u << 1)) ? "ok" : "no", self->srBootOk_ ? "ok" : "no");
        self->bcnLiInitAsync();
        self->setVarU32Async(
            "rxchain_pwrsave_enable", 1u,
            [](SwitchWLAN *s, bool okRx, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *) {
                if (!okRx)
                    IOLog("SwitchWLAN: rxchain_pwrsave_enable=1 refused: %s\n", s->why_);
            });
#if DEVELOPMENT || DEBUG
        self->coexBringUpAsync();
        self->getVarAsync(
            "sr_enable", 4,
            [](SwitchWLAN *s, bool okSr, int16_t, const uint8_t *r, size_t n, uint64_t, uint64_t, void *) {
                const int sr = okSr && r && n >= 4 ? static_cast<int>(swlan::le32(r)) : -1;
                s->wowSrState_ = sr;
                os_log(OS_LOG_DEFAULT, "SwitchWLAN: sr_enable=%d (pre-up=%u)", sr, s->srBootOk_ ? 1u : 0u);
            });
#endif
        self->coexConfigureAsync();
        self->bootPhase_ = BootPhase::kCountry;
        self->getVarAsync(
            "country", 12,
            [](SwitchWLAN *s, bool okC, int16_t, const uint8_t *r, size_t rn, uint64_t, uint64_t, void *) {
                if (s->bootPhase_ != BootPhase::kCountry)
                    return;
                char abbrev[5] = "?";
                char code[5] = "?";
                int rev = 0;
                if (okC && rn >= 12) {
                    memcpy(abbrev, r, 4);
                    abbrev[4] = 0;
                    rev = static_cast<int>(swlan::le32(r + 4));
                    memcpy(code, r + 8, 4);
                    code[4] = 0;
                }
                IOLog("SwitchWLAN: radio up, MAC %02x:%02x:%02x:%02x:%02x:%02x, country %s/%d (%s)\n", s->mac_[0],
                      s->mac_[1], s->mac_[2], s->mac_[3], s->mac_[4], s->mac_[5], abbrev, rev, code);
                s->bootPhase_ = BootPhase::kA3Caps;
                s->getVarAsync(
                    SWITCH_A3_CAPS_IOVAR, sizeof(switch_a3_caps),
                    [](SwitchWLAN *w, bool okA, int16_t, const uint8_t *ar, size_t an, uint64_t, uint64_t, void *) {
                        if (w->bootPhase_ != BootPhase::kA3Caps)
                            return;
                        if (okA && an == sizeof(switch_a3_caps)) {
                            switch_a3_caps a3 = {};
                            memcpy(&a3, ar, sizeof(a3));
                            switch_wlan_a3_radio_attach(&a3, w->permMac_, w->awdlD11n(), w->mb_.awdlFirstRing(),
                                                        w->mb_.awdlRingCount());
                            if (w->awdlOpen_ && switch_wlan_a3_radio_present() && w->up_ && w->mb_.awdlAvailable()) {
                                static const uint8_t kMarkerDa[6] = SWITCH_A3_TX_MARKER_BYTES;
                                (void)w->mb_.awdlOpenMarkerFlow(0, kMarkerDa, w->permMac_);
                            }
                            w->capEn0Offload_ = a3.magic == SWITCH_A3_CAPS_MAGIC &&
                                                a3.version == SWITCH_A3_CAPS_VERSION && a3.size == sizeof(a3) &&
                                                a3.status == SWITCH_A3_ATTACHED && a3.register_status == 0 &&
                                                (a3.features & SWITCH_A3_FEATURE_EN0_OFFLOAD) != 0u;
                            IOLog("SwitchWLAN: A3 backend: status %u, registration %d, features %#x\n", a3.status,
                                  a3.register_status, a3.features);
                            if (w->capEn0Offload_)
                                w->en0OffloadApplyAsync();
                        }
                        if (w->capAwdl_ && !switch_wlan_a3_radio_present()) {
                            w->bootPhase_ = BootPhase::kAwdlProbe;
                            w->startAwdlProbeAsync();
                            return;
                        }
                        w->finishBootSuccess();
                    });
            });
    });
}

void SwitchWLAN::finishBootSuccess()
{
    bootPhase_ = BootPhase::kIdle;
    retryBackoffMs_ = kRetryFirstMs;
    status_.state = powerOn_ ? SWLAN_STA_IDLE : SWLAN_STA_OFF;
    status_.power = powerOn_;
    if (!powerOn_) {
        switch_wlan_a3_radio_power(false);
        cmdIntAsync(WLC_DOWN, 1);
    }
    if (!bootIsRecovery_) {
        IOLog("SwitchWLAN: BCM%x rev %u, %u cores, RAM %u KiB at %#x\n", chip_.id(), chip_.rev(), chip_.coreCount(),
              chip_.ramSize() / 1024, chip_.ramBase());
        bootReadyOnce_ = true;
        if (!netStarted_ && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) && bootPublishCall_) {
            memcpy(bootPublishMac_, permMac_, sizeof(bootPublishMac_));
            bootPublishMsis_ = interrupts_;
            bootPublishAwdlReady_ = switch_wlan_a3_radio_present() || __atomic_load_n(&capRead_, __ATOMIC_ACQUIRE);
            bootPublishPending_ = true;
            netStarted_ = true;
            thread_call_enter(bootPublishCall_);
        }
    } else {
        ++recoveries_;
        IOLog("SwitchWLAN: chip back after loss %u\n", losses_);
        if (haveLast_ && powerOn_ && !joinRequested_) {
            joinReq_ = last_;
            joinRequested_ = true;
        }
    }
    armWatchdog();
    triggerDispatch();
}

uint32_t SwitchWLAN::watchdogIntervalMs(bool hadTraffic) const
{
    if (scanning_ || scanRequested_ || joinFsm_->phase != JoinFsm::Phase::kIdle)
        return kWatchdogMs;
    if (hadTraffic || ioctlInFlight_ || ioctlCount_ > 0 || macOp_.phase != MacOpPhase::kIdle || leaveInProgress_ ||
        powerInProgress_)
        return kActiveWatchdogMs;
    return kIdleWatchdogMs;
}

void SwitchWLAN::armWatchdog()
{
    if (!up_ || sleepPhase_ != SleepPhase::kAwake || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
        if (watchdogTimer_)
            watchdogTimer_->cancelTimeout();
        return;
    }
    const uint32_t frames = mb_.framesReceived() + mb_.framesSent();
    watchdogTimer_->setTimeoutMS(watchdogIntervalMs(frames != watchdogFrames_));
}

void SwitchWLAN::onWatchdogTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self)
        return;
    self->watchdog();
    if (self->up_ && self->sleepPhase_ == SleepPhase::kAwake && !__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) {
        const uint32_t frames = self->mb_.framesReceived() + self->mb_.framesSent();
        const bool hadTraffic = frames != self->watchdogFrames_;
        self->watchdogFrames_ = frames;
        self->watchdogTimer_->setTimeoutMS(self->watchdogIntervalMs(hadTraffic));
    }
}

void SwitchWLAN::watchdog()
{
    if (!up_ || sleepPhase_ != SleepPhase::kAwake)
        return;
    char why[400] = {};
    if (recovery_.requested()) {
        if (!recovery_.canReset(ioctlInFlight_)) {
            triggerDispatch();
            return;
        }
        snprintf(why, sizeof(why), "host requested radio recovery");
    } else if (gone_) {
        snprintf(why, sizeof(why), "chip reads all ones (interrupt)");
    } else {
        const uint32_t flags = chip_.liveFlags();
        if (flags == 0xFFFFFFFF) {
            snprintf(why, sizeof(why), "chip reads all ones");
        } else if (halted_ || (flags & swlan::Chip::kSharedDied)) {
            char crash[200];
            char console[160];
            chip_.crash(crash, sizeof(crash));
            chip_.consoleTail(console, sizeof(console));
            snprintf(why, sizeof(why), "firmware died (%s); console: %s", crash, console);
        } else if (!pcie_.endpointDecodes()) {
            snprintf(why, sizeof(why), "chip reset itself (memory decoding off)");
        }
    }
    if (why[0])
        lost(why);
}

void SwitchWLAN::lost(const char *why)
{
    const bool wasUp = status_.state == SWLAN_STA_UP;
    up_ = false;
    status_.state = SWLAN_STA_OFF;
    status_.phy_mode = 0;
    linkBestKbps_ = 0;
    syncTxAccept();
    ++losses_;
    awdlActive_ = false;
    __atomic_store_n(&gSwitchWlanAwdlActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSwitchWlanInfraFreq, 0u, __ATOMIC_RELEASE);
    switch_bluetooth_awdl_changed();
    char state[200];
    pcie_.describe(state, sizeof(state));
    IOLog("SwitchWLAN: chip lost (%u so far): %s [%s]\n", losses_, why, state);

    watchdogTimer_->cancelTimeout();
    cancelStatsTimerLocked();
    scanTimer_->cancelTimeout();
    joinTimer_->cancelTimeout();
    landingTimer_->cancelTimeout();
    exitCoalesceLocked(false);
    failAllIoctls();
    statsInFlight_ = false;
    ++arpApply_.gen;

    secured_ = false;
    arpoeEnabled_ = false;
    capEn0Offload_ = false;
    en0OffloadRefused_ = false;
    en0WowMode_ = false;
    pktFilterReady_ = false;
    keepAliveActive_ = false;
    wowArpOlSlept_ = false;
    wowPktFilterSlept_ = false;
    wowBcnLiSlept_ = false;
    wowPmSlept_ = false;
    wowKeepAliveSlept_ = false;
    srBootOk_ = false;
    wowKeepAliveMask_ = 0;
    memset(wowTcpka_, 0, sizeof(wowTcpka_));
    wowTcpkaCount_ = 0;
    wowPatternsArmed_ = false;
#if DEVELOPMENT || DEBUG
    wowPmDurValid_ = false;
    wowSrState_ = -1;
#endif
    supInfo_ = {};

    if (scanning_) {
        scanning_ = false;
        scanStationHeld_ = false;
        scanForJoin_ = false;
        if (events_ && events_->scan_done)
            events_->scan_done();
    }
    if (joinFsm_->phase != JoinFsm::Phase::kIdle) {
        memset(&joinFsm_->params, 0, sizeof(joinFsm_->params));
        memset(&joinFsm_->plan, 0, sizeof(joinFsm_->plan));
        joinFsm_->phase = JoinFsm::Phase::kIdle;
        joinFsm_->stationPaused = false;
        status_.result = SWLAN_RES_FAILED;
        if (events_ && events_->connect_done)
            events_->connect_done(SWLAN_RES_FAILED);
    }
    macOp_ = {};
    macOpStandalone_ = false;
    leaveInProgress_ = false;
    powerInProgress_ = false;

    if (wasUp && events_ && events_->link_lost)
        events_->link_lost(-1);
    const bool awdl = awdlOpen_;
    awdlIfidx_ = awdlBssidx_ = -1;
    switch_wlan_a3_radio_lost();
    resetStationPause();
    if (awdl && awdlLossFn_) {
        const swlan_awdl_event e = {SWLAN_AWDL_CHIP_LOST, 0, 0, 0, 0, 0};
        awdlLossFn_(awdlLossCtx_, &e);
    }
    if (sleepPhase_ == SleepPhase::kAwake && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
        retryBackoffMs_ = kRetryFirstMs;
        bootPhase_ = BootPhase::kRecoverWait;
        stepTimer_->setTimeoutMS(kRetryFirstMs);
    }
}

void SwitchWLAN::onStepTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE))
        return;
    if (self->sleepPhase_ == SleepPhase::kArmWowD3) {
        self->onWowD3Acked();
        return;
    }
    if (self->sleepPhase_ == SleepPhase::kResumePcie) {
        self->stepResumeFromWowPcie();
        return;
    }
    if (self->bootPhase_ != BootPhase::kIdle) {
        self->stepBoot();
        return;
    }
}

void SwitchWLAN::dispatch()
{
    if (!bootReadyOnce_ && bootPhase_ == BootPhase::kPcie && !up_ && sleepPhase_ == SleepPhase::kAwake) {
        if (!bootStarted_) {
            bootStarted_ = true;
            startBringUp();
            return;
        }
    }
    if (sleepPhase_ != SleepPhase::kAwake)
        return;
    if (up_ && (gone_ || halted_ || recovery_.requested())) {
        watchdog();
        if (!up_)
            return;
    }
    if (!up_ || bootPhase_ != BootPhase::kIdle)
        return;

    // Drain atomic BT link notifications (from SwitchBluetooth's workloop without lock nesting).
    if (__atomic_exchange_n(&btChangedAtomic_, 0u, __ATOMIC_ACQ_REL))
        btChanged_ = true;

    // Cancel an in-progress join if leave was requested.
    if (leaveRequested_ && joinFsm_->phase == JoinFsm::Phase::kWaitEvents) {
        leaveRequested_ = false;
        joinFinish(SWLAN_RES_FAILED);
        return;
    }

    // Background non-exclusive updates.
    if (clearPmksaRequested_) {
        clearPmksaRequested_ = false;
        clearPmksaAsync();
    }
    if (btChanged_) {
        coexModeAsync();
        if (status_.state == SWLAN_STA_UP)
            coexApplyAsync();
        else
            pmChanged_ = false;
    } else if (pmChanged_) {
        if (status_.state == SWLAN_STA_UP)
            coexApplyAsync();
        else
            pmChanged_ = false;
    }
    if (mcastChanged_)
        multicastApplyAsync();
    if (arpChanged_)
        arpOffloadApplyAsync();
    if (en0OffloadDirty_)
        en0OffloadApplyAsync();
    if (awdlEventMaskChanged_) {
        awdlEventMaskChanged_ = false;
        setEventMaskAsync(awdlOpen_);
    }
    if (awdlMpcChanged_) {
        awdlMpcChanged_ = false;
        setMpcAsync(!awdlActive_);
    }

    // Mutually exclusive station operations.
    const bool opBusy = joinFsm_->phase != JoinFsm::Phase::kIdle || macOpStandalone_ || leaveInProgress_ ||
                        powerInProgress_ || a3PausePending_;
    if (opBusy)
        return;

    if (powerRequested_) {
        powerRequested_ = false;
        startPowerAsync(pendingPowerOn_);
        return;
    }
    if (!powerOn_)
        return;
    if (leaveRequested_) {
        leaveRequested_ = false;
        startLeaveAsync();
        return;
    }
    if (macRequested_) {
        macRequested_ = false;
        macOpStandalone_ = true;
        enterStationPause([](SwitchWLAN *s, int err) {
            if (err) {
                s->macOpStandalone_ = false;
                s->triggerDispatch();
                return;
            }
            const MacSource src = memcmp(s->requestedMac_, s->permMac_, 6) == 0 ? kMacHardware : kMacExplicit;
            s->startApplyMac(s->requestedMac_, src, true, [](SwitchWLAN *w, bool) {
                w->macOpStandalone_ = false;
                w->leaveStationPause();
                w->triggerDispatch();
            });
        });
        return;
    }
    if (joinRequested_) {
        JoinParams p = joinReq_;
        memset(joinReq_.key, 0, sizeof(joinReq_.key));
        memset(joinReq_.fallbackPmk, 0, sizeof(joinReq_.fallbackPmk));
        joinRequested_ = false;
        startJoinAsync(p);
        memset(&p, 0, sizeof(p));
        return;
    }
    if (scanRequested_ && !scanning_) {
        scanRequested_ = false;
        uint8_t ssid[32];
        memcpy(ssid, scanSsid_, sizeof(ssid));
        uint16_t chans[kMaxScanChannels];
        if (scanChannelCount_)
            memcpy(chans, scanChannels_, scanChannelCount_ * sizeof(chans[0]));
        startScanAsync(scanSsidLength_ ? ssid : nullptr, scanSsidLength_, scanChannelCount_ ? chans : nullptr,
                       scanChannelCount_, scanDwellMs_, false);
    }
}

void SwitchWLAN::handleLinkEvent(const FwEvent &e)
{
    if (joinFsm_->phase != JoinFsm::Phase::kIdle) {
        joinHandleEvent(e);
        return;
    }
    if (status_.state != SWLAN_STA_UP)
        return;
    if (e.type == E_ROAM && e.status == 0) {
        startRoamReadBss();
        return;
    }
    const bool down = (e.type == E_LINK && ((e.flags & kLinkUp) == 0u)) || e.type == E_DEAUTH ||
                      e.type == E_DEAUTH_IND || e.type == E_DISASSOC || e.type == E_DISASSOC_IND;
    if (down)
        linkDown(e);
}

void SwitchWLAN::setEvents(const swlan_events *events)
{
    locked([&] {
        events_ = events;
    });
}

int SwitchWLAN::requestScan(const uint8_t *ssid, size_t length, const uint16_t *channels, size_t channelCount,
                            uint32_t dwellMs)
{
    int result = 0;
    locked([&] {
        if (!up_ || !powerOn_) {
            result = -1;
            return;
        }
        scanRequested_ = true;
        scanSsidLength_ = ssid && length <= 32 ? length : 0;
        if (scanSsidLength_)
            memcpy(scanSsid_, ssid, scanSsidLength_);
        scanChannelCount_ =
            channels && channelCount ? (channelCount < kMaxScanChannels ? channelCount : kMaxScanChannels) : 0;
        if (scanChannelCount_)
            memcpy(scanChannels_, channels, scanChannelCount_ * sizeof(scanChannels_[0]));
        scanDwellMs_ = dwellMs;
        triggerDispatch();
    });
    return result;
}

int SwitchWLAN::bssCount()
{
    int n = 0;
    locked([&] {
        n = static_cast<int>(bssCount_);
    });
    return n;
}

int SwitchWLAN::bssGet(int index, swlan_bss *out)
{
    int result = -1;
    locked([&] {
        if (index < 0 || static_cast<unsigned>(index) >= bssCount_)
            return;
        *out = bss_[index];
        out->age_ms = static_cast<uint32_t>((scanNowNs() - bssSeenNs_[index]) / 1000000);
        result = 0;
    });
    return result;
}

int SwitchWLAN::currentBss(swlan_bss *out)
{
    int result = -1;
    locked([&] {
        if (status_.state < SWLAN_STA_ASSOC)
            return;
        *out = *current_;
        out->age_ms = 0;
        result = 0;
    });
    return result;
}

int SwitchWLAN::requestJoin(const swlan_connect_params &params)
{
    if (!params.ssid || !params.ssid_len || params.ssid_len > 32 || params.key_len > 64 || params.fallback_pmk_len > 32)
        return -1;
    int result = 0;
    locked([&] {
        if (!up_ || !powerOn_) {
            result = -1;
            return;
        }
        JoinParams &p = joinReq_;
        memset(&p, 0, sizeof(p));
        memcpy(p.ssid, params.ssid, params.ssid_len);
        p.ssidLength = params.ssid_len;
        p.hasBssid = params.bssid && (static_cast<unsigned>(params.bssid[0]) | params.bssid[1] | params.bssid[2] |
                                      params.bssid[3] | params.bssid[4] | params.bssid[5]);
        if (p.hasBssid)
            memcpy(p.bssid, params.bssid, 6);
        p.authUpper = params.auth_upper;
        p.assocFlags = params.assoc_flags;
        p.hasKey = params.key && params.key_len;
        if (p.hasKey)
            memcpy(p.key, params.key, params.key_len);
        p.keyLength = p.hasKey ? params.key_len : 0;
        p.keyIsPmk = params.key_is_pmk != 0;
        if (params.fallback_pmk && params.fallback_pmk_len == 32) {
            memcpy(p.fallbackPmk, params.fallback_pmk, 32);
            p.fallbackPmkLength = 32;
        }
        if (params.private_mac && (params.private_mac[0] & 1u) == 0u &&
            (static_cast<unsigned>(params.private_mac[0]) | params.private_mac[1] | params.private_mac[2] |
             params.private_mac[3] | params.private_mac[4] | params.private_mac[5]) != 0u) {
            memcpy(p.privateMac, params.private_mac, 6);
            p.hasPrivateMac = true;
        }
        joinRequested_ = true;
        leaveRequested_ = false;
        status_.result = SWLAN_RES_FAILED;
        triggerDispatch();
    });
    return result;
}

int SwitchWLAN::requestSetMac(const uint8_t mac[6])
{
    if (!mac || (mac[0] & 1u) != 0u ||
        (static_cast<unsigned>(mac[0]) | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u)
        return EINVAL;
    locked([&] {
        memcpy(mac_, mac, 6);
        memcpy(status_.mac, mac, 6);
        macSource_ = memcmp(mac, permMac_, 6) == 0 ? kMacHardware : kMacExplicit;
        memcpy(requestedMac_, mac, 6);
        macRequested_ = true;
        triggerDispatch();
    });
    return 0;
}

void SwitchWLAN::supplicantInfo(swlan_supplicant_info *out)
{
    locked([&] {
        *out = supInfo_;
    });
}

void SwitchWLAN::requestClearPmksa()
{
    locked([&] {
        clearPmksaRequested_ = true;
        triggerDispatch();
    });
}

void SwitchWLAN::requestLeave()
{
    locked([&] {
        leaveRequested_ = true;
        haveLast_ = false;
        memset(&last_, 0, sizeof(last_));
        triggerDispatch();
    });
}

int SwitchWLAN::requestPower(bool on)
{
    locked([&] {
        pendingPowerOn_ = on;
        powerRequested_ = true;
        if (!on) {
            haveLast_ = false;
            memset(&last_, 0, sizeof(last_));
        }
        triggerDispatch();
    });
    return 0;
}

unsigned SwitchWLAN::txRoom()
{
    if (__atomic_load_n(&txAcceptAtomic_, __ATOMIC_ACQUIRE)) {
        const unsigned fast = mb_.txRoomFast();
        if (fast)
            return fast;
    }
    unsigned room = 0;
    locked([&] {
        if (sleepPhase_ == SleepPhase::kAwake && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) &&
            recovery_.canSubmit(up_, gone_, halted_) && status_.state == SWLAN_STA_UP)
            room = mb_.txRoom();
    });
    return room;
}

unsigned SwitchWLAN::transmitFrames(swlan_tx_fill_fn fill, void *context, unsigned max)
{
    unsigned taken = 0;
    locked([&] {
        if (sleepPhase_ != SleepPhase::kAwake || __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
            !recovery_.canSubmit(up_, gone_, halted_) || status_.state != SWLAN_STA_UP)
            return;
        while (taken < max && mb_.txRoom()) {
            uint8_t *buffer = mb_.txBuffer();
            const size_t length = buffer ? fill(context, buffer, swlan::kTxFrameMax) : 0;
            if (!length)
                break;
            if (!mb_.txPost(length))
                break;
            txBytes_ += length;
            ++taken;
        }
        mb_.txFlush();
        if (taken && !statsTimerArmed_)
            armStatsTimerLocked();
    });
    return taken;
}

void SwitchWLAN::status(swlan_status *out)
{
    locked([&] {
        *out = status_;
        memcpy(out->mac, mac_, 6);
        memcpy(out->perm_mac, permMac_, 6);
    });
}

void SwitchWLAN::telemetry(swlan_telemetry *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->noise_dbm = -95;
    locked([&] {
        out->tx_total = telemetry_.sta.tx_total ? telemetry_.sta.tx_total : telemetry_.sta.tx_pkts;
        out->tx_retries = telemetry_.sta.tx_retried;
        out->tx_failures = telemetry_.sta.tx_failures;
        out->rx_total =
            telemetry_.sta.rx_total ? telemetry_.sta.rx_total : (telemetry_.sta.rx_ucast + telemetry_.sta.rx_mcast);
        out->rx_unicast = rxUnicast_;
        out->rx_group = rxGroup_;
        out->pm_dur_ms = telemetry_.pmDurMs;
        out->noise_dbm = telemetry_.noiseDbm;
        out->roam_count = telemetry_.roamCount;
        out->valid = telemetry_.valid ? 1u : 0u;
    });
}

namespace {

void setBytes(IORegistryEntry *entry, const char *key, const uint8_t *bytes, unsigned length)
{
    if (OSData *data = OSData::withBytes(bytes, length)) {
        entry->setProperty(key, data);
        data->release();
    }
}

void publishMac(const uint8_t mac[6])
{
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        setBytes(chosen, "mac-address-wifi0", mac, 6);
        chosen->release();
    }
    if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
        setBytes(wlan, "local-mac-address", mac, 6);
        wlan->release();
    }
}

}  // namespace

extern "C" int switch_wlan_publish(void)
{
    if (switch_boot_flag("switch-no-wlan"))
        return 0;
    if (gSwitchWlanDriver)
        return 0;
    uint8_t mac[6];
    if (switch_wlan_mac(mac, nullptr)) {
        static const uint8_t fallback[6] = {0x02, 0x4E, 0x58, 0x4B, 0x57, 0x01};
        memcpy(mac, fallback, sizeof(mac));
        IOLog("SwitchWLAN: fuses not readable, using the locally administered address 02:4e:58:4b:57:01\n");
    }
    publishMac(mac);
    const IOService *platform = IOService::getPlatform();
    if (!platform || !platform->getProvider() || !platform->getProvider()->getProperty(kIOPlatformUUIDKey)) {
        IOLog("SwitchWLAN: no IOPlatformUUID (ADT /chosen unique-chip-id, chip-id): configd will stall, no Wi-Fi in "
              "Settings\n");
    }
    IOService *resources = IOService::getResourceService();
    SwitchWLAN *candidate = OSTypeAlloc(SwitchWLAN);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        IOLog("SwitchWLAN: attach failed\n");
        OSSafeReleaseNULL(candidate);
        return -1;
    }
    candidate->setMac(mac);
    __atomic_store_n(&gSwitchWlanDriver, candidate, __ATOMIC_RELEASE);
    if (!candidate->start(resources)) {
        SwitchWLAN *expected = candidate;
        __atomic_compare_exchange_n(&gSwitchWlanDriver, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        candidate->detach(resources);
        candidate->release();
        return -1;
    }
    candidate->release();
    return 0;
}
