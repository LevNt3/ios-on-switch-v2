// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchAudio: kernel half of the Switch's iPadOS audio service (SwitchAudioAbi.h).
// Drives the Tegra210 APE pipeline (ADMAIF1 -> MIXER1 -> SFC1 -> MVC1 -> OPE1 -> I2S1 -> RT5639; capture
// I2S1 -> [SFC2] -> ADMAIF1) with runtime APE power-gating, or a timer-driven null backend under switch-no-audio.
#include "SwitchAudio.h"
#include "SwitchAudioDriver.h"
#include "../SwitchDisplayPort/SwitchDisplayPort.h"
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"

using namespace switch_audio_hw;

namespace {
struct SleepArgs {
    bool entering;
    bool apeReady;
    bool takeStreamHold;
    bool releaseStreamHold;
};

uint64_t timerHz()
{
    mach_timebase_info_data_t tb;
    clock_timebase_info(&tb);
    return 1000000000ULL * tb.denom / tb.numer;
}

void disableInterrupts(IOInterruptEventSource *const *sources, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (sources[i])
            sources[i]->disable();
    }
}

void cancelTimers(IOTimerEventSource *const *timers, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (timers[i])
            timers[i]->cancelTimeout();
    }
}

void removeSources(IOWorkLoop *workLoop, IOEventSource *const *sources, size_t count)
{
    if (!workLoop)
        return;
    for (size_t i = 0; i < count; ++i) {
        if (sources[i])
            workLoop->removeEventSource(sources[i]);
    }
}
}  // namespace

static SwitchAudio *gAudio;
static SwitchAudioSink gDisplaySink;

SwitchAudio *SwitchAudio::activeInstance()
{
    return __atomic_load_n(&gAudio, __ATOMIC_ACQUIRE);
}

// CoreAudio reads a 24 MHz host-clock constant from a read-only dyld shared cache page; rewrite it once to this
// board's timer frequency (19.2 MHz) and keep the page wired in hostClockWire so VM reclaim cannot evict and reset it.
IOReturn SwitchAudio::setHostClock(task_t task, uint64_t address)
{
    constexpr uint64_t kApple = 0x4176e36000000000ULL;  // 24000000.0
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    if (!task || task != current_task())
        return kIOReturnNotPermitted;
    if ((address & 7) || address < 0x180000000ULL || address >= 0x400000000ULL)
        return kIOReturnBadArgument;
    pmap_t const pmap = get_task_pmap(task);
    if (!pmap)
        return kIOReturnNotReadable;
    IOMemoryDescriptor *const wire = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!wire)
        return kIOReturnNoMemory;
    IOReturn result = wire->prepare();
    if (result != kIOReturnSuccess) {
        wire->release();
        return result;
    }
    uint64_t seen = 0;
    const uint64_t pa = copyin(address, &seen, sizeof(seen)) ? 0 : pmap_find_pa(pmap, address);
    const unsigned top = 63 - static_cast<unsigned>(__builtin_clzll(hz));
    const uint64_t ours = static_cast<uint64_t>(1023 + top) << 52 | ((hz << (52 - top)) & ((1ULL << 52) - 1));
    result = pa ? kIOReturnUnsupported : kIOReturnNotReadable;
    if (pa) {
        volatile uint64_t *const value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        if (*value == seen && (seen == kApple || seen == ours)) {
            *value = ours;
            __asm__ volatile("dsb sy" ::: "memory");
            result = kIOReturnSuccess;
        }
    }
    if (result == kIOReturnSuccess) {
        // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): ownership transfers to hostClockWire (released on replace/free)
        IOMemoryDescriptor *const prev = __atomic_exchange_n(&hostClockWire, wire, __ATOMIC_ACQ_REL);
        if (prev) {
            prev->complete();
            prev->release();
        }
        return kIOReturnSuccess;
    }
    wire->complete();
    wire->release();
    return result;
}

