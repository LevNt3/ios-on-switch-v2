// SPDX-License-Identifier: BSD-2-Clause-Patent
// SOC_THERM's group temperatures for the thermal consumers (SwitchSocTherm.h), moved by its LVL0 threshold interrupt
// (THERMCTL_INTR, SPI 48 = INTID 80, level high; L4T soctherm.c soctherm_thermal_isr). Each group's window sits one degree
// either side of the temperature last reported; when the group leaves it, the interrupt's work-loop action re-centres
// the window on the new reading, as L4T's tegra_thermctl_set_trips does (the group's interrupts off, thresholds written,
// back on), and hands the reading to every listener. Each arming also sets THERMTRIP and the PMC's reset on it, the last
// resort above SwitchThermal's own shutdown (SwitchThermalLimits.h), and L4T's hardware throttle
// (SwitchSocThermThrottle.h), both of which SC7 loses with the rest of SOC_THERM.
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <sys/sysctl.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchMMIO/SwitchMMIO.h"
#include "../../kits/SwitchSysctl/SwitchSysctl.h"
#include "SwitchSensors.h"
#include "SwitchSocTherm.h"
#include "SwitchSocThermThrottle.h"
#include "SwitchSocThermWindow.h"

namespace {
constexpr uint32_t kThermIntid = 32 + 48;
constexpr unsigned kListeners = 4;

int groupMillic(volatile uint8_t *regs, unsigned group)
{
    const switch_soctherm_group_regs &g = switch_soctherm_groups[group];
    return switch_soctherm_millic((switch_mmio_read32(regs, g.temp) >> g.temp_shift) & 0xffffu);
}

// The group's interrupts off, its window around `millic`, then back on (tegra_thermctl_set_trips' order).
void centre(volatile uint8_t *regs, unsigned group, int millic)
{
    const switch_soctherm_group_regs &g = switch_soctherm_groups[group];
    switch_mmio_write32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_DISABLE, switch_soctherm_intr_bits(&g));
    switch_mmio_write32(regs, g.lvl0, switch_soctherm_lvl0_window(switch_mmio_read32(regs, g.lvl0), millic));
    switch_mmio_write32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_EN, switch_soctherm_intr_bits(&g));
}
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchSocTherm : public OSObject {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchSocTherm) IOWorkLoop *loop = nullptr;
    IOInterruptEventSource *source = nullptr;
    IOSimpleLock *mmioLock = nullptr;
    volatile uint8_t *regs = nullptr;
    bool interruptAttempted = false;

    struct {
        switch_soctherm_moved moved;
        void *ctx;
    } listeners[kListeners] = {};

    unsigned listenerCount = 0;
    bool unexpectedLogged = false, thermtripLogged = false, throttleLogged = false;

    static void fired(OSObject *owner, IOInterruptEventSource *, int);
    void ensureInterruptLocked();
    void armThermtrip(volatile uint8_t *mapped);
    void armThrottle(volatile uint8_t *mapped);
    static IOReturn attachAction(OSObject *owner, void *, void *, void *, void *);
    static IOReturn armAction(OSObject *owner, void *mapped, void *, void *, void *);
    static IOReturn listenAction(OSObject *owner, void *moved, void *ctx, void *added, void *);
    static IOReturn unlistenAction(OSObject *owner, void *moved, void *ctx, void *, void *);
    void tell(unsigned group, int millic);

public:
    static SwitchSocTherm *create();
    void free() override;
    void attachInterrupt();
    void arm(volatile uint8_t *mapped);
    bool listen(switch_soctherm_moved moved, void *ctx);
    void unlisten(switch_soctherm_moved moved, void *ctx);
    bool readGroup(unsigned group, int *millic) const;
#if DEVELOPMENT || DEBUG
    unsigned int gpuThrottleStatus() const;
    bool readThrottleState(switch_soctherm_throttle_state *out) const;
#endif
};

OSDefineMetaClassAndStructors(SwitchSocTherm, OSObject)

    namespace
{
    SwitchSocTherm *gSocTherm;
}  // namespace

SwitchSocTherm *SwitchSocTherm::create()
{
    auto *self = OSTypeAlloc(SwitchSocTherm);
    if (!self || !self->OSObject::init())
        goto fail;
    self->mmioLock = IOSimpleLockAlloc();
    self->loop = IOWorkLoop::workLoop();
    if (!self->mmioLock || !self->loop)
        goto fail;
    return self;
fail:
    IOLog("SwitchSocTherm: no work loop for the SOC_THERM interrupt; its temperature events are off\n");
    OSSafeReleaseNULL(self);
    return nullptr;
}

