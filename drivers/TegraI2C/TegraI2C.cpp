// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tegra210 I2C master: packet mode with PIO FIFOs, per-bus non-blocking async FIFO queue, every completion by
// interrupt. Register layout and bring-up follow hekate bdk/soc/{i2c,clock,pinmux}.c (proven on this board); packet
// headers, FIFO triggers, the interrupt handler and error handling follow Linux i2c-tegra.c (tegra_i2c_xfer_msg,
// tegra_i2c_isr; T210 has_config_load_reg, has_per_pkt_xfer_complete_irq, supports_bus_clear).
//
// Chained buses (I2C3, the touch panel's): a write-then-read is one submission, as L4T's
// tegra_i2c_multi_pkt_xfer sends an i2c_transfer of several messages on T210 (switchroot's 4.9 kernel, the one that
// drives this board's FTM4): the write packet (REPEAT_START, no per-packet interrupt), its payload and the read packet's
// header go into the TX FIFO together (at most 3 + 2 + 3 words, so writes of up to 8 bytes), and the one completion is
// ALL_PACKETS_XFER_COMPLETE, after the read. One interrupt and one wake-up per register read instead of two of each and
// the wait between the packets. A read that fits the 32-byte RX FIFO (hekate i2c_xfer_packet; L4T
// I2C_PIO_MODE_MAX_LEN) leaves the RX request masked and is drained at the completion, so it takes no RX interrupts.
// A longer read goes by APB DMA (request 23, tegra210.dtsi i2c@7000c500 dmas; one word per request at the 1-word RX
// trigger); the completion then also waits for the channel's end of count. Each stays off until the bus's owner has
// checked it once against the one-packet path (tegra_i2c_transfer_chained / _dma, TegraI2C.h), and a check that fails
// costs one line and that path for the boot, never a panic: a chain whose completion never comes times out (nothing is
// left asserted), and a DMA end of count that has never reached the CPU is reported, not panicked on; once one has, a
// lost one panics. Other buses keep one packet per message.
#ifdef TEGRA_I2C_HOST_MODEL
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#else
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <sys/types.h>
#include <string.h>
#include "TegraI2C.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraAPBDMA/TegraAPBDMA.h"
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../../kits/SwitchLock/SwitchBusQueue.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#ifndef TEGRA_I2C_HOST_MODEL
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchMMIO/SwitchKernelContext.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
// kernel/switch/diag/threads.c
extern "C" void switch_print_processors(const char *who);
#else
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
// NOLINTNEXTLINE(readability-redundant-declaration): host model stubs supply preemption_enabled
extern "C" boolean_t preemption_enabled(void);

inline bool switch_can_sleep_context()
{
    return preemption_enabled() != 0;
}
#endif