IOReturn SwitchAudio::sleepGated(OSObject *owner, void *sleepArg, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    auto *const args = static_cast<SleepArgs *>(sleepArg);
    const HwTransitionGuard guard(self);
    if (args->entering) {
        self->asleep = true;
        if (self->control->state || self->ahubDraining || self->ahubActive) {
            self->ahubDraining = false;
            self->tegraStop();
        }
        self->timer->cancelTimeout();
        if (self->streamApeHeld) {
            self->streamApeHeld = false;
            args->releaseStreamHold = true;
        }
        return kIOReturnSuccess;
    }
    self->asleep = false;
    if (__atomic_load_n(&self->hardwareLost, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;
    if (!args->apeReady) {
        __atomic_store_n(&self->hardwareLost, true, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    self->control->anchor_host = mach_absolute_time();
    if (self->control->state) {
        if (!self->streamApeHeld) {
            self->streamApeHeld = true;
            args->takeStreamHold = true;
        }
        self->tegraStart();
        if (self->control->state & SwitchAudioInputRunning)
            self->captureStart();
    }
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::shutdownGated(OSObject *owner, void *releaseOut, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const HwTransitionGuard guard(self);
    self->asleep = true;
    if (self->control->state || self->ahubDraining || self->ahubActive) {
        self->ahubDraining = false;
        self->tegraStop();
    }
    if (self->timer)
        self->timer->cancelTimeout();
    if (self->cascade)
        self->cascade->disable();
    if (self->streamApeHeld) {
        self->streamApeHeld = false;
        if (releaseOut)
            *static_cast<bool *>(releaseOut) = true;
    }
    __atomic_store_n(&self->hardwareLost, true, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::powerMessage(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    if (type == kIOMessageSystemWillPowerOff || type == kIOMessageSystemWillRestart)
        static_cast<SwitchAudio *>(target)->systemShutdown();
    return kIOReturnSuccess;
}

bool SwitchAudio::realizeWakeLocked()
{
    const auto cur = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    if (cur == SwitchAudioPowerState::kShuttingDown)
        return false;
    if (cur == SwitchAudioPowerState::kAwake)
        return true;
    apeGate.resume();
    __atomic_store_n(&powerState, static_cast<uint8_t>(SwitchAudioPowerState::kAwake), __ATOMIC_RELEASE);
    ApeHold resumeHold(this);
    const bool lost = __atomic_load_n(&hardwareLost, __ATOMIC_ACQUIRE);
    const bool apeReady = !lost && resumeHold.acquire();
    if (!lost && !apeReady) {
        IOLog("SwitchAudio: APE partition did not power on after sleep (PMC PWRGATE_STATUS %#x CLAMP %#x); audio "
              "off\n",
              switch_pmc_read(PWRGATE_STATUS), switch_pmc_read(CLAMP_STATUS));
    }
    SleepArgs args = {false, apeReady, false, false};
    gate->runAction(&SwitchAudio::sleepGated, &args);
    if (args.takeStreamHold)
        resumeHold.detach();
    codecGate->runAction(&SwitchAudio::codecSleepGated, nullptr);
    return apeReady;
}

void SwitchAudio::systemShutdown()
{
    displayShutdown();
    if (!tegra)
        return;
    const LockGuard lock(requestLock);
    const auto prev = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    if (prev == SwitchAudioPowerState::kShuttingDown)
        return;
    __atomic_store_n(&powerState, static_cast<uint8_t>(SwitchAudioPowerState::kShuttingDown), __ATOMIC_RELEASE);
    if (prev == SwitchAudioPowerState::kAwake)
        codecStep(kCodecMute);
    bool releaseStreamHold = false;
    gate->runAction(&SwitchAudio::shutdownGated, &releaseStreamHold);
    if (releaseStreamHold)
        releaseApe();
    codecGate->runAction(&SwitchAudio::codecShutdownGated);
    apeGate.drainAndSuspend();
}

void SwitchAudio::systemSuspend()
{
    displaySuspend();
    if (!tegra)
        return;
    const LockGuard lock(requestLock);
    const auto prev = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    if (prev == SwitchAudioPowerState::kShuttingDown || prev == SwitchAudioPowerState::kAsleep)
        return;
    __atomic_store_n(&powerState, static_cast<uint8_t>(SwitchAudioPowerState::kAsleep), __ATOMIC_RELEASE);
    if (prev == SwitchAudioPowerState::kDarkDeferred) {
        apeGate.drainAndSuspend();
        return;
    }
    codecStep(kCodecMute);
    SleepArgs args = {true, false, false, false};
    gate->runAction(&SwitchAudio::sleepGated, &args);
    if (args.releaseStreamHold)
        releaseApe();
    codecGate->runAction(&SwitchAudio::codecSleepGated, reinterpret_cast<void *>(1));
    apeGate.drainAndSuspend();
}

void SwitchAudio::systemResume(bool darkWake)
{
    if (!darkWake)
        displayResume();
    if (!tegra)
        return;
    const auto initial = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    if (initial == SwitchAudioPowerState::kShuttingDown)
        return;
    if (!darkWake && initial != SwitchAudioPowerState::kAwake)
        apeGate.resume();
    const LockGuard lock(requestLock);
    const auto cur = static_cast<SwitchAudioPowerState>(__atomic_load_n(&powerState, __ATOMIC_ACQUIRE));
    if (cur == SwitchAudioPowerState::kShuttingDown) {
        if (!darkWake)
            apeGate.drainAndSuspend();
        return;
    }
    const bool hasStream = __atomic_load_n(&control->state, __ATOMIC_ACQUIRE) != 0u;
    const SwitchAudioResumeAction action = switch_audio_resume_action(cur, darkWake, hasStream);
    if (action == SwitchAudioResumeAction::kDeferDark) {
        __atomic_store_n(&powerState, static_cast<uint8_t>(SwitchAudioPowerState::kDarkDeferred), __ATOMIC_RELEASE);
        return;
    }
    if (action == SwitchAudioResumeAction::kRealizeWake)
        (void)realizeWakeLocked();
}

bool SwitchAudio::initLocksAndRings()
{
    requestLock = IOLockAlloc();
    memoryLock = IOLockAlloc();
    clientLock = IOLockAlloc();
    if (!requestLock || !memoryLock || !clientLock)
        return false;
    const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryKernelUserShared) |
                                 static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    const uint32_t sizes[3] = {static_cast<uint32_t>(PAGE_SIZE), kOutBytes, kInBytes};
    for (int i = 0; i < 3; ++i) {
        memory[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, sizes[i], kDmaMask);
        if (!memory[i])
            return false;
        bzero(memory[i]->getBytesNoCopy(), sizes[i]);
    }
    loop = IOWorkLoop::workLoop();
    gate = loop ? IOCommandGate::commandGate(this) : nullptr;
    return gate && loop->addEventSource(gate) == kIOReturnSuccess;
}

void SwitchAudio::logReady() const
{
    const uint64_t milliHz = switch_audio_clock_millihz(38400000, *clock);
    IOLog("SwitchAudio: Tegra I2S1 + RT5639 ready (%s%s): S32_LE, I2S 32-bit slots at 64 fs (%u kHz BCLK), "
          "RT5639 %u-bit, %llu.%03llu Hz\n",
          __atomic_load_n(&tegraCapture, __ATOMIC_ACQUIRE) ? "playback and capture" : "playback",
          speakerOnly ? ", speaker only" : "",
          static_cast<unsigned>((milliHz * static_cast<uint64_t>(SWITCH_AUDIO_BCLK_FS) + 500000) / 1000000),
          SWITCH_AUDIO_CODEC_BITS, milliHz / 1000, milliHz % 1000);
}

bool SwitchAudio::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    tegra = !switch_boot_flag("switch-no-audio");
    if (tegra)
        SwitchRT5639::enablePower();
    __atomic_store_n(&tegraCapture, tegra, __ATOMIC_RELEASE);
    if (!initLocksAndRings())
        return false;

    control = static_cast<SwitchAudioControl *>(memory[SwitchAudioMemoryControl]->getBytesNoCopy());
    control->magic = SWITCH_AUDIO_MAGIC;
    control->version = SWITCH_AUDIO_VERSION;
    control->rate = clientRate;
    control->out_channels = SWITCH_AUDIO_OUT_CHANNELS;
    control->in_channels = SWITCH_AUDIO_IN_CHANNELS;
    control->ring_frames = SWITCH_AUDIO_RING_FRAMES;
    control->lead_frames = SWITCH_AUDIO_LEAD_FRAMES;
    hz = timerHz();
    if (tegra) {
        // Attach the interrupt source before the watchdog timer so pending period interrupts are served first.
        tegraInit();
        codecStart();
        control->period_frames = kInPeriodFrames;
        control->backend = SwitchAudioBackendTegraI2S;
        for (uint32_t i = 0; i < SWITCH_AUDIO_MAX_RATES; ++i)
            control->rates[i] = kSupportedRates[i];
        noteClock();
        timer = IOTimerEventSource::timerEventSource(this, &SwitchAudio::watchdogFired);
    } else {
        control->period_frames = SWITCH_AUDIO_PERIOD_FRAMES;
        control->backend = SwitchAudioBackendNull;
        control->rates[0] = SWITCH_AUDIO_RATE;
        noteClock();
        timer = IOTimerEventSource::timerEventSource(this, &SwitchAudio::tick);
    }
    if (!timer || loop->addEventSource(timer) != kIOReturnSuccess)
        return false;
    // registerPrioritySleepWakeInterest dereferences the root domain unchecked.
    shutdownNotifier =
        getPMRootDomain() ? registerPrioritySleepWakeInterest(&SwitchAudio::powerMessage, this) : nullptr;
    if (!shutdownNotifier)
        IOLog("SwitchAudio: no shut down notification; the codec loses power with the PMIC\n");
    control->anchor_host = mach_absolute_time();
    if (!displayInit())
        return false;

    setProperty("NativeSandboxGrantProcess", "audiomxd");
    setProperty("IOUserClientClass", "SwitchAudioUserClient");
    setProperty("SwitchAudioBackend", tegra ? "tegra-i2s" : "null");
    registerService();
#if DEVELOPMENT || DEBUG
    registerSysctl();
#endif
    if (tegra)
        logReady();
    return true;
}

void SwitchAudio::teardown()
{
    if (__atomic_exchange_n(&tornDown, true, __ATOMIC_ACQ_REL))
        return;
    SwitchAudio *expected = this;
    (void)__atomic_compare_exchange_n(&gAudio, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (clientLock) {
        const LockGuard lock(clientLock);
        activeClient = nullptr;
    }
#if DEVELOPMENT || DEBUG
    unregisterSysctl();
#endif
    if (shutdownNotifier) {
        shutdownNotifier->remove();
        shutdownNotifier = nullptr;
    }
    displayFree();
    IOTimerEventSource *const audioTimers[] = {timer};
    IOInterruptEventSource *const audioIrqs[] = {cascade};
    cancelTimers(audioTimers, sizeof(audioTimers) / sizeof(audioTimers[0]));
    disableInterrupts(audioIrqs, sizeof(audioIrqs) / sizeof(audioIrqs[0]));
    IOEventSource *const audioSources[] = {timer, cascade, gate};
    removeSources(loop, audioSources, sizeof(audioSources) / sizeof(audioSources[0]));

    IOInterruptEventSource *const codecIrqs[] = {jackSource, pv6Source, codecEvent, codecI2cEvent};
    disableInterrupts(codecIrqs, sizeof(codecIrqs) / sizeof(codecIrqs[0]));
#if SWITCH_STATS_IO
    IOTimerEventSource *const codecTimers[] = {jackTimer,   idleTimer,  codecTimer, headsetTimer,
                                               unmuteTimer, pauseTimer, statsTimer};
    IOEventSource *const codecSources[] = {jackSource, pv6Source,    codecEvent,  codecI2cEvent, jackTimer,  idleTimer,
                                           codecTimer, headsetTimer, unmuteTimer, pauseTimer,    statsTimer, codecGate};
#else
    IOTimerEventSource *const codecTimers[] = {jackTimer, idleTimer, codecTimer, headsetTimer, unmuteTimer, pauseTimer};
    IOEventSource *const codecSources[] = {jackSource, pv6Source,    codecEvent,  codecI2cEvent, jackTimer, idleTimer,
                                           codecTimer, headsetTimer, unmuteTimer, pauseTimer,    codecGate};
#endif
    cancelTimers(codecTimers, sizeof(codecTimers) / sizeof(codecTimers[0]));
    removeSources(codecLoop, codecSources, sizeof(codecSources) / sizeof(codecSources[0]));
    codec.teardownAsync();
    apeGate.stop();
}

void SwitchAudio::stop(IOService *provider)
{
    teardown();
    IOService::stop(provider);
}

void SwitchAudio::free()
{
    teardown();
    if (IOMemoryDescriptor *const wire = __atomic_exchange_n(&hostClockWire, nullptr, __ATOMIC_ACQ_REL)) {
        wire->complete();
        wire->release();
    }
    OSSafeReleaseNULL(timer);
#if SWITCH_STATS_IO
    OSSafeReleaseNULL(statsTimer);
#endif
    OSSafeReleaseNULL(cascade);
    OSSafeReleaseNULL(gate);
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(jackSource);
    OSSafeReleaseNULL(pv6Source);
    OSSafeReleaseNULL(codecEvent);
    OSSafeReleaseNULL(codecI2cEvent);
    OSSafeReleaseNULL(jackTimer);
    OSSafeReleaseNULL(idleTimer);
    OSSafeReleaseNULL(codecTimer);
    OSSafeReleaseNULL(headsetTimer);
    OSSafeReleaseNULL(unmuteTimer);
    OSSafeReleaseNULL(pauseTimer);
    OSSafeReleaseNULL(codecGate);
    OSSafeReleaseNULL(codecLoop);
    IOBufferMemoryDescriptor *toRelease[5] = {};
    if (memoryLock)
        IOLockLock(memoryLock);
    for (size_t i = 0; i < 5; ++i) {
        toRelease[i] = memory[i];
        memory[i] = nullptr;
    }
    if (memoryLock)
        IOLockUnlock(memoryLock);
    for (auto *&m : toRelease)
        OSSafeReleaseNULL(m);
    if (memoryLock) {
        IOLockFree(memoryLock);
        memoryLock = nullptr;
    }
    if (requestLock) {
        IOLockFree(requestLock);
        requestLock = nullptr;
    }
    if (clientLock) {
        IOLockFree(clientLock);
        clientLock = nullptr;
    }
    IOService::free();
}

IOMemoryDescriptor *SwitchAudio::copyMemory(uint32_t type)
{
    if (type > SwitchAudioMemoryDisplayOutput || !memoryLock || __atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return nullptr;
    IOLockLock(memoryLock);
    IOBufferMemoryDescriptor *const desc = memory[type];
    if (desc)
        desc->retain();
    IOLockUnlock(memoryLock);
    return desc;
}

bool SwitchAudio::claimClient(IOUserClient *client)
{
    if (!client || !clientLock || __atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return false;
    const LockGuard lock(clientLock);
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE) || (activeClient && activeClient != client))
        return false;
    activeClient = client;
    return true;
}

void SwitchAudio::releaseClient(IOUserClient *client)
{
    if (!clientLock)
        return;
    const LockGuard lock(clientLock);
    if (activeClient == client)
        activeClient = nullptr;
}

bool SwitchAudio::isActiveClient(const IOUserClient *client) const
{
    if (!client || !clientLock)
        return false;
    IOLockLock(clientLock);
    const bool ok = activeClient == client;
    IOLockUnlock(clientLock);
    return ok;
}

OSDefineMetaClassAndStructors(SwitchAudio, IOService)

    // NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
    class SwitchAudioUserClient : public IOUserClient {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchAudioUserClient)

        enum : uint32_t {
        kClientOut = 1u << 0,
        kClientIn = 1u << 1,
        kClientDisplay = 1u << 2,
    };

    struct MethodGuard {
        SwitchAudioUserClient *self;

        explicit MethodGuard(SwitchAudioUserClient *client) : self(client)
        {}

        ~MethodGuard()
        {
            self->endMethod();
        }
    };

    task_t owner = nullptr;
    SwitchAudio *audio = nullptr;
    IOLock *stateLock = nullptr;
    uint32_t activeStreams = 0;
    uint32_t inFlightMethods = 0;
    bool closing = false;

    bool beginMethod()
    {
        if (isInactive() || !stateLock)
            return false;
        IOLockLock(stateLock);
        const bool ok = !closing && audio && !audio->isInactive() && audio->isActiveClient(this);
        if (ok)
            ++inFlightMethods;
        IOLockUnlock(stateLock);
        return ok;
    }

    void endMethod()
    {
        IOLockLock(stateLock);
        if (--inFlightMethods == 0 && closing)
            IOLockWakeup(stateLock, &inFlightMethods, false);
        IOLockUnlock(stateLock);
    }

    void setStreamBit(uint32_t bit, bool on)
    {
        IOLockLock(stateLock);
        if (on)
            activeStreams |= bit;
        else
            activeStreams &= ~bit;
        IOLockUnlock(stateLock);
    }

    IOReturn dispatchStream(uint32_t selector)
    {
        const IOReturn result = audio->request(selector);
        if (selector == SwitchAudioStartOutput && result == kIOReturnSuccess)
            setStreamBit(kClientOut, true);
        else if (selector == SwitchAudioStopOutput)
            setStreamBit(kClientOut, false);
        else if (selector == SwitchAudioStartInput && result == kIOReturnSuccess)
            setStreamBit(kClientIn, true);
        else if (selector == SwitchAudioStopInput)
            setStreamBit(kClientIn, false);
        return result;
    }

    IOReturn dispatchDisplay(bool start)
    {
        const IOReturn result = audio->displayRequest(start);
        if (start && result == kIOReturnSuccess)
            setStreamBit(kClientDisplay, true);
        else if (!start)
            setStreamBit(kClientDisplay, false);
        return result;
    }

    void closeAndRelease()
    {
        if (!stateLock)
            return;
        IOLockLock(stateLock);
        if (closing) {
            IOLockUnlock(stateLock);
            return;
        }
        closing = true;
        while (inFlightMethods > 0)
            IOLockSleep(stateLock, &inFlightMethods, THREAD_UNINT);
        const uint32_t streams = activeStreams;
        activeStreams = 0;
        SwitchAudio *const svc = audio;
        IOLockUnlock(stateLock);
        if (svc) {
            if (streams & kClientOut)
                (void)svc->request(SwitchAudioStopOutput);
            if (streams & kClientIn)
                (void)svc->request(SwitchAudioStopInput);
            if (streams & kClientDisplay)
                (void)svc->displayRequest(false);
            svc->releaseClient(this);
        }
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
    {
        if (!IOUserClient::initWithTask(task, security, type, properties))
            return false;
        stateLock = IOLockAlloc();
        if (!stateLock)
            return false;
        owner = task;
        return true;
    }

    bool start(IOService *provider) override
    {
        audio = OSDynamicCast(SwitchAudio, provider);
        if (!audio || !audio->claimClient(this)) {
            audio = nullptr;
            return false;
        }
        if (!IOUserClient::start(provider)) {
            audio->releaseClient(this);
            audio = nullptr;
            return false;
        }
        return true;
    }

    void stop(IOService *provider) override
    {
        closeAndRelease();
        IOUserClient::stop(provider);
    }

    void free() override
    {
        closeAndRelease();
        if (stateLock) {
            IOLockFree(stateLock);
            stateLock = nullptr;
        }
        audio = nullptr;
        IOUserClient::free();
    }

    IOReturn clientClose() override
    {
        closeAndRelease();
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override
    {
        if (isInactive())
            return kIOReturnNotAttached;
        if (!beginMethod())
            return kIOReturnNotAttached;
        const MethodGuard guard(this);
        IOMemoryDescriptor *const m = audio->copyMemory(type);
        if (!m)
            return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        return kIOReturnSuccess;
    }

    static bool scalarU32(const IOExternalMethodArguments *args, uint32_t *out)
    {
        if (args->scalarInputCount != 1 || args->scalarInput[0] > UINT32_MAX)
            return false;
        *out = static_cast<uint32_t>(args->scalarInput[0]);
        return true;
    }

    IOReturn dispatchMethod(uint32_t selector, const IOExternalMethodArguments *args)
    {
        uint32_t val32 = 0;
        switch (selector) {
        case SwitchAudioStartOutput:
        case SwitchAudioStopOutput:
        case SwitchAudioStartInput:
        case SwitchAudioStopInput:
            return args->scalarInputCount == 0 ? dispatchStream(selector) : kIOReturnBadArgument;
        case SwitchAudioSetHostClock:
            return args->scalarInputCount == 1 ? audio->setHostClock(owner, args->scalarInput[0])
                                               : kIOReturnBadArgument;
        case SwitchAudioSetRate:
            return scalarU32(args, &val32) ? audio->setRate(val32) : kIOReturnBadArgument;
        case SwitchAudioSetHeadphoneLevel:
            return args->scalarInputCount == 1 ? audio->setHeadphoneLevel(args->scalarInput[0]) : kIOReturnBadArgument;
        case SwitchAudioSetSpeakerLevel:
            return args->scalarInputCount == 1 ? audio->setSpeakerLevel(args->scalarInput[0]) : kIOReturnBadArgument;
        case SwitchAudioSetMute:
            return args->scalarInputCount == 1 ? audio->setMute(args->scalarInput[0] != 0) : kIOReturnBadArgument;
        case SwitchAudioSetRoute:
            return scalarU32(args, &val32) ? audio->setRoute(val32) : kIOReturnBadArgument;
        case SwitchAudioStartDisplayOutput:
        case SwitchAudioStopDisplayOutput:
            return args->scalarInputCount == 0 ? dispatchDisplay(selector == SwitchAudioStartDisplayOutput)
                                               : kIOReturnBadArgument;
        case SwitchAudioSetDisplayRate:
            return scalarU32(args, &val32) ? audio->displaySetRate(val32) : kIOReturnBadArgument;
        default:
            return kIOReturnBadArgument;
        }
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *,
                            void *) override
    {
        if (isInactive())
            return kIOReturnNotAttached;
        if (!args || args->structureInputSize || args->structureOutputSize || args->scalarOutputCount)
            return kIOReturnBadArgument;
        if (!beginMethod())
            return kIOReturnNotAttached;
        const MethodGuard guard(this);
        return dispatchMethod(selector, args);
    }
};

OSDefineMetaClassAndStructors(SwitchAudioUserClient, IOUserClient)

    bool SwitchAudio::waitMmioActive(const volatile uint8_t *base, uint32_t offset, uint32_t mask, uint32_t value,
                                     uint32_t timeoutUs)
{
    constexpr uint32_t kFastUs = 200u;
    const uint32_t fastUs = timeoutUs < kFastUs ? timeoutUs : kFastUs;
    if (switch_mmio_wait32(base, offset, mask, value, fastUs))
        return true;
    if (timeoutUs <= kFastUs)
        return false;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutUs - kFastUs, NSEC_PER_USEC, &deadline);
    while (mach_absolute_time() < deadline) {
        delay_for_interval(250u, NSEC_PER_USEC);
        if ((switch_mmio_read32(base, offset) & mask) == value)
            return true;
    }
    return (switch_mmio_read32(base, offset) & mask) == value;
}

SwitchAudioSink switch_audio_display_sink()
{
    SwitchAudioSink sink;
    __atomic_load(&gDisplaySink, &sink, __ATOMIC_ACQUIRE);
    return sink;
}

extern "C" void switch_displayport_audio_sink(const uint8_t *edid, unsigned valid_blocks, bool connected)
{
    const uint32_t formats = connected ? switch_hda_sink_formats(edid, valid_blocks) : 0;
    SwitchAudioSink sink = switch_audio_display_sink();
    if (!formats && !sink.formats)
        return;
    sink.formats = formats;
    ++sink.generation;
    __atomic_store(&gDisplaySink, &sink, __ATOMIC_RELEASE);
    if (SwitchAudio *const audio = __atomic_load_n(&gAudio, __ATOMIC_ACQUIRE))
        audio->displaySink();
}

extern "C" bool switch_displayport_audio_eld(const uint8_t *edid, unsigned valid_blocks)
{
    uint8_t eld[128];
    const uint32_t bytes = switch_hda_eld(edid, valid_blocks, eld);
    switch_displayport_audio_presence(eld, bytes, bytes != 0);
    return bytes != 0;
}

extern "C" int switch_audio_publish(void)
{
    static bool published;
    if (published)
        return 0;
    IOService *const resources = IOService::getResourceService();
    SwitchAudio *audio = OSTypeAlloc(SwitchAudio);
    if (!resources || !audio || !audio->init() || !audio->attach(resources)) {
        OSSafeReleaseNULL(audio);
        IOLog("SwitchAudio: publish failed\n");
        return -1;
    }
    if (!audio->start(resources)) {
        audio->detach(resources);
        audio->release();
        IOLog("SwitchAudio: start failed\n");
        return -1;
    }
    __atomic_store_n(&gAudio, audio, __ATOMIC_RELEASE);
    if (switch_audio_display_sink().formats)
        audio->displayStartProbe();
    audio->release();
    published = true;
    IOLog("SwitchAudio: started\n");
    return 0;
}

extern "C" void switch_audio_suspend(void)
{
    if (SwitchAudio *const audio = SwitchAudio::activeInstance())
        audio->systemSuspend();
}

extern "C" void switch_audio_resume_mode(bool darkWake)
{
    if (SwitchAudio *const audio = SwitchAudio::activeInstance())
        audio->systemResume(darkWake);
}

extern "C" void switch_audio_resume(void)
{
    switch_audio_resume_mode(false);
}

extern "C" void switch_audio_shutdown(void)
{
    if (SwitchAudio *const audio = SwitchAudio::activeInstance())
        audio->systemShutdown();
}
