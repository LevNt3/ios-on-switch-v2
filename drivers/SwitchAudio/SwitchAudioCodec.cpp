// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchAudio: the RT5639 on its own work loop, jack detect, routing, volume staging and stats.
#include "SwitchAudioDriver.h"

using namespace switch_audio_hw;

namespace {
constexpr uint32_t routeToAbi(rt5639::Route route)
{
    if (route == rt5639::kRouteSpeaker)
        return SwitchAudioRouteSpeaker;
    if (route == rt5639::kRouteHeadphones)
        return SwitchAudioRouteHeadphones;
    return SwitchAudioRouteAuto;
}

#if SWITCH_STATS_IO
struct StatsSnapshot {
    uint32_t state = 0;
    uint32_t starts = 0;
    uint32_t underruns = 0;
    uint64_t frames = 0;
    uint64_t ioCycles = 0;
    uint64_t ioFrames = 0;
    int peak = 0;
    uint32_t ringPeakL = 0;
    uint32_t ringPeakR = 0;
    int64_t leadMin = INT64_MAX;
    int64_t lagMin = INT64_MAX;
    int64_t lagMax = INT64_MIN;
    bool apeReadable = false;
    bool ahubActive = false;
    bool sfcActive = false;
    uint32_t admaStatus = 0;
    uint32_t admaXfer = 0;
    uint32_t i2sEn = 0;
    uint32_t i2sRx = 0;
    uint32_t admaifTx = 0;
    uint32_t mvcPeakL = 0;
    uint32_t mvcPeakR = 0;
    uint32_t mvcErr = 0;
    uint32_t opeEn = 0;
    uint32_t peqEn = 0;
    uint32_t mbdrcEn = 0;
};
#endif
}  // namespace

void SwitchAudio::CodecSeqHost::armTimer(uint32_t ms) const
{
    if (audio->codec.busy()) {
        audio->deferredSeqTimerMs = ms;
        return;
    }
    audio->deferredSeqTimerMs = 0;
    audio->codecTimer->setTimeoutMS(ms);
}

void SwitchAudio::CodecSeqHost::cancelTimer() const
{
    audio->deferredSeqTimerMs = 0;
    audio->codecTimer->cancelTimeout();
}

void SwitchAudio::CodecSeqHost::onBiasReady() const
{
    audio->codecBiasReady();
}

void SwitchAudio::CodecSeqHost::onRouteReady(rt5639::Route route) const
{
    audio->codecRouteReady(route);
}

void SwitchAudio::CodecSeqHost::onOff() const
{
    audio->codecNowOff();
}

bool SwitchAudio::ensureCodecApe()
{
    if (codecApeHeld)
        return true;
    if (!acquireApe())
        return false;
    codecApeHeld = true;
    return true;
}

void SwitchAudio::releaseCodecApe()
{
    if (!codecApeHeld)
        return;
    codecApeHeld = false;
    releaseApe();
}

rt5639::Route SwitchAudio::wantedRoute() const
{
    const uint32_t req = __atomic_load_n(&requestedRoute, __ATOMIC_ACQUIRE);
    const bool plugged = __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE);
    if (req == SwitchAudioRouteSpeaker)
        return rt5639::kRouteSpeaker;
    if (req == SwitchAudioRouteHeadphones && plugged)
        return rt5639::kRouteHeadphones;
    return plugged && !speakerOnly ? rt5639::kRouteHeadphones : rt5639::kRouteSpeaker;
}

void SwitchAudio::codecBiasReady()
{
    if (codecOff || codecQuiescing)
        return;
    if (headsetDetectPending && __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE)) {
        headsetDetectPending = false;
        headsetDetectActive = true;
        codec.detectHeadsetBegin();
        headsetTimer->setTimeoutMS(switch_audio::kCodecHeadsetDetectMS);
    }
    if (wantCaptureCodec && codecOn && !captureCodecOn)
        captureCodec(true);
}

void SwitchAudio::codecRouteReady(rt5639::Route route)
{
    const uint32_t nextAbi = routeToAbi(route);
    const uint32_t prevAbi = __atomic_exchange_n(&control->active_route, nextAbi, __ATOMIC_ACQ_REL);
    if (route != lastAppliedOpeRoute || prevAbi != nextAbi) {
        lastAppliedOpeRoute = route;
        reconfigureOpeForRoute();
    }
    applyMvcLive(true);
    if (wantUnmuted && __atomic_load_n(&control->state, __ATOMIC_ACQUIRE) && !pauseRampPending && !unmuteTimerArmed &&
        !codecQuiescing && !codecOff)
        codec.mute(false);
    codecGate->commandWakeup(&codecSeq, false);
}

void SwitchAudio::codecNowOff()
{
    codecOn = false;
    captureCodecOn = false;
    wantCaptureCodec = false;
    lastAppliedOpeRoute = rt5639::kRouteNone;
    const bool release = wantReleaseApe;
    wantReleaseApe = false;
    if (release && !codecOff && !codecQuiescing)
        releaseCodecApe();
    codecGate->commandWakeup(&codecSeq, false);
}