void SwitchSocTherm::free()
{
    if (source) {
        source->disable();
        if (loop)
            loop->removeEventSource(source);
        OSSafeReleaseNULL(source);
    }
    OSSafeReleaseNULL(loop);
    if (mmioLock) {
        IOSimpleLockFree(mmioLock);
        mmioLock = nullptr;
    }
    OSObject::free();
}

void SwitchSocTherm::ensureInterruptLocked()
{
    if (source || interruptAttempted || !loop)
        return;
    interruptAttempted = true;
    source = IOInterruptEventSource::interruptEventSource(this, &SwitchSocTherm::fired,
                                                          switch_interrupt_nub(kThermIntid, false), 0);
    if (!source || loop->addEventSource(source) != kIOReturnSuccess) {
        IOLog("SwitchSocTherm: cannot attach the SOC_THERM interrupt; its temperature events are off\n");
        OSSafeReleaseNULL(source);
        return;
    }
    if (regs)
        source->enable();
}

IOReturn SwitchSocTherm::attachAction(OSObject *owner, void *, void *, void *, void *)
{
    static_cast<SwitchSocTherm *>(owner)->ensureInterruptLocked();
    return kIOReturnSuccess;
}

void SwitchSocTherm::attachInterrupt()
{
    loop->runAction(&SwitchSocTherm::attachAction, this);
}

void SwitchSocTherm::tell(unsigned group, int millic)
{
    for (unsigned i = 0; i < listenerCount; ++i)
        listeners[i].moved(listeners[i].ctx, static_cast<switch_soctherm_group>(group), millic);
}

void SwitchSocTherm::fired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchSocTherm *>(owner);
    volatile uint8_t *regs = self->regs;
    if (!regs)
        return;
    uint32_t status = switch_mmio_read32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_STATUS);
    for (unsigned group = 0; group < SWITCH_SOCTHERM_GROUPS; ++group) {
        const uint32_t bits = switch_soctherm_intr_bits(&switch_soctherm_groups[group]);
        if (!(status & bits))
            continue;
        status &= ~bits;
        switch_mmio_write32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_STATUS, bits);
        const int millic = groupMillic(regs, group);
        centre(regs, group, millic);
        self->tell(group, millic);
    }
    status &= ~SWITCH_SOCTHERM_INTR_THROTTLE_LEVELS;
    if (status) {
        switch_mmio_write32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_STATUS, status);
        if (!self->unexpectedLogged)
            IOLog("SwitchSocTherm: THERMCTL_INTR_STATUS bits %#x nobody armed, cleared\n", status);
        self->unexpectedLogged = true;
    }
}

void SwitchSocTherm::armThermtrip(volatile uint8_t *mapped)
{
    switch_mmio_write32(mapped, SWITCH_SOCTHERM_THERMTRIP_CTL,
                        switch_soctherm_thermtrip_ctl(switch_mmio_read32(mapped, SWITCH_SOCTHERM_THERMTRIP_CTL)));
    switch_pmc_write(SWITCH_PMC_SENSOR_CTRL,
                     switch_pmc_read(SWITCH_PMC_SENSOR_CTRL) | SWITCH_PMC_SENSOR_CTRL_ENABLE_RST);
    if (thermtripLogged)
        return;
    thermtripLogged = true;
    const uint32_t ctl = switch_mmio_read32(mapped, SWITCH_SOCTHERM_THERMTRIP_CTL);
    const uint32_t sensor = switch_pmc_read(SWITCH_PMC_SENSOR_CTRL);
    IOLog("SwitchSocTherm: hardware THERMTRIP backstop armed: PLLX %u.%u C, CPU %u.%u C, GPU %u.%u C, PMC reset "
          "(software shutdown first: SoC diode %d.%d C, PLLX %d.%d C; THERMTRIP_CTL %#x, PMC_SENSOR_CTRL %#x)\n",
          (ctl & 0x1ffu) / 2, (ctl & 1u) * 5, ((ctl >> 9) & 0x1ffu) / 2, ((ctl >> 9) & 1u) * 5,
          ((ctl >> 18) & 0x1ffu) / 2, ((ctl >> 18) & 1u) * 5, SWITCH_THERMAL_SHUTDOWN_DIODE_MILLIC / 1000,
          SWITCH_THERMAL_SHUTDOWN_DIODE_MILLIC % 1000 / 100, SWITCH_THERMAL_SHUTDOWN_PLLX_MILLIC / 1000,
          SWITCH_THERMAL_SHUTDOWN_PLLX_MILLIC % 1000 / 100, ctl, sensor);
}

