// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchAudio: Tegra APE playback/capture pipeline, ADMA periods, interrupts, and hardware timestamps.
#include "SwitchAudioDriver.h"

using namespace switch_audio_hw;

namespace {
// Combined AHUB playback FIFO prefill across ADMA, ADMAIF1, MIXER1, SFC1, MVC1, OPE1, and I2S1 (~4.5 ms at 44.1 kHz).
// Shifting the initial anchor backward keeps hw_host_time <= mach_absolute_time() while avoiding a period-0 step.
constexpr uint32_t kAhubFifoPrefillFrames = 198u;

struct RequestArgs {
    uint32_t selector;
    bool hasApeHold;
    bool takeStreamHold;
    bool releaseStreamHold;
};

bool applyStreamSelector(uint32_t was, uint32_t selector, uint32_t *next)
{
    switch (selector) {
    case SwitchAudioStartOutput:
        *next = was | SwitchAudioOutputRunning;
        return true;
    case SwitchAudioStopOutput:
        *next = was & ~static_cast<uint32_t>(SwitchAudioOutputRunning);
        return true;
    case SwitchAudioStartInput:
        *next = was | SwitchAudioInputRunning;
        return true;
    case SwitchAudioStopInput:
        *next = was & ~static_cast<uint32_t>(SwitchAudioInputRunning);
        return true;
    default:
        return false;
    }
}
}  // namespace

void SwitchAudio::tick(OSObject *owner, IOTimerEventSource *source)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (!self->control->state)
        return;
    self->advance();
    source->setTimeoutMS(kTickMS);
}

