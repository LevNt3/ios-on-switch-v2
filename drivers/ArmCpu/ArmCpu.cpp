// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOCPU.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <libkern/kernel_mach_header.h>
#include <arm64/switch_smp.h>
#include "../ArmGIC/ArmGIC.h"
#include "../ArmGIC/SwitchGicV2.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchHwPage.h"
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../diagnostics/switch/SwitchPanicSave.h"
#include "../../diagnostics/switch/SwitchPowerTrail.h"
#include "../SwitchSuspend/SwitchSleepSteps.h"
#include "../SwitchSuspend/SwitchSuspend.h"
#include "ArmCpuAffinity.h"
#include "ArmCpuIdle.h"
#include "ArmCpuTune.h"

// Exact private entry from Darwin 23 arm/rtclock.h. Its full data header is
// not exported to IOKit; the IRQ path calls the real kernel implementation.
extern "C" void rtclock_intr(unsigned int);
// Kernel-internal entries used for secondary CPU startup (Darwin 23 osfmk).
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" vm_offset_t ml_static_vtop(vm_offset_t);

extern "C" char LowResetVectorBase[], LowResetVectorEnd[], ResetHandlerData[], const_boot_args[];
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t processor_start(processor_t);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" void thread_deallocate(thread_t);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" thread_t current_thread(void);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t thread_terminate(thread_t);

extern "C" int switch_smp_publish_cpu_state(void);
// System sleep (drivers/SwitchSuspend): the scheduler's processor exit, XNU's sleep path, the platform quiesce/active
// actions.
#if !XNU_12377_121_6
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t processor_exit(processor_t);
#endif
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" void ml_arm_sleep(void);
extern "C" void switch_cpu_abort_sleep(void) __attribute__((noreturn));
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t IOCPURunPlatformQuiesceActions(void);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t IOCPURunPlatformActiveActions(void);

// Owned here, read by the kernel (osfmk/arm64/cpu.c): arm64_prepare_for_sleep calls switch_cpu_sleep_handler when
// set, and cpu_machine_idle_init sets the flag at boot, so a kernel without the hook (whose arm64_prepare_for_sleep
// only parks in WFI) is recognised and sleep stays off. arm_init_cpu (osfmk/arm/arm_init.c) calls
// switch_cpu_wake_handler on the boot CPU back from SC7, before anything else in the kernel runs there.
extern "C" {
void (*switch_cpu_sleep_handler)(boolean_t) = nullptr;
void (*switch_cpu_wake_handler)() = nullptr;
bool switch_cpu_sleep_hook_present = false;
}

struct alignas(64) ArmCpuCoreIrqCounts {
    volatile uint32_t timer;
    volatile uint32_t sgi;
    volatile uint32_t spi;
};

static ArmCpuCoreIrqCounts gCoreIrqCounts[8];

extern "C" {
volatile uint32_t armcpu_gic_version = 0;
volatile uint32_t armcpu_registered = 0;
volatile uint32_t armcpu_gic_ready = 0;
volatile uint32_t armcpu_core_timer[8],
    armcpu_core_sgi[8];  // per logical core: exported mirror for NativeSwitchBlock root-wait diagnostics
#if DEVELOPMENT || DEBUG
volatile uint32_t armcpu_core_spi[8];
#endif

void armcpu_read_core_irq_counts(uint32_t cpu, uint32_t *timer, uint32_t *sgi, uint32_t *spi)
{
    if (cpu >= 8) {
        *timer = *sgi = *spi = 0;
        return;
    }
    *timer = __atomic_load_n(&gCoreIrqCounts[cpu].timer, __ATOMIC_RELAXED);
    *sgi = __atomic_load_n(&gCoreIrqCounts[cpu].sgi, __ATOMIC_RELAXED);
    *spi = __atomic_load_n(&gCoreIrqCounts[cpu].spi, __ATOMIC_RELAXED);
}

volatile uint32_t armcpu_quiesce_calls = 0, armcpu_halt_calls = 0;
// Secondary-CPU bring-up evidence. Step values: 1 nub started, 2 registered, 3 start thread running,
// 4 PSCI CPU_ON issued, 5 entered initCPU on the new core, 6 local GIC ready,
// 7 initCPU returned, 8 scheduler/timer/self-IPI/cross-IPI qualified.
volatile uint32_t armcpu_smp_requested = 0, armcpu_smp_running = 0, armcpu_smp_conduit = 0;
volatile uint32_t armcpu_smp_step[8], armcpu_smp_mpidr[8], armcpu_smp_seen_mpidr[8], armcpu_smp_fail[8],
    armcpu_boot_mpidr = 0;
volatile int32_t armcpu_smp_psci_rc[8];
volatile uint32_t armcpu_gic_targets[8], armcpu_smp_scheduler_ack[8];
volatile uint32_t armcpu_smp_self_ipi_ack[8], armcpu_smp_cross_out[8], armcpu_smp_cross_back[8];
}

// A CPU's GICv2 interface mask, once its interface is up. ArmGIC hands out SPI nubs only after CPU0's, and a
// driver that asks earlier sleeps on this event (switch_interrupt_nub).
extern "C" void arm_gic_cpu_online(uint32_t cpu);

static void publishGicTarget(uint32_t logicalId, uint32_t target)
{
    __atomic_store_n(&armcpu_gic_targets[logicalId], target, __ATOMIC_RELEASE);
    if (logicalId == 0) {
        thread_wakeup((event_t)&armcpu_gic_targets[0]);
    } else {
        arm_gic_cpu_online(logicalId);
    }
}

#define ARMCPU_SMP_SLOTS 8

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class ArmCpu : public IOCPU {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(ArmCpu) OSSharedPtr<IOMemoryMap> distributor;
    OSSharedPtr<IOMemoryMap> redistributors;
    IOCPUInterruptController *controller = nullptr;
    const OSSymbol *cpuName = nullptr;
    uintptr_t dist = 0;
    uintptr_t redist = 0;
    uint64_t affinity = 0;
    uintptr_t redistBase = 0;
    uint64_t redistSize = 0;
    bool gicV2 = false;
    uint32_t gicV2TargetBit = 0;
    bool secondary = false;
    uint32_t logicalId = 0;
    perfmon_interrupt_handler_func pmiHandler = nullptr;
    bool mapGic();
    bool initDistributor() const;
    bool prepareGicV2();
    bool prepareGicV2Local();
    void configureBankedV2() const;
    void resumeCPU();
    bool wakeRedistributor(bool local);
    bool finishSecondary();
    static void drainPending();
    bool prepareGic();
    void registerPmuInterrupt();
    static void pmuInterrupt(OSObject *, void *refCon, IOService *, int);
    void startSecondary();
    static void startThread(void *argument, wait_result_t);
    static void observeThread(void *argument, wait_result_t);
    void startAllObserver() const;
    static void observeAllThread(void *, wait_result_t);
    void enableGic() const;
    void interrupt();
    void timerInterrupt() const;
    void ipiInterrupt() const;
    static void otherInterrupt(uintptr_t distributor, uint32_t intid);
    static void dispatch(void *target, void *, void *, int);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void initCPU(bool boot) override;
    void quiesceCPU() override;
    void haltCPU() override;
    kern_return_t startCPU(vm_offset_t, vm_offset_t) override;
    void signalCPU(IOCPU *target) override;

    uint64_t signalTarget() const
    {
        return affinity;
    }

    void enableCPUTimeBase(bool enabled) override;
    const OSSymbol *getCPUName() override;
};

OSDefineMetaClassAndStructors(ArmCpu, IOCPU)

    // Redistributor ISENABLER0: SGIs 0..15 (only SGI 0 is used by the kernel; the others let the self-SGI probe tell which INTIDs the GIC accepts) and PPI 27.
    static const uint32_t kSgiPpiEnable = 0xffffU | (1U << 27);

// The GIC's frames are kept as addresses (uintptr_t): the accesses are kits/SwitchMMIO's.
static uint32_t read32(uintptr_t base, unsigned offset)
{
    return switch_mmio_read32(reinterpret_cast<const volatile uint8_t *>(base), offset);
}

static void write32(uintptr_t base, unsigned offset, uint32_t value)
{
    switch_mmio_write32(reinterpret_cast<volatile uint8_t *>(base), offset, value);
}

// NOLINTBEGIN(misc-const-correctness): each value is written by the asm after it
static uint64_t counter()
{
    uint64_t value = 0;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static uint64_t counterFrequency()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static uint64_t readMpidr()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(value));
    return value;
}

static uint64_t readAffinity()
{
    return armcpu::mpidrAffinity(readMpidr());
}

// NOLINTEND(misc-const-correctness)

static bool waitClear(uintptr_t base, unsigned offset, uint32_t mask)
{
    const uint64_t frequency = counterFrequency();
    const uint64_t started = counter();
    while ((read32(base, offset) & mask) != 0) {
        if (counter() - started > frequency / 10) {
            return false;
        }
    }
    return true;
}

// GIC state shared by all CPU nubs. The boot CPU maps the distributor and redistributor frames; a secondary core
// only needs the virtual addresses and its own redistributor frame.
static OSSharedPtr<IOMemoryMap> gDistMap, gRedistMap;
static uintptr_t gDist = 0, gFrames = 0;
static uint64_t gDistPhys = 0;
static constexpr uint64_t kTegra210DistPhys = 0x50041000ULL;
static volatile uint8_t *gDiagPmc = nullptr, *gDiagFlow = nullptr, *gDiagCar = nullptr;
static uintptr_t gV2CpuIf = 0;
static uint8_t gV2BootTarget = 0;
static uint32_t gV2CpuCtlr = 0;
static uint64_t gFramesSize = 0;
static IOCPUInterruptController *gController = nullptr;
static volatile uint32_t gGicShared = 0;
static uint64_t gRedistStride = 0;  // DT redistributor-stride; 0 = infer from GICR_TYPER.VLPIS
extern "C" {
volatile uint32_t armcpu_gic_stride = 0, armcpu_gic_typer_probe[2];
}
static bool gNativeSmp = false;
static bool gSharedGicV2 = false;
static uint32_t gV2ClaimedTargets = 0;
static uint32_t gCrossRequested[ARMCPU_SMP_SLOTS], gCrossAwaiting[ARMCPU_SMP_SLOTS];
static uint32_t gCrossReply[ARMCPU_SMP_SLOTS];
static uint32_t gStartDone[ARMCPU_SMP_SLOTS];
static int gStartStatus[ARMCPU_SMP_SLOTS];
static uint32_t gCpuOnAttempted[ARMCPU_SMP_SLOTS];
static uint32_t gSmpEvent[ARMCPU_SMP_SLOTS];
static uint32_t gAllObservedEvent = 0;
static bool gCpuInitStarted = false;
static bool gCpuInitCompleted = false;
static uint32_t gCpuInitEvent = 0;

