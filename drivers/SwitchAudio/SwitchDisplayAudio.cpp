// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchAudio.h"
#include "SwitchAudioDriver.h"
#include "../SwitchDisplayPort/SwitchDisplayPort.h"
#include <kern/clock.h>
#include <kern/thread.h>

using namespace switch_audio_hw;

namespace {
struct DisplayRequestGuard {
    IOCommandGate *gate;
    bool *busy;

    DisplayRequestGuard(IOCommandGate *commandGate, bool *flag) : gate(commandGate), busy(flag)
    {
        while (*busy)
            gate->commandSleep(busy, THREAD_UNINT);
        *busy = true;
    }

    ~DisplayRequestGuard()
    {
        *busy = false;
        gate->commandWakeup(busy, false);
    }
};
}  // namespace

bool SwitchAudio::displayInit()
{
    const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryKernelUserShared) |
                                 static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    memory[SwitchAudioMemoryDisplayControl] =
        IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, PAGE_SIZE, kDmaMask);
    if (!memory[SwitchAudioMemoryDisplayControl])
        return false;
    bzero(memory[SwitchAudioMemoryDisplayControl]->getBytesNoCopy(), PAGE_SIZE);
    displayLoop = IOWorkLoop::workLoop();
    displayGate = displayLoop ? IOCommandGate::commandGate(this) : nullptr;
    displayPowerTimer =
        displayGate ? IOTimerEventSource::timerEventSource(this, &SwitchAudio::displayPowerFired) : nullptr;
    if (!displayPowerTimer || displayLoop->addEventSource(displayGate) != kIOReturnSuccess ||
        displayLoop->addEventSource(displayPowerTimer) != kIOReturnSuccess)
        return false;
    auto *const page = static_cast<SwitchAudioControl *>(memory[SwitchAudioMemoryDisplayControl]->getBytesNoCopy());
    if (!displayAudio.initialize(displayLoop, displayGate, displayPowerTimer, page, hz))
        return false;
    IOService *const nub = switch_interrupt_nub(SwitchHDA::kIntid, false);
    displayInterrupt = IOInterruptEventSource::interruptEventSource(this, displayFired, nub, 0);
    if (!displayInterrupt || displayLoop->addEventSource(displayInterrupt) != kIOReturnSuccess)
        panic("SwitchAudio: cannot attach HDA interrupt, INTID %u", SwitchHDA::kIntid);
    displayEvent = IOInterruptEventSource::interruptEventSource(this, displayChanged);
    if (!displayEvent || displayLoop->addEventSource(displayEvent) != kIOReturnSuccess)
        return false;
    displayEvent->enable();
    displayCall =
        thread_call_allocate_with_options(displayProbe, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    return displayCall != nullptr;
}

void SwitchAudio::displayFree()
{
    if (displayEvent) {
        displayEvent->disable();
        if (displayLoop)
            displayLoop->removeEventSource(displayEvent);
        OSSafeReleaseNULL(displayEvent);
    }
    if (displayCall) {
        thread_call_cancel_wait(displayCall);
        thread_call_free(displayCall);
        displayCall = nullptr;
    }
    if (displayInterrupt) {
        displayInterrupt->disable();
        if (displayLoop)
            displayLoop->removeEventSource(displayInterrupt);
        OSSafeReleaseNULL(displayInterrupt);
    }
    displayAudio.release();
    if (displayPowerTimer) {
        displayPowerTimer->cancelTimeout();
        if (displayLoop)
            displayLoop->removeEventSource(displayPowerTimer);
        OSSafeReleaseNULL(displayPowerTimer);
    }
    if (displayGate) {
        if (displayLoop)
            displayLoop->removeEventSource(displayGate);
        OSSafeReleaseNULL(displayGate);
    }
    OSSafeReleaseNULL(displayLoop);
}

void SwitchAudio::displayFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SwitchAudio *>(owner)->displayAudio.interrupt();
}