void SwitchAudio::publishHwAnchor(uint64_t sampleTime, uint64_t hostTime, bool bumpSeed)
{
    const uint32_t seq = __atomic_load_n(&control->hw_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&control->hw_seq, seq + 1, __ATOMIC_RELEASE);
    // Order the odd sequence store before payload updates on ARM64 so EL0 readers never observe a torn snapshot.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&control->hw_sample_time, sampleTime, __ATOMIC_RELAXED);
    __atomic_store_n(&control->hw_host_time, hostTime, __ATOMIC_RELAXED);
    if (bumpSeed) {
        __atomic_store_n(&control->hw_seed, __atomic_load_n(&control->hw_seed, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&control->hw_seq, seq + 2, __ATOMIC_RELEASE);
}

int32_t SwitchAudio::desiredMvcMdB() const
{
    if (wantedRoute() == rt5639::kRouteHeadphones) {
        uint8_t reg = 0;
        int32_t mvcMdB = 0;
        switch_audio_hp_stage_split(__atomic_load_n(&headphoneAttenuationMdB, __ATOMIC_RELAXED), &reg, &mvcMdB);
        return mvcMdB;
    }
    const uint32_t atten = __atomic_load_n(&speakerAttenuationMdB, __ATOMIC_RELAXED);
    return atten > SWITCH_AUDIO_SPEAKER_RANGE_MDB ? -120000 : -static_cast<int32_t>(atten);
}

void SwitchAudio::applyMvcLiveUnlocked(bool immediate)
{
    if (__atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !streamApeHeld || !apeGate.powered() || !ahubActive ||
        ahubDraining)
        return;
    const rt5639::Route route = wantedRoute();
    const bool muted =
        __atomic_load_n(&outputMuted, __ATOMIC_RELAXED) ||
        (route == rt5639::kRouteHeadphones
             ? __atomic_load_n(&headphoneAttenuationMdB, __ATOMIC_RELAXED) > SWITCH_AUDIO_HEADPHONE_RANGE_MDB
             : __atomic_load_n(&speakerAttenuationMdB, __ATOMIC_RELAXED) > SWITCH_AUDIO_SPEAKER_RANGE_MDB);
    (void)switch_audio_ahub::mvcSetVolume(ahub, desiredMvcMdB(), muted, immediate);
}

void SwitchAudio::applyMvcLive(bool immediate)
{
    if (!tegra || !loop || !gate || __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !apeGate.powered())
        return;
    if (!loop->inGate()) {
        const IOCommandGate::Action thunk = [](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
            static_cast<SwitchAudio *>(owner)->applyMvcLive(arg != nullptr);
            return kIOReturnSuccess;
        };
        gate->runAction(thunk, reinterpret_cast<void *>(static_cast<uintptr_t>(immediate ? 1u : 0u)));
        return;
    }
    const HwTransitionGuard guard(this);
    applyMvcLiveUnlocked(immediate);
}

bool SwitchAudio::rampMvcMute()
{
    if (!tegra || !loop || !gate || __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !apeGate.powered())
        return false;
    bool ramped = false;
    const IOCommandGate::Action thunk = [](OSObject *owner, void *out, void *, void *, void *) -> IOReturn {
        auto *const self = static_cast<SwitchAudio *>(owner);
        const HwTransitionGuard guard(self);
        if (__atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE) || !self->streamApeHeld ||
            !self->apeGate.powered() || !self->ahubActive)
            return kIOReturnSuccess;
        const bool ok = switch_audio_ahub::mvcSetVolume(self->ahub, -120000, true, false);
        if (ok)
            self->ahubDraining = true;
        *static_cast<bool *>(out) = ok;
        return kIOReturnSuccess;
    };
    gate->runAction(thunk, &ramped);
    return ramped;
}

IOReturn SwitchAudio::finishStopGated(OSObject *owner, void *releaseOut, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const HwTransitionGuard guard(self);
    if (self->ahubDraining && !self->control->state) {
        self->ahubDraining = false;
        self->tegraStop();
        if (self->streamApeHeld) {
            self->streamApeHeld = false;
            if (releaseOut)
                *static_cast<bool *>(releaseOut) = true;
        }
    }
    return kIOReturnSuccess;
}

// Per TRM Ch. 23.2.12, OPE1 cannot change live; pause ADMA ch0 briefly while disabling and re-enabling it.
void SwitchAudio::reconfigureOpeForRoute()
{
    if (!tegra || !loop || !gate || __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !apeGate.powered())
        return;
    if (!loop->inGate()) {
        const IOCommandGate::Action thunk = [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<SwitchAudio *>(owner)->reconfigureOpeForRoute();
            return kIOReturnSuccess;
        };
        gate->runAction(thunk);
        return;
    }
    const HwTransitionGuard guard(this);
    if (__atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !streamApeHeld || !apeGate.powered() || !ahubActive ||
        ahubDraining)
        return;
    switch_mmio_write32(adma, CH_CTRL, kChCtrl[kChOut] | 1u);
    (void)waitMmio(adma, CH_STATUS, 1u << 1, 1u << 1, 1000);
    if (!switch_audio_ahub::opeStop(ahub))
        IOLog("SwitchAudio: OPE1 did not stop during route switch\n");
    if (!switch_audio_ahub::opeConfigure(ahub, clock->rate, wantedRoute() == rt5639::kRouteSpeaker,
                                         SWITCH_AUDIO_OUT_CHANNELS)) {
        IOLog("SwitchAudio: OPE1 reconfigure failed during route switch\n");
    }
    switch_audio_ahub::opeEnable(ahub);
    switch_mmio_write32(adma, CH_CTRL, kChCtrl[kChOut]);
}

void SwitchAudio::tegraStart()
{
    if (__atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !streamApeHeld || !apeGate.powered())
        return;
    switch_audio_sample_t *const out = ring(SwitchAudioMemoryOutput);
    bzero(out, kOutBytes);
    switch_dcache_clean(out, kOutBytes);
    __atomic_store_n(&control->out_frames, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&control->in_frames, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&control->in_anchor, SWITCH_AUDIO_NO_CAPTURE, __ATOMIC_RELEASE);
    __atomic_store_n(&control->out_written, 0, __ATOMIC_RELEASE);

    switch_mmio_write32(ahub, I2S_CTRL, kI2sCtrl);
    switch_mmio_write32(ahub, I2S_ENABLE, 1);
    switch_mmio_write32(ahub, I2S_TIMING, kI2sTiming);
    switch_mmio_write32(ahub, I2S_RX_CTRL, kI2sDataOffset);
    switch_mmio_write32(ahub, I2S_TX_CTRL, kI2sDataOffset);
    switch_mmio_write32(ahub, I2S_RX_CIF, switch_audio_i2s_rx_cif());
    switch_mmio_write32(ahub, I2S_TX_CIF, switch_audio_i2s_tx_cif());
    // Reset both I2S directions up front: a later TX reset clears I2S_CTRL under active playback.
    i2sSoftReset(I2S_RX_SOFT_RESET, "I2S1 RX");
    if (__atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE))
        i2sSoftReset(I2S_TX_SOFT_RESET, "I2S1 TX");

    playbackSfcActive = clientRate != clock->rate;
    switch_audio_ahub::xbarRoutePlayback(ahub, playbackSfcActive);
    const rt5639::Route route = wantedRoute();
    const bool muted =
        __atomic_load_n(&outputMuted, __ATOMIC_RELAXED) ||
        (route == rt5639::kRouteHeadphones
             ? __atomic_load_n(&headphoneAttenuationMdB, __ATOMIC_RELAXED) > SWITCH_AUDIO_HEADPHONE_RANGE_MDB
             : __atomic_load_n(&speakerAttenuationMdB, __ATOMIC_RELAXED) > SWITCH_AUDIO_SPEAKER_RANGE_MDB);
    if (!switch_audio_ahub::opeConfigure(ahub, clock->rate, route == rt5639::kRouteSpeaker, SWITCH_AUDIO_OUT_CHANNELS))
        panic("SwitchAudio: OPE1 configure failed");
    if (!switch_audio_ahub::mvcConfigure(ahub, SWITCH_AUDIO_OUT_CHANNELS, desiredMvcMdB(), muted))
        panic("SwitchAudio: MVC1 configure failed");
    if (playbackSfcActive && !switch_audio_ahub::sfcConfigure(ahub, switch_audio_ahub::kSfc1Base, clientRate,
                                                              clock->rate, SWITCH_AUDIO_OUT_CHANNELS)) {
        panic("SwitchAudio: SFC1 configure failed (%u -> %u Hz)", clientRate, clock->rate);
    }
    if (!switch_audio_ahub::mixerConfigure(ahub, SWITCH_AUDIO_OUT_CHANNELS))
        panic("SwitchAudio: MIXER1 configure failed");
    softReset(ADMAIF_TX_SOFT_RESET, "ADMAIF1 TX");
    softReset(ADMAIF_RX_SOFT_RESET, "ADMAIF1 RX");
    switch_mmio_write32(ahub, ADMAIF_TX_CIF, switch_audio_admaif_cif(SWITCH_AUDIO_OUT_CHANNELS));
    programChannel(kChOut);

    // TRM Ch. 23.2.1.1: enable AHUB playback chain strictly tail-to-source before starting ADMA ch0.
    switch_mmio_write32(ahub, I2S_RX_ENABLE, 1);
    switch_audio_ahub::opeEnable(ahub);
    switch_audio_ahub::mvcEnable(ahub);
    if (playbackSfcActive)
        switch_audio_ahub::sfcEnable(ahub, switch_audio_ahub::kSfc1Base);
    switch_audio_ahub::mixerEnable(ahub);
    switch_mmio_write32(ahub, ADMAIF_TX_ENABLE, 1);

    switch_mmio_write32(adma, GLOBAL_CG, 0);
    const uint64_t anchorHost = mach_absolute_time();
    control->anchor_host = anchorHost;
    switch_mmio_write32(adma, CH_CMD, 1);
    switch_mmio_write32(adma, GLOBAL_CG, 7);
    __atomic_store_n(&ahubActive, true, __ATOMIC_RELEASE);
    const uint64_t linkTicksQ32 = switch_audio_clock_ticks_per_frame_q32(hz, 38400000, *clock);
    const uint64_t prefillTicks = (static_cast<uint64_t>(kAhubFifoPrefillFrames) * linkTicksQ32) >> 32;
    publishHwAnchor(0, anchorHost > prefillTicks ? anchorHost - prefillTicks : 0, true);

    periods[kChOut] = 0;
    xferSeen[kChOut] = static_cast<uint16_t>(switch_mmio_read32(adma, CH_XFER_STATUS));
    graced = false;
    timer->setTimeoutMS(watchdogMS());
#if SWITCH_STATS_IO
    ++statStarts;
#endif
}