namespace {
constexpr vm_offset_t kI2CPA = 0x7000C000, kI2CSize = 0x2000;          // I2C1..I2C6
constexpr vm_offset_t kCarPA = 0x60006000, kCarSize = 0x1000;          // CLK_RST_CONTROLLER
constexpr vm_offset_t kPinmuxPA = 0x70003000, kPinmuxSize = 0x1000;    // PINMUX_AUX
constexpr vm_offset_t kApbMiscPA = 0x70000000, kApbMiscSize = 0x1000;  // APB_MISC: the pads' drive (GP_*_CFGPADCTRL)
constexpr unsigned kBuses = 5;
constexpr uint32_t kClkM = 19200000;  // CLK_M = 38.4 MHz OSC / 2
constexpr uint32_t kBusDivide = 48;   // (TLOW 4 + THIGH 2 + 2) * (CLK_DIVISOR std/fast 5 + 1)
constexpr uint32_t kGraceMs = 50;     // after a timed-out wait, for an interrupt action already under way
constexpr unsigned kFifoWords = 8;    // TX and RX FIFO depth, 32-bit words (hekate i2c_xfer_packet: 32 bytes each)
constexpr size_t kChainMaxWrite =
    static_cast<size_t>(kFifoWords - 6) * 4;  // a chain's write payload: both headers + it fit the TX FIFO
constexpr uint32_t kDmaBufferSize = 4096;     // TEGRA_I2C_MAX_TRANSFER

// Controller registers.
enum : uint32_t {
    CNFG = 0x00,
    SL_CNFG = 0x20,
    SL_ADDR1 = 0x2c,
    SL_ADDR2 = 0x30,
    TX_FIFO = 0x50,
    RX_FIFO = 0x54,
    PACKET_TRANSFER_STATUS = 0x58,
    FIFO_CONTROL = 0x5c,
    FIFO_STATUS = 0x60,
    INT_MASK = 0x64,
    INT_STATUS = 0x68,
    CLK_DIVISOR = 0x6c,
    BUS_CLEAR_CNFG = 0x84,
    BUS_CLEAR_STATUS = 0x88,
    CONFIG_LOAD = 0x8c,
    INTERFACE_TIMING_0 = 0x94,
};

enum : uint32_t {
    CNFG_DEBOUNCE_4T = 2u << 12,
    CNFG_PACKET_MODE = 1u << 10,
    CNFG_NEW_MASTER_FSM = 1u << 11,
    CNFG_MULTI_MASTER = 1u << 17,
    SL_CNFG_NACK = 1u << 1,
    SL_CNFG_NEWSL = 1u << 2,
    FIFO_FLUSH = 3u << 0,      // RX_FLUSH | TX_FLUSH
    FIFO_TX_TRIG_8 = 7u << 5,  // TX request when 8 slots are free, RX request at 1 word
    INT_RX_REQ = 1u << 0,
    INT_TX_REQ = 1u << 1,
    INT_ARB_LOST = 1u << 2,
    INT_NO_ACK = 1u << 3,
    INT_ALL_PACKETS_DONE = 1u << 6,  // the TX FIFO's last packet ended (L4T I2C_INT_ALL_PACKETS_XFER_COMPLETE)
    INT_PACKET_DONE = 1u << 7,
    PKT_ARB_LOST = 1u << 1,  // PACKET_TRANSFER_STATUS bits 1-3 (Atmosphere vapours/tegra/tegra_i2c.hpp)
    PKT_NOACK_DATA = 1u << 2,
    PKT_NOACK_ADDR = 1u << 3,
    INT_BUS_CLEAR_DONE = 1u << 11,
    MSTR_CONFIG_LOAD = 1u << 0,
    BC_ENABLE = 1u << 0,
    BC_CONFIG = (9u << 16) | (1u << 2) | (1u << 1),  // 9 pulses, STOP, terminate
    BC_STATUS = 1u << 0,
    // Packet header words (generic header 0, I2C header 1, protocol header 2).
    PKT0_I2C = (1u << 16) | (1u << 4),  // packet id 1, protocol I2C
    HDR_REPEAT_START = 1u << 16,
    HDR_IE = 1u << 17,
    HDR_READ = 1u << 19,
};

constexpr uint32_t kPinmuxI2C = 1u << 6;  // function 0 (I2Cx), input enabled, no pull
constexpr size_t kDmaCacheLine = 64;

enum : uint32_t {
    kStateIdle = 0,
    kStateActive = 1u << 0,
    kStateNeedPacket = 1u << 1,
    kStateNeedDma = 1u << 2,
    kStateDone = 1u << 3,
    kStateResultShift = 8,
};

enum : uint8_t {
    kReqSync = kSwitchBusReqSync,
    kReqForceChain = 1u << 1,
    kReqForceDma = 1u << 2,
};

struct CheckedChainCtx {
    char *why;
    size_t whySize;
};

constexpr uint32_t encodeResult(int result)
{
    return static_cast<uint32_t>(-result) << kStateResultShift;
}

constexpr int decodeResult(uint32_t state)
{
    return -static_cast<int>(state >> kStateResultShift);
}

struct BusInfo {
    uint16_t regs;                     // offset from kI2CPA
    uint16_t reset;                    // CAR RST_DEV_x_SET (CLR is +4)
    uint16_t enable;                   // CAR CLK_ENB_x_SET (CLR is +4)
    uint16_t source;                   // CAR CLK_SOURCE_I2Cx
    uint16_t resetState, enableState;  // CAR RST_DEVICES_x / CLK_OUT_ENB_x
    uint8_t bit;
    uint8_t divider;    // CLK_M divider: 4 -> 100 kHz, 1 -> 400 kHz
    uint16_t scl, sda;  // PINMUX_AUX offsets
    uint16_t spi;       // GIC SPI: Linux tegra210.dtsi:676/691/706/721/739, OLED DTB i2c@7000c000.. interrupts
    uint16_t sclDrive, sdaDrive;  // APB_MISC GP_*_I2C_*_CFGPADCTRL
    uint8_t pullDown;             // DRVDN, the pads' pull-down (sink) strength; DRVUP is 0
    bool chained;                 // write-then-read as one submission, short reads without RX interrupts (file comment)
    uint8_t dmaRequest;           // APB DMA request line for long reads (0: none), tegra210.dtsi dmas
    uint8_t dmaChannel;           // its TegraAPBDMA channel
};

// hekate clock.c _clock_i2c[] and pinmux.h PINMUX_AUX_X_I2C_SCL/SDA. The drive: Horizon's
// (Atmosphere pinmux_initial_drive_pad_config.inc: Gen1/Gen2/Cam/Pwr I2C 0x1f, Gen3 0x07) and L4T's for the OLED
// (tegra210b01-fric-pinmux.dtsi drive_default: the same pull-down strengths, pull-up 0); offsets from
// pinmux_drive_pad_characters.inc and Linux pinctrl-tegra210.c.
// Chained write-then-read on single-master buses (I2C1-I2C4); I2C5 stays unchained for BPMP/DFLL multi-master safety.
constexpr BusInfo kBus[kBuses] = {
    {0x0000, 0x300, 0x320, 0x124, 0x004, 0x010, 12, 4, 0xbc, 0xc0, 38, 0x9a8, 0x9ac, 0x1f, true, 0, 0},  // I2C1 (L)
    {0x0400, 0x308, 0x328, 0x198, 0x008, 0x014, 22, 1, 0xc4, 0xc8, 84, 0x9b0, 0x9b4, 0x1f, true, 0, 0},  // I2C2 (H)
    {0x0500, 0x310, 0x330, 0x1b8, 0x00c, 0x018, 3, 1, 0xcc, 0xd0, 92, 0x9b8, 0x9bc, 0x07, true, TEGRA_APBDMA_REQ_I2C3,
     TEGRA_APBDMA_CH_I2C3_RX},  // I2C3 (U)
    {0x0700, 0x430, 0x440, 0x3c4, 0x358, 0x360, 7, 4, 0xd4, 0xd8, 120, 0x934, 0x938, 0x1f, true, 0,
     0},  // I2C4 (V), CAM_I2C pads
    {0x1000, 0x308, 0x328, 0x128, 0x008, 0x014, 15, 1, 0xdc, 0xe0, 53, 0xa6c, 0xa70, 0x1f, false, 0,
     0},  // I2C5 (H), PWR_I2C pads
};
constexpr uint32_t kDriveMask = (0x1fu << 20) | (0x1fu << 12);  // DRVUP 24:20, DRVDN 16:12

#ifdef TEGRA_I2C_HOST_MODEL
struct BusSimpleLock {
    bool held;
};

struct HostThreadCall {
    void (*fn)(void *, void *);
    void *param0;
    uint64_t token;
    bool pending;
    bool running;
    bool rearm;
    uint64_t rearmAt;
};

using BusLock = BusSimpleLock *;
using LockState = int;
using BusThreadCall = HostThreadCall *;
#else
using BusLock = IOSimpleLock *;
using LockState = IOInterruptState;
using BusThreadCall = thread_call_t;
#endif

struct Bus {
    volatile uint8_t *regs;
    IOLock *lock;   // one-time init / openDma / final transfer ownership only
    BusLock qLock;  // protects queue and phase transitions (never held across wire time or sleeps)
    BusThreadCall pumpCall;
    BusThreadCall timeoutCall;
    BusThreadCall completeCall;
#ifdef TEGRA_I2C_HOST_MODEL
    IOFilterInterruptEventSource *irq;
#else
    IOService *irqNub;
#endif
    unsigned busNumber;
    uint32_t hz;
    bool ready;
    bool setupDone;
    bool owned;        // we reset/clocked it, so error recovery may reset it again
    bool multiMaster;  // another master shares the pads: never reset or bus-cleared
    bool final;        // tegra_i2c_final_transfer() has the bus for the rest of the boot
    bool finalOwned;
    bool suspended;
    bool idleWaiters;
    bool pumpOwnsStart;
    bool pumpOwnsFinish;
    bool pumpOwnsDmaFinish;
    bool activeTwoPhase;
    bool activeDma;
    bool timeoutGrace;
    uint8_t activeStep;
    SwitchBusPhase phase;
    int pendingResult;
    uint32_t xferGen, wireGen;
    uint64_t wireDeadline, graceDeadline;
    uint32_t dmaGen, dmaArmedGen, activeDmaGen;
    uint32_t savedClkSource, savedClkDivisor;
    bool savedClockValid;
    tegra_i2c_request *active;
    tegra_i2c_request *head, *tail;
    tegra_i2c_request *doneHead, *doneTail;
    const uint8_t *tx;
    uint8_t *rx;
    size_t len, done;
    bool busClear, overflow, dmaActive, drainByCaller;
    uint32_t doneBit, intMask;
    uint32_t state;  // kStateIdle, kStateActive | kStateNeed*, or kStateDone | encodeResult(err)
    tegra_apbdma_channel *dma;
    tegra_apbdma_buffer dmaBuffer;
    bool dmaOn, dmaFailed;
    bool chainOn;     // chained write-then-read after the owner's check passed
    bool dmaUnheard;  // a wait ended because the channel's first end of count never reached the CPU
    bool fifoClean;   // FIFO_CONTROL has FIFO_TX_TRIG_8 and the last transfer left both FIFOs empty
    // tegra_i2c_get_counters: primary interrupts, transfers, reads by DMA.
    uint32_t interrupts, transfers, dmaReads;
    // Diagnostics (tegra_i2c_describe): the last failed packet's INT_STATUS and PACKET_TRANSFER_STATUS, as the filter
    // or the timeout found them before recovery reset the controller; the pads as the boot chain left them.
    uint32_t faultInt, faultPacket;
    uint8_t addr, faultAddr;  // the packet in flight's address; the failed one's
    bool faulted, padsSaved;
    uint32_t bootPad[2], bootDrive[2];
    uint32_t clearStatus;  // BUS_CLEAR_STATUS after the last bus clear
    int clearResult;       // and how its wait ended
};

IOLock *gSetupLock;
volatile uint8_t *gI2C, *gCar, *gPinmux, *gApbMisc;
#ifdef TEGRA_I2C_HOST_MODEL
IOWorkLoop *gLoop;
#endif
Bus gBus[kBuses];

#ifndef TEGRA_I2C_HOST_MODEL  // SwitchTouch/test/switch_touch_test.cpp supplies these over its controller model
inline uint32_t r32(const volatile uint8_t *base, uint32_t o)
{
    return switch_mmio_read32(base, o);
}

inline void w32(volatile uint8_t *base, uint32_t o, uint32_t v)
{
    switch_mmio_write32(base, o, v);
}

// dmaBuffer is zeroed and cleaned+invalidated on allocation and never written by the CPU afterwards, so invalidating
// whole cache lines after DMA completes drops any speculative prefetches without dirty-line writeback risk.
inline void dmaInvalidate(const uint8_t *va, size_t size)
{
    static_assert(kDmaCacheLine == SWITCH_DCACHE_LINE, "TegraI2C cache line size");
    switch_dcache_invalidate(va, size);
}
#endif

#ifdef TEGRA_I2C_HOST_MODEL
BusLock allocBusLock()
{
    return new BusSimpleLock{false};
}

inline LockState lockBus(Bus &b)
{
    if (b.qLock->held)
        panic("TegraI2C: recursive qLock");
    b.qLock->held = true;
    return 0;
}

inline void unlockBus(Bus &b, LockState)
{
    b.qLock->held = false;
}

BusThreadCall allocThreadCall(void (*fn)(void *, void *), void *param0)
{
    return new HostThreadCall{fn, param0, 0, false, false, false, 0};
}

void scheduleHostCall(HostThreadCall *tc, uint64_t when)
{
    tc->pending = true;
    const uint64_t tok = ++tc->token;
    gSchedule(when, [tc, tok] {
        if (!tc->pending || tc->token != tok)
            return;
        tc->pending = false;
        tc->running = true;
        tc->fn(tc->param0, nullptr);
        tc->running = false;
        if (tc->rearm) {
            const uint64_t at = tc->rearmAt;
            tc->rearm = false;
            scheduleHostCall(tc, at);
        }
    });
}

void enterThreadCall(BusThreadCall tc)
{
    if (!tc)
        return;
    if (tc->running) {
        tc->rearm = true;
        tc->rearmAt = gNow;
        return;
    }
    scheduleHostCall(tc, gNow);
}

void enterThreadCallDelayed(BusThreadCall tc, uint64_t deadline)
{
    if (!tc)
        return;
    if (tc->running) {
        tc->rearm = true;
        tc->rearmAt = deadline;
        return;
    }
    scheduleHostCall(tc, deadline);
}

void cancelThreadCall(BusThreadCall tc)
{
    if (!tc)
        return;
    ++tc->token;
    tc->pending = false;
    tc->rearm = false;
}

boolean_t thread_call_cancel_wait(BusThreadCall tc)
{
    cancelThreadCall(tc);
    return 1;
}

void assertWaitEvent(void *event)
{
    (void)assert_wait_deadline(reinterpret_cast<event_t>(event), THREAD_UNINT, ~uint64_t{0});
}
#else
BusLock allocBusLock()
{
    return IOSimpleLockAlloc();
}

inline LockState lockBus(Bus &b)
{
    return IOSimpleLockLockDisableInterrupt(b.qLock);
}

inline void unlockBus(Bus &b, LockState state)
{
    IOSimpleLockUnlockEnableInterrupt(b.qLock, state);
}

BusThreadCall allocThreadCall(thread_call_func_t fn, void *param0)
{
    return thread_call_allocate_with_options(fn, param0, THREAD_CALL_PRIORITY_KERNEL_HIGH, THREAD_CALL_OPTIONS_ONCE);
}

void enterThreadCall(BusThreadCall tc)
{
    if (tc)
        (void)thread_call_enter(tc);
}

void enterThreadCallDelayed(BusThreadCall tc, uint64_t deadline)
{
    if (tc)
        (void)thread_call_enter_delayed(tc, deadline);
}

void cancelThreadCall(BusThreadCall tc)
{
    if (tc)
        (void)thread_call_cancel(tc);
}

void assertWaitEvent(void *event)
{
    (void)assert_wait(reinterpret_cast<event_t>(event), THREAD_UNINT);
}
#endif

inline uint32_t intid(unsigned bus)
{
    return 32 + kBus[bus - 1].spi;
}

// I2C5 runs in MULTI_MASTER_MODE unless switch-no-dfll: the CPU may go on the DFLL (SwitchThermal's governed
// default), whose integrated I2C master writes VDD_CPU over the same PWR_I2C pads. L4T sets
// the bit on every T210 controller (i2c-tegra.c tegra_i2c_init, tegra210_i2c_hw.has_multi_master_mode). CL-DVFS grants
// PWR_I2C to one of the two masters at a time, round robin (Tegra X1 TRM 35.4), while it is clocked, which TegraDFLL
// holds whenever it is out of reset; so a lost arbitration is not expected and is not repeated: one line and that
// transfer fails, with no bus clear (it would cut into the other master's transfer).
bool multiMasterBus(unsigned bus)
{
    return bus == 5 && !switch_boot_flag("switch-no-dfll");
}

// Register handshakes without an interrupt of their own (FIFO flush, config load): a few microseconds.
bool waitClear(const Bus &b, uint32_t reg, uint32_t bits, uint32_t us)
{
#ifndef TEGRA_I2C_HOST_MODEL
    return switch_mmio_wait32(b.regs, reg, bits, 0u, us);
#else
    if ((r32(b.regs, reg) & bits) == 0u)
        return true;
    uint64_t deadline = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    while (r32(b.regs, reg) & bits) {
        if (mach_absolute_time() >= deadline)
            return (r32(b.regs, reg) & bits) == 0u;
    }
    return true;
#endif
}

bool loadConfig(const Bus &b)
{
    w32(b.regs, CONFIG_LOAD, MSTR_CONFIG_LOAD);
    return waitClear(b, CONFIG_LOAD, MSTR_CONFIG_LOAD, 2000);
}

// Tegra X1 TRM 5.1.7, "To set up a non-boot device": reset asserted, clock on, the divisor, 2 us, the source (CLK_M,
// 31:29 = 6, as at reset: 5.2.60), 2 us, reset released, every bit through the CAR's _SET/_CLR registers.
void clockEnable(const BusInfo &info)
{
    const uint32_t bit = 1u << info.bit;
    const uint32_t divisor = info.divider - 1u;
    w32(gCar, info.reset, bit);
    w32(gCar, info.enable, bit);
    w32(gCar, info.source, (r32(gCar, info.source) & ~0xffffu) | divisor);
    IODelay(2);
    w32(gCar, info.source, (6u << 29) | divisor);
    IODelay(2);
    w32(gCar, info.reset + 4, bit);
    (void)r32(gCar, info.reset);
}

void restoreClockSource(const BusInfo &info, uint32_t savedSource)
{
    const uint32_t bit = 1u << info.bit;
    const uint32_t divisor = savedSource & 0xffffu;
    w32(gCar, info.reset, bit);
    w32(gCar, info.enable, bit);
    w32(gCar, info.source, (r32(gCar, info.source) & ~0xffffu) | divisor);
    IODelay(2);
    w32(gCar, info.source, savedSource);
    IODelay(2);
    w32(gCar, info.reset + 4, bit);
    (void)r32(gCar, info.reset);
}

// The bus's two pads: function I2Cx with the input on (hekate pinmux_config_i2c), and on I2C2 the pull-down strength
// Horizon and L4T give the OLED's GEN2_I2C pads (kBus): pinmux 0x40 is Atmosphere pinmux_initial_pad_config_aula.inc
// Gen2I2cScl/Sda (I2C2, no pull, driven, input, normal voltage) and L4T tegra210b01-fric-pinmux.dtsi; the drive is
// Atmosphere pinmux_initial_drive_pad_config.inc (DRVDN 0x1f, DRVUP 0, the non-Hoag table) and L4T's drive_default.
// The ALS NACKs at reset strength as at this one, so the drive is not its problem. The other buses keep their
// current strength (touch, the PMIC and the camera bus work with it; a wrong drive on PWR_I2C would cost the boot). The
// values found first are kept for tegra_i2c_describe().
void padConfig(Bus &b, const BusInfo &info)
{
    if (!b.padsSaved) {
        b.bootPad[0] = r32(gPinmux, info.scl);
        b.bootPad[1] = r32(gPinmux, info.sda);
        b.bootDrive[0] = r32(gApbMisc, info.sclDrive);
        b.bootDrive[1] = r32(gApbMisc, info.sdaDrive);
        b.padsSaved = true;
    }
    w32(gPinmux, info.scl, kPinmuxI2C);
    w32(gPinmux, info.sda, kPinmuxI2C);
    if (info.sclDrive != kBus[1].sclDrive)
        return;
    w32(gApbMisc, info.sclDrive,
        (r32(gApbMisc, info.sclDrive) & ~kDriveMask) | static_cast<uint32_t>(info.pullDown) << 12);
    w32(gApbMisc, info.sdaDrive,
        (r32(gApbMisc, info.sdaDrive) & ~kDriveMask) | static_cast<uint32_t>(info.pullDown) << 12);
}

bool clockRunning(const BusInfo &info)
{
    const uint32_t bit = 1u << info.bit;
    return ((r32(gCar, info.enableState) & bit) != 0u) && ((r32(gCar, info.resetState) & bit) == 0u);
}

// TRM 35.4: CL-DVFS arbitrates PWR_I2C; if it is out of reset with its clock gated, I2C5 stalls.
void ensureDvfsClockForPwrI2c()
{
    constexpr uint32_t kRstDevicesW = 0x35c, kClkOutEnbW = 0x364, kClkEnbWSet = 0x448;
    constexpr uint32_t kWDvfs = 1u << 27;
    if (!(r32(gCar, kRstDevicesW) & kWDvfs) && !(r32(gCar, kClkOutEnbW) & kWDvfs)) {
        w32(gCar, kClkEnbWSet, kWDvfs);
        (void)r32(gCar, kClkOutEnbW);
        IODelay(2);
    }
}

// Moves payload between the FIFOs and the packet: drains the RX FIFO for a read (discarding words past the end,
// which is an overflow), tops up the TX FIFO for a write. Nothing while the APB DMA takes the read's words.
void serviceFifo(Bus &b)
{
    if (b.dmaActive)
        return;
    const uint32_t fifo = r32(b.regs, FIFO_STATUS);
    if (b.rx) {
        for (uint32_t words = fifo & 0xf; words; --words) {
            const uint32_t word = r32(b.regs, RX_FIFO);
            if (b.done == b.len) {
                b.overflow = true;
                continue;
            }
            const size_t n = b.len - b.done < 4 ? b.len - b.done : 4;
            memcpy(b.rx + b.done, &word, n);
            b.done += n;
        }
    } else {
        for (uint32_t words = (fifo >> 4) & 0xf; words && b.done < b.len; --words) {
            uint32_t word = 0;
            const size_t n = b.len - b.done < 4 ? b.len - b.done : 4;
            memcpy(&word, b.tx + b.done, n);
            b.done += n;
            w32(b.regs, TX_FIFO, word);
        }
    }
}

int drainRxFifo(Bus &b)
{
    const uint32_t fifo = r32(b.regs, FIFO_STATUS);
    for (uint32_t words = fifo & 0xf; words; --words) {
        const uint32_t word = r32(b.regs, RX_FIFO);
        if (b.done == b.len) {
            b.overflow = true;
            continue;
        }
        const size_t n = b.len - b.done < 4 ? b.len - b.done : 4;
        memcpy(b.rx + b.done, &word, n);
        b.done += n;
    }
    return (b.done == b.len && !b.overflow) ? TEGRA_I2C_OK : TEGRA_I2C_EIO;
}

void disableIrq(Bus &b)
{
#ifdef TEGRA_I2C_HOST_MODEL
    if (b.irq)
        b.irq->disable();
#else
    if (b.irqNub)
        b.irqNub->disableInterrupt(0);
#endif
}

void enableIrq(Bus &b)
{
#ifdef TEGRA_I2C_HOST_MODEL
    if (b.irq)
        b.irq->enable();
#else
    if (b.irqNub)
        b.irqNub->enableInterrupt(0);
#endif
}

bool requestIsChained(const Bus &b, const tegra_i2c_request &req)
{
    if (req.internal_flags & (kReqForceChain | kReqForceDma))
        return true;
    return __atomic_load_n(&b.chainOn, __ATOMIC_ACQUIRE) && (req.txlen != 0u) && (req.rxlen != 0u) &&
           req.txlen <= kChainMaxWrite;
}

bool requestNeedsDma(const Bus &b, const tegra_i2c_request &req)
{
    if (req.internal_flags & kReqForceDma)
        return true;
    if (req.internal_flags & kReqForceChain)
        return false;
    return requestIsChained(b, req) && __atomic_load_n(&b.dmaOn, __ATOMIC_ACQUIRE) &&
           req.rxlen > static_cast<size_t>(kFifoWords) * 4 && req.rxlen <= b.dmaBuffer.size;
}

int startActiveTransfer(unsigned bus, Bus &b);

void failStartActive(Bus &b, int err, bool wakePump)
{
    const LockState s = lockBus(b);
    if (b.phase != kSwitchBusStarting) {
        unlockBus(b, s);
        return;
    }
    b.pendingResult = err;
    b.phase = kSwitchBusFinishing;
    b.pumpOwnsFinish = true;
    b.fifoClean = false;
    unlockBus(b, s);
    if (wakePump)
        enterThreadCall(b.pumpCall);
}

void finishDmaCopy(Bus &b, void *rxDst, size_t rxLen)
{
    const uint32_t words = static_cast<uint32_t>((rxLen + 3) / 4);
    const size_t bytes = static_cast<size_t>(words) * 4;
    const size_t syncBytes = (bytes + kDmaCacheLine - 1u) & ~(kDmaCacheLine - 1u);
    dmaInvalidate(b.dmaBuffer.va, syncBytes <= b.dmaBuffer.size ? syncBytes : b.dmaBuffer.size);
    memcpy(rxDst, b.dmaBuffer.va, rxLen);
    __atomic_fetch_add(&b.dmaReads, 1u, __ATOMIC_RELAXED);
}

void finishSuccessLocked(Bus &b, LockState s, bool allowInline = true)
{
    tegra_i2c_request *const doneReq = b.active;
    b.tx = nullptr;
    b.rx = nullptr;
    b.dmaActive = false;
    b.drainByCaller = false;

    const bool wakeComplete = switch_bus_complete_locked(b, doneReq, TEGRA_I2C_OK);

    bool startInline = false;
    bool wakePump = false;
    if (!b.suspended && !b.finalOwned && b.head != nullptr) {
        switch_bus_pop_next_locked(b);
        if (allowInline && b.fifoClean && !requestNeedsDma(b, *b.active)) {
            b.pumpOwnsStart = false;
            startInline = true;
        } else {
            b.pumpOwnsStart = true;
            wakePump = allowInline;
        }
    } else {
        switch_bus_set_idle_locked(b);
    }
    unlockBus(b, s);

    if (wakeComplete)
        enterThreadCall(b.completeCall);
    if (startInline) {
        const int err = startActiveTransfer(b.busNumber, b);
        if (err != TEGRA_I2C_OK)
            failStartActive(b, err, true);
    } else if (wakePump) {
        enterThreadCall(b.pumpCall);
    }
}

void finishErrorLocked(Bus &b, LockState s, int err)
{
    cancelThreadCall(b.timeoutCall);
    __atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
    b.fifoClean = false;
    b.pendingResult = err;
    b.phase = kSwitchBusFinishing;
    b.pumpOwnsFinish = true;
    b.pumpOwnsDmaFinish = false;
    unlockBus(b, s);
    enterThreadCall(b.pumpCall);
}

void completeBitLocked(Bus &b, LockState s, uint32_t bit, int res)
{
    const uint32_t cur = __atomic_load_n(&b.state, __ATOMIC_RELAXED);
    if (!(cur & kStateActive) || !(cur & bit)) {
        unlockBus(b, s);
        return;
    }
    uint32_t next = cur & ~bit;
    if (res != TEGRA_I2C_OK && decodeResult(next) == TEGRA_I2C_OK)
        next |= encodeResult(res);
    const bool finished = (next & (kStateNeedPacket | kStateNeedDma)) == 0u;
    if (!finished) {
        __atomic_store_n(&b.state, next, __ATOMIC_RELEASE);
        unlockBus(b, s);
        return;
    }
    const int finalRes = decodeResult(next);
    if (finalRes != TEGRA_I2C_OK) {
        finishErrorLocked(b, s, finalRes);
        return;
    }
    cancelThreadCall(b.timeoutCall);
    __atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
    if (b.dmaActive) {
        b.phase = kSwitchBusFinishing;
        b.pumpOwnsFinish = false;
        b.pumpOwnsDmaFinish = true;
        unlockBus(b, s);
        enterThreadCall(b.pumpCall);
        return;
    }
    finishSuccessLocked(b, s);
}

void advanceTwoPhaseLocked(Bus &b, uint32_t status)
{
    const size_t rxlen = b.active->rxlen;
    const bool drainAtEnd = (rxlen + 3) / 4 <= kFifoWords;
    b.activeStep = 1;
    b.tx = nullptr;
    b.rx = static_cast<uint8_t *>(b.active->rx);
    b.len = rxlen;
    b.done = 0;
    b.overflow = false;
    b.drainByCaller = drainAtEnd;
    b.doneBit = INT_PACKET_DONE;
    b.intMask = INT_NO_ACK | INT_ARB_LOST | INT_PACKET_DONE | (drainAtEnd ? 0u : INT_RX_REQ);
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, INT_STATUS, status);
    w32(b.regs, TX_FIFO, PKT0_I2C);
    w32(b.regs, TX_FIFO, static_cast<uint32_t>(rxlen) - 1);
    w32(b.regs, TX_FIFO, HDR_IE | HDR_READ | (static_cast<uint32_t>(b.addr) << 1));
    w32(b.regs, INT_MASK, b.intMask);
    (void)r32(b.regs, INT_STATUS);
}