void SwitchSocTherm::armThrottle(volatile uint8_t *mapped)
{
    switch_soctherm_throttle_vectors(mapped);
    switch_car_rmw(SWITCH_CAR_SUPER_CCLKG_DIVIDER, 0, SWITCH_CAR_CDIV_USE_THERM);
    switch_soctherm_throttle_monitors(mapped);
    if (throttleLogged)
        return;
    throttleLogged = true;
    char line[320];
    const switch_soctherm_throttle_state state =
        switch_soctherm_throttle_read(mapped, switch_car_read(SWITCH_CAR_SUPER_CCLKG_DIVIDER));
    switch_soctherm_throttle_format(&state, line, sizeof(line));
    IOLog("SwitchSocTherm: hardware throttle as L4T sets it on T210B01: %s\n", line);
}

IOReturn SwitchSocTherm::armAction(OSObject *owner, void *mapped, void *, void *, void *)
{
    auto *self = static_cast<SwitchSocTherm *>(owner);
    volatile uint8_t *regs = static_cast<volatile uint8_t *>(mapped);
    self->ensureInterruptLocked();
    if (regs) {
        self->armThermtrip(regs);
        self->armThrottle(regs);
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->mmioLock);
        __atomic_store_n(&self->regs, regs, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(self->mmioLock, s);
    } else {
        if (self->source)
            self->source->disable();
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->mmioLock);
        __atomic_store_n(&self->regs, static_cast<volatile uint8_t *>(nullptr), __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(self->mmioLock, s);
        // The wake's bring-up resets SOC_THERM next: the CPU's divider leaves its pulse skipper first, as at boot.
        switch_car_rmw(SWITCH_CAR_SUPER_CCLKG_DIVIDER, SWITCH_CAR_CDIV_USE_THERM, 0);
    }
    for (unsigned group = 0; regs && group < SWITCH_SOCTHERM_GROUPS; ++group) {
        const int millic = groupMillic(regs, group);
        switch_mmio_write32(regs, SWITCH_SOCTHERM_THERMCTL_INTR_STATUS,
                            switch_soctherm_intr_bits(&switch_soctherm_groups[group]));
        centre(regs, group, millic);
        self->tell(group, millic);
    }
    if (regs && self->source)
        self->source->enable();
    return kIOReturnSuccess;
}

IOReturn SwitchSocTherm::listenAction(OSObject *owner, void *moved, void *ctx, void *added, void *)
{
    auto *self = static_cast<SwitchSocTherm *>(owner);
    self->ensureInterruptLocked();
    *static_cast<bool *>(added) = self->listenerCount < kListeners;
    if (self->listenerCount >= kListeners)
        return kIOReturnSuccess;
    const auto fn = reinterpret_cast<switch_soctherm_moved>(moved);
    self->listeners[self->listenerCount++] = {fn, ctx};
    for (unsigned group = 0; self->regs && group < SWITCH_SOCTHERM_GROUPS; ++group)
        fn(ctx, static_cast<switch_soctherm_group>(group), groupMillic(self->regs, group));
    return kIOReturnSuccess;
}

IOReturn SwitchSocTherm::unlistenAction(OSObject *owner, void *moved, void *ctx, void *, void *)
{
    auto *self = static_cast<SwitchSocTherm *>(owner);
    const auto fn = reinterpret_cast<switch_soctherm_moved>(moved);
    unsigned out = 0;
    for (unsigned i = 0; i < self->listenerCount; ++i) {
        if (self->listeners[i].moved == fn && self->listeners[i].ctx == ctx)
            continue;
        self->listeners[out++] = self->listeners[i];
    }
    self->listenerCount = out;
    return kIOReturnSuccess;
}

bool SwitchSocTherm::readGroup(unsigned group, int *millic) const
{
    if (group >= SWITCH_SOCTHERM_GROUPS || !mmioLock)
        return false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(mmioLock);
    volatile uint8_t *mapped = __atomic_load_n(&regs, __ATOMIC_ACQUIRE);
    const bool ok = mapped != nullptr;
    if (ok)
        *millic = groupMillic(mapped, group);
    IOSimpleLockUnlockEnableInterrupt(mmioLock, s);
    return ok;
}

#if DEVELOPMENT || DEBUG
unsigned int SwitchSocTherm::gpuThrottleStatus() const
{
    if (!mmioLock)
        return ~0u;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(mmioLock);
    volatile uint8_t *mapped = __atomic_load_n(&regs, __ATOMIC_ACQUIRE);
    const unsigned int value = mapped ? switch_mmio_read32(mapped, SWITCH_SOCTHERM_GPU_PSKIP_STATUS) : ~0u;
    IOSimpleLockUnlockEnableInterrupt(mmioLock, s);
    return value;
}

