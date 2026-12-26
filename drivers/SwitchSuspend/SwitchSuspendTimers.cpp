// SPDX-License-Identifier: BSD-2-Clause-Patent
// The timers system sleep keeps (SwitchSuspendService.h): the Tegra RTC's alarms across SC7 (the sub-2 s countdown and,
// on debug kernels, the backstop, both PMC wake 16), the SoC watchdog's journal line and the hold on the CPU after a
// radio wake.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "../../kits/SwitchMMIO/SwitchKernelContext.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "SwitchSuspendService.h"
#include "SwitchWake.h"

using namespace switchsuspend;

namespace {
// The Tegra RTC at the start of the PMC page (Linux rtc-tegra.c); its APB clock is CAR L4. A write waits for BUSY
// clear (the RTC posts its counters to the bus every eight 32 kHz ticks, at most ~490 us).
enum : uint32_t {
    RTC_BUSY = 0x004,
    RTC_SECONDS = 0x008,
    RTC_SECONDS_ALARM0 = 0x014,
    RTC_MSEC_CDN_ALARM = 0x024,
    RTC_INTR_MASK = 0x028,
    RTC_INTR_STATUS = 0x02c,
    RTC_SEC_ALARM0 = 1u << 0,
    RTC_MSEC_CDN_INT = 1u << 4,
    RTC_MSEC_CDN_ENABLE = 1u << 31,
    RTC_MSEC_CDN_MASK = 0x3fffffffu,
};

#if DEVELOPMENT || DEBUG
// The Tegra RTC's ALARM0 (PMC wake 16, inside the always-on PMC) ends every SC7 this long after entry, whatever else
// does. A sleep the power key cannot end then shows whether SC7 exit works without the MAX77620.
constexpr uint32_t kBackstopSeconds = 180;
#endif

enum : uint32_t {
    CAR_RST_DEVICES_L = 0x004,
    CAR_CLK_OUT_ENB_L = 0x010,
    CAR_CLK_ENB_L_SET = 0x320,
    CAR_L_RTC = 1u << 4
};
}  // namespace

// The RTC keeps time through SC7 by itself; only its register interface needs the APB clock, which nothing else here
// turns off. In reset it reads nothing: the wake line then has no time asleep.
bool SwitchSuspend::rtcClockOn(bool log)
{
    if (switch_mmio_read32(car, CAR_RST_DEVICES_L) & CAR_L_RTC) {
        if (log)
            IOLog("SwitchSuspend: the Tegra RTC is held in reset; no time asleep in the wake lines\n");
        return false;
    }
    if (!(switch_mmio_read32(car, CAR_CLK_OUT_ENB_L) & CAR_L_RTC)) {
        switch_mmio_write32(car, CAR_CLK_ENB_L_SET, CAR_L_RTC);
        (void)switch_mmio_read32(car, CAR_CLK_OUT_ENB_L);
        IODelay(2);
    }
    return true;
}

bool SwitchSuspend::rtcWrite(uint32_t o, uint32_t v)
{
    constexpr uint32_t kRtcPollStepUS = 150;
    const bool canSleep = switch_can_sleep_context();
    const uint64_t start = mach_absolute_time();
    while (rd(RTC_BUSY) & 1u) {
        if (switch_ns_since(start) >= static_cast<uint64_t>(kRtcBusyUS) * 1000u)
            return false;
        if (canSleep)
            delay_for_interval(kRtcPollStepUS, NSEC_PER_USEC);
        else
            IODelay(10);
    }
    wr(o, v);
    return true;
}

bool SwitchSuspend::armSocRtcMs(uint32_t ms)
{
    if (!rtcUsable || !rtcClockOn(false))
        return false;
    const uint32_t clamped = ms > RTC_MSEC_CDN_MASK ? RTC_MSEC_CDN_MASK : ms;
    return rtcWrite(RTC_MSEC_CDN_ALARM, 0) && rtcWrite(RTC_INTR_STATUS, RTC_MSEC_CDN_INT) &&
           rtcWrite(RTC_INTR_MASK, rd(RTC_INTR_MASK) | RTC_MSEC_CDN_INT) &&
           rtcWrite(RTC_MSEC_CDN_ALARM, RTC_MSEC_CDN_ENABLE | clamped);
}

bool SwitchSuspend::disarmSocRtcMs()
{
    if (!socRtcArmed)
        return false;
    socRtcArmed = false;
    const bool fired = rtcClockOn(false) && ((rd(RTC_INTR_STATUS) & RTC_MSEC_CDN_INT) != 0);
    if (!rtcWrite(RTC_INTR_MASK, rd(RTC_INTR_MASK) & ~RTC_MSEC_CDN_INT) || !rtcWrite(RTC_MSEC_CDN_ALARM, 0) ||
        !rtcWrite(RTC_INTR_STATUS, RTC_MSEC_CDN_INT))
        IOLog("SwitchSuspend: the Tegra RTC stayed busy; its countdown alarm may still be set\n");
    return fired;
}