void handleBusClearIrqLocked(Bus &b, uint32_t status)
{
    if (status & INT_BUS_CLEAR_DONE) {
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, status);
        (void)r32(b.regs, INT_STATUS);
        __atomic_store_n(&b.state, kStateDone | encodeResult(TEGRA_I2C_OK), __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&b.state));
        return;
    }
    w32(b.regs, INT_STATUS, status);
    (void)r32(b.regs, INT_STATUS);
}

int packetDoneResult(Bus &b)
{
    if (b.dmaActive)
        return TEGRA_I2C_OK;
    if (b.drainByCaller)
        return drainRxFifo(b);
    return (b.done == b.len && !b.overflow) ? TEGRA_I2C_OK : TEGRA_I2C_EIO;
}

// Primary interrupt context, the bus's SPI (level): mask/ack hardware with a posted APB readback before completing or
// returning to GICC_EOIR so the deasserted level reaches the GIC before EOI.
void handleBusInterrupt(Bus &b)
{
    __atomic_fetch_add(&b.interrupts, 1u, __ATOMIC_RELAXED);
    const LockState s = lockBus(b);
    const uint32_t status = r32(b.regs, INT_STATUS);
    if (!(__atomic_load_n(&b.state, __ATOMIC_ACQUIRE) & kStateActive)) {
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, status);
        (void)r32(b.regs, INT_STATUS);
        unlockBus(b, s);
        return;
    }
    if (b.busClear) {
        handleBusClearIrqLocked(b, status);
        unlockBus(b, s);
        return;
    }
    if (b.phase != kSwitchBusWire) {
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, status);
        (void)r32(b.regs, INT_STATUS);
        unlockBus(b, s);
        return;
    }
    if (status & (INT_NO_ACK | INT_ARB_LOST)) {
        b.faultInt = status;
        b.faultPacket = r32(b.regs, PACKET_TRANSFER_STATUS);
        b.faultAddr = b.addr;
        b.faulted = true;
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, status);
        (void)r32(b.regs, INT_STATUS);
        finishErrorLocked(b, s, (status & INT_NO_ACK) ? TEGRA_I2C_ENACK : TEGRA_I2C_EARB);
        return;
    }
    if (!b.dmaActive && !b.drainByCaller)
        serviceFifo(b);
    if (status & b.doneBit) {
        const int res = packetDoneResult(b);
        if (res == TEGRA_I2C_OK && b.activeTwoPhase && b.activeStep == 0) {
            advanceTwoPhaseLocked(b, status);
            unlockBus(b, s);
            return;
        }
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, status);
        (void)r32(b.regs, INT_STATUS);
        completeBitLocked(b, s, kStateNeedPacket, res);
        return;
    }
    if (!b.dmaActive && !b.rx && b.done == b.len && (b.intMask & INT_TX_REQ)) {
        b.intMask &= ~INT_TX_REQ;
        w32(b.regs, INT_MASK, b.intMask);
    }
    w32(b.regs, INT_STATUS, status);  // the FIFO request bits are levels and ignore this
    (void)r32(b.regs, INT_STATUS);
    unlockBus(b, s);
}