static void completeCpuInit()
{
    if (__atomic_exchange_n(&gCpuInitStarted, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    ml_cpu_init_completed();
    IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
    __atomic_store_n(&gCpuInitCompleted, true, __ATOMIC_RELEASE);
    thread_wakeup(&gCpuInitEvent);
}

extern "C" bool armcpu_cpu_init_completed(void)
{
    return __atomic_load_n(&gCpuInitCompleted, __ATOMIC_ACQUIRE);
}
// Secondary nubs never wait for the boot CPU (IOSleep needs the timer that only the boot nub enables): they queue here and
// the boot nub, or a late secondary once the boot CPU is registered, finishes them.
static class ArmCpu *volatile gPending[ARMCPU_SMP_SLOTS];
static volatile uint32_t gBootRegistered = 0;
// System sleep is on (armcpu_system_sleep_enable): haltCPU/quiesceCPU/initCPU(false) take the PSCI sleep path.
static bool gSystemSleep = false;
static uint64_t gSleepEntryPA = 0, gSleepRecordPA = 0;
// The SoC watchdog across the steps no kernel watchdog sees (debug kernels): SC7 entry after the boot CPU's halt, and
// SC7 exit until IOPMrootDomain's own watchdog runs again. Either takes milliseconds.
static constexpr unsigned kSleepWatchSeconds = 10;

// Shared peripheral interrupts (INTID 32..1019) belong to the ArmGIC controller (drivers/ArmGIC), which drivers reach
// through IOInterruptEventSource. An SPI no driver owns is counted and disabled instead of being acknowledged forever.
static uint64_t gBootAffinity = 0;
extern "C" {
volatile uint64_t armcpu_spi_unhandled = 0;
volatile uint32_t armcpu_spi_unhandled_id = 0;
}

extern "C" void switch_smp_scheduler_online(unsigned int cpu)
{
    if (cpu < ARMCPU_SMP_SLOTS) {
        __atomic_store_n(&armcpu_smp_scheduler_ack[cpu], 1U, __ATOMIC_RELEASE);
        if (cpu != 0) {
            thread_wakeup(&gSmpEvent[cpu]);
            if (!gSharedGicV2) {
                thread_wakeup(&gAllObservedEvent);
            }
        }
    }
}

// A redistributor's frames: the DT's stride, else two 64 KiB frames, four with GICR_TYPER.VLPIS.
static uint64_t redistributorStride(uint64_t typer)
{
    if (gRedistStride != 0)
        return gRedistStride;
    return (typer & 2) != 0 ? 0x40000 : 0x20000;
}

static uint8_t gicV2TargetMask(uint32_t bankedTargets)
{
    bankedTargets |= bankedTargets >> 16;
    bankedTargets |= bankedTargets >> 8;
    return static_cast<uint8_t>(bankedTargets);
}

static void gicV2Send(uint32_t target)
{
    switchgic::sendSgi([target] {
        write32(gDist, 0xf00, target << 16);  // TargetListFilter=0, SGI 0.
    });
}

// Set once every secondary core passed its startup self- and cross-IPI qualification (observeThread): from then on
// SGIs skip gicV2IpiObserved, which only that qualification reads.
static bool gIpiQualified = false;

#if DEVELOPMENT || DEBUG
static inline void countOwn(volatile uint32_t &counter)
{
    __atomic_store_n(&counter, __atomic_load_n(&counter, __ATOMIC_RELAXED) + 1U, __ATOMIC_RELAXED);
}
#endif

static void gicV2IpiObserved(uint32_t cpu, uint32_t acknowledge)
{
    if (!gNativeSmp || cpu >= SWITCH_SMP_CORE_COUNT) {
        return;
    }
    const uint32_t source = 1U << ((acknowledge >> 10) & 7);
    if (source == __atomic_load_n(&armcpu_gic_targets[cpu], __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&armcpu_smp_self_ipi_ack[cpu], 1U, __ATOMIC_RELEASE) == 0U && cpu != 0) {
            thread_wakeup(&gSmpEvent[cpu]);
        }
    }
    if (cpu == 0) {
        for (uint32_t peer = 1; peer < SWITCH_SMP_CORE_COUNT; ++peer) {
            const uint32_t target = __atomic_load_n(&armcpu_gic_targets[peer], __ATOMIC_ACQUIRE);
            if (source == target && __atomic_exchange_n(&gCrossReply[peer], 0U, __ATOMIC_ACQ_REL)) {
                __atomic_store_n(&armcpu_smp_cross_back[peer], 1U, __ATOMIC_RELEASE);
                thread_wakeup(&gSmpEvent[peer]);
            }
            if (target && __atomic_exchange_n(&gCrossRequested[peer], 0U, __ATOMIC_ACQ_REL)) {
                __atomic_store_n(&gCrossAwaiting[peer], 1U, __ATOMIC_RELEASE);
                gicV2Send(target);
            }
        }
    } else if (source == gV2BootTarget && __atomic_exchange_n(&gCrossAwaiting[cpu], 0U, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&armcpu_smp_cross_out[cpu], 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&gCrossReply[cpu], 1U, __ATOMIC_RELEASE);
        gicV2Send(gV2BootTarget);
    }
}

IOService *ArmCpu::probe(IOService *provider, SInt32 *score)
{
    uint32_t id = 0;
    if (!switch_dt_string_is(provider, "device_type", "cpu") ||
        !switch_dt_read_prefix(provider, "reg", &id, sizeof(id))) {
        return nullptr;
    }
    if (ml_get_cpu_number(id) != ml_get_boot_cpu_number() &&
        (ml_get_cpu_number(id) < 0 || ml_get_cpu_number(id) >= ARMCPU_SMP_SLOTS)) {
        return nullptr;
    }
    return IOCPU::probe(provider, score);
}

bool ArmCpu::mapGic()
{
    const IORegistryEntry *soc = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    const IORegistryEntry *gic = IORegistryEntry::fromPath("/arm-io/intc", gIODTPlane);
    if ((soc == nullptr) || (gic == nullptr)) {
        if (soc != nullptr) {
            soc->release();
        }
        if (gic != nullptr) {
            gic->release();
        }
        return false;
    }
    uint64_t bus[3];
    uint64_t regions[4];
    // A GICv2 ADT supplies distributor and CPU-interface MMIO, not a redistributor.
    gicV2 = switch_dt_string_is(gic, "compatible", "arm,cortex-a15-gic") ||
            switch_dt_string_is(gic, "compatible", "arm,gic-400");
    const bool gicV3 = switch_dt_string_is(gic, "compatible", "arm,gic-v3");
    const bool valid =
        (gicV2 || gicV3) && switch_dt_value(soc, "ranges", &bus) && switch_dt_value(gic, "reg", &regions);
    if (switch_dt_value(gic, "redistributor-stride", &gRedistStride) && gRedistStride != 0x20000 &&
        gRedistStride != 0x30000 && gRedistStride != 0x40000) {
        gRedistStride = 0;
    }
    armcpu_gic_stride = static_cast<uint32_t>(gRedistStride);
    soc->release();
    gic->release();
    if (!valid || (regions[1] < (gicV2 ? 0x1000U : 0x10000U)) || (regions[3] < (gicV2 ? 0x100U : 0x20000U))) {
        return false;
    }
    for (unsigned index = 0; index < 4; index += 2) {
        if ((regions[index] < bus[0]) || (regions[index] - bus[0] > bus[2]) ||
            (regions[index + 1] > bus[2] - (regions[index] - bus[0])) || (bus[1] + regions[index] - bus[0] < bus[1])) {
            return false;
        }
    }
    const uint64_t distPhys = bus[1] + regions[0] - bus[0];
    const OSSharedPtr<IOMemoryDescriptor> distMemory(
        IOMemoryDescriptor::withPhysicalAddress(distPhys, regions[1], kIODirectionInOut), OSNoRetain);
    const OSSharedPtr<IOMemoryDescriptor> rdMemory(
        IOMemoryDescriptor::withPhysicalAddress(bus[1] + regions[2] - bus[0], regions[3], kIODirectionInOut),
        OSNoRetain);
    if (!distMemory || !rdMemory) {
        return false;
    }
    distributor = OSSharedPtr<IOMemoryMap>(distMemory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    redistributors = OSSharedPtr<IOMemoryMap>(rdMemory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    if (!distributor || !redistributors) {
        return false;
    }
    dist = static_cast<uintptr_t>(distributor->getVirtualAddress());
    if (((read32(dist, gicV2 ? 0xfe8 : 0xffe8) >> 4) & 15) != (gicV2 ? 2U : 3U)) {
        return false;
    }
    redistBase = static_cast<uintptr_t>(redistributors->getVirtualAddress());
    redistSize = regions[3];
    gDistMap = distributor;
    gRedistMap = redistributors;
    gDist = dist;
    gDistPhys = distPhys;
    gFrames = redistBase;
    gFramesSize = redistSize;
    gV2CpuIf = gicV2 ? redistBase : 0;
    armcpu_gic_version = gicV2 ? 2 : 3;
    return true;
}

bool ArmCpu::initDistributor() const
{
    const uint32_t ctl = read32(dist, 0);
    write32(dist, 0, ctl & ~3U);
    if (!waitClear(dist, 0, 1U << 31)) {
        return false;
    }
    write32(dist, 0, (ctl & ~3U) | 16U);
    if (!waitClear(dist, 0, 1U << 31)) {
        return false;
    }
    const unsigned interrupts = ((read32(dist, 4) & 31) + 1) * 32;
    for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {
        write32(dist, 0x180 + id / 8, 0xffffffff);
    }
    return true;
}

// Runs on the core whose redistributor is configured: the frame is selected by that core's own MPIDR affinity.
bool ArmCpu::wakeRedistributor(bool local)
{
    const uintptr_t frames = redistBase;
    // local: this core finds its own frame from MPIDR. Remote: the boot CPU prepares a not-yet-started core's frame
    // from the DT affinity, so the new core never needs GIC MMIO of its own.
    if (local) {
        affinity = readAffinity();
    }
    const uint32_t target = static_cast<uint32_t>((affinity & 0xffffff) | ((affinity >> 8) & 0xff000000));
    redist = 0;
    for (uint64_t offset = 0; offset + 0x20000 <= redistSize;) {
        armcpu_gic_typer_probe[0] = static_cast<uint32_t>(offset);
        const uint64_t typer = *reinterpret_cast<volatile uint64_t *>(frames + offset + 8);
        armcpu_gic_typer_probe[1] = static_cast<uint32_t>(typer);
        if (static_cast<uint32_t>(typer >> 32) == target) {
            redist = frames + offset;
            break;
        }
        if ((typer & 16) != 0) {
            break;
        }
        offset += redistributorStride(typer);
    }
    if (redist == 0) {
        return false;
    }
    write32(redist, 0x14, read32(redist, 0x14) & ~2U);
    if (!waitClear(redist, 0x14, 4)) {
        return false;
    }
    const uintptr_t sgi = redist + 0x10000;
    write32(sgi, 0x180, 0xffffffff);
    write32(sgi, 0x80, 0xffffffff);
    write32(sgi, 0xd00, 0);
    write32(sgi, 0x280, 0xffffffff);
    for (unsigned offset = 0x400; offset < 0x420; offset += 4) {
        write32(sgi, offset, 0x80808080);
    }
    if (!local) {
        write32(sgi, 0x100, kSgiPpiEnable);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return waitClear(redist, 0, 8);
}

// Arm IHI 0048B.b: GICv2 uses banked SGI/PPI registers in GICD and a
// memory-mapped GICC. The NS GICC view controls Group 1; firmware must already
// have assigned those interrupts to the non-secure OS. Do not attempt to
// change security ownership from EL1. With Security Extensions absent, the
// same enable bit controls the ordinary interrupt group.
bool ArmCpu::prepareGicV2()
{
    const unsigned cpus = static_cast<unsigned>(ml_get_max_cpu_number()) + 1;
    if ((cpus != 1 && (!gNativeSmp || cpus != SWITCH_SMP_CORE_COUNT)) || cpus > (((read32(dist, 4) >> 5) & 7) + 1)) {
        return false;
    }
    // Only the boot CPU touches global SPI state. Secondaries must never reset
    // the distributor while peripheral drivers are using it.
    write32(dist, 0, read32(dist, 0) & ~1U);
    const unsigned interrupts = ((read32(dist, 4) & 31) + 1) * 32;
    for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {
        write32(dist, 0x180 + id / 8, 0xffffffff);
    }
    return prepareGicV2Local();
}

bool ArmCpu::prepareGicV2Local()
{
    affinity = readAffinity();
    if (logicalId >= ARMCPU_SMP_SLOTS || (secondary && affinity != armcpu_smp_mpidr[logicalId]) ||
        (gNativeSmp && affinity != logicalId)) {
        return false;
    }
    if (!secondary) {
        gBootAffinity = affinity;
    }
    // The GIC target mask is hardware-defined; it need not equal MPIDR Aff0.
    const uint8_t target = gicV2TargetMask(read32(dist, 0x800));
    // GICv2 uniprocessor implementations make ITARGETSR RAZ/WI (IHI 0048B, 4.3.12).
    // Only a multi-interface controller requires a nonzero discovered target.
    const bool uniprocessor = ((read32(dist, 4) >> 5) & 7) == 0;
    if ((!uniprocessor && !target) || (target & (target - 1u)) != 0) {
        return false;
    }
    uint32_t claimed = __atomic_load_n(&gV2ClaimedTargets, __ATOMIC_ACQUIRE);
    do {
        if (target && (claimed & target)) {
            return false;
        }
    } while (!__atomic_compare_exchange_n(&gV2ClaimedTargets, &claimed, claimed | target, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    __atomic_store_n(&gicV2TargetBit, target, __ATOMIC_RELEASE);
    if (!secondary) {
        gV2BootTarget = target;
    }
    if (secondary && !gNativeSmp) {
        return false;
    }
    configureBankedV2();
    return true;
}

// This core's banked GICD view: SGI 0 and the virtual timer PPI 27. At first start and after system sleep.
void ArmCpu::configureBankedV2() const
{
    write32(dist, 0x180, 0xffff0000);                         // Disable PPIs while configuring.
    write32(dist, 0x280, 1U << 27);                           // Virtual timer PPI pending clear.
    write32(dist, 0xf10, 0xff);                               // SGI 0: clear all source-CPU pending bits.
    write32(dist, 0x380, (1U << 27) | 1U);                    // Initial timer/SGI active clear.
    write32(dist, 0xc04, read32(dist, 0xc04) & ~(2U << 22));  // PPI 27 is level-sensitive.
    switch_mmio_write8(reinterpret_cast<volatile uint8_t *>(dist), 0x400, 0x80);
    switch_mmio_write8(reinterpret_cast<volatile uint8_t *>(dist), 0x400 + 27, 0x80);
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

// This core's banked GIC state back from a C7 power-down (ArmCpuIdle.cpp): what configureBankedV2 and enableGic set
// and ATF's warm boot (tegra_gic_pcpu_init) reset, with nothing pending cleared: the IPI that woke the core may be.
void armcpu::restoreBankedGic()
{
    switch_mmio_write8(reinterpret_cast<volatile uint8_t *>(gDist), 0x400, 0x80);
    switch_mmio_write8(reinterpret_cast<volatile uint8_t *>(gDist), 0x400 + 27, 0x80);
    write32(gV2CpuIf, 4, 0xff);
    write32(gV2CpuIf, 8, 0);
    write32(gV2CpuIf, 0, gV2CpuCtlr);
    write32(gDist, 0x100, (1U << 27) | 1U);
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

bool ArmCpu::prepareGic()
{
    if (!mapGic()) {
        return false;
    }
    if (gicV2) {
        if (!prepareGicV2()) {
            return false;
        }
    } else if (!initDistributor() || !wakeRedistributor(true)) {
        return false;
    }
    gSharedGicV2 = gicV2;
    __atomic_store_n(&gGicShared, 1U, __ATOMIC_RELEASE);
    return true;
}

void ArmCpu::enableGic() const
{
    if (gicV2) {
        write32(gV2CpuIf, 4, 0xff);  // GICC_PMR
        write32(gV2CpuIf, 8, 0);     // GICC_BPR
        // Keep bypass disable bits, select EOImode 0, and enable the NS interface.
        // Acknowledgement and deactivation then pair through IAR/EOIR, not DIR.
        const uint32_t ctlr = (read32(gV2CpuIf, 0) & 0x1e0U) | 1U;
        if (!secondary) {
            gV2CpuCtlr = ctlr;
        }
        write32(gV2CpuIf, 0, ctlr);
        write32(dist, 0x100, (1U << 27) | 1U);
        if (!secondary) {
            write32(dist, 0, read32(dist, 0) | 1U);
        }
        __asm__ volatile("dsb sy\nisb" ::: "memory");
        if ((read32(gV2CpuIf, 0) & 1) == 0 || (read32(dist, 0) & 1) == 0 ||
            (read32(dist, 0x100) & ((1U << 27) | 1U)) != ((1U << 27) | 1U)) {
            panic("ArmCpu: GICv2 timer/interface not accessible; check firmware security handoff");
        }
        __atomic_store_n(&armcpu_gic_ready, 1U, __ATOMIC_RELEASE);
        return;
    }
    uint64_t value = 0;
    __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(value));
    value |= 1;
    __asm__ volatile("msr icc_sre_el1, %0\nisb" ::"r"(value) : "memory");
    __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(value));
    if ((value & 1) == 0) {
        panic("ArmCpu: GICv3 system register interface unavailable");
    }
    __asm__ volatile("mrs %0, icc_ctlr_el1" : "=r"(value));
    value &= ~2ULL;  // EOImode 0: EOIR also deactivates the interrupt.
    __asm__ volatile("msr icc_ctlr_el1, %0" ::"r"(value) : "memory");
    value = 0xff;
    __asm__ volatile("msr icc_pmr_el1, %0" ::"r"(value) : "memory");
    value = 0;
    __asm__ volatile("msr icc_bpr1_el1, %0" ::"r"(value) : "memory");
    if (!secondary) {
        gBootAffinity = armcpu::mpidrAffinity(affinity);
    }
    {
        write32(redist + 0x10000, 0x100, kSgiPpiEnable);
        write32(dist, 0, read32(dist, 0) | 0x12U);
    }
    value = 1;
    __asm__ volatile("msr icc_igrpen1_el1, %0\ndsb sy\nisb" ::"r"(value) : "memory");
    armcpu_gic_ready = 1;
}

bool ArmCpu::start(IOService *provider)
{
    uint32_t physical = 0;
    if (!switch_dt_read_prefix(provider, "reg", &physical, sizeof(physical))) {
        return false;
    }
    logicalId = static_cast<uint32_t>(ml_get_cpu_number(physical));
    if (logicalId >= ARMCPU_SMP_SLOTS) {
        return false;
    }
    secondary = logicalId != static_cast<uint32_t>(ml_get_boot_cpu_number());
    if (secondary) {
        if (!IOCPU::start(provider)) {
            return false;
        }
        armcpu_smp_step[logicalId] = 1;
        affinity = armcpu::mpidrAffinity(physical);
        armcpu_smp_mpidr[logicalId] = static_cast<uint32_t>(affinity);
        cpuName = OSSymbol::withCStringNoCopy("ARM architectural secondary CPU");
        if (cpuName == nullptr) {
            return false;
        }
        retain();
        __atomic_store_n(&gPending[logicalId], this, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gBootRegistered, __ATOMIC_ACQUIRE) != 0) {
            drainPending();
        }
        return true;
    }
    gNativeSmp = ml_get_max_cpu_number() != 0;
    const uint64_t bootMpidr = readMpidr();
    armcpu_boot_mpidr = static_cast<uint32_t>(bootMpidr);
    if (!prepareGic() || !IOCPU::start(provider)) {
        return false;
    }
    const bool tegraGicV2 = gicV2 && gDistPhys == kTegra210DistPhys;
    armcpu::tune::initBoot(tegraGicV2);
    if (tegraGicV2) {
        gDiagPmc = switch_mmio_map(0x7000e000ULL, 0x1000);
        gDiagFlow = switch_mmio_map(0x60007000ULL, 0x1000);
        gDiagCar = switch_mmio_map(0x60006000ULL, 0x1000);
    }
    cpuName = OSSymbol::withCStringNoCopy("ARM architectural boot CPU");
    if (cpuName == nullptr) {
        return false;
    }
    setCPUNumber(logicalId);
    ml_processor_info_t info = {};
    info.cpu_id = this;
    info.phys_id = physical;
    info.log_id = logicalId;
    info.cluster_id = static_cast<uint32_t>(ml_get_cluster_number(physical));
    info.cluster_type = ml_get_boot_cluster_type();
    info.powergate_latency = 25000;
    const kern_return_t status = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmiHandler);
    if (status != KERN_SUCCESS) {
        panic("ArmCpu: CPU %u registration failed: %d", logicalId, status);
    }
    armcpu_registered = 1;
    armcpu_smp_requested = 1;
    const unsigned cpuCount = static_cast<unsigned>(ml_get_max_cpu_number()) + 1;
    controller = new IOCPUInterruptController;
    if ((controller == nullptr) || (controller->initCPUInterruptController(cpuCount, 1) != kIOReturnSuccess)) {
        panic("ArmCpu: CPU interrupt controller allocation failed");
    }
    controller->registerCPUInterruptController();
    controller->enableCPUInterrupt(this);
    if (controller->registerInterrupt(provider, logicalId, this, &ArmCpu::dispatch, nullptr) != kIOReturnSuccess) {
        panic("ArmCpu: CPU IRQ action registration failed");
    }
    gController = controller;
    if (getCPUState() != kIOCPUStateRunning) {
        initCPU(true);
    }
    registerService();
    registerPmuInterrupt();
    __atomic_store_n(&gBootRegistered, 1U, __ATOMIC_RELEASE);
    startAllObserver();
    drainPending();
    if (!gNativeSmp) {
        completeCpuInit();
    }
    return true;
}

void ArmCpu::drainPending()
{
    for (ArmCpu *volatile &slot : gPending) {
        ArmCpu *cpu = __atomic_exchange_n(&slot, static_cast<ArmCpu *>(nullptr), __ATOMIC_ACQ_REL);
        if (cpu != nullptr) {
            if (!cpu->finishSecondary()) {
                cpu->release();
            }
        }
    }
}

bool ArmCpu::finishSecondary()
{
    if (!__atomic_load_n(&gGicShared, __ATOMIC_ACQUIRE)) {
        return false;
    }
    gicV2 = gSharedGicV2;
    dist = gDist;
    redistBase = gFrames;
    redistSize = gFramesSize;
    if (gicV2 && (!gNativeSmp || logicalId >= SWITCH_SMP_CORE_COUNT || affinity != logicalId)) {
        armcpu_smp_fail[logicalId] = 3;
        return false;
    }
    // Before registering: xnu-12377 starts the core inside ml_processor_register, and its initCPU records its own
    // steps and marks it running.
    armcpu_smp_step[logicalId] = 2;
    setCPUState(kIOCPUStateUninitalized);
    setCPUNumber(logicalId);
    ml_processor_info_t info = {};
    info.cpu_id = this;
    info.phys_id = static_cast<uint32_t>(affinity);
    info.log_id = logicalId;
    info.cluster_id = static_cast<uint32_t>(ml_get_cluster_number(static_cast<uint32_t>(affinity)));
    info.cluster_type = ml_get_boot_cluster_type();
    info.powergate_latency = 25000;
    const kern_return_t status = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmiHandler);
    if (status != KERN_SUCCESS) {
        armcpu_smp_fail[logicalId] = 4;
        return false;
    }
    registerService();
    startSecondary();
    return true;
}

// NOLINTNEXTLINE(misc-const-correctness): IOInterruptAction's signature
void ArmCpu::pmuInterrupt(OSObject *, void *refCon, IOService *, int)
{
    ArmCpu *self = static_cast<ArmCpu *>(refCon);
    if (self != nullptr && self->pmiHandler != nullptr) {
        self->pmiHandler(self);
    }
}

// Tegra210 Cortex-A57 per-core PMUv3 overflow SPIs (INT_CPU0..3_PMU_INTR = INTID 176..179, level-high).
// Must only be enabled once this core's GIC target is published and verified in GICD_ITARGETSR so the
// PMI always lands on the core whose PMOVSCLR_EL0 asserted the line.
void ArmCpu::registerPmuInterrupt()
{
    constexpr uint32_t kPmuIntidBase = 32U + 144U;
    if (!gicV2 || pmiHandler == nullptr || logicalId >= SWITCH_SMP_CORE_COUNT || gDistPhys != kTegra210DistPhys) {
        IOLog("ArmCpu: CPU%u PMU interrupt not registered (GICv2 %d, PMI handler %d, distributor %#llx)\n", logicalId,
              gicV2, pmiHandler != nullptr, static_cast<unsigned long long>(gDistPhys));
        return;
    }
    const uint32_t expectedTarget = __atomic_load_n(&armcpu_gic_targets[logicalId], __ATOMIC_ACQUIRE);
    if (expectedTarget == 0U || dist == 0) {
        IOLog("ArmCpu: CPU%u PMU interrupt not registered: no GIC target published\n", logicalId);
        return;
    }
    const uint32_t intid = kPmuIntidBase + logicalId;
    IOService *nub = switch_interrupt_nub(intid, false);
    if (nub->registerInterrupt(0, nullptr, &ArmCpu::pmuInterrupt, this) != kIOReturnSuccess) {
        // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): ArmGIC owns its interrupt nubs
        IOLog("ArmCpu: CPU%u PMU INTID %u registration failed\n", logicalId, intid);
        return;
    }
    const uint8_t target = switch_mmio_read8(reinterpret_cast<const volatile uint8_t *>(dist), 0x800 + intid);
    if (target != expectedTarget) {
        nub->unregisterInterrupt(0);
        IOLog("ArmCpu: CPU%u PMU INTID %u targets %#x, expected %#x; leaving masked\n", logicalId, intid, target,
              expectedTarget);
        return;
    }
    if (nub->enableInterrupt(0) != kIOReturnSuccess) {
        nub->unregisterInterrupt(0);
        IOLog("ArmCpu: CPU%u PMU INTID %u enable failed\n", logicalId, intid);
    }
}

// PSCI conduit comes from the /psci node of the device tree ("smc" or "hvc"); no default is assumed.
static bool psciConduit(bool *hvc)
{
    const IORegistryEntry *psci = IORegistryEntry::fromPath("/psci", gIODTPlane);
    if (psci == nullptr) {
        return false;
    }
    bool ok = false;
    if (switch_dt_string_is(psci, "method", "smc")) {
        *hvc = false;
        ok = true;
    } else if (switch_dt_string_is(psci, "method", "hvc")) {
        *hvc = true;
        ok = true;
    }
    if (armcpu_gic_version == 2) {
        const bool known = switch_dt_string_is(psci, "compatible", "arm,psci-0.2") ||
                           switch_dt_string_is(psci, "compatible", "arm,psci-1.0");
        ok = ok && !*hvc && known && gNativeSmp;
    }
    psci->release();
    return ok;
}

static int64_t psciCall(bool hvc, uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
    // NOLINTBEGIN(misc-const-correctness): the asm below reads and writes x0-x3
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = a;
    register uint64_t x2 __asm__("x2") = b;
    register uint64_t x3 __asm__("x3") = c;
    // NOLINTEND(misc-const-correctness)
    // NOLINTNEXTLINE(bugprone-branch-clone): hvc and smc are different conduits
    if (hvc) {
        __asm__ volatile("hvc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                           "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    } else {
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                           "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    }
    return static_cast<int64_t>(x0);
}

// The first PSCI_FEATURES the sleep path needs that the firmware lacks (its call's result in *rc), or nullptr.
static const char *missingPsciFeature(int64_t *rc)
{
    static const struct {
        uint32_t function;
        const char *reason;
    } kNeeded[] = {
        {0xc400000e, "PSCI_FEATURES: no SYSTEM_SUSPEND"},
        {0x84000002, "PSCI_FEATURES: no CPU_OFF"},
        {0xc4000004, "PSCI_FEATURES: no AFFINITY_INFO"},
    };

    for (const auto &feature : kNeeded) {
        *rc = psciCall(false, 0x8400000a, feature.function, 0, 0);
        if (*rc != 0) {
            return feature.reason;
        }
    }
    return nullptr;
}

namespace {
struct PsciQualifyDetail {
    const char *reason = nullptr;
    int64_t rc = 0;
    int64_t bootAffinityState = -1;
    int64_t targetAffinityState = -1;
};
}  // namespace

static bool qualifyNativePsci(uint64_t target, PsciQualifyDetail *detail = nullptr)
{
    const auto fail = [detail](const char *reason, int64_t rc, int64_t bootState = -1, int64_t targetState = -1) {
        if (detail != nullptr) {
            detail->reason = reason;
            detail->rc = rc;
            detail->bootAffinityState = bootState;
            detail->targetAffinityState = targetState;
        }
        return false;
    };
    if (!armcpu::isCanonicalAffinity(target) || !armcpu::isCanonicalAffinity(gBootAffinity)) {
        return fail("non-canonical affinity", static_cast<int64_t>(target));
    }
    const int64_t rawVersion = psciCall(false, 0x84000000, 0, 0, 0);
    const uint64_t version = static_cast<uint64_t>(rawVersion);
    const unsigned major = static_cast<unsigned>(version >> 16);
    if (version > UINT32_MAX || major > 1 || (!major && version < 2)) {
        return fail("unsupported PSCI version", rawVersion);
    }
    if (major) {
        const int64_t cpuOnFeat = psciCall(false, 0x8400000a, 0xc4000003, 0, 0);
        if (cpuOnFeat != 0) {
            return fail("PSCI_FEATURES(CPU_ON)", cpuOnFeat);
        }
        const int64_t affFeat = psciCall(false, 0x8400000a, 0xc4000004, 0, 0);
        if (affFeat != 0) {
            return fail("PSCI_FEATURES(AFFINITY_INFO)", affFeat);
        }
    }
    // PSCI 0.2 mandates CPU_ON and AFFINITY_INFO. Never start an already-on or
    // transitioning core, and verify the boot affinity is online on this conduit.
    const int64_t bootState = psciCall(false, 0xc4000004, gBootAffinity, 0, 0);
    if (bootState != 0) {
        return fail("boot AFFINITY_INFO != ON", bootState, bootState, -1);
    }
    const int64_t targetState = psciCall(false, 0xc4000004, target, 0, 0);
    if (targetState != 1) {
        return fail("target AFFINITY_INFO != OFF", targetState, bootState, targetState);
    }
    return true;
}

static void invalidateSecondaryStatus(const switch_smp_record *record)
{
    const uintptr_t status = reinterpret_cast<uintptr_t>(record) + SWITCH_SMP_STATUS_OFFSET;
    // This cache line belongs exclusively to the secondary after CPU_ON. The
    // boot CPU never dirties it while polling cache-off entry/fault evidence.
    __asm__ volatile("dsb sy\ndc ivac, %0\ndsb sy" ::"r"(status) : "memory");
}

static bool nativeSmpReady(uint32_t cpu, uint64_t stage)
{
    return cpu < SWITCH_SMP_CORE_COUNT && stage == SWITCH_SMP_STAGE_C &&
           (__atomic_load_n(&armcpu_smp_scheduler_ack[cpu], __ATOMIC_ACQUIRE) != 0u) &&
           (__atomic_load_n(&armcpu_gic_targets[cpu], __ATOMIC_ACQUIRE) != 0u) &&
           (__atomic_load_n(&armcpu_smp_self_ipi_ack[cpu], __ATOMIC_ACQUIRE) != 0u);
}

void ArmCpu::startAllObserver() const
{
    if (!gNativeSmp) {
        return;
    }
    thread_t observer = nullptr;
    if (kernel_thread_start(&ArmCpu::observeAllThread, nullptr, &observer) != KERN_SUCCESS) {
        panic("ArmCpu: all-four startup observer allocation failed");
    }
    thread_deallocate(observer);
}

enum class ObserveStep : uint8_t {
    kWait,
    kRequestCross,
    kDone,
    kFail,
};

static bool allSecondariesReady()
{
    if (!gSharedGicV2) {
        const uint32_t maxCpu = static_cast<uint32_t>(ml_get_max_cpu_number());
        if (__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) != maxCpu) {
            return false;
        }
        for (uint32_t cpu = 1; cpu <= maxCpu && cpu < ARMCPU_SMP_SLOTS; ++cpu) {
            if (!__atomic_load_n(&armcpu_smp_scheduler_ack[cpu], __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&gStartDone[cpu], __ATOMIC_ACQUIRE)) {
                return false;
            }
        }
        return true;
    }
    if (__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) != SWITCH_SMP_CORE_COUNT - 1) {
        return false;
    }
    for (uint32_t cpu = 1; cpu < SWITCH_SMP_CORE_COUNT; ++cpu) {
        if (__atomic_load_n(&armcpu_smp_step[cpu], __ATOMIC_ACQUIRE) != 8) {
            return false;
        }
    }
    return true;
}

static ObserveStep probeSecondary(uint32_t cpu, bool requested)
{
    const switch_smp_record *record = &switch_secondary_records[cpu];
    const bool issued = __atomic_load_n(&armcpu_smp_step[cpu], __ATOMIC_ACQUIRE) >= 4;
    if (issued) {
        invalidateSecondaryStatus(record);
    }
    const bool returned = __atomic_load_n(&gStartDone[cpu], __ATOMIC_ACQUIRE) != 0u;
    if (__atomic_load_n(&armcpu_smp_fail[cpu], __ATOMIC_ACQUIRE) || (issued && record->error) ||
        (returned && (gStartStatus[cpu] != KERN_SUCCESS || armcpu_smp_psci_rc[cpu] != 0))) {
        return ObserveStep::kFail;
    }
    if (!issued || !returned || !nativeSmpReady(cpu, record->stage)) {
        return ObserveStep::kWait;
    }
    if (!requested) {
        return ObserveStep::kRequestCross;
    }
    return __atomic_load_n(&armcpu_smp_cross_back[cpu], __ATOMIC_ACQUIRE) ? ObserveStep::kDone : ObserveStep::kWait;
}

void ArmCpu::observeAllThread(void *, wait_result_t)
{
    // This observer starts before draining nubs, so missing nubs or failed
    // registration/start threads cannot evade the per-core qualification checks.
    uint64_t deadline = 0;
    clock_interval_to_deadline(20, NSEC_PER_SEC, &deadline);
    for (;;) {
        if (allSecondariesReady()) {
            completeCpuInit();
            if (gSharedGicV2) {
                IOLog("ArmCpu: %u of %u secondary cores running\n", SWITCH_SMP_CORE_COUNT - 1,
                      SWITCH_SMP_CORE_COUNT - 1);
                armcpu_idle_start();
            }
            thread_terminate(current_thread());
            return;
        }
        if (mach_absolute_time() >= deadline) {
            break;
        }
        assert_wait_deadline(&gAllObservedEvent, THREAD_UNINT, deadline);
        if (allSecondariesReady()) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            continue;
        }
        if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT && !allSecondariesReady()) {
            break;
        }
    }
    // Cores that never reached the scheduler are simply absent; the system runs on the rest.
    IOLog("ArmCpu: %u of %u secondary cores running (CPU1=%u/%u/%d CPU2=%u/%u/%d CPU3=%u/%u/%d step/fail/rc)\n",
          armcpu_smp_running, SWITCH_SMP_CORE_COUNT - 1, armcpu_smp_step[1], armcpu_smp_fail[1], armcpu_smp_psci_rc[1],
          armcpu_smp_step[2], armcpu_smp_fail[2], armcpu_smp_psci_rc[2], armcpu_smp_step[3], armcpu_smp_fail[3],
          armcpu_smp_psci_rc[3]);
    thread_terminate(current_thread());
}

void ArmCpu::startThread(void *argument, wait_result_t)
{
    ArmCpu *self = static_cast<ArmCpu *>(argument);
    // xnu-12377 boots a core inside ml_processor_register (processor_boot, !USE_APPLEARMSMP), which has called
    // startCPU by now, and answers a kext's processor_start with KERN_FAILURE without doing anything
    // (processor_start_from_kext). xnu-10063 leaves the core to processor_start.
    const bool booted = __atomic_load_n(&armcpu_smp_step[self->logicalId], __ATOMIC_ACQUIRE) >= 4;
    if (!booted) {
        __atomic_store_n(&armcpu_smp_step[self->logicalId], 3U, __ATOMIC_RELEASE);
    }
    if (self->gicV2) {
        thread_t observer = nullptr;
        if (kernel_thread_start(&ArmCpu::observeThread, self, &observer) != KERN_SUCCESS) {
            panic("ArmCpu: CPU%u startup observer allocation failed", self->logicalId);
        }
        thread_deallocate(observer);
    }
    const kern_return_t result = booted ? KERN_SUCCESS : processor_start(self->machProcessor);
    gStartStatus[self->logicalId] = result;
    __atomic_store_n(&gStartDone[self->logicalId], 1U, __ATOMIC_RELEASE);
    thread_wakeup(&gSmpEvent[self->logicalId]);
    if (!self->gicV2) {
        thread_wakeup(&gAllObservedEvent);
    }
    thread_terminate(current_thread());
}

void ArmCpu::observeThread(void *argument, wait_result_t)
{
    ArmCpu *self = static_cast<ArmCpu *>(argument);
    const uint32_t cpu = self->logicalId;
    uint64_t deadline = 0;
    clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
    bool requested = false;
    for (;;) {
        const ObserveStep step = probeSecondary(cpu, requested);
        if (step == ObserveStep::kFail) {
            break;
        }
        if (step == ObserveStep::kRequestCross) {
            __atomic_store_n(&gCrossRequested[cpu], 1U, __ATOMIC_RELEASE);
            gicV2Send(gV2BootTarget);
            requested = true;
            continue;
        }
        if (step == ObserveStep::kDone) {
            self->registerPmuInterrupt();
            __atomic_store_n(&armcpu_smp_step[cpu], 8U, __ATOMIC_RELEASE);
            if (__atomic_add_fetch(&armcpu_smp_running, 1U, __ATOMIC_RELEASE) == SWITCH_SMP_CORE_COUNT - 1)
                __atomic_store_n(&gIpiQualified, true, __ATOMIC_RELEASE);
            thread_wakeup(&gAllObservedEvent);
            thread_terminate(current_thread());
            return;
        }
        if (mach_absolute_time() >= deadline) {
            break;
        }
        assert_wait_deadline(&gSmpEvent[cpu], THREAD_UNINT, deadline);
        if (probeSecondary(cpu, requested) != ObserveStep::kWait) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            continue;
        }
        if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT &&
            probeSecondary(cpu, requested) == ObserveStep::kWait) {
            break;
        }
    }
    const switch_smp_record *record = &switch_secondary_records[self->logicalId];
    // A core that never acknowledged the scheduler gets no work: leave it out and continue. One that joined
    // the scheduler but cannot take interrupts would hang the system, so that still stops the boot.
    if (!__atomic_load_n(&armcpu_smp_scheduler_ack[self->logicalId], __ATOMIC_ACQUIRE)) {
        IOLog("ArmCpu: CPU%u did not start (rc=%d step=%u fail=%u entry=%llu error=%llu ESR=%llx ELR=%llx); continuing "
              "without it\n",
              self->logicalId, armcpu_smp_psci_rc[self->logicalId], armcpu_smp_step[self->logicalId],
              armcpu_smp_fail[self->logicalId], record->stage, record->error, record->esr, record->elr);
        thread_terminate(current_thread());
    }
    panic("ArmCpu: CPU%u startup failed rc=%d step=%u fail=%u entry=%llu error=%llu ESR=%llx ELR=%llx FAR=%llx "
          "sched=%u self=%u cross=%u/%u",
          self->logicalId, armcpu_smp_psci_rc[self->logicalId], armcpu_smp_step[self->logicalId],
          armcpu_smp_fail[self->logicalId], record->stage, record->error, record->esr, record->elr, record->far,
          armcpu_smp_scheduler_ack[self->logicalId], armcpu_smp_self_ipi_ack[self->logicalId],
          armcpu_smp_cross_out[self->logicalId], armcpu_smp_cross_back[self->logicalId]);
    thread_terminate(current_thread());
}