void SwitchAudio::programChannel(unsigned ch)
{
    const uint32_t base = ch * CH_STRIDE;
    switch_mmio_write32(adma, base + CH_CMD, 0);
    switch_mmio_write32(adma, base + CH_INT_CLEAR, 1);
    switch_mmio_write32(adma, base + CH_TC, ch == kChOut ? kOutPeriodBytes : kInPeriodBytes);
    switch_mmio_write32(adma, base + CH_CTRL, kChCtrl[ch]);
    switch_mmio_write32(adma, base + CH_SRC, ch == kChOut ? ringPA[SwitchAudioMemoryOutput] : 0);
    switch_mmio_write32(adma, base + CH_TRG, ch == kChOut ? 0 : ringPA[SwitchAudioMemoryInput]);
    switch_mmio_write32(adma, base + CH_FIFO_CTRL, kChFifo[ch]);
    switch_mmio_write32(adma, base + CH_CONFIG, kChConfig[ch]);
}

void SwitchAudio::captureStart()
{
    if (!__atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE) || captureRunning ||
        __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !streamApeHeld || !apeGate.powered())
        return;
    switch_audio_sample_t *const in = ring(SwitchAudioMemoryInput);
    bzero(in, kInBytes);
    switch_dcache_clean_invalidate(in, kInBytes);

    captureSfcActive = clientRate != clock->rate;
    switch_audio_ahub::xbarRouteCapture(ahub, captureSfcActive);
    if (captureSfcActive) {
        if (!switch_audio_ahub::sfcConfigure(ahub, switch_audio_ahub::kSfc2Base, clock->rate, clientRate,
                                             SWITCH_AUDIO_IN_CHANNELS)) {
            panic("SwitchAudio: SFC2 configure failed (%u -> %u Hz)", clock->rate, clientRate);
        }
        switch_audio_ahub::sfcEnable(ahub, switch_audio_ahub::kSfc2Base);
    }
    softReset(ADMAIF_RX_SOFT_RESET, "ADMAIF1 RX");
    switch_mmio_write32(ahub, ADMAIF_RX_CIF, switch_audio_admaif_cif(SWITCH_AUDIO_IN_CHANNELS));
    programChannel(kChIn);
    switch_mmio_write32(ahub, I2S_TX_ENABLE, 1);
    switch_mmio_write32(ahub, ADMAIF_RX_ENABLE, 1);
    captureStartFrame = nowFrame();
    __atomic_store_n(&control->in_frames, captureStartFrame, __ATOMIC_RELEASE);
    __atomic_store_n(&control->in_anchor, captureStartFrame, __ATOMIC_RELEASE);
    switch_mmio_write32(adma, GLOBAL_CG, 0);
    switch_mmio_write32(adma, kChIn * CH_STRIDE + CH_CMD, 1);
    switch_mmio_write32(adma, GLOBAL_CG, 7);
    periods[kChIn] = 0;
    xferSeen[kChIn] = static_cast<uint16_t>(switch_mmio_read32(adma, kChIn * CH_STRIDE + CH_XFER_STATUS));
    captureRunning = true;
}