#ifdef TEGRA_I2C_HOST_MODEL
// NOLINTNEXTLINE(misc-const-correctness): IOFilterInterruptEventSource::Filter's signature
bool filterInterrupt(OSObject *, IOFilterInterruptEventSource *sender)
{
    for (Bus &b : gBus) {
        if (b.irq != sender)
            continue;
        handleBusInterrupt(b);
        return false;
    }
    return false;
}

void noAction(OSObject *, IOInterruptEventSource *, int)
{}
#else
void i2cInterrupt(OSObject *, void *refCon, IOService *, int)
{
    handleBusInterrupt(*static_cast<Bus *>(refCon));
}
#endif

// Primary interrupt context (TegraAPBDMA's filter, end of count already acknowledged): validate generation token so a
// late EOC after NACK/timeout cannot touch a subsequent transfer.
void dmaEnded(void *context)
{
    auto *const b = static_cast<Bus *>(context);
    __atomic_fetch_add(&b->interrupts, 1u, __ATOMIC_RELAXED);
    const uint32_t gen = __atomic_load_n(&b->dmaArmedGen, __ATOMIC_ACQUIRE);
    if (gen == 0u)
        return;
    const LockState s = lockBus(*b);
    if (b->phase != kSwitchBusWire || !b->dmaActive || __atomic_load_n(&b->dmaArmedGen, __ATOMIC_RELAXED) != gen ||
        b->activeDmaGen != gen) {
        unlockBus(*b, s);
        return;
    }
    __atomic_store_n(&b->dmaArmedGen, 0u, __ATOMIC_RELEASE);
    completeBitLocked(*b, s, kStateNeedDma, TEGRA_I2C_OK);
}

int waitBusClear(unsigned bus, Bus &b, uint64_t us)
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(us), kMicrosecondScale, &deadline);
    for (bool grace = false;; grace = true) {
        for (;;) {
            const wait_result_t wait =
                assert_wait_deadline(reinterpret_cast<event_t>(&b.state), THREAD_UNINT, deadline);
            const uint32_t state = __atomic_load_n(&b.state, __ATOMIC_ACQUIRE);
            if (state & kStateDone) {
                if (wait == THREAD_WAITING)
                    clear_wait(current_thread(), THREAD_AWAKENED);
                __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
                return decodeResult(state);
            }
            if (wait != THREAD_WAITING || thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT)
                break;
        }
        const uint32_t state = __atomic_load_n(&b.state, __ATOMIC_ACQUIRE);
        if (state & kStateDone) {
            __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
            return decodeResult(state);
        }
        const uint32_t status = r32(b.regs, INT_STATUS);
        const uint32_t mask = r32(b.regs, INT_MASK);
        if (!(status & mask))
            break;
        if (grace) {
#ifndef TEGRA_I2C_HOST_MODEL
            switch_print_processors("TegraI2C");
#endif
            char gic[192];
            switch_interrupt_describe(intid(bus), gic, sizeof(gic));
            panic("TegraI2C: I2C%u interrupt lost (INTID %u): INT_STATUS %#x INT_MASK %#x FIFO_STATUS %#x, %s", bus,
                  intid(bus), status, mask, r32(b.regs, FIFO_STATUS), gic);
        }
        clock_interval_to_deadline(kGraceMs, kMillisecondScale, &deadline);
    }
    w32(b.regs, INT_MASK, 0);
    disableIrq(b);
    const LockState s = lockBus(b);
    const uint32_t prev = __atomic_exchange_n(&b.state, kStateIdle, __ATOMIC_ACQUIRE);
    w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    (void)r32(b.regs, INT_STATUS);
    unlockBus(b, s);
    enableIrq(b);
    return (prev & kStateDone) ? decodeResult(prev) : TEGRA_I2C_ETIMEDOUT;
}

// hekate i2c_init() plus Linux tegra_i2c_init(): master FSM in packet mode, interrupts masked, std/fast divisor 5,
// never answer as a slave, then a bus clear (completion by INT_BUS_CLEAR_DONE) so a device left holding SDA by an
// interrupted transfer releases it.
int configure(unsigned bus, Bus &b)
{
    w32(b.regs, CNFG,
        CNFG_NEW_MASTER_FSM | CNFG_PACKET_MODE | CNFG_DEBOUNCE_4T | (b.multiMaster ? CNFG_MULTI_MASTER : 0));
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, CLK_DIVISOR, (5u << 16) | 1u);
    w32(b.regs, SL_CNFG, r32(b.regs, SL_CNFG) | SL_CNFG_NACK | SL_CNFG_NEWSL);
    w32(b.regs, SL_ADDR1, 0xfc);
    w32(b.regs, SL_ADDR2, 0);
    b.fifoClean = false;
    w32(b.regs, FIFO_CONTROL, FIFO_FLUSH);
    if (!waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000) || !loadConfig(b)) {
        IOLog("TegraI2C: I2C%u config load timed out\n", bus);
        return TEGRA_I2C_ETIMEDOUT;
    }
    w32(b.regs, BUS_CLEAR_CNFG, BC_CONFIG);
    if (!loadConfig(b))
        return TEGRA_I2C_ETIMEDOUT;
    w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    b.busClear = true;
    b.dmaActive = false;
    b.drainByCaller = false;
    b.doneBit = INT_BUS_CLEAR_DONE;
    b.intMask = INT_BUS_CLEAR_DONE;
    __atomic_store_n(&b.state, kStateActive | kStateNeedPacket, __ATOMIC_RELEASE);
#ifndef TEGRA_I2C_HOST_MODEL
    __asm__ volatile("dmb oshst" ::: "memory");
#endif
    w32(b.regs, INT_MASK, INT_BUS_CLEAR_DONE);
    w32(b.regs, BUS_CLEAR_CNFG, BC_CONFIG | BC_ENABLE);
    const int cleared = waitBusClear(bus, b, 10000);
    b.busClear = false;
    b.clearResult = cleared;
    b.clearStatus = r32(b.regs, BUS_CLEAR_STATUS);
    if (cleared != TEGRA_I2C_OK || !(b.clearStatus & BC_STATUS))
        IOLog("TegraI2C: I2C%u bus clear did not complete\n", bus);
    return TEGRA_I2C_OK;
}

// The bus's SPI registered directly on the GIC nub (no work loop); switch_interrupt_nub() sleeps until the GIC is up.
// Only called once the controller is clocked, so the handler never reads an unclocked block.
void attachInterrupt(unsigned bus, Bus &b)
{
#ifdef TEGRA_I2C_HOST_MODEL
    if (b.irq)
        return;
    w32(b.regs, INT_MASK, 0);
    IOService *const nub = switch_interrupt_nub(intid(bus), false);
    b.irq = IOFilterInterruptEventSource::filterInterruptEventSource(gLoop, &noAction, &filterInterrupt, nub, 0);
    if (!b.irq || gLoop->addEventSource(b.irq) != kIOReturnSuccess)
        panic("TegraI2C: cannot attach the I2C%u interrupt (INTID %u)", bus, intid(bus));
    b.irq->enable();
#else
    if (b.irqNub)
        return;
    w32(b.regs, INT_MASK, 0);
    IOService *const nub = switch_interrupt_nub(intid(bus), false);
    if (!nub || nub->registerInterrupt(0, nullptr, &i2cInterrupt, &b) != kIOReturnSuccess)
        panic("TegraI2C: cannot attach the I2C%u interrupt (INTID %u)", bus, intid(bus));
    b.irqNub = nub;
    b.irqNub->enableInterrupt(0);
#endif
}

int bringUp(unsigned bus, Bus &b)
{
    const BusInfo &info = kBus[bus - 1];
    b.regs = __atomic_load_n(&gI2C, __ATOMIC_RELAXED) + info.regs;
    b.multiMaster = multiMasterBus(bus);
    __atomic_store_n(&b.chainOn, info.chained && bus != 3, __ATOMIC_RELEASE);
    if (bus == 5 && clockRunning(info)) {
        // PWR_I2C left clocked by U-Boot (PLLP, 400 kHz): adopt its clock and config, never reset or re-clock it.
        b.owned = false;
        b.hz = 400000;
        const uint32_t cnfg = r32(b.regs, CNFG);
        const uint32_t want = cnfg | CNFG_PACKET_MODE | CNFG_NEW_MASTER_FSM | (b.multiMaster ? CNFG_MULTI_MASTER : 0);
        if (cnfg != want) {
            w32(b.regs, CNFG, want);
            if (!loadConfig(b))
                return TEGRA_I2C_ETIMEDOUT;
        }
        attachInterrupt(bus, b);
        return TEGRA_I2C_OK;
    }
    b.owned = true;
    b.hz = kClkM / info.divider / kBusDivide;
    clockEnable(info);
    padConfig(b, info);
    if (bus == 3 || bus == 4) {
        // hekate pinmux_config_i2c(): detach the CAM_I2C (I2C4) pads from the I2C3 function.
        w32(gPinmux, kBus[3].scl, r32(gPinmux, kBus[3].scl) | 1u);
        w32(gPinmux, kBus[3].sda, r32(gPinmux, kBus[3].sda) | 1u);
    }
    attachInterrupt(bus, b);
    return configure(bus, b);
}

// Avoids FIFO_FLUSH + FIFO_STATUS MMIO polls between consecutive clean transfers: the previous transfer's ISR already
// masked INT_MASK and both FIFOs are empty; one posted W1C write clears any late-latched status bits.
bool ensureFifosClean(Bus &b)
{
    if (b.fifoClean) {
        w32(b.regs, INT_STATUS, INT_NO_ACK | INT_ARB_LOST | INT_PACKET_DONE | INT_ALL_PACKETS_DONE);
        return true;
    }
    w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    w32(b.regs, FIFO_CONTROL, FIFO_TX_TRIG_8 | FIFO_FLUSH);
    if (!waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000)) {
        b.fifoClean = false;
        return false;
    }
    b.fifoClean = true;
    return true;
}

// Flush the FIFOs if needed, then queue one packet (polled path: interrupts masked).
int startPacket(Bus &b, uint8_t addr, const uint8_t *out, uint8_t *in, size_t len, bool repeatStart)
{
    if (!ensureFifosClean(b))
        return TEGRA_I2C_ETIMEDOUT;
    b.tx = out;
    b.rx = in;
    b.len = len;
    b.done = 0;
    b.overflow = false;
    w32(b.regs, TX_FIFO, PKT0_I2C);
    w32(b.regs, TX_FIFO, static_cast<uint32_t>(len) - 1);
    w32(b.regs, TX_FIFO,
        HDR_IE | (repeatStart ? HDR_REPEAT_START : 0u) | (in ? HDR_READ : 0u) | (static_cast<uint32_t>(addr) << 1));
    if (out)
        serviceFifo(b);
    return TEGRA_I2C_OK;
}