void ArmCpu::startSecondary()
{
    thread_t thread = nullptr;
    if (kernel_thread_start(&ArmCpu::startThread, this, &thread) != KERN_SUCCESS) {
        armcpu_smp_psci_rc[logicalId] = -1000;
        return;
    }
    thread_deallocate(thread);
}

void ArmCpu::initCPU(bool boot)
{
    if (!boot) {
        resumeCPU();
        return;
    }
    if (secondary) {
        __atomic_store_n(&armcpu_smp_step[logicalId], 5U, __ATOMIC_RELEASE);
        const uint64_t mpidr = readMpidr();
        armcpu_smp_seen_mpidr[logicalId] = static_cast<uint32_t>(mpidr);
        // A failure is recorded and the core parked (rather than a panic that hides the other cores' state).
        if (armcpu::mpidrAffinity(mpidr) != affinity) {
            __atomic_store_n(&armcpu_smp_fail[logicalId], 1U, __ATOMIC_RELEASE);
            for (;;) {
                __asm__ volatile("wfe");
            }
        }
        if (gicV2 ? !prepareGicV2Local() : !wakeRedistributor(true)) {
            // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): start() refused a logical ID past the slots
            __atomic_store_n(&armcpu_smp_fail[logicalId], 2U, __ATOMIC_RELEASE);
            for (;;) {
                __asm__ volatile("wfe");
            }
        }
        __atomic_store_n(&armcpu_smp_step[logicalId], 6U, __ATOMIC_RELEASE);
        enableGic();
        armcpu::tune::applyCore();
        // The shared IOCPUInterruptController blocks registrations until every core is enabled, so the secondary cores
        // install their handler directly. ml_install_interrupt_handler() records it in the calling core's cpu_data.
        ml_install_interrupt_handler(this, static_cast<int>(logicalId), this,
                                     reinterpret_cast<IOInterruptHandler>(&ArmCpu::dispatch), nullptr);
        enableCPUTimeBase(true);
        setCPUState(kIOCPUStateRunning);
        if (gicV2) {
            publishGicTarget(logicalId, gicV2TargetBit);
        }
        __atomic_store_n(&armcpu_smp_step[logicalId], 7U, __ATOMIC_RELEASE);
        if (!gicV2) {
            __atomic_fetch_add(&armcpu_smp_running, 1U, __ATOMIC_RELEASE);
        }
        // XNU clears SIGPdisabled for a core the first time that core takes an IPI, and cpu_signal() silently skips a core until then; Apple's
        // CPU driver provokes it with a self-IPI from initCPU (osfmk/kern/machine.c, processor_up).
        signalCPU(this);
        return;
    }
    if (gController == nullptr) {
        // xnu-12377 boots the boot processor inside ml_processor_register (processor_boot), before start() has set
        // up the interrupt controller; the self-IPI below would find no handler in this core's cpu_data.
        ml_install_interrupt_handler(this, static_cast<int>(logicalId), this,
                                     reinterpret_cast<IOInterruptHandler>(&ArmCpu::dispatch), nullptr);
    }
    enableGic();
    enableCPUTimeBase(true);
    setCPUState(kIOCPUStateRunning);
    if (gicV2) {
        publishGicTarget(logicalId, gicV2TargetBit);
    }
    signalCPU(this);
}