void SwitchAudio::startCodecProbe(bool checkFirst)
{
    codecProbing = true;
    deferredSeqTimerMs = 0;
    codec.probeBegin(checkFirst, __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE));
}

void SwitchAudio::codecProbeDone(bool ok)
{
    codecProbing = false;
    if (!ok) {
        codecOff = true;
        codecOn = false;
        captureCodecOn = false;
        wantCaptureCodec = false;
        wantUnmuted = false;
        codecSeq.reset();
        releaseCodecApe();
        return;
    }
    if (codecOff || codecAsleep || codecQuiescing)
        return;
    codecEvent->enable();
    pv6Source->enable();
    jackSource->enable();
    jackTimer->setTimeoutMS(kJackSettleMS);
#if SWITCH_STATS_IO
    if (statsTimer)
        statsResume();
#endif
    if (codecOn) {
        const rt5639::Route want = wantedRoute();
        __atomic_store_n(&control->active_route, routeToAbi(want), __ATOMIC_RELEASE);
        codecSeq.setTarget(true, true, want);
        codecSeq.reconcile();
    } else if (!__atomic_load_n(&control->state, __ATOMIC_ACQUIRE)) {
        idleTimer->setTimeoutMS(kIdleMS);
    }
}

void SwitchAudio::handleJackRead(uint16_t value, bool ok)
{
    const bool in = ok && SwitchRT5639::answering() && SwitchRT5639::jackPlugged(value);
    const bool first = !jackKnown;
    const bool prevIn = __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE);
    if (first) {
        jackKnown = true;
        IOLog("SwitchAudio: headphones %s at start\n", in ? "in" : "out");
    } else if (in != prevIn) {
        IOLog("SwitchAudio: headphones %s\n", in ? "plugged in" : "unplugged");
    } else {
        return;
    }
    __atomic_store_n(&jackIn, in, __ATOMIC_RELEASE);
    // The references come up here once with every output off, and go down kIdleMS later as after a stream. At
    // boot the VREF capacitor starts from 0 V: charged by the first stream instead, its 15 ms of fast charge left
    // the reference still rising when the class-D amplifier came on, the loud click of the first sound after
    // boot. Later power-ups start from a charged capacitor.
    if (first && !codec.biasIsOn()) {
        bootPrecharge = true;
        codecSeq.setWantBias(true);
    }
    noteJack();
    const rt5639::Route want = wantedRoute();
    __atomic_store_n(&control->active_route, routeToAbi(want), __ATOMIC_RELEASE);
    if (codecOn) {
        if (__atomic_load_n(&control->state, __ATOMIC_ACQUIRE) && !pauseRampPending)
            wantUnmuted = true;
        codecSeq.setTarget(true, true, want);
    }
    codecSeq.reconcile();
}

void SwitchAudio::handleHeadsetRead(uint16_t value, bool ok)
{
    if (!headsetDetectActive)
        return;
    headsetDetectActive = false;
    const bool capture = __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE);
    const bool plugged = __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE);
    headset = ok && capture && plugged && codec.detectHeadsetFinish(value);
    if (!captureCodecOn || !headset)
        codec.micBias(false);
    publishJack();
}

void SwitchAudio::codecReadDone(uint16_t tag, uint16_t value, bool ok)
{
    if (codecOff || codecAsleep || codecQuiescing)
        return;
    if (tag == kCodecReadTagJack)
        handleJackRead(value, ok);
    else if (tag == kCodecReadTagHeadset)
        handleHeadsetRead(value, ok);
}

void SwitchAudio::codecQueueDrained()
{
    if (deferredSeqTimerMs && !codecProbing && !codecOff && !codecQuiescing) {
        const uint32_t ms = deferredSeqTimerMs;
        deferredSeqTimerMs = 0;
        codecTimer->setTimeoutMS(ms);
    }
    codecGate->commandWakeup(&codecDrainToken, false);
}