void SwitchAudio::captureStop()
{
    if (!captureRunning)
        return;
    captureRunning = false;
    __atomic_store_n(&control->in_anchor, SWITCH_AUDIO_NO_CAPTURE, __ATOMIC_RELEASE);
    const uint32_t base = kChIn * CH_STRIDE;
    switch_mmio_write32(adma, base + CH_CMD, 0);
    if (!waitMmio(adma, base + CH_STATUS, 1, 0, 10000))
        panic("SwitchAudio: ADMA ch1 did not stop (STATUS %#x)", switch_mmio_read32(adma, base + CH_STATUS));
    switch_mmio_write32(adma, base + CH_INT_CLEAR, 1);
    stopUnit(ADMAIF_RX_ENABLE, ADMAIF_RX_STATUS, "ADMAIF1 RX");
    softReset(ADMAIF_RX_SOFT_RESET, "ADMAIF1 RX");
    if (captureSfcActive) {
        if (!switch_audio_ahub::sfcStop(ahub, switch_audio_ahub::kSfc2Base))
            panic("SwitchAudio: SFC2 did not stop");
        switch_audio_ahub::xbarRouteCapture(ahub, false);
        captureSfcActive = false;
    }
    stopUnit(I2S_TX_ENABLE, I2S_TX_STATUS, "I2S1 TX");
}

// TRM Ch. 23.2.1.1: stop AHUB playback chain strictly source-to-tail.
void SwitchAudio::tegraStop()
{
    timer->cancelTimeout();
    if (__atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE) || !streamApeHeld || !apeGate.powered())
        return;
    captureStop();
    if (!ahubActive)
        return;
    ahubStopping = true;
    switch_mmio_write32(adma, CH_CMD, 0);
    if (!waitMmio(adma, CH_STATUS, 1, 0, 10000))
        panic("SwitchAudio: ADMA ch0 did not stop (STATUS %#x)", switch_mmio_read32(adma, CH_STATUS));
    switch_mmio_write32(adma, CH_INT_CLEAR, 1);
    stopUnit(ADMAIF_TX_ENABLE, ADMAIF_TX_STATUS, "ADMAIF1 TX");
    softReset(ADMAIF_TX_SOFT_RESET, "ADMAIF1 TX");
    if (!switch_audio_ahub::mixerStop(ahub))
        panic("SwitchAudio: MIXER1 did not stop");
    if (playbackSfcActive) {
        if (!switch_audio_ahub::sfcStop(ahub, switch_audio_ahub::kSfc1Base))
            panic("SwitchAudio: SFC1 did not stop");
        switch_audio_ahub::xbarRoutePlayback(ahub, false);
        playbackSfcActive = false;
    }
    if (!switch_audio_ahub::mvcStop(ahub))
        panic("SwitchAudio: MVC1 did not stop");
    if (!switch_audio_ahub::opeStop(ahub))
        panic("SwitchAudio: OPE1 did not stop");
    stopUnit(I2S_RX_ENABLE, I2S_RX_STATUS, "I2S1 RX");
    switch_mmio_write32(ahub, I2S_ENABLE, 0);
    __atomic_store_n(&ahubActive, false, __ATOMIC_RELEASE);
    ahubStopping = false;
}