void ArmCpu::dispatch(void *target, void *, void *, int)
{
    static_cast<ArmCpu *>(target)->interrupt();
}

// Every interrupt on every core comes through here: each core's own counters are plain stores (only that core writes
// its slot, with interrupts masked), not exclusive-monitor read-modify-writes.
void ArmCpu::interrupt()
{
    if (gicV2) {
        struct CpuInterface {
            const ArmCpu *cpu;
            uintptr_t registers;
            uintptr_t distributor;

            uint32_t acknowledge() const
            {
                return read32(registers, 0xc);
            }

            // The whole acknowledge: an SGI's source CPU bits [12:10] go back with its INTID.
            void end(uint32_t acknowledge) const
            {
                write32(registers, 0x10, acknowledge);
            }

            void timer() const
            {
                cpu->timerInterrupt();
            }

            void ipi(uint32_t acknowledge) const
            {
                cpu->ipiInterrupt();
                if (!__atomic_load_n(&gIpiQualified, __ATOMIC_RELAXED))
                    gicV2IpiObserved(cpu->logicalId, acknowledge);
            }

            void other(uint32_t intid) const
            {
#if DEVELOPMENT || DEBUG
                countOwn(gCoreIrqCounts[cpu->logicalId].spi);
#endif
                ArmCpu::otherInterrupt(distributor, intid);
            }
        } cpuInterface{this, gV2CpuIf, gDist};

        switchgic::acknowledgeLoop(cpuInterface);
        return;
    }
    for (;;) {
        uint64_t id = 0;
        __asm__ volatile("mrs %0, icc_iar1_el1" : "=r"(id));
        const uint32_t intid = static_cast<uint32_t>(id & 0xffffff);
        if (intid >= switchgic::kSpurious)
            break;
        if (intid == switchgic::kTimerPpi) {
            timerInterrupt();
        } else if (intid == switchgic::kIpiSgi) {
            ipiInterrupt();
        } else {
            otherInterrupt(gDist, intid);
        }
        __asm__ volatile("msr icc_eoir1_el1, %0\nisb" ::"r"(id) : "memory");
    }
}