void SwitchAudio::drainCodecQueue(uint32_t timeoutMs)
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    while (codec.busy() && mach_absolute_time() < deadline) {
        if (codecGate->commandSleep(&codecDrainToken, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
}

void SwitchAudio::codecI2cDone(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SwitchAudio *>(owner)->codec.handleI2cEvent();
}

void SwitchAudio::codecPowerUp()
{
    idleTimer->cancelTimeout();
    unmuteTimer->cancelTimeout();
    unmuteTimerArmed = false;
    if (pauseRampPending) {
        pauseTimer->cancelTimeout();
        pauseRampPending = false;
        codec.mute(true);
    }
    wantReleaseApe = false;
    wantUnmuted = false;
    if (!ensureCodecApe())
        return;
#if SWITCH_STATS_IO
    statsResume();
#endif
    tegra_gpio_check_delivery(kCodecIrq, "SwitchAudio");  // before trusting the jack state
    const rt5639::Route want = wantedRoute();
    const bool routeChanged = codec.route() != want;
    codecOn = true;
    if (codecProbing) {
        __atomic_store_n(&control->active_route, routeToAbi(want), __ATOMIC_RELEASE);
        return;
    }
    codecSeq.setTarget(true, true, want);
    codecSeq.reconcile();
    const rt5639::Route active = codecSeq.targetRoute() != rt5639::kRouteNone ? codecSeq.targetRoute() : want;
    __atomic_store_n(&control->active_route, routeToAbi(active), __ATOMIC_RELEASE);
    if (codecSeq.isRouteSettled() && routeChanged && lastAppliedOpeRoute != codec.route()) {
        lastAppliedOpeRoute = codec.route();
        reconfigureOpeForRoute();
        applyMvcLive(true);
    }
}

void SwitchAudio::captureCodec(bool on)
{
    const bool capture = __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE);
    wantCaptureCodec = on && capture;
    if (on && capture && codecOn && !codecProbing && codec.biasIsOn() && !captureCodecOn) {
        codec.micBias(headset);
        codec.powerCapture();
        captureCodecOn = true;
    } else if (!on && captureCodecOn) {
        codec.powerCaptureOff();
        codec.micBias(false);
        captureCodecOn = false;
    }
}

void SwitchAudio::codecPowerDown(bool cancelHeadset, bool releaseWhenOff)
{
    unmuteTimer->cancelTimeout();
    unmuteTimerArmed = false;
    wantUnmuted = false;
    bootPrecharge = false;
    wantCaptureCodec = false;
    captureCodec(false);
    if (pauseRampPending) {
        pauseTimer->cancelTimeout();
        pauseRampPending = false;
        codec.mute(true);
        bool releaseStreamHold = false;
        if (gate)
            gate->runAction(&SwitchAudio::finishStopGated, &releaseStreamHold);
        if (releaseStreamHold)
            releaseApe();
    }
    if (cancelHeadset) {
        headsetTimer->cancelTimeout();
        headsetDetectPending = false;
        headsetDetectActive = false;
        if (!codecProbing)
            codec.micBias(false);
    }
    if (codecProbing) {
        codecOn = false;
        wantReleaseApe = releaseWhenOff;
        return;
    }
    wantReleaseApe = releaseWhenOff;
    const bool keepBias = headsetDetectPending || headsetDetectActive;
    codecSeq.setTarget(keepBias, false, rt5639::kRouteNone);
    codecSeq.reconcile();
    if (codecSeq.isOff()) {
        codecNowOff();
        return;
    }
    if (!SwitchRT5639::answering()) {
        codecSeq.reset();
        codecNowOff();
    }
}

void SwitchAudio::codecUnmute()
{
    if (!__atomic_load_n(&control->state, __ATOMIC_ACQUIRE) || pauseRampPending)
        return;
    wantUnmuted = true;
    if (codec.isMuted() && !unmuteTimerArmed) {
        unmuteTimerArmed = true;
        unmuteTimer->setTimeoutMS(switch_audio::kCodecUnmuteSettleMS);
    }
}

void SwitchAudio::codecMute()
{
    unmuteTimer->cancelTimeout();
    unmuteTimerArmed = false;
    wantUnmuted = false;
    if (pauseRampPending) {
        pauseTimer->cancelTimeout();
        pauseRampPending = false;
    }
    if (!codecProbing) {
        codec.mute(true);
        if (codecApeHeld && apeGate.powered())
            drainCodecQueue(50);
    }
}

void SwitchAudio::codecPause()
{
    unmuteTimer->cancelTimeout();
    unmuteTimerArmed = false;
    wantUnmuted = false;
    if (codecOn && rampMvcMute()) {
        pauseRampPending = true;
        pauseTimer->setTimeoutMS(switch_audio::kCodecPauseRampMS);
        return;
    }
    pauseTimer->cancelTimeout();
    pauseRampPending = false;
    if (!codecProbing)
        codec.mute(true);
    if (codecOn || codec.biasIsOn() || !codecSeq.isOff())
        idleTimer->setTimeoutMS(kIdleMS);
}

void SwitchAudio::codecRouteSync()
{
    const rt5639::Route want = wantedRoute();
    const uint32_t nextAbi = routeToAbi(want);
    const uint32_t prevAbi = __atomic_exchange_n(&control->active_route, nextAbi, __ATOMIC_ACQ_REL);
    if (codecOn && !codecProbing && (!codecSeq.isRouteSettled() || codecSeq.activeRoute() != want)) {
        if (__atomic_load_n(&control->state, __ATOMIC_ACQUIRE) && !pauseRampPending)
            wantUnmuted = true;
        codecSeq.setTarget(true, true, want);
        codecSeq.reconcile();
        return;
    }
    if (prevAbi != nextAbi)
        reconfigureOpeForRoute();
    applyMvcLive(false);
}

void SwitchAudio::syncHeadphoneAnalog()
{
    const uint32_t att = __atomic_load_n(&headphoneAttenuationMdB, __ATOMIC_RELAXED);
    const bool muted = att > SWITCH_AUDIO_HEADPHONE_RANGE_MDB;
    uint8_t hpReg = 8;
    int32_t mvcMdB = 0;
    switch_audio_hp_stage_split(att, &hpReg, &mvcMdB);
    (void)mvcMdB;
    codec.setHeadphoneAnalog(hpReg, muted);
}

IOReturn SwitchAudio::codecGated(OSObject *owner, void *step, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff || self->codecAsleep)
        return kIOReturnSuccess;
    const auto action = static_cast<CodecStep>(reinterpret_cast<uintptr_t>(step));
    if (self->codecQuiescing && action != kCodecMute && action != kCodecIdleNow)
        return kIOReturnSuccess;
    switch (action) {
    case kCodecPowerUp:
        self->codecPowerUp();
        break;
    case kCodecUnmute:
        self->codecUnmute();
        break;
    case kCodecMute:
        self->codecMute();
        break;
    case kCodecPause:
        self->codecPause();
        break;
    case kCodecIdleNow:
        self->idleTimer->cancelTimeout();
        if (!__atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE)) {
            if (self->codec.biasIsOn())
                tegra_gpio_check_delivery(kCodecIrq, "SwitchAudio");
            self->codecPowerDown(true, true);
        }
        break;
    case kCodecHeadphoneLevel:
        self->syncHeadphoneAnalog();
        break;
    case kCodecNoMicrophone:
        self->captureCodec(false);
        if (!self->codecProbing)
            self->codec.micBias(false);
        self->publishJack();
        break;
    case kCodecCaptureOn:
        self->captureCodec(true);
        break;
    case kCodecCaptureOff:
        self->captureCodec(false);
        break;
    case kCodecRouteSync:
        self->codecRouteSync();
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}

