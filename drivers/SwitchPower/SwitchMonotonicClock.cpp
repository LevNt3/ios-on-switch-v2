// SPDX-License-Identifier: BSD-2-Clause-Patent
// The PMU monotonic clock J120 publishes (AppleD2400PMU's AppleDialogPMURTC), with its sysctls as Apple names and types
// them: kern.monotonicclock (seconds, IU), kern.monotonicclock_usecs ({usec, mach_absolute_time} latched together, Q),
// kern.monotonicclock_rate_usecs (the clock's tick, Q) and kern.monotoniclock_offset_usecs (calendar = monotonic +
// offset, Q; Apple's spelling). XNU reads _usecs at calendar init and at every wake to measure the time asleep
// (clock.c, ENABLE_LEGACY_CLOCK_CODE) and panics if it fails after it once worked; locationd, timed and
// BackgroundTaskAgent read the others.
//
// The source is the Tegra RTC at the start of the PMC page (Linux rtc-tegra.c): a millisecond counter in the always-on
// partition that keeps counting through SC7 and that nothing writes, read through SwitchTegraRTC.h under gLatch. Its
// registers need the APB clock (CAR L4), checked before every read so a read never fails once the clock is registered.
// Where it starts each boot: SwitchMonotonicBase.h.
#include "SwitchMonotonicClock.h"
#include "SwitchMonotonicBase.h"
#include "SwitchTegraRTC.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchSysctl/SwitchSysctl.h"
#include "../../kits/SwitchTime/SwitchTime.h"

namespace {
constexpr unsigned kRtcClock = 4;  // TEGRA210_CLK_RTC: CAR L bit 4
constexpr uint64_t kRateUsec = 1000;
constexpr uint64_t kUsecPerSec = 1000000;

struct LatchedTime {
    uint64_t monotonicUsec;
    uint64_t machTime;
};

volatile uint8_t *gRtc;
IOSimpleLock *gLatch;
uint64_t gBaseUsec;
int64_t gOffsetUsec;
bool gOffsetSet;

LatchedTime latch()
{
    if (!switch_car_clock_enabled(kRtcClock))
        switch_car_clock_enable(kRtcClock);
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gLatch);
    const switch_tegra_rtc_reading rtc = switch_tegra_rtc_read(gRtc);
    const uint64_t now = mach_absolute_time();
    IOSimpleLockUnlockEnableInterrupt(gLatch, state);
    return {(static_cast<uint64_t>(rtc.seconds) * 1000 + rtc.millis) * 1000 + gBaseUsec, now};
}

bool calendarOffsetUsec(const LatchedTime &t, int64_t *offset)
{
    if (__atomic_load_n(&gOffsetSet, __ATOMIC_ACQUIRE)) {
        *offset = __atomic_load_n(&gOffsetUsec, __ATOMIC_RELAXED);
        return true;
    }
    uint64_t utc = 0;
    if (switch_rtc_utc_usec(&utc) != kIOReturnSuccess)
        return false;
    *offset = static_cast<int64_t>(utc - t.monotonicUsec);
    return true;
}

int monotonicSeconds SYSCTL_HANDLER_ARGS
{
    const uint32_t seconds = static_cast<uint32_t>(latch().monotonicUsec / kUsecPerSec);
    return SYSCTL_OUT(req, &seconds, sizeof(seconds));
}

// Apple's handler hands back as much of the pair as the caller has room for.
int monotonicUsecs SYSCTL_HANDLER_ARGS
{
    const LatchedTime t = latch();
    size_t length = sizeof(t);
    if (req->oldptr && req->oldlen < length)
        length = req->oldlen;
    return SYSCTL_OUT(req, &t, length);
}

int monotonicRate SYSCTL_HANDLER_ARGS
{
    const uint64_t rate = kRateUsec;
    return SYSCTL_OUT(req, &rate, sizeof(rate));
}

int monotonicOffset SYSCTL_HANDLER_ARGS
{
    int64_t offset = 0;
    (void)calendarOffsetUsec(latch(), &offset);
    int err = SYSCTL_OUT(req, &offset, sizeof(offset));
    if (err || !req->newptr)
        return err;
    int64_t next = 0;
    err = SYSCTL_IN(req, &next, sizeof(next));
    if (err)
        return err;
    __atomic_store_n(&gOffsetUsec, next, __ATOMIC_RELAXED);
    __atomic_store_n(&gOffsetSet, true, __ATOMIC_RELEASE);
    return 0;
}