void ArmCpu::timerInterrupt() const
{
    rtclock_intr(0);
#if DEVELOPMENT || DEBUG
    countOwn(gCoreIrqCounts[logicalId].timer);
    const uint32_t v = __atomic_load_n(&gCoreIrqCounts[logicalId].timer, __ATOMIC_RELAXED);
    if ((v & 63u) == 1u)
        __atomic_store_n(&armcpu_core_timer[logicalId], v, __ATOMIC_RELAXED);
#endif
}

void ArmCpu::ipiInterrupt() const
{
    if (ipi_handler != nullptr) {
        ipi_handler();
    }
#if DEVELOPMENT || DEBUG
    countOwn(gCoreIrqCounts[logicalId].sgi);
    const uint32_t v = __atomic_load_n(&gCoreIrqCounts[logicalId].sgi, __ATOMIC_RELAXED);
    if ((v & 63u) == 1u)
        __atomic_store_n(&armcpu_core_sgi[logicalId], v, __ATOMIC_RELAXED);
#endif
}

// An SPI goes to its driver's vector; one no driver owns is disabled at `distributor` and counted.
void ArmCpu::otherInterrupt(uintptr_t distributor, uint32_t intid)
{
    if (intid >= 32 && switch_gic_dispatch(intid))
        return;
    if (intid >= 32 && distributor != 0) {
        __atomic_add_fetch(&armcpu_spi_unhandled, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&armcpu_spi_unhandled_id, intid, __ATOMIC_RELAXED);
        write32(distributor, 0x180 + (intid / 32) * 4, 1U << (intid % 32));
        __asm__ volatile("dsb oshst" ::: "memory");
        return;
    }
    panic("ArmCpu: unexpected architectural IRQ %u", intid);
}