void SwitchAudio::codecStep(CodecStep step)
{
    if (!codecGate || __atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return;
    codecGate->runAction(&SwitchAudio::codecGated, reinterpret_cast<void *>(step));
}

void SwitchAudio::codecSeqTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff)
        return;
    if (self->codec.probeTimerPending()) {
        self->codec.probeTimerFired();
        return;
    }
    self->codecSeq.timerFired();
}

void SwitchAudio::headsetDetectSettled(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (!self->headsetDetectActive || self->codecOff || self->codecQuiescing || self->codecProbing)
        return;
    if (!self->codec.readAsync(rt5639::IRQ_CTRL2, kCodecReadTagHeadset)) {
        self->headsetDetectActive = false;
        self->headset = false;
        if (!self->captureCodecOn)
            self->codec.micBias(false);
        self->publishJack();
    }
}

void SwitchAudio::codecUnmuteFired(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    self->unmuteTimerArmed = false;
    if (!__atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE) || !self->wantUnmuted || self->pauseRampPending ||
        self->codecOff || self->codecQuiescing || self->codecProbing)
        return;
    if (self->codecSeq.isRouteSettled())
        self->codec.mute(false);
}

void SwitchAudio::codecPauseFired(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (!self->pauseRampPending || self->codecOff || self->codecQuiescing)
        return;
    self->pauseRampPending = false;
    if (__atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE))
        return;
    if (!self->codecProbing)
        self->codec.mute(true);
    self->idleTimer->setTimeoutMS(kIdleMS);
    bool releaseStreamHold = false;
    if (self->gate)
        self->gate->runAction(&SwitchAudio::finishStopGated, &releaseStreamHold);
    if (releaseStreamHold)
        self->releaseApe();
}

void SwitchAudio::codecNoMicFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff || self->codecQuiescing)
        return;
    self->captureCodec(false);
    if (!self->codecProbing)
        self->codec.micBias(false);
    self->publishJack();
}

void SwitchAudio::codecIdle(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (__atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE) || self->codecOff || self->codecAsleep ||
        self->codecQuiescing)
        return;
    if (self->codecProbing || self->headsetDetectPending || self->headsetDetectActive) {
        self->idleTimer->setTimeoutMS(kIdleMS);
        return;
    }
    if (self->codec.biasIsOn())
        tegra_gpio_check_delivery(kCodecIrq, "SwitchAudio");
    self->codecPowerDown(false, true);
}

// PBB4 and PV6, both edges: wait for jack contacts to settle before probing the codec.
void SwitchAudio::jackEdge(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SwitchAudio *>(owner)->jackTimer->setTimeoutMS(kJackSettleMS);
}

void SwitchAudio::noteJack()
{
    headsetTimer->cancelTimeout();
    headsetDetectPending = false;
    headsetDetectActive = false;
    if (__atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE) && __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE)) {
        if (codec.biasIsOn()) {
            headsetDetectActive = true;
            codec.detectHeadsetBegin();
            headsetTimer->setTimeoutMS(switch_audio::kCodecHeadsetDetectMS);
        } else {
            headsetDetectPending = true;
            codecSeq.setWantBias(true);
        }
        if (!__atomic_load_n(&control->state, __ATOMIC_ACQUIRE))
            idleTimer->setTimeoutMS(kIdleMS);
        return;
    }
    headset = false;
    if (!captureCodecOn || !headset)
        codec.micBias(false);
    publishJack();
}