void launchPacket(Bus &b, const tegra_i2c_request &req, bool twoPhase)
{
    const auto *const out = req.txlen ? static_cast<const uint8_t *>(req.tx) : nullptr;
    auto *const in = req.txlen ? nullptr : static_cast<uint8_t *>(req.rx);
    const size_t len = req.txlen ? req.txlen : req.rxlen;
    const bool drainAtEnd = (in != nullptr) && (len + 3) / 4 <= kFifoWords;
    constexpr size_t kInitialTxMax = (kFifoWords - 3) * 4;
    const size_t initialTx = out ? (len < kInitialTxMax ? len : kInitialTxMax) : 0;
    uint32_t fifoRequest = 0;
    if (in)
        fifoRequest = drainAtEnd ? 0u : INT_RX_REQ;
    else if (initialTx < len)
        fifoRequest = INT_TX_REQ;
    const uint32_t mask = INT_NO_ACK | INT_ARB_LOST | INT_PACKET_DONE | fifoRequest;
    const uint64_t timeoutUs = twoPhase
                                   ? (10000 + static_cast<uint64_t>(req.txlen + req.rxlen + 4) * 18 * 1000000 / b.hz)
                                   : (5000 + static_cast<uint64_t>(len + 2) * 18 * 1000000 / b.hz);
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(timeoutUs), kMicrosecondScale, &deadline);

    const LockState s = lockBus(b);
    b.tx = out;
    b.rx = in;
    b.len = len;
    b.done = initialTx;
    b.overflow = false;
    b.addr = req.addr;
    b.busClear = false;
    b.dmaActive = false;
    b.drainByCaller = drainAtEnd;
    b.doneBit = INT_PACKET_DONE;
    b.intMask = mask;
    switch_bus_arm_wire_locked(b, deadline);
    __atomic_store_n(&b.state, kStateActive | kStateNeedPacket, __ATOMIC_RELEASE);
#ifndef TEGRA_I2C_HOST_MODEL
    __asm__ volatile("dmb oshst" ::: "memory");
#endif
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, TX_FIFO, PKT0_I2C);
    w32(b.regs, TX_FIFO, static_cast<uint32_t>(len) - 1);
    w32(b.regs, TX_FIFO,
        HDR_IE | (twoPhase ? HDR_REPEAT_START : 0u) | (in ? HDR_READ : 0u) | (static_cast<uint32_t>(req.addr) << 1));
    for (size_t at = 0; at < initialTx; at += 4) {
        uint32_t word = 0;
        memcpy(&word, out + at, initialTx - at < 4 ? initialTx - at : 4);
        w32(b.regs, TX_FIFO, word);
    }
    w32(b.regs, INT_MASK, mask);
    enterThreadCallDelayed(b.timeoutCall, deadline);
    unlockBus(b, s);
}

bool launchChain(unsigned bus, Bus &b, const tegra_i2c_request &req, bool dma)
{
    const BusInfo &info = kBus[bus - 1];
    const auto *const out = static_cast<const uint8_t *>(req.tx);
    auto *const in = static_cast<uint8_t *>(req.rx);
    const uint32_t words = static_cast<uint32_t>((req.rxlen + 3) / 4);
    const uint64_t timeoutUs = 5000 + static_cast<uint64_t>(req.txlen + req.rxlen + 4) * 18 * 1000000 / b.hz;
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(timeoutUs), kMicrosecondScale, &deadline);

    if (dma) {
        const uint32_t dmaGen = __atomic_fetch_add(&b.dmaGen, 1u, __ATOMIC_RELAXED) + 1u;
        b.activeDmaGen = dmaGen;
        __atomic_store_n(&b.dmaArmedGen, dmaGen, __ATOMIC_RELEASE);
        if (!tegra_apbdma_start_rx_words(b.dma, static_cast<uint32_t>(kI2CPA + info.regs + RX_FIFO), info.dmaRequest,
                                         b.dmaBuffer.pa, words)) {
            __atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);
            b.activeDmaGen = 0;
            if (req.internal_flags & kReqForceDma)
                return false;
            dma = false;
            b.activeDma = false;
        }
    }

    const bool drainAtEnd = !dma && words <= kFifoWords;
    const uint32_t mask = INT_NO_ACK | INT_ARB_LOST | INT_ALL_PACKETS_DONE | (!dma && !drainAtEnd ? INT_RX_REQ : 0u);

    const LockState s = lockBus(b);
    b.tx = nullptr;
    b.rx = dma ? nullptr : in;
    b.len = req.rxlen;
    b.done = 0;
    b.overflow = false;
    b.busClear = false;
    b.dmaActive = dma;
    b.drainByCaller = drainAtEnd;
    b.doneBit = INT_ALL_PACKETS_DONE;
    b.addr = req.addr;
    b.intMask = mask;
    switch_bus_arm_wire_locked(b, deadline);
    __atomic_store_n(&b.state, kStateActive | kStateNeedPacket | (dma ? kStateNeedDma : 0u), __ATOMIC_RELEASE);
#ifndef TEGRA_I2C_HOST_MODEL
    __asm__ volatile("dmb oshst" ::: "memory");
#endif
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, TX_FIFO, PKT0_I2C);
    w32(b.regs, TX_FIFO, static_cast<uint32_t>(req.txlen) - 1);
    w32(b.regs, TX_FIFO, HDR_REPEAT_START | (static_cast<uint32_t>(req.addr) << 1));
    for (size_t at = 0; at < req.txlen; at += 4) {
        uint32_t word = 0;
        memcpy(&word, out + at, req.txlen - at < 4 ? req.txlen - at : 4);
        w32(b.regs, TX_FIFO, word);
    }
    w32(b.regs, TX_FIFO, PKT0_I2C);
    w32(b.regs, TX_FIFO, static_cast<uint32_t>(req.rxlen) - 1);
    w32(b.regs, TX_FIFO, HDR_READ | (static_cast<uint32_t>(req.addr) << 1));
    w32(b.regs, INT_MASK, mask);
    enterThreadCallDelayed(b.timeoutCall, deadline);
    unlockBus(b, s);
    return true;
}

int startActiveTransfer(unsigned bus, Bus &b)
{
    tegra_i2c_request *const req = b.active;
    const bool chained = requestIsChained(b, *req);
    const bool dma = requestNeedsDma(b, *req);
    const bool twoPhase = !chained && (req->txlen != 0u) && (req->rxlen != 0u);
    __atomic_fetch_add(&b.transfers, 1u, __ATOMIC_RELAXED);
    if (!ensureFifosClean(b))
        return TEGRA_I2C_ETIMEDOUT;
    b.activeTwoPhase = twoPhase;
    b.activeDma = dma;
    b.activeStep = 0;
    b.dmaUnheard = false;
    if (chained)
        return launchChain(bus, b, *req, dma) ? TEGRA_I2C_OK : TEGRA_I2C_ENODMA;
    launchPacket(b, *req, twoPhase);
    return TEGRA_I2C_OK;
}

// Reset after a failed transfer. The interrupt is disabled while the clock is gated so the filter never reads an
// unclocked block. A multi-master bus only gets its FIFOs flushed: a reset's bus clear would cut into the other master.
void recover(unsigned bus, Bus &b)
{
    disableIrq(b);
    __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
    b.fifoClean = false;
    if (b.owned && !b.multiMaster) {
        clockEnable(kBus[bus - 1]);
        w32(b.regs, INT_MASK, 0);
        enableIrq(b);
        (void)configure(bus, b);
        return;
    }
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, FIFO_CONTROL, r32(b.regs, FIFO_CONTROL) | FIFO_FLUSH);
    (void)waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000);
    w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    (void)r32(b.regs, INT_STATUS);
    enableIrq(b);
}

void formatCheckedFailure(const Bus &b, const tegra_i2c_request &req, int res)
{
    auto *const cc = static_cast<CheckedChainCtx *>(req.ctx);
    char state[192];
    if (b.activeDma)
        tegra_apbdma_describe(b.dma, state, sizeof(state));
    else
        snprintf(state, sizeof(state), "INT_STATUS %#x PACKET_TRANSFER_STATUS %#x", b.faultInt, b.faultPacket);
    const char *what = b.activeDma ? "DMA read failed" : "chained read failed";
    if (b.dmaUnheard)
        what = "its first end of count never reached the CPU";
    snprintf(cc->why, cc->whySize, "%s (%d): %s", what, res, state);
}

void finishFailedActive(unsigned bus, Bus &b, bool kickPump)
{
    const int res = b.pendingResult;
    tegra_i2c_request *const req = b.active;
    if (b.dmaActive)
        tegra_apbdma_stop(b.dma);
    const bool isChecked = (req->internal_flags & (kReqForceChain | kReqForceDma)) != 0u;
    if (isChecked)
        formatCheckedFailure(b, *req, res);
    b.tx = nullptr;
    b.rx = nullptr;
    b.dmaActive = false;
    b.drainByCaller = false;
    recover(bus, b);
    if (res == TEGRA_I2C_EARB && !isChecked)
        IOLog("TegraI2C: I2C%u 0x%02x lost arbitration; the transfer fails\n", bus, req->addr);

    bool wakePump = false;
    const LockState s = lockBus(b);
    const bool wakeComplete = switch_bus_complete_locked(b, req, res);
    if (!b.suspended && !b.finalOwned && b.head != nullptr) {
        switch_bus_pop_next_locked(b);
        b.pumpOwnsStart = true;
        wakePump = kickPump;
    } else {
        switch_bus_set_idle_locked(b);
    }
    unlockBus(b, s);

    if (wakeComplete)
        enterThreadCall(b.completeCall);
    if (wakePump)
        enterThreadCall(b.pumpCall);
}

void finishDmaActive(Bus &b)
{
    void *const rxDst = b.active->rx;
    const size_t rxLen = b.active->rxlen;
    finishDmaCopy(b, rxDst, rxLen);
    const LockState s = lockBus(b);
    finishSuccessLocked(b, s, false);
}

void pumpBus(Bus &b)
{
    const unsigned bus = b.busNumber;
    for (;;) {
        bool doFinishDma = false;
        bool doFinishFail = false;
        bool doStart = false;
        const LockState s = lockBus(b);
        if (b.phase == kSwitchBusFinishing && b.pumpOwnsDmaFinish) {
            b.pumpOwnsDmaFinish = false;
            doFinishDma = true;
        } else if (b.phase == kSwitchBusFinishing && b.pumpOwnsFinish) {
            b.pumpOwnsFinish = false;
            doFinishFail = true;
        } else if (b.phase == kSwitchBusStarting && b.pumpOwnsStart) {
            b.pumpOwnsStart = false;
            doStart = true;
        } else if (b.phase == kSwitchBusIdle && !b.suspended && !b.finalOwned && b.head != nullptr) {
            switch_bus_pop_next_locked(b);
            doStart = true;
        }
        unlockBus(b, s);

        if (doFinishDma) {
            finishDmaActive(b);
            continue;
        }
        if (doFinishFail) {
            finishFailedActive(bus, b, false);
            continue;
        }
        if (doStart) {
            const int err = startActiveTransfer(bus, b);
            if (err != TEGRA_I2C_OK) {
                failStartActive(b, err, false);
                continue;
            }
            return;
        }
        return;
    }
}

void pumpCallEntry(void *param0, void *)
{
    pumpBus(*static_cast<Bus *>(param0));
}

void reportLostInterruptOrGrace(unsigned bus, Bus &b, uint32_t myGen, bool grace, uint32_t status, uint32_t mask,
                                uint32_t fifo, bool dmaEnd)
{
    if (!switch_bus_timeout_grace_or_lost(b, myGen, grace, kGraceMs, lockBus, unlockBus, enterThreadCallDelayed))
        return;
    if (dmaEnd && !tegra_apbdma_interrupts(b.dma)) {
        b.dmaUnheard = true;  // the caller's check reports it (TegraI2C.h), DMA stays off
        return;
    }
    if (dmaEnd) {
        char dma[256];
        tegra_apbdma_describe(b.dma, dma, sizeof(dma));
        panic("TegraI2C: I2C%u DMA end of count lost: %s", bus, dma);
    }
#ifndef TEGRA_I2C_HOST_MODEL
    switch_print_processors("TegraI2C");
#endif
    char gic[192];
    switch_interrupt_describe(intid(bus), gic, sizeof(gic));
    panic("TegraI2C: I2C%u interrupt lost (INTID %u): INT_STATUS %#x INT_MASK %#x FIFO_STATUS %#x, %s", bus, intid(bus),
          status, mask, fifo, gic);
}