// This core's GICv2 CPU interface, for a lost-interrupt panic (ArmGIC::describe). An SPI pending and enabled for this
// core but held off while higher-priority interrupts still arrive is below its running priority: one this core
// acknowledged and never ended.
extern "C" void armcpu_gic_cpu_describe(char *buffer, size_t size)
{
    if (!gV2CpuIf) {
        snprintf(buffer, size, "cpu%d: no GICv2 CPU interface", cpu_number());
        return;
    }
    snprintf(buffer, size, "cpu%d rpr %#x hppir %#x apr %#x pmr %#x", cpu_number(), read32(gV2CpuIf, 0x14),
             read32(gV2CpuIf, 0x18), read32(gV2CpuIf, 0xd0), read32(gV2CpuIf, 0x4));
}

void ArmCpu::signalCPU(IOCPU *target)
{
#if DEVELOPMENT || DEBUG
    if (OSDynamicCast(ArmCpu, target) == nullptr) {
        panic("ArmCpu: unsupported CPU signal target");
    }
#endif
    const ArmCpu *peer = static_cast<const ArmCpu *>(target);
    if (peer == nullptr || (peer->signalTarget() & 0xff) >= 16) {
        panic("ArmCpu: unsupported CPU signal target");
    }
    const uint64_t aff = peer->signalTarget();
    if (gicV2) {
        if (!peer->gicV2) {
            panic("ArmCpu: mixed GIC CPU signal target");
        }
        if (peer == this) {
            switchgic::sendSgi([this] {
                write32(dist, 0xf00, 2U << 24);  // Requesting CPU, SGI 0.
            });
        } else {
            const uint32_t targetMask = __atomic_load_n(&peer->gicV2TargetBit, __ATOMIC_RELAXED);
            if (!gNativeSmp || !targetMask || (targetMask & (targetMask - 1))) {
                panic("ArmCpu: GICv2 CPU%u target unavailable", peer->logicalId);
            }
            gicV2Send(targetMask);
        }
        return;
    }
    const uint64_t sgi =
        ((aff & 0xff00000000ULL) << 16) | ((aff & 0xff0000) << 16) | ((aff & 0xff00) << 8) | (1ULL << (aff & 0xff));
    __asm__ volatile("dsb ishst\nmsr icc_sgi1r_el1, %0\nisb" ::"r"(sgi) : "memory");
}

void ArmCpu::enableCPUTimeBase(bool enabled)
{
    const uint64_t value = enabled ? 1 : 2;
    __asm__ volatile("msr cntv_ctl_el0, %0\nisb" ::"r"(value) : "memory");
}

// On the core going down, from cpu_sleep() (PE_cpu_machine_quiesce), interrupts off, on its interrupt stack. The
// boot CPU runs the platform quiesce actions first (SwitchSuspend: GPIO, pinmux and GIC distributor saved): the
// secondaries are already off by then. ml_arm_sleep() publishes the sleep token, stops the timebase and calls
// arm64_prepare_for_sleep(), which hands over to psciSleep() below; it does not return.
void ArmCpu::quiesceCPU()
{
    __atomic_fetch_add(&armcpu_quiesce_calls, 1U, __ATOMIC_RELAXED);
    if (!gSystemSleep || !gicV2) {
        panic("ArmCpu: CPU%u quiesce for system sleep, but SwitchSuspend did not enable SC7", logicalId);
    }
    if (!secondary) {
        switch_sleep_trail(SWITCH_STEP_QUIESCE);
        const kern_return_t result = IOCPURunPlatformQuiesceActions();
        if (result != KERN_SUCCESS) {
            panic("ArmCpu: platform quiesce actions failed (%d)", result);
        }
    }
    enableCPUTimeBase(false);
    write32(gV2CpuIf, 0, read32(gV2CpuIf, 0) & ~1U);
    write32(dist, 0x280, 1U << 27);
    write32(dist, 0xf10, 0xffU);
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    if (secondary) {
        __atomic_store_n(&armcpu_gic_targets[logicalId], 0U, __ATOMIC_RELEASE);
        setCPUState(kIOCPUStateStopped);
    }
    ml_arm_sleep();
}

// IOCPUSleepKernel() (iokit/Kernel/IOCPU.cpp) calls this on the boot CPU's thread for each running secondary and
// then for the boot CPU itself. processor_exit() takes the processor out of the scheduler and runs cpu_sleep() on
// it (osfmk/kern/machine.c processor_offline_intstack). For a secondary it returns once that core is on its sleep
// path; for the boot CPU it returns after wake, as AppleARMSMP's IOCPUSleepKernel does.
void ArmCpu::haltCPU()
{
    __atomic_fetch_add(&armcpu_halt_calls, 1U, __ATOMIC_RELAXED);
    if (!gSystemSleep) {
        panic("ArmCpu: CPU%u halt requested, but SwitchSuspend did not enable SC7", logicalId);
    }
    if (secondary) {
        switch_sleep_trail(SWITCH_STEP_HALT_CPU1 + logicalId - 1);
    } else {
        // IOCPUSleepKernel has just stopped IOPMrootDomain's sleep watchdog: from here to the wake, a hang that does not
        // end in SC7 warm-resets instead. SC7 powers the timer down with the rest of the core.
        switch_sleep_trail(SWITCH_STEP_HALT_BOOT_CPU);
        switch_power_trail_watch(kSleepWatchSeconds, "SC7 entry");
    }
#if !XNU_12377_121_6
    // xnu-12377 IOCPUSleepKernel calls processor_sleep() directly after haltCPU() and stubs processor_exit() to fail.
    const kern_return_t result = processor_exit(machProcessor);
    if (result != KERN_SUCCESS) {
        panic("ArmCpu: processor_exit for CPU%u failed (%d)", logicalId, result);
    }
#endif
}