void SwitchAudio::playedPeriod()
{
    const uint64_t irqHost = mach_absolute_time();
    const uint64_t n = periods[kChOut]++;
    switch_audio_sample_t *const slot =
        ring(SwitchAudioMemoryOutput) + (n % kOutPeriods) * kOutPeriodFrames * SWITCH_AUDIO_OUT_CHANNELS;
    const uint64_t done = (n + 1) * kOutPeriodFrames;
    publishHwAnchor(done, irqHost, false);
    const uint64_t now = nowFrame();
    const uint64_t written = __atomic_load_n(&control->out_written, __ATOMIC_ACQUIRE);
#if DEVELOPMENT || DEBUG
    if ((control->state & SwitchAudioOutputRunning) && static_cast<int64_t>(written) - static_cast<int64_t>(done) < 0)
        ++statUnderruns;
#endif
#if SWITCH_STATS_IO
    if (statsTimer)
        notePlayed(slot, done);
#endif
    // The HAL accumulates into gOut via switch_audio_ring_mix (+=), so every running or written period must be zeroed
    // before the next lap; unwritten periods during post-stop drain are already clean zeros.
    if ((control->state & SwitchAudioOutputRunning) != 0u || written > n * kOutPeriodFrames) {
        bzero(slot, kOutPeriodBytes);
        switch_dcache_clean(slot, kOutPeriodBytes);
    }
    __atomic_store_n(&control->out_frames, done, __ATOMIC_RELEASE);
    if (done > now + kOutPeriodFrames) {
        panic("SwitchAudio: ADMA ch0 runs fast: %llu frames played at clock frame %llu (I2S %#x CTRL %#x TIMING %#x)",
              done, now, switch_mmio_read32(ahub, I2S_RX_STATUS), switch_mmio_read32(ahub, I2S_CTRL),
              switch_mmio_read32(ahub, I2S_TIMING));
    }
}

#if SWITCH_STATS_IO
void SwitchAudio::notePlayed(const switch_audio_sample_t *slot, uint64_t done)
{
    statFrames += kOutPeriodFrames;
    const bool settled = done > kSettlePeriods * kOutPeriodFrames;
    if (settled) {
        const int64_t lagTicks = static_cast<int64_t>(mach_absolute_time() - control->anchor_host) -
                                 static_cast<int64_t>((done / kOutPeriodFrames) * periodTicksQ16 >> 16);
        const int64_t lagUs = lagTicks * 1000000 / static_cast<int64_t>(hz);
        if (lagUs < statLagMin)
            statLagMin = lagUs;
        if (lagUs > statLagMax)
            statLagMax = lagUs;
    }
    if (!(control->state & SwitchAudioOutputRunning))
        return;
    uint32_t peakL = 0u;
    uint32_t peakR = 0u;
    for (uint32_t i = 0; i < kOutPeriodFrames; ++i) {
        const int64_t l = slot[2u * i];
        const int64_t r = slot[2u * i + 1u];
        const uint32_t absL = static_cast<uint32_t>(l < 0 ? -l : l);
        const uint32_t absR = static_cast<uint32_t>(r < 0 ? -r : r);
        if (absL > peakL)
            peakL = absL;
        if (absR > peakR)
            peakR = absR;
    }
    if (peakL > __atomic_load_n(&statRingPeakL, __ATOMIC_RELAXED))
        __atomic_store_n(&statRingPeakL, peakL, __ATOMIC_RELAXED);
    if (peakR > __atomic_load_n(&statRingPeakR, __ATOMIC_RELAXED))
        __atomic_store_n(&statRingPeakR, peakR, __ATOMIC_RELAXED);
    const int64_t lead =
        static_cast<int64_t>(__atomic_load_n(&control->out_written, __ATOMIC_ACQUIRE)) - static_cast<int64_t>(done);
    if (settled && lead < statLeadMin)
        statLeadMin = lead;
    const int peak = static_cast<int>(switch_audio_ahub::mvcReadPeak(ahub) >> 16);
    if (peak > statPeak)
        statPeak = peak;
}
#endif