void handleTimeout(Bus &b)
{
    const unsigned bus = b.busNumber;
    const LockState s = lockBus(b);
    if (b.phase != kSwitchBusWire) {
        unlockBus(b, s);
        return;
    }
    const uint64_t due = b.timeoutGrace ? b.graceDeadline : b.wireDeadline;
    if (mach_absolute_time() < due) {
        enterThreadCallDelayed(b.timeoutCall, due);
        unlockBus(b, s);
        return;
    }
    const bool grace = b.timeoutGrace;
    const bool dmaActive = b.dmaActive;
    const uint32_t state = __atomic_load_n(&b.state, __ATOMIC_ACQUIRE);
    const uint32_t myGen = b.wireGen;
    const uint32_t status = r32(b.regs, INT_STATUS);
    const uint32_t mask = r32(b.regs, INT_MASK);
    const uint32_t fifo = (grace && (status & mask)) ? r32(b.regs, FIFO_STATUS) : 0u;
    unlockBus(b, s);

    bool dmaEnd = false;
    if (dmaActive && (state & kStateNeedDma))
        (void)tegra_apbdma_moved(b.dma, &dmaEnd);
    if ((status & mask) || dmaEnd) {
        reportLostInterruptOrGrace(bus, b, myGen, grace, status, mask, fifo, dmaEnd);
        if (!grace || !b.dmaUnheard)
            return;
    }

    const LockState s2 = lockBus(b);
    if (b.phase != kSwitchBusWire || b.wireGen != myGen) {
        unlockBus(b, s2);
        return;
    }
    __atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
    b.phase = kSwitchBusFinishing;
    b.pumpOwnsFinish = false;
    b.pendingResult = TEGRA_I2C_ETIMEDOUT;
    b.fifoClean = false;
    unlockBus(b, s2);

    w32(b.regs, INT_MASK, 0);
    disableIrq(b);
    if (b.dmaActive)
        tegra_apbdma_stop(b.dma);
    b.faultInt = r32(b.regs, INT_STATUS);
    b.faultPacket = r32(b.regs, PACKET_TRANSFER_STATUS);
    b.faultAddr = b.addr;
    b.faulted = true;
    w32(b.regs, INT_STATUS, b.faultInt);
    (void)r32(b.regs, INT_STATUS);
    enableIrq(b);
    finishFailedActive(bus, b, true);
}

void timeoutCallEntry(void *param0, void *)
{
    handleTimeout(*static_cast<Bus *>(param0));
}

void completeCallEntry(void *param0, void *)
{
    switch_bus_drain_done(*static_cast<Bus *>(param0), lockBus, unlockBus);
}

bool validTransferArgs(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx, size_t rxlen)
{
    return bus >= 1 && bus <= kBuses && addr <= 0x7f && (txlen || rxlen) && txlen <= TEGRA_I2C_MAX_TRANSFER &&
           rxlen <= TEGRA_I2C_MAX_TRANSFER && (!txlen || tx != nullptr) && (!rxlen || rx != nullptr);
}

int submitRequest(unsigned bus, tegra_i2c_request *req, bool syncThread)
{
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        return TEGRA_I2C_ENOTREADY;
    req->next = nullptr;
    req->status = TEGRA_I2C_OK;
    req->internal_done = 0;

    bool startInline = false;
    bool wakePump = false;
    const LockState s = lockBus(b);
    if (!__atomic_load_n(&b.ready, __ATOMIC_RELAXED) || b.finalOwned) {
        unlockBus(b, s);
        return TEGRA_I2C_ENOTREADY;
    }
    switch_bus_fifo_push(b.head, b.tail, req);
    if (b.phase == kSwitchBusIdle && !b.suspended) {
        switch_bus_pop_next_locked(b);
        if (syncThread || (b.fifoClean && !requestNeedsDma(b, *b.active))) {
            b.pumpOwnsStart = false;
            startInline = true;
        } else {
            b.pumpOwnsStart = true;
            wakePump = true;
        }
    }
    unlockBus(b, s);

    if (startInline) {
        const int err = startActiveTransfer(bus, b);
        if (err != TEGRA_I2C_OK)
            failStartActive(b, err, true);
    } else if (wakePump) {
        enterThreadCall(b.pumpCall);
    }
    return TEGRA_I2C_OK;
}

int waitSyncRequest(Bus &b, tegra_i2c_request &req)
{
    return switch_bus_wait_sync(b, req, lockBus, unlockBus, assertWaitEvent);
}

void waitBusIdle(Bus &b)
{
    switch_bus_wait_idle(b, lockBus, unlockBus, cancelThreadCall, assertWaitEvent);
}

void takeBusFinal(Bus &b, bool canSleep)
{
    const LockState s = lockBus(b);
    b.finalOwned = true;
    if (!canSleep) {
        cancelThreadCall(b.timeoutCall);
        cancelThreadCall(b.pumpCall);
        b.phase = kSwitchBusIdle;
        b.active = nullptr;
    }
    unlockBus(b, s);
    if (canSleep) {
        waitBusIdle(b);
        bool wakeComplete = false;
        const LockState s2 = lockBus(b);
        tegra_i2c_request *abandoned = b.head;
        b.head = b.tail = nullptr;
        while (abandoned) {
            tegra_i2c_request *next = abandoned->next;
            abandoned->next = nullptr;
            abandoned->status = TEGRA_I2C_ENOTREADY;
            if (abandoned->internal_flags & kReqSync) {
                abandoned->internal_done = 1;
                thread_wakeup(reinterpret_cast<event_t>(&abandoned->internal_done));
            } else {
                switch_bus_fifo_push(b.doneHead, b.doneTail, abandoned);
                wakeComplete = true;
            }
            abandoned = next;
        }
        unlockBus(b, s2);
        if (wakeComplete)
            enterThreadCall(b.completeCall);
        if (b.timeoutCall)
            (void)thread_call_cancel_wait(b.timeoutCall);
        if (b.pumpCall)
            (void)thread_call_cancel_wait(b.pumpCall);
    }
}

void ensureBusClockedForFinal(unsigned bus, Bus &b)
{
    const BusInfo &info = kBus[bus - 1];
    if (bus == 5)
        ensureDvfsClockForPwrI2c();
    if (clockRunning(info))
        return;
    if (bus == 5 && !b.owned && b.savedClockValid) {
        restoreClockSource(info, b.savedClkSource);
        w32(b.regs, CNFG,
            CNFG_NEW_MASTER_FSM | CNFG_PACKET_MODE | CNFG_DEBOUNCE_4T | (b.multiMaster ? CNFG_MULTI_MASTER : 0));
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, CLK_DIVISOR, b.savedClkDivisor ? b.savedClkDivisor : ((5u << 16) | 1u));
        w32(b.regs, SL_CNFG, r32(b.regs, SL_CNFG) | SL_CNFG_NACK | SL_CNFG_NEWSL);
        w32(b.regs, SL_ADDR1, 0xfc);
        w32(b.regs, SL_ADDR2, 0);
        w32(b.regs, FIFO_CONTROL, FIFO_FLUSH);
        (void)waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000);
        (void)loadConfig(b);
        return;
    }
    clockEnable(info);
    if (bus != 5 || b.owned)
        padConfig(b, info);
    w32(b.regs, CNFG,
        CNFG_NEW_MASTER_FSM | CNFG_PACKET_MODE | CNFG_DEBOUNCE_4T | (b.multiMaster ? CNFG_MULTI_MASTER : 0));
    w32(b.regs, INT_MASK, 0);
    w32(b.regs, CLK_DIVISOR, (5u << 16) | 1u);
    w32(b.regs, SL_CNFG, r32(b.regs, SL_CNFG) | SL_CNFG_NACK | SL_CNFG_NEWSL);
    w32(b.regs, SL_ADDR1, 0xfc);
    w32(b.regs, SL_ADDR2, 0);
    w32(b.regs, FIFO_CONTROL, FIFO_FLUSH);
    (void)waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000);
    (void)loadConfig(b);
}

// The bus's DMA channel and its buffer, once (thread context). False with the reason in `why`; the bus then stays on
// PIO for the boot.
bool openDma(const BusInfo &info, Bus &b, char *why, size_t whySize)
{
    if (__atomic_load_n(&b.dma, __ATOMIC_ACQUIRE) != nullptr)
        return true;
    IOLockLock(b.lock);
    if (__atomic_load_n(&b.dma, __ATOMIC_RELAXED) != nullptr) {
        IOLockUnlock(b.lock);
        return true;
    }
    if (b.dmaFailed) {
        IOLockUnlock(b.lock);
        snprintf(why, whySize, "its DMA could not be had earlier");
        return false;
    }
    b.dmaFailed = true;
    if (!b.dmaBuffer.va && !tegra_apbdma_alloc(kDmaBufferSize, &b.dmaBuffer)) {
        IOLockUnlock(b.lock);
        snprintf(why, whySize, "no DMA buffer (%u bytes below 4 GiB)", kDmaBufferSize);
        return false;
    }
    char reason[96] = "";
    tegra_apbdma_channel *const ch = tegra_apbdma_open(info.dmaChannel, nullptr, &dmaEnded, &b, reason, sizeof(reason));
    if (!ch) {
        IOLockUnlock(b.lock);
        snprintf(why, whySize, "APB DMA channel %u: %s", info.dmaChannel, reason);
        return false;
    }
    __atomic_store_n(&b.dma, ch, __ATOMIC_RELEASE);
    b.dmaFailed = false;
    IOLockUnlock(b.lock);
    return true;
}

// tegra_i2c_final_transfer()'s packet: the one polled transfer in this driver (TegraI2C.h). The controller's interrupts
// stay masked; INT_STATUS is read until an error or PACKET_DONE ends the packet, moving FIFO words on every pass, within
// the same budget the interrupt path gives.
int pollPacket(Bus &b, uint8_t addr, const uint8_t *out, uint8_t *in, size_t len, bool repeatStart)
{
    b.fifoClean = false;
    b.dmaActive = false;
    b.drainByCaller = false;
    int result = startPacket(b, addr, out, in, len, repeatStart);
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(5000 + static_cast<uint64_t>(len + 2) * 18 * 1000000 / b.hz),
                               kMicrosecondScale, &deadline);
    while (result == TEGRA_I2C_OK) {
        const uint32_t status = r32(b.regs, INT_STATUS);
        serviceFifo(b);
        if (status & (INT_NO_ACK | INT_ARB_LOST)) {
            result = (status & INT_NO_ACK) ? TEGRA_I2C_ENACK : TEGRA_I2C_EARB;
            break;
        }
        if (status & INT_PACKET_DONE) {
            result = (b.done == b.len && !b.overflow) ? TEGRA_I2C_OK : TEGRA_I2C_EIO;
            break;
        }
        if (mach_absolute_time() >= deadline)
            result = TEGRA_I2C_ETIMEDOUT;
    }
    w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    b.fifoClean = false;
    b.tx = nullptr;
    b.rx = nullptr;
    return result;
}