struct sysctl_oid gOids[4];
}  // namespace

extern "C" bool switch_monotonic_clock_start(int64_t rtc_secs, uint64_t rtc_stamp)
{
    if (__atomic_load_n(&gRtc, __ATOMIC_ACQUIRE))
        return true;
    if (switch_car_reset_asserted(kRtcClock)) {
        IOLog("SwitchMonotonicClock: the Tegra RTC is held in reset; no monotonic clock, sleep is timed by the UTC "
              "RTC\n");
        return false;
    }
    IOSimpleLock *lock = IOSimpleLockAlloc();
    if (!lock) {
        IOLog("SwitchMonotonicClock: cannot allocate RTC lock; no monotonic clock\n");
        return false;
    }
    volatile uint8_t *rtc = switch_mmio_map(SWITCH_PMC_PA & ~0xfffULL, 0x1000);
    if (!rtc) {
        IOSimpleLockFree(lock);
        IOLog("SwitchMonotonicClock: cannot map the Tegra RTC; no monotonic clock\n");
        return false;
    }
    if (!switch_car_clock_enabled(kRtcClock))
        switch_car_clock_enable(kRtcClock);
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    const switch_tegra_rtc_reading initial = switch_tegra_rtc_read(rtc);
    const uint64_t firstMach = mach_absolute_time();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
    const uint64_t firstUsec = (static_cast<uint64_t>(initial.seconds) * 1000 + initial.millis) * 1000;
    const uint64_t machUsec = switch_abs_to_us(firstMach);
    const uint64_t sinceRtcUsec =
        (rtc_secs >= 0 && firstMach > rtc_stamp) ? switch_abs_to_us(firstMach - rtc_stamp) : 0;
    gBaseUsec = switch_monotonic_base_usec(rtc_secs, firstUsec, sinceRtcUsec, machUsec);
    gLatch = lock;
    __atomic_store_n(&gRtc, rtc, __ATOMIC_RELEASE);

    constexpr unsigned kRead = CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED;
    constexpr unsigned kReadWrite = CTLFLAG_RW | CTLFLAG_KERN | CTLFLAG_LOCKED;
    switch_sysctl_oid(&gOids[0], &sysctl__kern_children, "monotonicclock", static_cast<int>(CTLTYPE_INT | kRead),
                      monotonicSeconds, "IU", "elapsed time");
    switch_sysctl_oid(&gOids[1], &sysctl__kern_children, "monotonicclock_usecs", static_cast<int>(CTLTYPE_QUAD | kRead),
                      monotonicUsecs, "Q", "elapsed time");
    switch_sysctl_oid(&gOids[2], &sysctl__kern_children, "monotonicclock_rate_usecs",
                      static_cast<int>(CTLTYPE_QUAD | kRead), monotonicRate, "Q", "elapsed time rate");
    switch_sysctl_oid(&gOids[3], &sysctl__kern_children, "monotoniclock_offset_usecs",
                      static_cast<int>(CTLTYPE_QUAD | kReadWrite), monotonicOffset, "Q", "calendar time offset");
    for (struct sysctl_oid &oid : gOids)
        sysctl_register_oid(&oid);
#if DEVELOPMENT || DEBUG
    IOLog("SwitchMonotonicClock: Tegra RTC at %llu ms, the clock at %llu s%s\n", firstUsec / 1000,
          (firstUsec + gBaseUsec) / kUsecPerSec,
          rtc_secs >= 0 ? " (seconds since 2000 by the MAX77620)" : " (no MAX77620 reading)");
#endif
    return true;
}

extern "C" bool switch_monotonic_clock_read(uint64_t *usec, uint64_t *mach_time)
{
    if (!__atomic_load_n(&gRtc, __ATOMIC_ACQUIRE))
        return false;
    const LatchedTime t = latch();
    *usec = t.monotonicUsec;
    *mach_time = t.machTime;
    return true;
}

extern "C" bool switch_monotonic_clock_offset(int64_t *usec)
{
    return (__atomic_load_n(&gRtc, __ATOMIC_ACQUIRE) != nullptr) && calendarOffsetUsec(latch(), usec);
}

extern "C" void switch_monotonic_clock_set_offset(int64_t usec)
{
    __atomic_store_n(&gOffsetUsec, usec, __ATOMIC_RELAXED);
    __atomic_store_n(&gOffsetSet, true, __ATOMIC_RELEASE);
}