void SwitchAudio::captureOff()
{
    const uint32_t in = kChIn * CH_STRIDE;
    const uint32_t id = kAgicAdma + kChIn;
    IOLog("SwitchAudio: headset microphone off for this boot: ADMA ch1 delivered no period in %llu frames "
          "(XFER %u STATUS %#x INT_STATUS %#x, ADMAIF RX %#x, I2S TX %#x)\n",
          nowFrame() - captureStartFrame, switch_mmio_read32(adma, in + CH_XFER_STATUS) & 0xffff,
          switch_mmio_read32(adma, in + CH_STATUS), switch_mmio_read32(adma, in + CH_INT_STATUS),
          switch_mmio_read32(ahub, ADMAIF_RX_STATUS), switch_mmio_read32(ahub, I2S_TX_STATUS));
    switch_mmio_write32(adma, in + CH_CMD, 0);
    switch_mmio_write32(adma, in + CH_INT_CLEAR, 1);
    switch_mmio_write32(agic, GICD_ICENABLER + 4 * (id / 32), 1u << (id % 32));
    switch_mmio_write32(ahub, ADMAIF_RX_ENABLE, 0);
    if (captureSfcActive) {
        switch_mmio_write32(ahub, switch_audio_ahub::kSfc2Base + switch_audio_ahub::kSfcEnable, 0);
        switch_audio_ahub::xbarRouteCapture(ahub, false);
        captureSfcActive = false;
    }
    switch_mmio_write32(ahub, I2S_TX_ENABLE, 0);
    __atomic_store_n(&tegraCapture, false, __ATOMIC_RELEASE);
    captureRunning = false;
    __atomic_store_n(&control->in_anchor, SWITCH_AUDIO_NO_CAPTURE, __ATOMIC_RELEASE);
    if (codecEvent)
        codecEvent->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchAudio::capturedPeriod()
{
    captureProven = true;
    const uint64_t n = periods[kChIn]++;
    switch_dcache_invalidate(
        ring(SwitchAudioMemoryInput) + (n % kInPeriods) * kInPeriodFrames * SWITCH_AUDIO_IN_CHANNELS, kInPeriodBytes);
    __atomic_store_n(&control->in_frames, captureStartFrame + (n + 1) * kInPeriodFrames, __ATOMIC_RELEASE);
}

void SwitchAudio::channelInterrupt(unsigned ch)
{
    const uint32_t base = ch * CH_STRIDE;
    const uint32_t status = switch_mmio_read32(adma, base + CH_INT_STATUS);
    if (status)
        switch_mmio_write32(adma, base + CH_INT_CLEAR, status);
    if (hwBusy || ahubStopping || (!control->state && !(ch == kChOut && ahubDraining)) ||
        (ch == kChIn && !captureRunning))
        return;
    const uint16_t xfer = static_cast<uint16_t>(switch_mmio_read32(adma, base + CH_XFER_STATUS));
    uint32_t done = static_cast<uint16_t>(xfer - xferSeen[ch]);
    xferSeen[ch] = xfer;
    if (done > (ch == kChOut ? kOutPeriods : kInPeriods)) {
        panic("SwitchAudio: ADMA ch%u completed %u periods in one interrupt (XFER_STATUS %#x): lost track", ch, done,
              xfer);
    }
    for (; done; --done)
        ch == kChOut ? playedPeriod() : capturedPeriod();
    if (ch != kChOut)
        return;
    graced = false;
    timer->setTimeoutMS(watchdogMS());
    if (!captureRunning)
        return;
    const uint64_t now = nowFrame();
    const uint64_t captured = periods[kChIn] * static_cast<uint64_t>(kInPeriodFrames);
    const uint64_t played = now > captureStartFrame ? now - captureStartFrame : 0;
    if (!captureProven && played > 2 * static_cast<uint64_t>(kOutPeriodFrames)) {
        captureOff();
        return;
    }
    if (played > captured + 2 * static_cast<uint64_t>(kOutPeriodFrames)) {
        const uint32_t in = kChIn * CH_STRIDE;
        const uint32_t id = kAgicAdma + kChIn;
        const uint32_t bit = 1u << (id % 32);
        const uint32_t word = 4 * (id / 32);
        panic("SwitchAudio: ADMA ch1 behind: %llu periods vs %llu, XFER %u seen %u INT_STATUS %#x STATUS %#x, AGIC "
              "pend %u, ADMAIF RX %#x I2S TX %#x",
              periods[kChIn], periods[kChOut], switch_mmio_read32(adma, in + CH_XFER_STATUS) & 0xffff, xferSeen[kChIn],
              switch_mmio_read32(adma, in + CH_INT_STATUS), switch_mmio_read32(adma, in + CH_STATUS),
              !!(switch_mmio_read32(agic, GICD_ISPENDR + word) & bit), switch_mmio_read32(ahub, ADMAIF_RX_STATUS),
              switch_mmio_read32(ahub, I2S_TX_STATUS));
    }
}

void SwitchAudio::cascadeFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->hwBusy || __atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE) || !self->streamApeHeld ||
        !self->apeGate.powered())
        return;
    const bool capture = __atomic_load_n(&self->tegraCapture, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t iar = switch_mmio_read32(self->agic, GICC_IAR);
        const uint32_t id = iar & 0x3ff;
        if (id >= 1020)
            break;
        if (id == kAgicAdma + kChOut || (capture && id == kAgicAdma + kChIn)) {
            self->channelInterrupt(id - kAgicAdma);
        } else {
            switch_mmio_write32(self->agic, GICD_ICENABLER + 4 * (id / 32), 1u << (id % 32));
            IOLog("SwitchAudio: AGIC interrupt %u is not ours, disabled\n", id);
        }
        switch_mmio_write32(self->agic, GICC_EOIR, iar);
    }
}