int resumeFirmwareBus(unsigned bus, Bus &b, const BusInfo &info)
{
    ensureDvfsClockForPwrI2c();
    if (clockRunning(info)) {
        const uint32_t cnfg = r32(b.regs, CNFG);
        const uint32_t want = cnfg | CNFG_PACKET_MODE | CNFG_NEW_MASTER_FSM | (b.multiMaster ? CNFG_MULTI_MASTER : 0);
        if (cnfg != want) {
            w32(b.regs, CNFG, want);
            if (!loadConfig(b))
                return TEGRA_I2C_ETIMEDOUT;
        }
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
        (void)r32(b.regs, INT_STATUS);
        b.fifoClean = false;
        enableIrq(b);
        return TEGRA_I2C_OK;
    }
    // Firmware owns PWR_I2C's open-drain/HV pinmux (restored by SwitchSuspend::activate); never strip it with padConfig.
    if (b.savedClockValid) {
        restoreClockSource(info, b.savedClkSource);
        w32(b.regs, CNFG,
            CNFG_NEW_MASTER_FSM | CNFG_PACKET_MODE | CNFG_DEBOUNCE_4T | (b.multiMaster ? CNFG_MULTI_MASTER : 0));
        w32(b.regs, INT_MASK, 0);
        w32(b.regs, CLK_DIVISOR, b.savedClkDivisor ? b.savedClkDivisor : ((5u << 16) | 1u));
        w32(b.regs, SL_CNFG, r32(b.regs, SL_CNFG) | SL_CNFG_NACK | SL_CNFG_NEWSL);
        w32(b.regs, SL_ADDR1, 0xfc);
        w32(b.regs, SL_ADDR2, 0);
        b.fifoClean = false;
        w32(b.regs, FIFO_CONTROL, FIFO_FLUSH);
        if (!waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000) || !loadConfig(b))
            return TEGRA_I2C_ETIMEDOUT;
        w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
        (void)r32(b.regs, INT_STATUS);
        enableIrq(b);
        return TEGRA_I2C_OK;
    }
    clockEnable(info);
    b.hz = kClkM / info.divider / kBusDivide;
    enableIrq(b);
    b.fifoClean = false;
    return configure(bus, b);
}

IOLock *setupLock()
{
    return switch_lazy_lock(gSetupLock);
}

bool mapRegisters()
{
    if (!__atomic_load_n(&gI2C, __ATOMIC_ACQUIRE)) {
        if (!gCar)
            gCar = reinterpret_cast<volatile uint8_t *>(ml_io_map(kCarPA, kCarSize));
        if (!gPinmux)
            gPinmux = reinterpret_cast<volatile uint8_t *>(ml_io_map(kPinmuxPA, kPinmuxSize));
        if (!gApbMisc)
            gApbMisc = reinterpret_cast<volatile uint8_t *>(ml_io_map(kApbMiscPA, kApbMiscSize));
        if (gCar && gPinmux && gApbMisc)
            __atomic_store_n(&gI2C, reinterpret_cast<volatile uint8_t *>(ml_io_map(kI2CPA, kI2CSize)),
                             __ATOMIC_RELEASE);
    }
#ifdef TEGRA_I2C_HOST_MODEL
    if (!gLoop)
        gLoop = IOWorkLoop::workLoop();
    return (__atomic_load_n(&gI2C, __ATOMIC_RELAXED) != nullptr) && (gLoop != nullptr);
#else
    return __atomic_load_n(&gI2C, __ATOMIC_RELAXED) != nullptr;
#endif
}

bool allocBusResources(Bus &b)
{
    if (!b.lock)
        b.lock = IOLockAlloc();
    if (!b.qLock)
        b.qLock = allocBusLock();
    if (!b.pumpCall)
        b.pumpCall = allocThreadCall(&pumpCallEntry, &b);
    if (!b.timeoutCall)
        b.timeoutCall = allocThreadCall(&timeoutCallEntry, &b);
    if (!b.completeCall)
        b.completeCall = allocThreadCall(&completeCallEntry, &b);
    return b.lock && b.qLock && b.pumpCall && b.timeoutCall && b.completeCall;
}
}  // namespace

extern "C" int tegra_i2c_init(unsigned bus)
{
    if (bus < 1 || bus > kBuses)
        return TEGRA_I2C_EINVAL;
    Bus &b = gBus[bus - 1];
    if (__atomic_load_n(&b.setupDone, __ATOMIC_ACQUIRE))
        return TEGRA_I2C_OK;
    IOLock *const setup = setupLock();
    if (!setup)
        return TEGRA_I2C_ENOMEM;
    IOLockLock(setup);
    int result = TEGRA_I2C_OK;
    if (!mapRegisters()) {
        result = TEGRA_I2C_ENOMEM;
    } else if (!__atomic_load_n(&b.ready, __ATOMIC_RELAXED)) {
        if (!allocBusResources(b)) {
            result = TEGRA_I2C_ENOMEM;
        } else {
            b.busNumber = bus;
            IOLockLock(b.lock);
            result = bringUp(bus, b);  // claims the bus's interrupt (sleeps until the GIC is up)
            if (result == TEGRA_I2C_OK) {
                __atomic_store_n(&b.ready, true, __ATOMIC_RELEASE);
                __atomic_store_n(&b.setupDone, true, __ATOMIC_RELEASE);
            }
            IOLockUnlock(b.lock);
        }
    }
    IOLockUnlock(setup);
    if (result != TEGRA_I2C_OK)
        IOLog("TegraI2C: I2C%u init failed (%d)\n", bus, result);
    return result;
}

extern "C" int tegra_i2c_submit_async(unsigned bus, struct tegra_i2c_request *req)
{
    if (!req || !req->complete || !validTransferArgs(bus, req->addr, req->tx, req->txlen, req->rx, req->rxlen))
        return TEGRA_I2C_EINVAL;
    req->internal_flags = 0;
    return submitRequest(bus, req, false);
}

extern "C" int tegra_i2c_read_async(unsigned bus, struct tegra_i2c_request *req, uint8_t addr, uint8_t reg, void *buf,
                                    size_t len, tegra_i2c_callback complete, void *ctx)
{
    if (!req || !len || !buf || !complete)
        return TEGRA_I2C_EINVAL;
    req->reg_buf[0] = reg;
    req->addr = addr;
    req->tx = req->reg_buf;
    req->txlen = 1;
    req->rx = buf;
    req->rxlen = len;
    req->complete = complete;
    req->ctx = ctx;
    return tegra_i2c_submit_async(bus, req);
}

extern "C" int tegra_i2c_write_async(unsigned bus, struct tegra_i2c_request *req, uint8_t addr, uint8_t reg,
                                     const void *buf, size_t len, tegra_i2c_callback complete, void *ctx)
{
    if (!req || len > TEGRA_I2C_MAX_REG_WRITE || (len && !buf) || !complete)
        return TEGRA_I2C_EINVAL;
    req->reg_buf[0] = reg;
    if (len)
        memcpy(req->reg_buf + 1, buf, len);
    req->addr = addr;
    req->tx = req->reg_buf;
    req->txlen = len + 1;
    req->rx = nullptr;
    req->rxlen = 0;
    req->complete = complete;
    req->ctx = ctx;
    return tegra_i2c_submit_async(bus, req);
}

extern "C" int tegra_i2c_transfer(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx, size_t rxlen)
{
    if (!validTransferArgs(bus, addr, tx, txlen, rx, rxlen))
        return TEGRA_I2C_EINVAL;
    tegra_i2c_request req = {};
    req.addr = addr;
    req.tx = tx;
    req.txlen = txlen;
    req.rx = rx;
    req.rxlen = rxlen;
    req.internal_flags = kReqSync;
    const int queued = submitRequest(bus, &req, true);
    if (queued != TEGRA_I2C_OK)
        return queued;
    return waitSyncRequest(gBus[bus - 1], req);
}

// System sleep (drivers/SwitchSuspend): mark each ready bus suspended, drain any active transfer, mask its interrupt,
// save I2C5's pre-SC7 CAR clock rate, and gate I2C5 without holding any sleeping lock across SC7.
extern "C" void tegra_i2c_suspend(void)
{
    for (unsigned bus = 1; bus <= kBuses; ++bus) {
        Bus &b = gBus[bus - 1];
        if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
            continue;
        const BusInfo &info = kBus[bus - 1];
        const LockState s = lockBus(b);
        b.suspended = true;
        unlockBus(b, s);
        waitBusIdle(b);
        if (b.timeoutCall)
            (void)thread_call_cancel_wait(b.timeoutCall);
        if (b.pumpCall)
            (void)thread_call_cancel_wait(b.pumpCall);
        if (b.completeCall)
            (void)thread_call_cancel_wait(b.completeCall);
        disableIrq(b);
        __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);
        __atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);
        if (clockRunning(info)) {
            if (bus == 5) {
                b.savedClkSource = r32(gCar, info.source);
                b.savedClkDivisor = r32(b.regs, CLK_DIVISOR);
                b.savedClockValid = true;
            }
            w32(b.regs, INT_MASK, 0);
            (void)r32(b.regs, INT_STATUS);
            if (bus == 5) {
                // bpmpfw_b01 skips resetting I2C5 out of packet mode if CLK_OUT_ENB_H[15] is still set,
                // leaving its normal-mode MAX77812 VDD_CPU disable broken in SC7.
                w32(gCar, info.enable + 4, 1u << info.bit);
                (void)r32(gCar, info.enableState);
            }
        }
    }
}

extern "C" void tegra_i2c_resume(void)
{
    for (unsigned bus = 1; bus <= kBuses; ++bus) {
        Bus &b = gBus[bus - 1];
        if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
            continue;
        const BusInfo &info = kBus[bus - 1];
        if (bus == 5 && !b.owned) {
            const int result = resumeFirmwareBus(bus, b, info);
            if (result != TEGRA_I2C_OK)
                panic("TegraI2C: I2C%u did not come back after sleep (%d)", bus, result);
        } else {
            clockEnable(info);
            padConfig(b, info);
            if (bus == 5)
                b.hz = kClkM / info.divider / kBusDivide;
            enableIrq(b);
            b.fifoClean = false;
            const int result = configure(bus, b);
            if (result != TEGRA_I2C_OK)
                panic("TegraI2C: I2C%u did not come back after sleep (%d)", bus, result);
        }
        const LockState s = lockBus(b);
        b.suspended = false;
        const bool wakePump = (b.head != nullptr && b.phase == kSwitchBusIdle && !b.finalOwned);
        const bool wakeComplete = (b.doneHead != nullptr);
        unlockBus(b, s);
        if (wakePump)
            enterThreadCall(b.pumpCall);
        if (wakeComplete)
            enterThreadCall(b.completeCall);
    }
}

// Shut Down / Restart only (TegraI2C.h). Polling is acceptable here and nowhere else: these are the boot's last
// transfers, nothing is left to interrupt, and the caller may have interrupts off. A failed packet only has the FIFOs
// flushed (no reset, no bus clear): the caller has nothing left to retry with but its fallback.
extern "C" int tegra_i2c_final_transfer(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx,
                                        size_t rxlen)
{
    if (!validTransferArgs(bus, addr, tx, txlen, rx, rxlen))
        return TEGRA_I2C_EINVAL;
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        return TEGRA_I2C_ENOTREADY;
    const bool canSleep = switch_can_sleep_context();
    if (!b.final) {
        if (canSleep) {
            IOLockLock(b.lock);
        } else {
            (void)IOLockTryLock(b.lock);
        }
        takeBusFinal(b, canSleep);
        b.final = true;
    }
    ensureBusClockedForFinal(bus, b);
    __atomic_store_n(&b.state, kStateIdle, __ATOMIC_RELAXED);  // a late filter for this bus only masks and clears
    w32(b.regs, INT_MASK, 0);
    int result = TEGRA_I2C_OK;
    if (txlen)
        result = pollPacket(b, addr, static_cast<const uint8_t *>(tx), nullptr, txlen, rxlen != 0);
    if (result == TEGRA_I2C_OK && rxlen)
        result = pollPacket(b, addr, nullptr, static_cast<uint8_t *>(rx), rxlen, false);
    if (result != TEGRA_I2C_OK) {
        w32(b.regs, FIFO_CONTROL, r32(b.regs, FIFO_CONTROL) | FIFO_FLUSH);
        (void)waitClear(b, FIFO_CONTROL, FIFO_FLUSH, 2000);
        w32(b.regs, INT_STATUS, r32(b.regs, INT_STATUS));
    }
    return result;
}