bool SwitchSocTherm::readThrottleState(switch_soctherm_throttle_state *out) const
{
    if (!mmioLock)
        return false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(mmioLock);
    volatile uint8_t *mapped = __atomic_load_n(&regs, __ATOMIC_ACQUIRE);
    const bool ok = mapped != nullptr;
    if (ok)
        *out = switch_soctherm_throttle_read(mapped, switch_car_read(SWITCH_CAR_SUPER_CCLKG_DIVIDER));
    IOSimpleLockUnlockEnableInterrupt(mmioLock, s);
    return ok;
}
#endif

void SwitchSocTherm::arm(volatile uint8_t *mapped)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): runAction passes void *; armAction restores volatile
    loop->runAction(&SwitchSocTherm::armAction, this, const_cast<uint8_t *>(mapped));
}

bool SwitchSocTherm::listen(switch_soctherm_moved moved, void *ctx)
{
    bool added = false;
    loop->runAction(&SwitchSocTherm::listenAction, this, reinterpret_cast<void *>(moved), ctx, &added);
    return added;
}

void SwitchSocTherm::unlisten(switch_soctherm_moved moved, void *ctx)
{
    loop->runAction(&SwitchSocTherm::unlistenAction, this, reinterpret_cast<void *>(moved), ctx);
}

namespace {
#if DEVELOPMENT || DEBUG
int throttleSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char line[320] = "down";
    const SwitchSocTherm *socTherm = __atomic_load_n(&gSocTherm, __ATOMIC_ACQUIRE);
    switch_soctherm_throttle_state state = {};
    if (socTherm && socTherm->readThrottleState(&state))
        switch_soctherm_throttle_format(&state, line, sizeof(line));
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

struct sysctl_oid gThrottleOid;

void registerThrottleSysctl()
{
    if (gThrottleOid.oid_name)
        return;
    switch_sysctl_oid(&gThrottleOid, &sysctl__kern_children, "switch_soctherm",
                      static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED), throttleSysctl, "A",
                      "SOC_THERM's hardware throttle: its vectors, the CPU and GPU throttle now, heavy entries and OC "
                      "events since boot");
    sysctl_register_oid(&gThrottleOid);
}
#endif

// SwitchThermal may listen before SwitchSensors arms SOC_THERM: whichever comes first makes it.
SwitchSocTherm *shared()
{
    SwitchSocTherm *have = __atomic_load_n(&gSocTherm, __ATOMIC_ACQUIRE);
    if (have)
        return have;
    SwitchSocTherm *fresh = SwitchSocTherm::create();
    SwitchSocTherm *none = nullptr;
    if (!fresh)
        return nullptr;
    if (__atomic_compare_exchange_n(&gSocTherm, &none, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        fresh->attachInterrupt();
#if DEVELOPMENT || DEBUG
        registerThrottleSysctl();
#endif
        return fresh;
    }
    fresh->release();
    return none;
}
}  // namespace

extern "C" void switch_soctherm_armed(volatile unsigned char *regs)
{
    if (SwitchSocTherm *socTherm = shared())
        socTherm->arm(regs);
}

void switch_soctherm_use_workloop(IOWorkLoop *)
{}

extern "C" int switch_soctherm_read(enum switch_soctherm_group group, int *millic)
{
    const SwitchSocTherm *socTherm = __atomic_load_n(&gSocTherm, __ATOMIC_ACQUIRE);
    return socTherm && socTherm->readGroup(group, millic) ? 0 : -1;
}

extern "C" int switch_soctherm_listen(switch_soctherm_moved moved, void *ctx)
{
    SwitchSocTherm *socTherm = shared();
    return socTherm && socTherm->listen(moved, ctx) ? 0 : -1;
}

extern "C" void switch_soctherm_unlisten(switch_soctherm_moved moved, void *ctx)
{
    if (SwitchSocTherm *socTherm = __atomic_load_n(&gSocTherm, __ATOMIC_ACQUIRE))
        socTherm->unlisten(moved, ctx);
}

#if DEVELOPMENT || DEBUG
extern "C" unsigned int switch_soctherm_gpu_throttle_status(void)
{
    const SwitchSocTherm *socTherm = __atomic_load_n(&gSocTherm, __ATOMIC_ACQUIRE);
    return socTherm ? socTherm->gpuThrottleStatus() : ~0u;
}
#endif