void SwitchAudio::watchdogFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    if (self->hwBusy) {
        if ((self->control->state || self->ahubDraining) && !self->ahubStopping &&
            !__atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE))
            sender->setTimeoutMS(self->watchdogMS());
        return;
    }
    if ((!self->control->state && !self->ahubDraining) || self->ahubStopping ||
        __atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE) || !self->streamApeHeld || !self->apeGate.powered())
        return;
    volatile uint8_t *const dma = self->adma, *const gic = self->agic;
    const uint32_t xfer = switch_mmio_read32(dma, CH_XFER_STATUS) & 0xffff;
    if (xfer != self->xferSeen[kChOut] && !self->graced) {
        self->graced = true;
        sender->setTimeoutMS(kGraceMS);
        return;
    }
    if (xfer != self->xferSeen[kChOut]) {
        char state[160];
        switch_interrupt_describe(kCascadeIntid, state, sizeof(state));
        const uint32_t id = kAgicAdma + kChOut;
        const uint32_t bit = 1u << (id % 32);
        const uint32_t word = 4 * (id / 32);
        panic("SwitchAudio: ADMA ch0 period interrupt lost: XFER %u seen %u INT_STATUS %#x, AGIC en %u pend %u act "
              "%u, %s",
              xfer, self->xferSeen[kChOut], switch_mmio_read32(dma, CH_INT_STATUS),
              !!(switch_mmio_read32(gic, GICD_ISENABLER + word) & bit),
              !!(switch_mmio_read32(gic, GICD_ISPENDR + word) & bit),
              !!(switch_mmio_read32(gic, GICD_ISACTIVER + word) & bit), state);
    }
    panic("SwitchAudio: ADMA ch0 stalled at period %llu: STATUS %#x TC_STATUS %#x, ADMAIF TX %#x, I2S RX %#x EN %#x",
          self->periods[kChOut], switch_mmio_read32(dma, CH_STATUS), switch_mmio_read32(dma, CH_TC_STATUS),
          switch_mmio_read32(self->ahub, ADMAIF_TX_STATUS), switch_mmio_read32(self->ahub, I2S_RX_STATUS),
          switch_mmio_read32(self->ahub, I2S_ENABLE));
}