// initCPU(false): the core is back from system sleep. The boot CPU comes through ATF's SYSTEM_SUSPEND return and
// XNU's reset path; a secondary through PSCI CPU_ON (startCPU on processor_start). The GIC distributor lost its
// state in SC7 (ATF re-initialized it): the boot CPU's platform active actions restore the SPIs (SwitchSuspend ->
// ArmGIC) before its interface is enabled. Each core re-sends itself the IPI that clears XNU's SIGPdisabled
// (osfmk/kern/machine.c processor_offline: "PE_cpu_machine_init() ... sends a self-IPI").
void ArmCpu::resumeCPU()
{
    if (!secondary)
        switch_sleep_trail(SWITCH_STEP_RESUME_CPU);
    if (!gSystemSleep || !gicV2) {
        panic("ArmCpu: CPU%u resumed, but system sleep is not enabled", logicalId);
    }
    const uint64_t mpidr = readMpidr();
    if (armcpu::mpidrAffinity(mpidr) != affinity) {
        panic("ArmCpu: CPU%u resumed on MPIDR %#llx, expected %#llx", logicalId, mpidr, affinity);
    }
    armcpu::tune::applyCore();
    if (!secondary) {
        armcpu::tune::restoreMselect();
    }
    configureBankedV2();
    if (!secondary) {
        switch_sleep_trail(SWITCH_STEP_RESUME_ACTIVE);
        const kern_return_t result = IOCPURunPlatformActiveActions();
        if (result != KERN_SUCCESS) {
            panic("ArmCpu: platform active actions failed (%d)", result);
        }
    } else {
        ml_install_interrupt_handler(this, static_cast<int>(logicalId), this,
                                     reinterpret_cast<IOInterruptHandler>(&ArmCpu::dispatch), nullptr);
    }
    enableGic();
    enableCPUTimeBase(true);
    setCPUState(kIOCPUStateRunning);
    if (secondary) {
        publishGicTarget(logicalId, gicV2TargetBit);
    }
    signalCPU(this);
}

// arm64_prepare_for_sleep()'s handler (XNU diff), on the core going down, after ml_arm_sleep(). PSCI 1.0 (Arm DEN
// 0022D): CPU_OFF 0x84000002, AFFINITY_INFO 0xC4000004 (1 = OFF), SYSTEM_SUSPEND 0xC400000E. SYSTEM_SUSPEND is
// refused while another core is still on at the firmware, and ml_arm_sleep() only waits for their sleep tokens,
// which come just before their CPU_OFF: the boot CPU waits (bounded) for AFFINITY_INFO to report each one off.
// The boot CPU resumes at switch_secondary_entry (EL2 -> EL1, then XNU's reset vector, start.s) with record 0.
static void cleanToMemory(const void *start, size_t length);

static void psciSleep(boolean_t)
{
    const uint64_t mpidr = readMpidr();
    const uint32_t cpu = static_cast<uint32_t>(mpidr & 0xff);
    if (cpu != 0) {
        const int64_t rc = psciCall(false, 0x84000002, 0, 0, 0);
        panic("ArmCpu: PSCI CPU_OFF on CPU%u returned %lld", cpu, rc);
    }
    switch_sleep_trail(SWITCH_STEP_PSCI_PEERS_OFF);
    for (uint64_t peer = 1; gNativeSmp && peer < SWITCH_SMP_CORE_COUNT; ++peer) {
        const uint64_t started = counter();
        int64_t state = 0;
        while ((state = psciCall(false, 0xc4000004, peer, 0, 0)) != 1) {
            if (counter() - started > UINT64_C(19200000) / 10) {
                panic("ArmCpu: CPU%llu still on at the firmware 100 ms after its sleep token (AFFINITY_INFO %lld)",
                      peer, state);
            }
        }
    }
    armcpu::fillBootRecord();
#if DEVELOPMENT || DEBUG
    // ATF's SYSTEM_SUSPEND returns at once, without suspending, while an interrupt is pending here (psci_suspend.c).
    uint64_t pending = 0;  // NOLINT(misc-const-correctness): written by the asm after it
    __asm__ volatile("mrs %0, isr_el1" : "=r"(pending));
    switch_power_trail("isr_el1 %#llx", pending);
#endif
    switch_panic_save_watchdog(0);
    if (switch_suspend_sc7_aborted()) {
        switch_power_trail("sc7 aborted before PSCI SYSTEM_SUSPEND");
        switch_cpu_abort_sleep();
    }
    switch_sleep_trail(SWITCH_STEP_SYSTEM_SUSPEND);
    const int64_t rc = psciCall(false, 0xc400000e, gSleepEntryPA, gSleepRecordPA, 0);
    if (rc == 0) {
        switch_power_trail("PSCI SYSTEM_SUSPEND returned 0; resuming");
        switch_cpu_abort_sleep();
    }
    panic("ArmCpu: PSCI SYSTEM_SUSPEND returned %lld", rc);
}

#if DEVELOPMENT || DEBUG
// The boot CPU back from SC7, the first C the kernel runs there (arm_init_cpu): interrupts off, the timebase not yet
// rebased. I2C5 pads remain locked in PMC DPD until SwitchSuspend::activate(), so only the RAM trail and watchdog run
// here (arm_watchdog restores TIMERUS_USEC_CFG first).
static void sc7Exit()
{
    switch_sleep_trail(SWITCH_STEP_RESUME);
    switch_power_trail_watch(kSleepWatchSeconds, "SC7 exit");
}
#endif

// The boot CPU's PSCI entry record, which only system sleep and C7 use (secondaries get theirs at CPU_ON).
void armcpu::fillBootRecord()
{
    switch_smp_record *record = &switch_secondary_records[0];
    memset(record, 0, sizeof(*record));
    record->magic = SWITCH_SMP_MAGIC;
    record->mpidr = 0;
    record->logical = 0;
    record->cntfrq = UINT64_C(19200000);
    record->cntvoff = 0;
    record->reset_pa = ml_static_vtop(reinterpret_cast<vm_offset_t>(LowResetVectorBase));
    cleanToMemory(record, sizeof(*record));
}

int64_t armcpu::psciSmc(uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
    return psciCall(false, function, a, b, c);
}

bool armcpu::psciSmcConduit()
{
    bool hvc = false;
    return psciConduit(&hvc) && !hvc;
}

bool armcpu::nativeGicV2Smp()
{
    return gSharedGicV2 && gNativeSmp && (armcpu_gic_ready != 0u) &&
           __atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) == SWITCH_SMP_CORE_COUNT - 1;
}

uintptr_t armcpu::gicDistributor()
{
    return gDist;
}

// SwitchSuspend's start: system sleep is possible when native GICv2 SMP (or the boot CPU alone) runs on switchroot
// ATF's PSCI with CPU_OFF, AFFINITY_INFO and SYSTEM_SUSPEND, and the kernel has the sleep hook. Returns 0 and turns
// sleep on, or -1 with the reason in `why`.
extern "C" int armcpu_system_sleep_enable(char *why, size_t size)
{
    if (gNativeSmp && !__atomic_load_n(&gCpuInitCompleted, __ATOMIC_ACQUIRE)) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
        while (!__atomic_load_n(&gCpuInitCompleted, __ATOMIC_ACQUIRE) && mach_absolute_time() < deadline) {
            assert_wait_deadline(&gCpuInitEvent, THREAD_UNINT, deadline);
            if (__atomic_load_n(&gCpuInitCompleted, __ATOMIC_ACQUIRE)) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                break;
            }
            if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) {
                break;
            }
        }
    }
    const char *reason = nullptr;
    bool hvc = false;
    int64_t rc = 0;
    const uint64_t frequency = counterFrequency();
    if (!switch_cpu_sleep_hook_present) {
        reason = "the kernel does not call switch_cpu_sleep_handler (XNU sleep diff)";
    } else if (armcpu_gic_version != 2 || !armcpu_gic_ready) {
        reason = "no GICv2 up";
    } else if (ml_get_max_cpu_number() != 0 && !gNativeSmp) {
        reason = "secondary cores without native SMP";
    }
    // A core parked after a failed start stays on at the firmware, and SYSTEM_SUSPEND would wait for it forever.
    else if (gNativeSmp && __atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) != SWITCH_SMP_CORE_COUNT - 1) {
        reason = "not every secondary core is running";
    } else if (!__atomic_load_n(&gCpuInitCompleted, __ATOMIC_ACQUIRE)) {
        reason = "CPU init not completed (ml_cpu_init_completed)";
    } else if (!psciConduit(&hvc) || hvc) {
        reason = "no PSCI SMC conduit in /psci";
    } else if ((static_cast<uint64_t>(psciCall(false, 0x84000000, 0, 0, 0)) >> 16) < 1) {
        reason = "PSCI older than 1.0";
    } else {
        reason = missingPsciFeature(&rc);
        if (!reason && frequency != UINT64_C(19200000)) {
            reason = "CNTFRQ is not 19.2 MHz";
        }
    }
    if (!reason) {
        gSleepEntryPA = ml_static_vtop(reinterpret_cast<vm_offset_t>(switch_secondary_entry));
        gSleepRecordPA = ml_static_vtop(reinterpret_cast<vm_offset_t>(&switch_secondary_records[0]));
        if (!gSleepEntryPA || gSleepEntryPA >= UINT64_C(0x100000000) || !gSleepRecordPA || (gSleepRecordPA & 63) ||
            ml_vtophys(reinterpret_cast<vm_offset_t>(&switch_secondary_records[0])) != gSleepRecordPA) {
            reason = "the PSCI entry or record 0 is not a usable physical address";
        }
    }
    if (reason) {
        snprintf(why, size, "%s (PSCI rc %lld)", reason, rc);
        return -1;
    }
    gSystemSleep = true;
    switch_cpu_sleep_handler = psciSleep;
#if DEVELOPMENT || DEBUG
    switch_cpu_wake_handler = sc7Exit;
#endif
    return 0;
}

// The new core runs with its MMU and caches off until start_cpu enables them, so it reads the reset vector, ResetHandlerData
// and the boot arguments from memory. Write those lines back to the point of coherency first: on this SoC the boot CPU's
// dirty cache lines are not guaranteed to be visible to a core with caches off (XNU only flushes the per-CPU data).
static void cleanToMemory(const void *start, size_t length)
{
    switch_dcache_clean(start, length);
    __asm__ volatile("isb" ::: "memory");
}