void SwitchAudio::publishJack()
{
    const bool plugged = __atomic_load_n(&jackIn, __ATOMIC_ACQUIRE);
    const bool capture = __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE);
    const uint32_t jack =
        (plugged ? SwitchAudioJackHeadphones : 0u) | (headset && capture ? SwitchAudioJackMicrophone : 0u);
    if (__atomic_load_n(&control->jack, __ATOMIC_ACQUIRE) == jack)
        return;
    __atomic_store_n(&control->jack, jack, __ATOMIC_RELEASE);
    messageClients(kIOMessageServicePropertyChange);
}

// Also the first reading, kJackSettleMS after codec probe completes; until then the jack counts as empty (the speaker).
void SwitchAudio::jackSettled(OSObject *owner, IOTimerEventSource *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff || self->codecAsleep || self->codecQuiescing || self->codecProbing ||
        __atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE) || !self->ensureCodecApe())
        return;
    if (!__atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE))
        self->idleTimer->setTimeoutMS(kIdleMS);
    (void)self->codec.readAsync(rt5639::INT_IRQ_ST, kCodecReadTagJack);
}

#if SWITCH_STATS_IO
IOReturn SwitchAudio::captureStatsGated(OSObject *owner, void *out, void *, void *, void *)
{
    auto *const audio = static_cast<SwitchAudio *>(owner);
    auto *const s = static_cast<StatsSnapshot *>(out);
    s->state = __atomic_load_n(&audio->control->state, __ATOMIC_ACQUIRE);
    s->frames = audio->statFrames;
    s->starts = audio->statStarts;
    s->underruns = audio->statUnderruns;
    s->peak = audio->statPeak;
    audio->statPeak = 0;
    s->ringPeakL = __atomic_exchange_n(&audio->statRingPeakL, 0u, __ATOMIC_RELAXED);
    s->ringPeakR = __atomic_exchange_n(&audio->statRingPeakR, 0u, __ATOMIC_RELAXED);
    s->ioCycles = audio->control->io_cycles;
    s->ioFrames = audio->control->io_frames;
    s->leadMin = audio->statLeadMin;
    s->lagMin = audio->statLagMin;
    s->lagMax = audio->statLagMax;
    audio->statLeadMin = INT64_MAX;
    audio->statLagMin = INT64_MAX;
    audio->statLagMax = INT64_MIN;
    if (!__atomic_load_n(&audio->hardwareLost, __ATOMIC_ACQUIRE) && !audio->hwBusy && audio->streamApeHeld &&
        audio->apeGate.powered()) {
        s->apeReadable = true;
        s->ahubActive = audio->ahubActive;
        s->sfcActive = audio->playbackSfcActive;
        s->admaStatus = switch_mmio_read32(audio->adma, CH_STATUS);
        s->admaXfer = switch_mmio_read32(audio->adma, CH_XFER_STATUS) & 0xffffu;
        s->i2sEn = switch_mmio_read32(audio->ahub, I2S_ENABLE);
        s->i2sRx = switch_mmio_read32(audio->ahub, I2S_RX_STATUS);
        s->admaifTx = switch_mmio_read32(audio->ahub, ADMAIF_TX_STATUS);
        if (audio->ahubActive) {
            using namespace switch_audio_ahub;
            mvcReadPeakChannels(audio->ahub, &s->mvcPeakL, &s->mvcPeakR);
            s->mvcErr = mvcReadConfigErr(audio->ahub);
            s->opeEn = switch_mmio_read32(audio->ahub, kOpe1Base + kOpeEnable) & 1u;
            s->peqEn = (switch_mmio_read32(audio->ahub, kPeq1Base + kPeqCfg) & kPeqCfgModeActive) ? 1u : 0u;
            s->mbdrcEn = (switch_mmio_read32(audio->ahub, kMbdrc1Base + kMbdrcCfg) & 0xfu) ? 1u : 0u;
        }
    }
    return kIOReturnSuccess;
}