#if DEVELOPMENT || DEBUG
// The SoC watchdog as the power trail just armed it (SwitchPanicSave.c: TMR5 periodic at 250 ms feeding WDT0, reset
// through the PMC), read back: whether the writes took and whether TMR5 counts.
void SwitchSuspend::journalWatchdog()
{
    if (!tmr)
        return;
    const auto reg = [this](uint32_t o) {
        return switch_mmio_read32(tmr, o);
    };
    const uint32_t count = reg(TMR5_PCR) & TMR_COUNT_MASK;
    IODelay(10);
    switch_power_journal("SwitchSuspend: watchdog: TMR5_PTV %#x, count %u then %u, WDT0_CFG %#x, WDT0_STATUS %#x",
                         reg(TMR5_PTV), count, reg(TMR5_PCR) & TMR_COUNT_MASK, reg(WDT0_CFG), reg(WDT0_STATUS));
}

bool SwitchSuspend::armBackstop()
{
    if (!rtcUsable || !rtcClockOn(false))
        return false;
    return rtcWrite(RTC_SECONDS_ALARM0, rd(RTC_SECONDS) + kBackstopSeconds) &&
           rtcWrite(RTC_INTR_STATUS, RTC_SEC_ALARM0) && rtcWrite(RTC_INTR_MASK, rd(RTC_INTR_MASK) | RTC_SEC_ALARM0);
}

void SwitchSuspend::disarmBackstop()
{
    if (!backstopArmed)
        return;
    backstopArmed = false;
    if (!rtcWrite(RTC_INTR_MASK, rd(RTC_INTR_MASK) & ~RTC_SEC_ALARM0) || !rtcWrite(RTC_SECONDS_ALARM0, 0) ||
        !rtcWrite(RTC_INTR_STATUS, RTC_SEC_ALARM0))
        IOLog("SwitchSuspend: the Tegra RTC stayed busy; its backstop alarm may still be set\n");
}
#endif

void SwitchSuspend::armWakeHold(uint32_t ms)
{
    if (!wakeHoldLock)
        return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    IOLockLock(wakeHoldLock);
    const bool kick = wakeHoldState.request(deadline);
    IOLockUnlock(wakeHoldLock);
    if (kick && wakeHoldBegin)
        thread_call_enter(wakeHoldBegin);
    if (wakeHoldEnd)
        thread_call_enter_delayed(wakeHoldEnd, deadline);
}

void SwitchSuspend::beginWakeHold(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchSuspend *>(owner);
    IOPMrootDomain *root = getPMRootDomain();
    if (!root || !self->wakeHoldLock)
        return;
    IOLockLock(self->wakeHoldLock);
    const bool acquire = self->wakeHoldState.beginStart();
    IOLockUnlock(self->wakeHoldLock);
    if (!acquire)
        return;
    const IOPMDriverAssertionID id = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn,
                                                             self, "SwitchSuspend radio wake");
    IOLockLock(self->wakeHoldLock);
    const IOPMDriverAssertionID drop = self->wakeHoldState.beginFinish(id);
    IOLockUnlock(self->wakeHoldLock);
    if (drop) {
        root->releasePMAssertion(drop);
        IOLockLock(self->wakeHoldLock);
        const bool retry = self->wakeHoldState.releaseFinish();
        IOLockUnlock(self->wakeHoldLock);
        if (retry && self->wakeHoldBegin)
            thread_call_enter(self->wakeHoldBegin);
    }
}

void SwitchSuspend::endWakeHold(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchSuspend *>(owner);
    if (!self->wakeHoldLock)
        return;
    uint64_t rearmDeadline = 0;
    IOLockLock(self->wakeHoldLock);
    const IOPMDriverAssertionID id = self->wakeHoldState.releaseStart(mach_absolute_time(), &rearmDeadline);
    IOLockUnlock(self->wakeHoldLock);
    if (rearmDeadline) {
        if (self->wakeHoldEnd)
            thread_call_enter_delayed(self->wakeHoldEnd, rearmDeadline);
        return;
    }
    if (!id)
        return;
    if (IOPMrootDomain *root = getPMRootDomain())
        root->releasePMAssertion(id);
    IOLockLock(self->wakeHoldLock);
    const bool retry = self->wakeHoldState.releaseFinish();
    IOLockUnlock(self->wakeHoldLock);
    if (retry && self->wakeHoldBegin)
        thread_call_enter(self->wakeHoldBegin);
}

void SwitchSuspend::releaseWakeHold()
{
    if (!wakeHoldLock)
        return;
    IOLockLock(wakeHoldLock);
    const bool scheduleEnd = wakeHoldState.requestRelease();
    if (wakeHoldBegin)
        (void)thread_call_cancel(wakeHoldBegin);
    if (wakeHoldEnd) {
        (void)thread_call_cancel(wakeHoldEnd);
        if (scheduleEnd)
            thread_call_enter(wakeHoldEnd);
    }
    IOLockUnlock(wakeHoldLock);
}

void SwitchSuspend::drainWakeHold()
{
    if (wakeHoldLock) {
        IOLockLock(wakeHoldLock);
        (void)wakeHoldState.requestRelease();
        IOLockUnlock(wakeHoldLock);
    }
    if (wakeHoldBegin)
        (void)thread_call_cancel_wait(wakeHoldBegin);
    if (wakeHoldEnd)
        (void)thread_call_cancel_wait(wakeHoldEnd);
    if (wakeHoldLock) {
        IOLockLock(wakeHoldLock);
        const IOPMDriverAssertionID id = wakeHoldState.drainForStop();
        IOLockUnlock(wakeHoldLock);
        if (wakeHoldEnd)
            (void)thread_call_cancel_wait(wakeHoldEnd);
        if (id) {
            if (IOPMrootDomain *root = getPMRootDomain())
                root->releasePMAssertion(id);
        }
    }
}