#ifndef TEGRA_I2C_HOST_MODEL
// tegra_i2c_raw_write (TegraI2C.h): no Bus state, no lock; the controller re-clocked and set up only if its clock or
// reset says it lost that (SC7), then one packet polled to its end.
extern "C" int tegra_i2c_raw_write(unsigned bus, uint8_t addr, const uint8_t *data, size_t len)
{
    if (bus < 1 || bus > kBuses || addr > 0x7f || !data || !len || len > 8)
        return TEGRA_I2C_EINVAL;
    volatile uint8_t *const i2cBase = __atomic_load_n(&gI2C, __ATOMIC_ACQUIRE);
    if (!i2cBase)
        return TEGRA_I2C_ENOTREADY;
    const BusInfo &info = kBus[bus - 1];
    volatile uint8_t *const regs = i2cBase + info.regs;
    if (bus == 5)
        ensureDvfsClockForPwrI2c();
    if (!clockRunning(info)) {
        clockEnable(info);
        if (bus != 5) {
            w32(gPinmux, info.scl, kPinmuxI2C);
            w32(gPinmux, info.sda, kPinmuxI2C);
        }
        w32(regs, CNFG,
            CNFG_NEW_MASTER_FSM | CNFG_PACKET_MODE | CNFG_DEBOUNCE_4T | (multiMasterBus(bus) ? CNFG_MULTI_MASTER : 0));
        w32(regs, CLK_DIVISOR, (5u << 16) | 1u);
        w32(regs, CONFIG_LOAD, MSTR_CONFIG_LOAD);
        if (!switch_mmio_wait32(regs, CONFIG_LOAD, MSTR_CONFIG_LOAD, 0u, 2000))
            return TEGRA_I2C_ETIMEDOUT;
    }
    w32(regs, INT_MASK, 0);
    w32(regs, INT_STATUS, r32(regs, INT_STATUS));
    w32(regs, FIFO_CONTROL, FIFO_FLUSH);
    if (!switch_mmio_wait32(regs, FIFO_CONTROL, FIFO_FLUSH, 0u, 2000))
        return TEGRA_I2C_ETIMEDOUT;
    w32(regs, TX_FIFO, PKT0_I2C);
    w32(regs, TX_FIFO, static_cast<uint32_t>(len) - 1);
    w32(regs, TX_FIFO, HDR_IE | (static_cast<uint32_t>(addr) << 1));
    for (size_t i = 0; i < len; i += 4) {
        uint32_t word = 0;
        for (size_t j = 0; j < 4 && i + j < len; ++j)
            word |= static_cast<uint32_t>(data[i + j]) << (8 * j);
        w32(regs, TX_FIFO, word);
    }
    int result = TEGRA_I2C_ETIMEDOUT;
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(5000 + static_cast<uint64_t>(len + 2) * 18 * 1000000 / 100000),
                               kMicrosecondScale, &deadline);
    while (mach_absolute_time() <= deadline) {
        const uint32_t status = r32(regs, INT_STATUS);
        if (status & (INT_NO_ACK | INT_ARB_LOST)) {
            result = (status & INT_NO_ACK) ? TEGRA_I2C_ENACK : TEGRA_I2C_EARB;
            break;
        }
        if (status & INT_PACKET_DONE) {
            result = TEGRA_I2C_OK;
            break;
        }
    }
    w32(regs, INT_STATUS, r32(regs, INT_STATUS));
    return result;
}
#endif

static const char *packetFailure(uint32_t status)
{
    if (status & PKT_NOACK_ADDR)
        return "address NACK";
    if (status & PKT_NOACK_DATA)
        return "data NACK";
    return (status & PKT_ARB_LOST) ? "arbitration lost" : "no NACK flag";
}

struct DescribeSnapshot {
    bool faulted;
    uint8_t faultAddr;
    uint32_t faultInt, faultPacket;
    uint32_t bootPad[2], bootDrive[2];
    int clearResult;
    uint32_t clearStatus;
};

static void formatBusDescription(unsigned bus, const Bus &b, const BusInfo &info, const DescribeSnapshot &snap,
                                 char *buffer, size_t size)
{
    char fault[112] = "no failed packet";
    if (snap.faulted) {
        snprintf(fault, sizeof(fault), "last failure 0x%02x: INT_STATUS %#x PACKET_TRANSFER_STATUS %#x (%s, 15:4 %u)",
                 snap.faultAddr, snap.faultInt, snap.faultPacket, packetFailure(snap.faultPacket),
                 (snap.faultPacket >> 4) & 0xfff);
    }
    const bool clocked = (b.regs != nullptr) && clockRunning(info);
    const uint32_t cnfg = clocked ? r32(b.regs, CNFG) : 0;
    const uint32_t divisor = clocked ? r32(b.regs, CLK_DIVISOR) : 0;
    const uint32_t timing0 = clocked ? r32(b.regs, INTERFACE_TIMING_0) : 0;
    snprintf(buffer, size,
             "I2C%u: pinmux %#x %#x (boot %#x %#x), drive %#x %#x (boot %#x %#x); %s CNFG %#x CLK_DIVISOR %#x "
             "TIMING0 %#x, last bus clear %d BUS_CLEAR_STATUS %#x; %s",
             bus, r32(gPinmux, info.scl), r32(gPinmux, info.sda), snap.bootPad[0], snap.bootPad[1],
             r32(gApbMisc, info.sclDrive), r32(gApbMisc, info.sdaDrive), snap.bootDrive[0], snap.bootDrive[1],
             clocked ? "clocked," : "NOT clocked,", cnfg, divisor, timing0, snap.clearResult, snap.clearStatus, fault);
}

// Thread context; waits for a transfer in flight. Registers are read only while the controller is clocked.
extern "C" void tegra_i2c_describe(unsigned bus, char *buffer, size_t size)
{
    if (!size)
        return;
    if (bus < 1 || bus > kBuses || !__atomic_load_n(&gBus[bus - 1].ready, __ATOMIC_ACQUIRE)) {
        snprintf(buffer, size, "I2C%u: not initialised", bus);
        return;
    }
    Bus &b = gBus[bus - 1];
    const BusInfo &info = kBus[bus - 1];
    for (;;) {
        const LockState s = lockBus(b);
        if (b.phase == kSwitchBusIdle || b.suspended) {
            const DescribeSnapshot snap = {b.faulted,
                                           b.faultAddr,
                                           b.faultInt,
                                           b.faultPacket,
                                           {b.bootPad[0], b.bootPad[1]},
                                           {b.bootDrive[0], b.bootDrive[1]},
                                           b.clearResult,
                                           b.clearStatus};
            unlockBus(b, s);
            formatBusDescription(bus, b, info, snap, buffer, size);
            return;
        }
        b.idleWaiters = true;
        assertWaitEvent(&b.phase);
        unlockBus(b, s);
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

namespace {
// One chained transfer for a check (TegraI2C.h), PIO or DMA, whatever the bus's modes: the owner compares the data
// with what the one-packet path read. A failure leaves the reason in `why` and the bus recovered.
int checkedChain(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx, size_t rxlen, bool dma, char *why,
                 size_t whySize)
{
    if (!whySize)
        return TEGRA_I2C_EINVAL;
    why[0] = 0;
    if (bus < 1 || bus > kBuses || addr > 0x7f || !tx || !rx || !txlen || txlen > kChainMaxWrite || !rxlen ||
        rxlen > (dma ? kDmaBufferSize : static_cast<size_t>(TEGRA_I2C_MAX_TRANSFER))) {
        snprintf(why, whySize, "bad arguments");
        return TEGRA_I2C_EINVAL;
    }
    const BusInfo &info = kBus[bus - 1];
    Bus &b = gBus[bus - 1];
    if (!info.chained || (dma && !info.dmaRequest)) {
        snprintf(why, whySize, "I2C%u has no %s path", bus, dma ? "DMA read" : "chained");
        return TEGRA_I2C_EINVAL;
    }
    if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE)) {
        snprintf(why, whySize, "I2C%u not initialised", bus);
        return TEGRA_I2C_ENOTREADY;
    }
    if (dma && !__atomic_load_n(&b.chainOn, __ATOMIC_ACQUIRE)) {
        snprintf(why, whySize, "it needs the chained path, which is off");
        return TEGRA_I2C_ENODMA;
    }
    if (dma && !openDma(info, b, why, whySize))
        return TEGRA_I2C_ENODMA;

    CheckedChainCtx cc = {why, whySize};
    tegra_i2c_request req = {};
    req.addr = addr;
    req.tx = tx;
    req.txlen = txlen;
    req.rx = rx;
    req.rxlen = rxlen;
    req.ctx = &cc;
    req.internal_flags = static_cast<uint8_t>(kReqSync | (dma ? kReqForceDma : kReqForceChain));
    const int queued = submitRequest(bus, &req, true);
    if (queued != TEGRA_I2C_OK) {
        snprintf(why, whySize, "I2C%u not initialised", bus);
        return queued;
    }
    return waitSyncRequest(b, req);
}
}  // namespace

extern "C" int tegra_i2c_transfer_chained(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx,
                                          size_t rxlen, char *why, size_t whySize)
{
    return checkedChain(bus, addr, tx, txlen, rx, rxlen, false, why, whySize);
}

extern "C" int tegra_i2c_transfer_dma(unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx, size_t rxlen,
                                      char *why, size_t whySize)
{
    return checkedChain(bus, addr, tx, txlen, rx, rxlen, true, why, whySize);
}

extern "C" void tegra_i2c_set_chained(unsigned bus, bool on)
{
    if (bus < 1 || bus > kBuses)
        return;
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        return;
    const LockState s = lockBus(b);
    const bool chainOn = on && kBus[bus - 1].chained;
    __atomic_store_n(&b.chainOn, chainOn, __ATOMIC_RELEASE);
    if (!chainOn)
        __atomic_store_n(&b.dmaOn, false, __ATOMIC_RELEASE);
    unlockBus(b, s);
}

extern "C" void tegra_i2c_set_dma(unsigned bus, bool on)
{
    if (bus < 1 || bus > kBuses)
        return;
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        return;
    const LockState s = lockBus(b);
    const bool dmaOn =
        on && (__atomic_load_n(&b.dma, __ATOMIC_ACQUIRE) != nullptr) && __atomic_load_n(&b.chainOn, __ATOMIC_RELAXED);
    __atomic_store_n(&b.dmaOn, dmaOn, __ATOMIC_RELEASE);
    unlockBus(b, s);
}

extern "C" void tegra_i2c_get_counters(unsigned bus, struct tegra_i2c_counters *out)
{
    *out = {};
    if (bus < 1 || bus > kBuses)
        return;
    const Bus &b = gBus[bus - 1];
    out->transfers = __atomic_load_n(&b.transfers, __ATOMIC_RELAXED);
    out->interrupts = __atomic_load_n(&b.interrupts, __ATOMIC_RELAXED);
    out->dmaReads = __atomic_load_n(&b.dmaReads, __ATOMIC_RELAXED);
    out->dmaOff = !__atomic_load_n(&b.dmaOn, __ATOMIC_RELAXED);
    out->chainOff = !__atomic_load_n(&b.chainOn, __ATOMIC_RELAXED);
}

extern "C" int tegra_i2c_read(unsigned bus, uint8_t addr, uint8_t reg, void *buf, size_t len)
{
    if (!len)
        return TEGRA_I2C_EINVAL;
    return tegra_i2c_transfer(bus, addr, &reg, 1, buf, len);
}

extern "C" int tegra_i2c_write(unsigned bus, uint8_t addr, uint8_t reg, const void *buf, size_t len)
{
    if (len > TEGRA_I2C_MAX_REG_WRITE || (len && !buf))
        return TEGRA_I2C_EINVAL;
    uint8_t data[TEGRA_I2C_MAX_REG_WRITE + 1];
    data[0] = reg;
    if (len)
        memcpy(data + 1, buf, len);
    return tegra_i2c_transfer(bus, addr, data, len + 1, nullptr, 0);
}