void SwitchAudio::displayPowerFired(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SwitchAudio *>(owner)->displayAudio.powerOffTimerFired();
}

void SwitchAudio::displayProbe(thread_call_param_t owner, thread_call_param_t)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    SwitchAudioSink sink;
    const bool prepared = self->displayGate->runAction(displayPrepareGated, &sink) == kIOReturnSuccess;
    const bool present = prepared && switch_displayport_audio_prepare_presence();
    self->displayGate->runAction(displayConnectGated, present ? &sink : nullptr);
}

IOReturn SwitchAudio::displayPrepareGated(OSObject *owner, void *capture, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    auto &sink = *static_cast<SwitchAudioSink *>(capture);
    sink = switch_audio_display_sink();
    if (!sink.formats || self->displayAsleep || !self->memoryLock)
        return kIOReturnNotReady;
    IOBufferMemoryDescriptor *output = nullptr;
    IOLockLock(self->memoryLock);
    output = self->memory[SwitchAudioMemoryDisplayOutput];
    if (output)
        output->retain();
    IOLockUnlock(self->memoryLock);
    if (!output) {
        const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                     static_cast<IOOptionBits>(kIOMemoryKernelUserShared) |
                                     static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
        IOBufferMemoryDescriptor *const fresh =
            IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, kOutBytes, kDmaMask);
        if (!fresh)
            return kIOReturnNoMemory;
        bzero(fresh->getBytesNoCopy(), kOutBytes);
        switch_dcache_clean(fresh->getBytesNoCopy(), kOutBytes);
        IOLockLock(self->memoryLock);
        if (self->memory[SwitchAudioMemoryDisplayOutput]) {
            output = self->memory[SwitchAudioMemoryDisplayOutput];
            output->retain();
            IOLockUnlock(self->memoryLock);
            fresh->release();
        } else {
            self->memory[SwitchAudioMemoryDisplayOutput] = fresh;
            output = fresh;
            output->retain();
            IOLockUnlock(self->memoryLock);
        }
    }
    self->displayInterrupt->enable();
    self->displayPresencePending = self->displayAudio.prepare(output);
    output->release();
    return self->displayPresencePending ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn SwitchAudio::displayConnectGated(OSObject *owner, void *present, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    self->displayPresencePending = false;
    const auto *const sink = static_cast<const SwitchAudioSink *>(present);
    if (!sink || self->displayAsleep || sink->generation != switch_audio_display_sink().generation ||
        !self->displayAudio.connect(sink->formats) || sink->generation != switch_audio_display_sink().generation) {
        self->displayAudio.sleep(true);
        self->displayInterrupt->disable();
    } else {
        auto *const page =
            static_cast<SwitchAudioControl *>(self->memory[SwitchAudioMemoryDisplayControl]->getBytesNoCopy());
        __atomic_store_n(&page->jack, SwitchAudioJackHeadphones, __ATOMIC_RELEASE);
    }
    self->displayGate->commandWakeup(&self->displayPresencePending, false);
    self->messageClients(kIOMessageServicePropertyChange);
    return kIOReturnSuccess;
}

void SwitchAudio::displayChanged(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const bool probe = switch_audio_display_sink().formats && self->displayCall && !self->displayAsleep;
    if (!probe && !self->displayPresencePending)
        self->displayAudio.sleep(true);
    else
        self->displayAudio.disconnect();
    self->displayInterrupt->disable();
    self->messageClients(kIOMessageServicePropertyChange);
    if (probe)
        self->displayStartProbe();
}