IOReturn SwitchAudio::requestTegraGated(void *reqArg)
{
    auto *const args = static_cast<RequestArgs *>(reqArg);
    SwitchAudioControl *const c = control;
    const HwTransitionGuard guard(this);
    const uint32_t was = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
    uint32_t next = was;
    if (!applyStreamSelector(was, args->selector, &next))
        return kIOReturnBadArgument;
    const uint32_t actions = switch_audio_transition(was, next);
    const bool inactive = asleep || __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE);
    if (!inactive && (actions & SWITCH_AUDIO_HW_START) && !streamApeHeld && !args->hasApeHold)
        return kIOReturnNotReady;
    __atomic_store_n(&c->state, next, __ATOMIC_RELEASE);
    if (inactive)
        return kIOReturnSuccess;
    if (actions & SWITCH_AUDIO_HW_START) {
        if (ahubDraining || ahubActive) {
            ahubDraining = false;
            tegraStop();
        }
        if (!streamApeHeld) {
            streamApeHeld = true;
            args->takeStreamHold = true;
        }
        tegraStart();
    } else if (next && ahubDraining) {
        ahubDraining = false;
        applyMvcLiveUnlocked(false);
    }
    if (actions & SWITCH_AUDIO_CAPTURE_START)
        captureStart();
    if (actions & SWITCH_AUDIO_CAPTURE_STOP)
        captureStop();
    if ((actions & SWITCH_AUDIO_HW_STOP) && !ahubDraining) {
        tegraStop();
        if (streamApeHeld) {
            streamApeHeld = false;
            args->releaseStreamHold = true;
        }
    }
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::requestNullGated(uint32_t selector)
{
    SwitchAudioControl *const c = control;
    const uint32_t was = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
    uint32_t next = was;
    if (!applyStreamSelector(was, selector, &next))
        return kIOReturnBadArgument;
    if (selector == SwitchAudioStartOutput && !(was & SwitchAudioOutputRunning)) {
        bzero(ring(SwitchAudioMemoryOutput), kOutBytes);
        __atomic_store_n(&c->out_frames, nowFrame(), __ATOMIC_RELEASE);
    } else if (selector == SwitchAudioStartInput && !(was & SwitchAudioInputRunning)) {
        const uint64_t frame = nowFrame();
        __atomic_store_n(&c->in_frames, frame, __ATOMIC_RELEASE);
        __atomic_store_n(&c->in_anchor, frame, __ATOMIC_RELEASE);
    } else if (selector == SwitchAudioStopInput) {
        __atomic_store_n(&c->in_anchor, SWITCH_AUDIO_NO_CAPTURE, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&c->state, next, __ATOMIC_RELEASE);
    const uint32_t actions = switch_audio_transition(was, c->state);
    if (actions & SWITCH_AUDIO_HW_START)
        timer->setTimeoutMS(kTickMS);
    if (actions & SWITCH_AUDIO_HW_STOP)
        timer->cancelTimeout();
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::requestGated(OSObject *owner, void *reqArg, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    auto *const args = static_cast<RequestArgs *>(reqArg);
    return self->tegra ? self->requestTegraGated(args) : self->requestNullGated(args->selector);
}

// ASoC order: power APE & codec (muted) before I2S clocks/DMA start, then unmute; last stop mutes before clocks stop.
IOReturn SwitchAudio::request(uint32_t selector)
{
    if (selector > SwitchAudioStopInput)
        return kIOReturnBadArgument;
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    if (!requestLock || !gate || !control)
        return kIOReturnNotReady;
    const LockGuard lock(requestLock);
    if (!tegra) {
        RequestArgs args = {selector, false, false, false};
        return gate->runAction(&SwitchAudio::requestGated, &args);
    }
    const bool run = selector == SwitchAudioStartOutput || selector == SwitchAudioStartInput;
    const auto ps = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    const SwitchAudioRequestAction reqAction = switch_audio_request_action(ps, run);
    if (reqAction == SwitchAudioRequestAction::kRejectNotReady)
        return kIOReturnNotReady;
    if (reqAction == SwitchAudioRequestAction::kRealizeWakeThenProceed && !realizeWakeLocked())
        return kIOReturnNotReady;
    const uint32_t bit = (selector == SwitchAudioStartOutput || selector == SwitchAudioStopOutput)
                             ? SwitchAudioOutputRunning
                             : SwitchAudioInputRunning;
    const bool stoppingLast = !run && !(__atomic_load_n(&control->state, __ATOMIC_ACQUIRE) & ~bit);
    ApeHold hold(this);
    if (run) {
        if (!hold.acquire())
            return kIOReturnNotReady;
        codecStep(kCodecPowerUp);
    }
    if (selector == SwitchAudioStartInput) {
        codecStep(kCodecCaptureOn);
    } else if (selector == SwitchAudioStopInput) {
        codecStep(kCodecCaptureOff);
    }
    if (stoppingLast)
        codecStep(kCodecPause);
    RequestArgs args = {selector, run, false, false};
    const IOReturn result = gate->runAction(&SwitchAudio::requestGated, &args);
    if (args.takeStreamHold)
        hold.detach();
    if (args.releaseStreamHold)
        releaseApe();
    if (run && result == kIOReturnSuccess)
        codecStep(kCodecUnmute);
    return result;
}