void SwitchAudio::statsFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff || self->codecAsleep || self->codecQuiescing)
        return;
    StatsSnapshot snap;
    if (self->gate)
        self->gate->runAction(&SwitchAudio::captureStatsGated, &snap);

    const uint64_t moved = snap.frames - self->statFramesShown;
    const uint32_t starts = snap.starts - self->statStartsShown;
    if (self->statsShown && !snap.state && !self->codecOn && !starts && !moved) {
        self->statsArmed = false;
        return;
    }
    self->statsShown = true;
    self->statFramesShown = snap.frames;
    self->statStartsShown += starts;
    const uint64_t cycles = snap.ioCycles - self->statIoCyclesShown;
    const uint64_t written = snap.ioFrames - self->statIoFramesShown;
    self->statIoCyclesShown = snap.ioCycles;
    self->statIoFramesShown = snap.ioFrames;
    char lead[24] = "-";
    char lag[48] = "-";
    if (snap.leadMin != INT64_MAX)
        snprintf(lead, sizeof(lead), "%lld", static_cast<long long>(snap.leadMin));
    if (snap.lagMax != INT64_MIN) {
        snprintf(lag, sizeof(lag), "%lld..%lld", static_cast<long long>(snap.lagMin),
                 static_cast<long long>(snap.lagMax));
    }
    char apeBuf[224] = "ape off";
    if (snap.apeReadable) {
        snprintf(apeBuf, sizeof(apeBuf),
                 "ring %#x/%#x, ADMA %#x xfer %u, I2S en %u rx %#x, ADMAIF tx %#x, SFC %u, MVC peak %#x/%#x err %#x, "
                 "OPE %u/%u/%u",
                 snap.ringPeakL, snap.ringPeakR, snap.admaStatus, snap.admaXfer, snap.i2sEn, snap.i2sRx, snap.admaifTx,
                 snap.sfcActive ? 1u : 0u, snap.mvcPeakL, snap.mvcPeakR, snap.mvcErr, snap.opeEn, snap.peqEn,
                 snap.mbdrcEn);
    }
    uint16_t irqSt = 0, pwrDig1 = 0, pwrAnlg1 = 0, pwrMixer = 0, pwrVol = 0, spkVol = 0, hpVol = 0, dacVol = 0,
             spoL = 0, spoR = 0, clsD = 0;
    if (self->codecApeHeld && self->apeGate.powered() && !self->codecProbing && !self->codec.busy() &&
        SwitchRT5639::answering()) {
        irqSt = SwitchRT5639::read(rt5639::INT_IRQ_ST);
        pwrDig1 = SwitchRT5639::read(rt5639::PWR_DIG1);
        pwrAnlg1 = SwitchRT5639::read(rt5639::PWR_ANLG1);
        pwrMixer = SwitchRT5639::read(rt5639::PWR_MIXER);
        pwrVol = SwitchRT5639::read(rt5639::PWR_VOL);
        spkVol = SwitchRT5639::read(rt5639::SPK_VOL);
        hpVol = SwitchRT5639::read(rt5639::HP_VOL);
        dacVol = SwitchRT5639::read(rt5639::DAC1_DIG_VOL);
        spoL = SwitchRT5639::read(rt5639::SPO_L_MIXER);
        spoR = SwitchRT5639::read(rt5639::SPO_R_MIXER);
        clsD = SwitchRT5639::read(rt5639::CLS_D_OUT);
    }
    static const char *const routes[] = {"none", "speaker", "headphones"};
    char line[640];
    snprintf(line, sizeof(line),
             "SwitchAudio stats: run %u starts %u moved %llu under %u peak %d io %llu x %llu f lead %s lag %s us | "
             "%s | jack %s st %#x pv6 %d, %s | codec %04x %04x %04x %04x vol %04x %04x dac %04x spo %04x/%04x clsd "
             "%04x",
             snap.state, starts, moved, snap.underruns, snap.peak, cycles, cycles ? written / cycles : 0, lead, lag,
             apeBuf, __atomic_load_n(&self->jackIn, __ATOMIC_ACQUIRE) ? "in" : "out", irqSt,
             tegra_gpio_read(kJackDetect), routes[self->codec.route()], pwrDig1, pwrAnlg1, pwrMixer, pwrVol, spkVol,
             hpVol, dacVol, spoL, spoR, clsD);
    os_log(OS_LOG_DEFAULT, "%s", line);  // log only, never the boot console
    sender->setTimeoutMS(kStatsMS);
}

void SwitchAudio::statsResume()
{
    if (!statsTimer || statsArmed)
        return;
    statsArmed = true;
    statsTimer->setTimeoutMS(kStatsMS);
}
#endif