static bool cleanKernelSegments()
{
    const kernel_mach_header_t *header = &_mh_execute_header;
    if (header->magic != MH_MAGIC_KERNEL || header->ncmds > 128 || header->sizeofcmds > 65536) {
        return false;
    }
    const uint8_t *command = reinterpret_cast<const uint8_t *>(header + 1);
    const uint8_t *end = command + header->sizeofcmds;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (static_cast<size_t>(end - command) < sizeof(load_command)) {
            return false;
        }
        const load_command *load = reinterpret_cast<const load_command *>(command);
        // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): the load commands follow the Mach-O header
        if (load->cmdsize < sizeof(*load) || load->cmdsize > static_cast<size_t>(end - command)) {
            return false;
        }
        if (load->cmd == LC_SEGMENT_KERNEL) {
            if (load->cmdsize < sizeof(kernel_segment_command_t)) {
                return false;
            }
            const kernel_segment_command_t *seg = reinterpret_cast<const kernel_segment_command_t *>(command);
            if (seg->vmsize > UINTPTR_MAX - seg->vmaddr || seg->vmsize > (UINT64_C(1) << 30) ||
                seg->vmaddr + seg->vmsize > UINTPTR_MAX - SWITCH_HW_PAGE_MASK) {
                return false;
            }
            if (static_cast<uint32_t>(seg->initprot) & static_cast<uint32_t>(VM_PROT_READ)) {
                // Discarded KLD/LINKEDIT pages can be unmapped by this point. Clean
                // only currently mapped RAM pages, never an MMIO alias or a hole.
                for (uintptr_t va = seg->vmaddr & ~SWITCH_HW_PAGE_MASK; va < seg->vmaddr + seg->vmsize;
                     va += SWITCH_HW_PAGE_SIZE) {
                    const uint64_t pa = ml_vtophys(va);
                    if (pa && switch_dma_pa_managed(pa)) {
                        switch_dcache_clean_lines(reinterpret_cast<const void *>(va), SWITCH_HW_PAGE_SIZE);
                    }
                }
            }
        }
        command += load->cmdsize;
    }
    // One barrier completes every page's clean (and anything written before), ahead of the core that reads them.
    switch_dcache_sync();
    __asm__ volatile("isb" ::: "memory");
    return command == end;
}

kern_return_t ArmCpu::startCPU(vm_offset_t, vm_offset_t)
{
    if (!secondary) {
        return KERN_NOT_SUPPORTED;
    }
    // After system sleep the same CPU_ON brings the core back (IOCPUSleepKernel -> processor_wake/start); only a core
    // that sleep stopped may be started a second time. cpu_start() discards startCPU()'s return value, so any failure
    // on resume panics here instead of timing out seconds later in processor_wait_for_start().
    const bool resume = gSystemSleep && getCPUState() == kIOCPUStateStopped;
    bool hvc = false;
    if (!psciConduit(&hvc)) {
        armcpu_smp_psci_rc[logicalId] = -1001;
        if (resume) {
            panic("ArmCpu: CPU%u resume start failed (-1001): no PSCI conduit", logicalId);
        }
        return KERN_NOT_SUPPORTED;
    }
    __atomic_store_n(&armcpu_smp_conduit, hvc ? 2U : 1U, __ATOMIC_RELAXED);
    // PSCI 0.2 CPU_ON (SMC64 function id); the entry point is the kernel's physical reset vector page, whose reset
    // code selects this core's cpu_data entry by MPIDR affinity. The context id is unused by that code.
    uint64_t entry = static_cast<uint64_t>(ml_static_vtop(reinterpret_cast<vm_offset_t>(LowResetVectorBase)));
    uint64_t context = 0;
    if (gicV2) {
        PsciQualifyDetail qualify;
        const bool alreadyAttempted = __atomic_exchange_n(&gCpuOnAttempted[logicalId], 1U, __ATOMIC_ACQ_REL) != 0u;
        const bool precheckOk =
            gNativeSmp && logicalId < SWITCH_SMP_CORE_COUNT && affinity == logicalId && (!alreadyAttempted || resume);
        if (!precheckOk || !qualifyNativePsci(affinity, &qualify)) {
            armcpu_smp_psci_rc[logicalId] = -1002;
            if (resume) {
                panic("ArmCpu: CPU%u resume start failed (-1002): native=%u affinity=%#llx reason=%s rc=%lld "
                      "aff0=%lld affN=%lld",
                      logicalId, gNativeSmp ? 1U : 0U, static_cast<unsigned long long>(affinity),
                      qualify.reason != nullptr ? qualify.reason : "precheck", static_cast<long long>(qualify.rc),
                      static_cast<long long>(qualify.bootAffinityState),
                      static_cast<long long>(qualify.targetAffinityState));
            }
            return KERN_NOT_SUPPORTED;
        }
        const uint64_t frequency = counterFrequency();
        switch_smp_record *record = &switch_secondary_records[logicalId];
        context = ml_static_vtop(reinterpret_cast<vm_offset_t>(record));
        const uint64_t reset = entry;
        entry = ml_static_vtop(reinterpret_cast<vm_offset_t>(switch_secondary_entry));
        if (frequency != UINT64_C(19200000) || !entry || entry >= UINT64_C(0x100000000) || !reset ||
            reset >= UINT64_C(0x100000000) || !context || (context & 63) ||
            context > UINT64_C(0x100000000) - sizeof(*record) ||
            ml_vtophys(reinterpret_cast<vm_offset_t>(record)) != context ||
            ml_vtophys(reinterpret_cast<vm_offset_t>(record) + sizeof(*record) - 1) != context + sizeof(*record) - 1) {
            armcpu_smp_psci_rc[logicalId] = -1003;
            if (resume) {
                panic("ArmCpu: CPU%u resume start failed (-1003): cntfrq=%llu entry=%#llx reset=%#llx ctx=%#llx",
                      logicalId, static_cast<unsigned long long>(frequency), static_cast<unsigned long long>(entry),
                      static_cast<unsigned long long>(reset), static_cast<unsigned long long>(context));
            }
            return KERN_FAILURE;
        }
        memset(record, 0, sizeof(*record));
        record->magic = SWITCH_SMP_MAGIC;
        record->mpidr = affinity;
        record->logical = logicalId;
        record->cntfrq = frequency;
        record->cntvoff = 0;
        record->reset_pa = reset;
        if (!resume && !cleanKernelSegments()) {
            armcpu_smp_psci_rc[logicalId] = -1004;
            return KERN_FAILURE;
        }
        const int publishErr = switch_smp_publish_cpu_state();
        if (publishErr != 0) {
            armcpu_smp_psci_rc[logicalId] = -1004;
            if (resume) {
                panic("ArmCpu: CPU%u resume start failed (-1004): publish_cpu_state=%d", logicalId, publishErr);
            }
            return KERN_FAILURE;
        }
        cleanToMemory(record, sizeof(*record));
    } else {
        // The generic GICv3 path. Native GICv2 publishes the actual Mach segments and kernel-owned CPU/table closure
        // above.
        cleanToMemory(LowResetVectorBase, 0x10000);
        cleanToMemory(ResetHandlerData, 0x1000);
        cleanToMemory(const_boot_args, 0x1000);
    }
    const int64_t result = psciCall(hvc, 0xc4000003ULL, armcpu::mpidrAffinity(affinity), entry, context);
    armcpu_smp_psci_rc[logicalId] = static_cast<int32_t>(result);
    if (result != 0) {
        if (resume) {
            panic("ArmCpu: CPU%u resume PSCI CPU_ON failed (rc=%lld affinity=%#llx entry=%#llx ctx=%#llx)", logicalId,
                  static_cast<long long>(result), static_cast<unsigned long long>(affinity),
                  static_cast<unsigned long long>(entry), static_cast<unsigned long long>(context));
        }
        return KERN_FAILURE;
    }
    // Advance step to 4 only if the newly started core has not already reached step 5+ (or step 8 on SC7 resume).
    uint32_t expected = 3U;
    __atomic_compare_exchange_n(&armcpu_smp_step[logicalId], &expected, 4U, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    expected = 2U;
    __atomic_compare_exchange_n(&armcpu_smp_step[logicalId], &expected, 4U, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return KERN_SUCCESS;
}

extern "C" void armcpu_smp_timeout_describe(unsigned int cpu, char *buffer, size_t size)
{
    if (buffer == nullptr || size == 0) {
        return;
    }
    buffer[0] = '\0';
    armcpu::SmpStartTimeoutSnapshot snap = {};
    if (cpu < ARMCPU_SMP_SLOTS) {
        snap.hasSmp = true;
        snap.psciRc = __atomic_load_n(&armcpu_smp_psci_rc[cpu], __ATOMIC_ACQUIRE);
        snap.step = __atomic_load_n(&armcpu_smp_step[cpu], __ATOMIC_ACQUIRE);
        snap.fail = __atomic_load_n(&armcpu_smp_fail[cpu], __ATOMIC_ACQUIRE);
    }
    if (gSharedGicV2 && gNativeSmp && cpu < SWITCH_SMP_CORE_COUNT) {
        if (__atomic_load_n(&armcpu_smp_conduit, __ATOMIC_ACQUIRE) == 1U) {
            snap.hasAffinityInfo = true;
            snap.affinityInfo = psciCall(false, 0xc4000004, cpu, 0, 0);
        }
        const switch_smp_record *record = &switch_secondary_records[cpu];
        invalidateSecondaryStatus(record);
        snap.hasRecord = true;
        snap.stage = record->stage;
        snap.error = record->error;
        snap.esr = record->esr;
        snap.elr = record->elr;
        snap.far = record->far;
        snap.sctlr = record->sctlr;
    }
    if (gDiagPmc != nullptr && gDiagFlow != nullptr && gDiagCar != nullptr && cpu < SWITCH_SMP_CORE_COUNT) {
        snap.hasSoc = true;
        snap.pmcPwrgateStatus = switch_mmio_read32(gDiagPmc, 0x438);
        snap.flowCsr = switch_mmio_read32(gDiagFlow, armcpu::flowCtrlCpuCsrOffset(cpu));
        snap.flowHalt = switch_mmio_read32(gDiagFlow, armcpu::flowCtrlCpuHaltOffset(cpu));
        snap.carCpuCmplxStatus = switch_mmio_read32(gDiagCar, 0x470);
        snap.carCclkgBurst = switch_mmio_read32(gDiagCar, 0x368);
    }
    armcpu::formatSmpTimeoutDetail(snap, buffer, size);
}

const OSSymbol *ArmCpu::getCPUName()
{
    return cpuName;
}