void SwitchAudio::displaySink()
{
    displayEvent->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchAudio::displayStartProbe()
{
    thread_call_enter(displayCall);
}

IOReturn SwitchAudio::displayRequestGated(OSObject *owner, void *startArg, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const DisplayRequestGuard guard(self->displayGate, &self->displayRequestBusy);
    if (!self->memory[SwitchAudioMemoryDisplayControl])
        return kIOReturnNotReady;
    const auto *const page =
        static_cast<const SwitchAudioControl *>(self->memory[SwitchAudioMemoryDisplayControl]->getBytesNoCopy());
    if (startArg) {
        if (self->displayAsleep || !__atomic_load_n(&page->jack, __ATOMIC_ACQUIRE) ||
            !switch_displayport_audio_format(page->rate, 2, page->sample_bits))
            return kIOReturnNotReady;
        const IOReturn result = self->displayAudio.start();
        if (result == kIOReturnSuccess)
            switch_displayport_audio_enable(true);
        return result;
    }
    self->displayAudio.stop();
    switch_displayport_audio_enable(false);
    return kIOReturnSuccess;
}

IOReturn SwitchAudio::displayRequest(bool start)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    if (!displayGate)
        return kIOReturnNotReady;
    return displayGate->runAction(displayRequestGated, start ? this : nullptr);
}

IOReturn SwitchAudio::displaySetRateGated(OSObject *owner, void *value, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const DisplayRequestGuard guard(self->displayGate, &self->displayRequestBusy);
    return self->displayAudio.setRate(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(value)));
}

IOReturn SwitchAudio::displaySetRate(uint32_t rate)
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE))
        return kIOReturnNotAttached;
    if (!displayGate)
        return kIOReturnNotReady;
    return displayGate->runAction(displaySetRateGated, reinterpret_cast<void *>(static_cast<uintptr_t>(rate)));
}

IOReturn SwitchAudio::displaySleepGated(OSObject *owner, void *actionArg, void *, void *, void *)
{
    auto *const self = static_cast<SwitchAudio *>(owner);
    const auto action = static_cast<DisplaySleepAction>(reinterpret_cast<uintptr_t>(actionArg));
    const bool shutdown = action == kDisplayShutdown;
    const bool entering = action != kDisplayWake;
    if (shutdown)
        self->displayShuttingDown = true;
    if (!entering && self->displayShuttingDown)
        return kIOReturnSuccess;
    if (self->displayAsleep == entering)
        return kIOReturnSuccess;
    self->displayAsleep = entering;
    if (self->displayAsleep) {
        self->displayAudio.disconnect();
        uint64_t deadline = 0;
        clock_interval_to_deadline(200, kMillisecondScale, &deadline);
        // SwitchSuspend and PM callers wait here; the worker finishes DP with the Display Audio gate open.
        while (self->displayPresencePending) {
            if (self->displayGate->commandSleep(&self->displayPresencePending, deadline, THREAD_UNINT) ==
                THREAD_TIMED_OUT) {
                IOLog("SwitchAudio: timed out waiting for display presence before sleep\n");
                break;
            }
        }
        self->displayAudio.sleep(true);
        switch_displayport_audio_enable(false);
    } else {
        self->displayAudio.sleep(false);
    }
    if (self->displayInterrupt)
        self->displayInterrupt->disable();
    if (!self->displayAsleep && !self->displayShuttingDown && switch_audio_display_sink().formats && self->displayCall)
        self->displayStartProbe();
    self->messageClients(kIOMessageServicePropertyChange);
    return kIOReturnSuccess;
}

void SwitchAudio::displaySuspend()
{
    if (displayGate)
        displayGate->runAction(&SwitchAudio::displaySleepGated, reinterpret_cast<void *>(kDisplaySleep));
}

void SwitchAudio::displayResume()
{
    if (displayGate)
        displayGate->runAction(&SwitchAudio::displaySleepGated, reinterpret_cast<void *>(kDisplayWake));
}

void SwitchAudio::displayShutdown()
{
    if (displayGate)
        displayGate->runAction(&SwitchAudio::displaySleepGated, reinterpret_cast<void *>(kDisplayShutdown));
}

extern "C" void switch_display_audio_suspend(void)
{
    if (SwitchAudio *const audio = SwitchAudio::activeInstance())
        audio->displaySuspend();
}

extern "C" void switch_display_audio_shutdown(void)
{
    if (SwitchAudio *const audio = SwitchAudio::activeInstance())
        audio->displayShutdown();
}