void SwitchAudio::codecStart()
{
    codecSeq.init(&codec, CodecSeqHost{this});
    codecLoop = IOWorkLoop::workLoop();
    codecGate = codecLoop ? IOCommandGate::commandGate(this) : nullptr;
    jackTimer = codecGate ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::jackSettled) : nullptr;
    idleTimer = jackTimer ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::codecIdle) : nullptr;
    codecTimer = idleTimer ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::codecSeqTimerFired) : nullptr;
    headsetTimer =
        codecTimer ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::headsetDetectSettled) : nullptr;
    unmuteTimer = headsetTimer ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::codecUnmuteFired) : nullptr;
    pauseTimer = unmuteTimer ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::codecPauseFired) : nullptr;
    codecEvent =
        pauseTimer ? IOInterruptEventSource::interruptEventSource(this, &SwitchAudio::codecNoMicFired) : nullptr;
    codecI2cEvent =
        codecEvent ? IOInterruptEventSource::interruptEventSource(this, &SwitchAudio::codecI2cDone) : nullptr;
    if (!codecI2cEvent || codecLoop->addEventSource(codecGate) != kIOReturnSuccess ||
        codecLoop->addEventSource(jackTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(idleTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(codecTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(headsetTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(unmuteTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(pauseTimer) != kIOReturnSuccess ||
        codecLoop->addEventSource(codecEvent) != kIOReturnSuccess ||
        codecLoop->addEventSource(codecI2cEvent) != kIOReturnSuccess) {
        panic("SwitchAudio: codec work loop setup failed");
    }
    codecI2cEvent->enable();
    // PV6 sits directly on the headphone-detect net so idle jack edges wake us even with APE/PLLA/AUD_MCLK gated off.
    // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): TegraGPIO keeps its nubs; this reference is not ours
    IOService *const pv6Nub = tegra_gpio_interrupt_nub(kJackDetect, TEGRA_GPIO_EDGE_BOTH);
    pv6Source =
        pv6Nub ? IOInterruptEventSource::interruptEventSource(this, &SwitchAudio::jackEdge, pv6Nub, 0) : nullptr;
    if (!pv6Source || codecLoop->addEventSource(pv6Source) != kIOReturnSuccess) {
        panic("SwitchAudio: cannot attach jack-detect GPIO (GPIO %u, PV6)", kJackDetect);
    }
    // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): TegraGPIO keeps its nubs; this reference is not ours
    IOService *const nub = tegra_gpio_interrupt_nub(kCodecIrq, TEGRA_GPIO_EDGE_BOTH);
    jackSource = nub ? IOInterruptEventSource::interruptEventSource(this, &SwitchAudio::jackEdge, nub, 0) : nullptr;
    if (!jackSource || codecLoop->addEventSource(jackSource) != kIOReturnSuccess) {
        panic("SwitchAudio: cannot attach the RT5639 IRQ (GPIO %u, PBB4)", kCodecIrq);
    }
#if SWITCH_STATS_IO
    statsTimer = IOTimerEventSource::timerEventSource(this, &SwitchAudio::statsFired);
    if (!statsTimer || codecLoop->addEventSource(statsTimer) != kIOReturnSuccess)
        panic("SwitchAudio: stats timer setup failed");
#endif
    SwitchRT5639Callbacks cb;
    cb.ctx = this;
    cb.armProbeTimer = [](void *ctx, uint32_t ms) {
        static_cast<SwitchAudio *>(ctx)->codecTimer->setTimeoutMS(ms);
    };
    cb.cancelProbeTimer = [](void *ctx) {
        static_cast<SwitchAudio *>(ctx)->codecTimer->cancelTimeout();
    };
    cb.onProbeDone = [](void *ctx, bool ok) {
        static_cast<SwitchAudio *>(ctx)->codecProbeDone(ok);
    };
    cb.onReadDone = [](void *ctx, uint16_t tag, uint16_t value, bool ok) {
        static_cast<SwitchAudio *>(ctx)->codecReadDone(tag, value, ok);
    };
    cb.onQueueDrained = [](void *ctx) {
        static_cast<SwitchAudio *>(ctx)->codecQueueDrained();
    };
    codec.initAsync(cb, codecI2cEvent);
    codecGate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        static_cast<SwitchAudio *>(owner)->startCodecProbe(false);
        return kIOReturnSuccess;
    });
}

void SwitchAudio::codecQuiesce(bool powerOffCodec)
{
    codecQuiescing = true;
    jackSource->disable();
    pv6Source->disable();
    codecEvent->disable();
    jackTimer->cancelTimeout();
    idleTimer->cancelTimeout();
    headsetTimer->cancelTimeout();
    unmuteTimer->cancelTimeout();
    pauseTimer->cancelTimeout();
    codecTimer->cancelTimeout();
    deferredSeqTimerMs = 0;
    unmuteTimerArmed = false;
    headsetDetectPending = false;
    headsetDetectActive = false;
#if SWITCH_STATS_IO
    if (statsTimer)
        statsTimer->cancelTimeout();
#endif
    if (pauseRampPending) {
        pauseRampPending = false;
        bool releaseStreamHold = false;
        if (gate)
            gate->runAction(&SwitchAudio::finishStopGated, &releaseStreamHold);
        if (releaseStreamHold)
            releaseApe();
    }
    const bool wasProbing = codecProbing;
    const switch_audio::CodecPhase prevPhase = codecSeq.phase();
    codecProbing = false;
    const bool canTalk = !wasProbing && SwitchRT5639::answering() && codecApeHeld && apeGate.powered();
    if (canTalk) {
        // Let any queued kCodecMute write land before ramping down output amplifiers and dropping PZ4.
        drainCodecQueue(50);
    } else {
        codec.cancelPending();
    }
    codecSeq.reset();
    if (canTalk) {
        const auto settle = [this](uint32_t ms) {
            drainCodecQueue(50);
            uint64_t deadline = 0;
            clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
            uint32_t settleToken = 0;
            while (mach_absolute_time() < deadline) {
                if (codecGate->commandSleep(&settleToken, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                    break;
            }
        };
        if (codec.route() == rt5639::kRouteSpeaker || prevPhase == switch_audio::CodecPhase::kSpkUpWaitUnmute ||
            prevPhase == switch_audio::CodecPhase::kSpkDownWait) {
            codec.speakerRouteDownBegin();
            settle(switch_audio::kCodecSpeakerDownMS);
            codec.speakerRouteDownFinish();
        } else if (codec.route() == rt5639::kRouteHeadphones || prevPhase == switch_audio::CodecPhase::kHpUpWaitDepop ||
                   prevPhase == switch_audio::CodecPhase::kHpDownWait) {
            codec.headphoneRouteDownBegin();
            settle(switch_audio::kCodecHeadphoneDownMS);
            codec.headphoneRouteDownFinish();
        } else if (prevPhase == switch_audio::CodecPhase::kSpkUpWaitClassD) {
            codec.speakerRouteDownEarly();
        } else if (prevPhase == switch_audio::CodecPhase::kHpUpWaitAmp) {
            codec.headphoneRouteDownEarly();
        }
        if (captureCodecOn)
            codec.powerCaptureOff();
        if (powerOffCodec) {
            codec.powerOff();
            settle(switch_audio::kCodecBiasOffMS);
        } else if (codec.biasIsOn() || codec.route() != rt5639::kRouteNone) {
            codec.biasOff();
            drainCodecQueue(50);
        } else {
            drainCodecQueue(50);
        }
    }
    codec.cancelPending();
    codecOn = false;
    captureCodecOn = false;
    wantCaptureCodec = false;
    wantUnmuted = false;
    bootPrecharge = false;
    wantReleaseApe = false;
    releaseCodecApe();
}

IOReturn SwitchAudio::codecSleepGated(OSObject *owner, void *entering, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff)
        return kIOReturnSuccess;
    if (entering) {
        self->codecAsleep = true;
        self->codecQuiesce(true);
        SwitchRT5639::disablePower();
        return kIOReturnSuccess;
    }
    self->codecAsleep = false;
    self->codecQuiescing = false;
    if (__atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;
    if (!self->ensureCodecApe())
        return kIOReturnSuccess;
    self->codecSeq.reset();
    self->captureCodecOn = false;
    self->lastAppliedOpeRoute = rt5639::kRouteNone;
    const uint32_t state = __atomic_load_n(&self->control->state, __ATOMIC_ACQUIRE);
    self->codecOn = state != 0u;
    self->wantUnmuted = state != 0u;
    self->wantCaptureCodec =
        (state & SwitchAudioInputRunning) != 0u && __atomic_load_n(&self->tegraCapture, __ATOMIC_ACQUIRE);
    self->syncHeadphoneAnalog();
    self->startCodecProbe(false);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::codecShutdownGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->codecOff)
        return kIOReturnSuccess;
    self->codecQuiesce(true);
    SwitchRT5639::disablePower();
    self->codecOff = true;
    self->codecGate->commandWakeup(&self->codecSeq, false);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::setHeadphoneLevel(uint64_t attenuationMdB)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    const bool muted = attenuationMdB > SWITCH_AUDIO_HEADPHONE_RANGE_MDB;
    const uint32_t stored = muted ? UINT32_MAX : static_cast<uint32_t>(attenuationMdB);
    const uint32_t prev = __atomic_exchange_n(&headphoneAttenuationMdB, stored, __ATOMIC_RELAXED);
    if (!tegra)
        return kIOReturnSuccess;
    applyMvcLive(false);
    const bool prevMuted = prev > SWITCH_AUDIO_HEADPHONE_RANGE_MDB;
    uint8_t prevHpReg = 8;
    uint8_t nextHpReg = 8;
    int32_t mvcMdB = 0;
    switch_audio_hp_stage_split(prev, &prevHpReg, &mvcMdB);
    switch_audio_hp_stage_split(stored, &nextHpReg, &mvcMdB);
    (void)mvcMdB;
    if (nextHpReg != prevHpReg || muted != prevMuted)
        codecStep(kCodecHeadphoneLevel);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::setSpeakerLevel(uint64_t attenuationMdB)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    const uint32_t stored =
        attenuationMdB > SWITCH_AUDIO_SPEAKER_RANGE_MDB ? UINT32_MAX : static_cast<uint32_t>(attenuationMdB);
    __atomic_store_n(&speakerAttenuationMdB, stored, __ATOMIC_RELAXED);
    if (!tegra)
        return kIOReturnSuccess;
    applyMvcLive(false);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::setMute(bool muted)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    __atomic_store_n(&outputMuted, muted, __ATOMIC_RELAXED);
    __atomic_store_n(&control->muted, muted ? 1u : 0u, __ATOMIC_RELEASE);
    if (!tegra)
        return kIOReturnSuccess;
    applyMvcLive(false);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::setRoute(uint32_t route)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    if (route > SwitchAudioRouteHeadphones)
        return kIOReturnBadArgument;
    __atomic_store_n(&requestedRoute, route, __ATOMIC_RELEASE);
    if (!tegra) {
        __atomic_store_n(&control->active_route, route, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    codecStep(kCodecRouteSync);
    return kIOReturnSuccess;
}
