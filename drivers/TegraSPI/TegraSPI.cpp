// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tegra210 SPI master: PIO blocks, packed four bytes to a FIFO word, per-bus non-blocking async FIFO queue, every
// completion by interrupt (TegraSPI.h).
// The command word, FIFO handling and interrupt handling follow Linux spi-tegra114.c (tegra_spi_setup_transfer_one,
// tegra_spi_start_cpu_based_transfer, tegra_spi_isr, handle_cpu_based_xfer, tegra_spi_clear_fifo; T210 chip data:
// intr_mask_reg); clock, reset and pinmux bring-up as ../TegraI2C (hekate clock_enable).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include "TegraSPI.h"
#include "TegraSPIWords.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchLock/SwitchBusQueue.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#if SWITCH_STATS_IO
#include <os/log.h>
#endif

namespace {
constexpr vm_offset_t kSpiPA = 0x7000D000, kSpiSize = 0x1000;        // SPI1 +0x400 .. SPI4 +0xa00
constexpr vm_offset_t kCarPA = 0x60006000, kCarSize = 0x1000;        // CLK_RST_CONTROLLER
constexpr vm_offset_t kPinmuxPA = 0x70003000, kPinmuxSize = 0x1000;  // PINMUX_AUX
constexpr unsigned kBuses = 4;
constexpr uint32_t kPllP = 408000000;
constexpr uint32_t kGraceMs = 50;  // after a timed-out wait, for an interrupt action already under way

enum : uint32_t {
    COMMAND1 = 0x000,
    TRANS_STATUS = 0x010,
    FIFO_STATUS = 0x014,
    DMA_CTL = 0x020,
    DMA_BLK = 0x024,
    TX_FIFO = 0x108,
    RX_FIFO = 0x188,
    INTR_MASK = 0x18c,
};

enum : uint32_t {
    CMD1_BIT_LENGTH_MASK = 0x1f,
    CMD1_BIT_LENGTH_8 = 7,
    CMD1_PACKED = 1u << 5,
    CMD1_TX_EN = 1u << 11,
    CMD1_RX_EN = 1u << 12,
    CMD1_BOTH_EN_BYTE = 1u << 13,
    CMD1_BOTH_EN_BIT = 1u << 14,
    CMD1_LSBYTE_FE = 1u << 15,
    CMD1_LSBIT_FE = 1u << 16,
    CMD1_BIDIROE = 1u << 17,
    CMD1_CS_SS_VAL = 1u << 20,  // with CS_SW_HW: the chip select's level (1 = high, inactive for these devices)
    CMD1_CS_SW_HW = 1u << 21,
    CMD1_CS_SEL_SHIFT = 26,
    CMD1_CS_SEL_MASK = 3u << 26,
    CMD1_MODE_SHIFT = 28,
    CMD1_MODE_MASK = 3u << 28,
    CMD1_M_S = 1u << 30,
    CMD1_PIO = 1u << 31,
    TRANS_RDY = 1u << 30,
    FIFO_RX_EMPTY = 1u << 0,
    FIFO_TX_EMPTY = 1u << 2,
    FIFO_ERRORS = 0xf0u,  // RX underflow/overflow, TX underflow/overflow
    FIFO_ERR = 1u << 8,
    FIFO_TX_FLUSH = 1u << 14,
    FIFO_RX_FLUSH = 1u << 15,
    INTR_ALL = 0x1fu << 25,  // FIFO errors and RDY; 1 = masked
};

constexpr uint32_t kRxCountShift = 23, kRxCountMask = 0x7f;

enum : uint32_t {
    kIdle,
    kActive,
    kDone,
};

enum : uint8_t {
    kReqSync = kSwitchBusReqSync,
};

struct BusInfo {
    uint16_t regs;                     // offset from kSpiPA; 0 = not described
    uint16_t reset, enable;            // CAR RST_DEV_x_SET, CLK_ENB_x_SET (CLR is +4)
    uint16_t resetState, enableState;  // CAR RST_DEVICES_x, CLK_OUT_ENB_x
    uint16_t source;                   // CAR CLK_SOURCE_SBCx
    uint8_t bit;
    uint8_t divider;                // 7.1 divider field from PLLP: rate = 408 MHz * 2 / (divider + 2)
    uint8_t mode;                   // SPI mode (CPOL << 1 | CPHA)
    uint16_t mosi, miso, sck, cs0;  // PINMUX_AUX offsets
    uint16_t spi;                   // GIC SPI
};

// SPI4: tegra210.dtsi spi@7000da00 (SPI 93, clock/reset 68 = U bit 4), CLK_SOURCE_SBC4 0x1b4 (clk-tegra-periph.c);
// the IMU's 8 MHz and mode 3 (tegra210-nx-sensor.dtsi); pads at PINMUX_AUX 0x3078/307c/3080/3084 (fric pinmux).
constexpr BusInfo kBus[kBuses] = {
    {},
    {},
    {},
    {0xa00, 0x310, 0x330, 0x00c, 0x018, 0x1b4, 4, 100, 3, 0x078, 0x07c, 0x080, 0x084, 93},
};
// PINMUX_AUX: function 1:0 (0 = SPIx), pull 3:2, tristate 4, park 5, input enable 6 (hekate bdk/soc/pinmux.h).
constexpr uint32_t kPinmuxFieldMask = 0x7f, kPinmuxOut = 0, kPinmuxIn = (2u << 2) | (1u << 4) | (1u << 6);

#if SWITCH_STATS_IO
struct BusStats {
    uint64_t start, last;
    uint32_t blocks, packed, bytes, words, failed;
};
#endif

struct Bus {
    volatile uint8_t *regs;
    IOSimpleLock *qLock;  // protects queue and phase transitions (never held across wire time or sleeps)
    IOLock *powerLock;    // serializes suspend/resume only
    IOService *irqNub;
    thread_call_t pumpCall;
    thread_call_t timeoutCall;
    thread_call_t completeCall;
    unsigned busNumber;
    uint32_t hz, idle;  // bus clock; COMMAND1 between transfers (master, mode, 8-bit words, chip select high)
    bool initialized;
    bool ready;
    bool clocked;
    bool suspended;
    bool idleWaiters;
    bool pumpOwnsStart;
    bool pumpOwnsFinish;
    bool activePacked;
    bool timeoutGrace;
    SwitchBusPhase phase;
    int pendingResult;
    uint32_t state;  // kIdle, kActive, kDone (shared with spiInterrupt)
    uint32_t fifo;   // FIFO_STATUS when the handler saw RDY: the RX word count and the error bits
    uint32_t xferGen, wireGen;
    uint64_t wireDeadline, graceDeadline;
    tegra_spi_request *active;
    tegra_spi_request *head, *tail;
    tegra_spi_request *doneHead, *doneTail;
#if SWITCH_STATS_IO
    BusStats stats;
    BusStats pendingEmit;
    uint64_t pendingEmitMs;
    bool statsReady;
#endif
};

IOLock *gSetupLock;
volatile uint8_t *gSpi, *gCar, *gPinmux;
Bus gBus[kBuses];

inline uint32_t intid(unsigned bus)
{
    return 32 + kBus[bus - 1].spi;
}

// hekate clock_enable(): reset, gate, select PLLP / divider, ungate, release reset.
void clockEnable(const BusInfo &info)
{
    const uint32_t bit = 1u << info.bit;
    switch_mmio_write32(gCar, info.reset, bit);
    switch_mmio_write32(gCar, info.enable + 4, bit);
    switch_mmio_write32(gCar, info.source, (0u << 29) | info.divider);
    switch_mmio_write32(gCar, info.enable, bit);
    IODelay(2);
    switch_mmio_write32(gCar, info.reset + 4, bit);
    (void)switch_mmio_read32(gCar, info.reset);
}

void pinmux(const BusInfo &info)
{
    const uint16_t outputs[] = {info.mosi, info.sck, info.cs0};
    for (const uint16_t pad : outputs)
        switch_mmio_write32(gPinmux, pad, (switch_mmio_read32(gPinmux, pad) & ~kPinmuxFieldMask) | kPinmuxOut);
    switch_mmio_write32(gPinmux, info.miso, (switch_mmio_read32(gPinmux, info.miso) & ~kPinmuxFieldMask) | kPinmuxIn);
}

// Both FIFOs empty (tegra_spi_clear_fifo): a flush completes within a few microseconds.
bool flushFifos(const Bus &b)
{
    const uint32_t status = switch_mmio_read32(b.regs, FIFO_STATUS);
    if ((status & (FIFO_RX_EMPTY | FIFO_TX_EMPTY)) == (FIFO_RX_EMPTY | FIFO_TX_EMPTY))
        return true;
    switch_mmio_write32(b.regs, FIFO_STATUS, status | FIFO_RX_FLUSH | FIFO_TX_FLUSH);
    return switch_mmio_wait32(b.regs, FIFO_STATUS, FIFO_RX_EMPTY | FIFO_TX_EMPTY, FIFO_RX_EMPTY | FIFO_TX_EMPTY, 2000);
}

void clearStatus(const Bus &b)
{
    switch_mmio_write32(b.regs, TRANS_STATUS, switch_mmio_read32(b.regs, TRANS_STATUS));  // write 1 to clear
    switch_mmio_write32(b.regs, FIFO_STATUS, FIFO_ERR | FIFO_ERRORS);
}

bool fifoIsClean(const Bus &b)
{
    const uint32_t status = switch_mmio_read32(b.regs, FIFO_STATUS);
    return (status & (FIFO_RX_EMPTY | FIFO_TX_EMPTY | FIFO_ERR | FIFO_ERRORS)) == (FIFO_RX_EMPTY | FIFO_TX_EMPTY);
}

// Normal transfers follow spiInterrupt(), which already cleared TRANS_STATUS and FIFO_ERRORS; skip clearStatus()
// unless FIFO_STATUS shows residual data or error bits.
bool ensureCleanFifos(const Bus &b)
{
    const uint32_t status = switch_mmio_read32(b.regs, FIFO_STATUS);
    if ((status & (FIFO_RX_EMPTY | FIFO_TX_EMPTY | FIFO_ERR | FIFO_ERRORS)) == (FIFO_RX_EMPTY | FIFO_TX_EMPTY))
        return true;
    if ((status & (FIFO_RX_EMPTY | FIFO_TX_EMPTY)) != (FIFO_RX_EMPTY | FIFO_TX_EMPTY)) {
        switch_mmio_write32(b.regs, FIFO_STATUS, status | FIFO_RX_FLUSH | FIFO_TX_FLUSH);
        if (!switch_mmio_wait32(b.regs, FIFO_STATUS, FIFO_RX_EMPTY | FIFO_TX_EMPTY, FIFO_RX_EMPTY | FIFO_TX_EMPTY,
                                2000)) {
            return false;
        }
    }
    clearStatus(b);
    return true;
}

// Master, the bus's mode, 8-bit packets MSB first (packed per block), chip select 0 under software control and high; no
// DMA; the RDY and FIFO error interrupts unmasked (tegra_spi_probe def_command1_reg, tegra_spi_set_intr_mask).
int configure(Bus &b, const BusInfo &info)
{
    uint32_t cmd = switch_mmio_read32(b.regs, COMMAND1);
    cmd &= ~(CMD1_BIT_LENGTH_MASK | CMD1_PACKED | CMD1_TX_EN | CMD1_RX_EN | CMD1_BOTH_EN_BYTE | CMD1_BOTH_EN_BIT |
             CMD1_LSBYTE_FE | CMD1_LSBIT_FE | CMD1_BIDIROE | CMD1_CS_SEL_MASK | CMD1_MODE_MASK | CMD1_PIO);
    cmd |= CMD1_M_S | (static_cast<uint32_t>(info.mode) << CMD1_MODE_SHIFT) | CMD1_CS_SW_HW | CMD1_CS_SS_VAL |
           CMD1_BIT_LENGTH_8;
    b.idle = cmd;
    switch_mmio_write32(b.regs, COMMAND1, cmd);
    switch_mmio_write32(b.regs, DMA_CTL, 0);
    switch_mmio_write32(b.regs, INTR_MASK, switch_mmio_read32(b.regs, INTR_MASK) & ~INTR_ALL);
    if (!flushFifos(b))
        return TEGRA_SPI_ETIMEDOUT;
    clearStatus(b);
    return TEGRA_SPI_OK;
}

#if SWITCH_STATS_IO
bool noteBlockLocked(Bus &b, size_t len, int result)
{
    BusStats &s = b.stats;
    const bool packed = tegra_spi_packed(len);
    const uint64_t now = mach_absolute_time();
    const uint64_t window = switch_abs_from_ms(10000);
    const uint64_t pause = switch_abs_from_ms(2000);
    if (s.start == 0 || now - s.last >= pause)
        s = {now, now, 0, 0, 0, 0, 0};
    s.last = now;
    ++s.blocks;
    s.packed += packed ? 1 : 0;
    s.bytes += static_cast<uint32_t>(len);
    s.words += static_cast<uint32_t>(tegra_spi_words(len, packed));
    s.failed += result != TEGRA_SPI_OK ? 1 : 0;
    if (now - s.start < window)
        return false;
    b.pendingEmit = s;
    b.pendingEmitMs = switch_abs_to_ms(now - s.start);
    b.statsReady = true;
    s = {now, now, 0, 0, 0, 0, 0};
    return true;
}

void logBusStats(unsigned bus, const BusStats &s, uint64_t ms)
{
    os_log(OS_LOG_DEFAULT,
           "TegraSPI stats: SPI%u %llu ms: %u blocks (%llu/s), %u packed, %u bytes in %u FIFO words each way, %u "
           "failed",
           bus, ms, s.blocks, ms ? uint64_t{s.blocks} * 1000 / ms : 0, s.packed, s.bytes, s.words, s.failed);
}
#endif

inline IOInterruptState lockBus(Bus &b)
{
    return IOSimpleLockLockDisableInterrupt(b.qLock);
}

inline void unlockBus(Bus &b, IOInterruptState s)
{
    IOSimpleLockUnlockEnableInterrupt(b.qLock, s);
}

inline void enterDelayedCall(thread_call_t tc, uint64_t deadline)
{
    (void)thread_call_enter_delayed(tc, deadline);
}

inline void cancelCall(thread_call_t tc)
{
    (void)thread_call_cancel(tc);
}

inline void assertWaitEvent(void *event)
{
    (void)assert_wait(reinterpret_cast<event_t>(event), THREAD_UNINT);
}

void launchActiveBlock(Bus &b)
{
    tegra_spi_request *const req = b.active;
    const bool packed = tegra_spi_packed(req->len);
    const uint32_t cmd = (b.idle & ~(CMD1_CS_SS_VAL | CMD1_CS_SEL_MASK)) |
                         (static_cast<uint32_t>(req->cs) << CMD1_CS_SEL_SHIFT) | CMD1_TX_EN | CMD1_RX_EN |
                         (packed ? CMD1_PACKED : 0u);
    const uint64_t timeoutUs = 2000 + static_cast<uint64_t>(req->len) * 8 * 1000000 / b.hz;
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(timeoutUs), kMicrosecondScale, &deadline);

    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(b.qLock);
    switch_bus_arm_wire_locked(b, deadline);
    b.activePacked = packed;
    __atomic_store_n(&b.state, kActive, __ATOMIC_RELEASE);
    switch_mmio_write32(b.regs, COMMAND1, cmd);
    const auto *const tx = static_cast<const uint8_t *>(req->tx);
    for (size_t i = 0; i < tegra_spi_words(req->len, packed); ++i)
        switch_mmio_write32(b.regs, TX_FIFO, tegra_spi_tx_word(tx, req->len, packed, i));
    switch_mmio_write32(b.regs, DMA_BLK, static_cast<uint32_t>(req->len) - 1);
    switch_mmio_write32_publish(b.regs, COMMAND1, cmd | CMD1_PIO);
    (void)thread_call_enter_delayed(b.timeoutCall, deadline);
    IOSimpleLockUnlockEnableInterrupt(b.qLock, s);
}

bool startActiveBlock(Bus &b)
{
    if (!ensureCleanFifos(b))
        return false;
    launchActiveBlock(b);
    return true;
}

int take(Bus &b, uint8_t *rx, size_t len, bool packed)
{
    const uint32_t fifo = __atomic_load_n(&b.fifo, __ATOMIC_RELAXED);
    size_t done = 0;
    bool overflow = false;
    for (uint32_t words = (fifo >> kRxCountShift) & kRxCountMask; words; --words) {
        const uint32_t word = switch_mmio_read32(b.regs, RX_FIFO);
        if (done == len) {
            overflow = true;
            continue;
        }
        done = tegra_spi_rx_word(word, rx, done, len, packed);
    }
    __atomic_store_n(&b.state, kIdle, __ATOMIC_RELAXED);
    return (fifo & FIFO_ERRORS) || overflow || done != len ? TEGRA_SPI_EIO : TEGRA_SPI_OK;
}

void finishWireLocked(Bus &b, IOInterruptState s)
{
    tegra_spi_request *const doneReq = b.active;
    const int res = take(b, static_cast<uint8_t *>(doneReq->rx), doneReq->len, b.activePacked);
    if (res != TEGRA_SPI_OK) {
        b.pendingResult = res;
        b.phase = kSwitchBusFinishing;
        b.pumpOwnsFinish = true;
        unlockBus(b, s);
        (void)thread_call_enter(b.pumpCall);
        return;
    }
    bool wakePump = false;
#if SWITCH_STATS_IO
    if (noteBlockLocked(b, doneReq->len, res))
        wakePump = true;
#endif
    const bool wakeComplete = switch_bus_complete_locked(b, doneReq, TEGRA_SPI_OK);

    bool startInline = false;
    if (!b.suspended && b.head != nullptr) {
        switch_bus_pop_next_locked(b);
        if (fifoIsClean(b)) {
            b.pumpOwnsStart = false;
            startInline = true;
        } else {
            b.pumpOwnsStart = true;
            wakePump = true;
        }
    } else {
        switch_bus_set_idle_locked(b);
    }
    unlockBus(b, s);

    if (wakeComplete)
        (void)thread_call_enter(b.completeCall);
    if (startInline)
        launchActiveBlock(b);
    if (wakePump)
        (void)thread_call_enter(b.pumpCall);
}

// Primary interrupt context, the bus's SPI (level): RDY ends the block. Status bits are cleared with a posted APB
// readback before publishing kDone or returning to GICC_EOIR so the deasserted level reaches the GIC before EOI.
void spiInterrupt(OSObject *, void *refCon, IOService *, int)
{
    auto &b = *static_cast<Bus *>(refCon);
    const IOInterruptState s = lockBus(b);
    const uint32_t trans = switch_mmio_read32(b.regs, TRANS_STATUS);
    const uint32_t fifo = switch_mmio_read32(b.regs, FIFO_STATUS);
    switch_mmio_write32(b.regs, TRANS_STATUS, trans);  // write 1 to clear: RDY off, the line low
    if (fifo & FIFO_ERRORS)
        switch_mmio_write32(b.regs, FIFO_STATUS, FIFO_ERR | (fifo & FIFO_ERRORS));
    (void)switch_mmio_read32(b.regs, TRANS_STATUS);
    if (!(trans & TRANS_RDY) || b.phase != kSwitchBusWire || __atomic_load_n(&b.state, __ATOMIC_RELAXED) != kActive) {
        unlockBus(b, s);
        return;
    }
    __atomic_store_n(&b.fifo, fifo, __ATOMIC_RELAXED);
    __atomic_store_n(&b.state, kDone, __ATOMIC_RELEASE);
    (void)thread_call_cancel(b.timeoutCall);
    switch_mmio_write32(b.regs, COMMAND1, b.idle);  // chip select high
    finishWireLocked(b, s);
}

// After a failed block the controller is reset and reprogrammed (as tegra_spi_transfer_one_message on a timeout).
// The interrupt is off meanwhile, so the handler never reads an unclocked controller.
void recover(Bus &b, const BusInfo &info)
{
    b.irqNub->disableInterrupt(0);
    clockEnable(info);
    (void)configure(b, info);
    b.irqNub->enableInterrupt(0);
}

void finishFailedActive(unsigned bus, Bus &b, bool kickPump)
{
    const int res = b.pendingResult;
    tegra_spi_request *const req = b.active;
    recover(b, kBus[bus - 1]);

    bool wakePump = false;
    const IOInterruptState s = lockBus(b);
#if SWITCH_STATS_IO
    if (noteBlockLocked(b, req->len, res))
        wakePump = true;
#endif
    const bool wakeComplete = switch_bus_complete_locked(b, req, res);
    if (!b.suspended && b.head != nullptr) {
        switch_bus_pop_next_locked(b);
        b.pumpOwnsStart = true;
        if (kickPump)
            wakePump = true;
    } else {
        switch_bus_set_idle_locked(b);
    }
    unlockBus(b, s);

    if (wakeComplete)
        (void)thread_call_enter(b.completeCall);
    if (wakePump)
        (void)thread_call_enter(b.pumpCall);
}

void pumpBus(Bus &b)
{
    const unsigned bus = b.busNumber;
    for (;;) {
        bool doFinishFail = false;
        bool doStart = false;
#if SWITCH_STATS_IO
        bool doLogStats = false;
        BusStats emit = {};
        uint64_t emitMs = 0;
#endif
        const IOInterruptState s = lockBus(b);
#if SWITCH_STATS_IO
        if (b.statsReady) {
            emit = b.pendingEmit;
            emitMs = b.pendingEmitMs;
            b.statsReady = false;
            doLogStats = true;
        }
#endif
        if (b.phase == kSwitchBusFinishing && b.pumpOwnsFinish) {
            b.pumpOwnsFinish = false;
            doFinishFail = true;
        } else if (b.phase == kSwitchBusStarting && b.pumpOwnsStart) {
            b.pumpOwnsStart = false;
            doStart = true;
        } else if (b.phase == kSwitchBusIdle && !b.suspended && b.head != nullptr) {
            switch_bus_pop_next_locked(b);
            doStart = true;
        }
        unlockBus(b, s);

#if SWITCH_STATS_IO
        if (doLogStats)
            logBusStats(bus, emit, emitMs);
#endif
        if (doFinishFail) {
            finishFailedActive(bus, b, false);
            continue;
        }
        if (doStart) {
            if (!startActiveBlock(b)) {
                const IOInterruptState s2 = lockBus(b);
                b.pendingResult = TEGRA_SPI_ETIMEDOUT;
                b.phase = kSwitchBusFinishing;
                b.pumpOwnsFinish = true;
                unlockBus(b, s2);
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

void handleTimeout(Bus &b)
{
    const unsigned bus = b.busNumber;
    const IOInterruptState s = lockBus(b);
    if (b.phase != kSwitchBusWire) {
        unlockBus(b, s);
        return;
    }
    const uint64_t due = b.timeoutGrace ? b.graceDeadline : b.wireDeadline;
    if (mach_absolute_time() < due) {
        enterDelayedCall(b.timeoutCall, due);
        unlockBus(b, s);
        return;
    }
    const bool grace = b.timeoutGrace;
    const uint32_t myGen = b.wireGen;
    const uint32_t trans = switch_mmio_read32(b.regs, TRANS_STATUS);
    const uint32_t mask = switch_mmio_read32(b.regs, INTR_MASK);
    const uint32_t fifo =
        ((trans & TRANS_RDY) && !(mask & INTR_ALL) && grace) ? switch_mmio_read32(b.regs, FIFO_STATUS) : 0u;
    unlockBus(b, s);

    if ((trans & TRANS_RDY) && !(mask & INTR_ALL)) {
        if (!switch_bus_timeout_grace_or_lost(b, myGen, grace, kGraceMs, lockBus, unlockBus, enterDelayedCall))
            return;
        char gic[192];
        switch_interrupt_describe(intid(bus), gic, sizeof(gic));
        panic("TegraSPI: SPI%u interrupt lost (INTID %u): TRANS_STATUS %#x FIFO_STATUS %#x INTR_MASK %#x, %s", bus,
              intid(bus), trans, fifo, mask, gic);
    }

    const IOInterruptState s3 = lockBus(b);
    if (b.phase != kSwitchBusWire || b.wireGen != myGen) {
        unlockBus(b, s3);
        return;
    }
    __atomic_store_n(&b.state, kIdle, __ATOMIC_RELAXED);
    b.phase = kSwitchBusFinishing;
    b.pumpOwnsFinish = false;
    b.pendingResult = TEGRA_SPI_ETIMEDOUT;
    unlockBus(b, s3);

    b.irqNub->disableInterrupt(0);
    switch_mmio_write32(b.regs, COMMAND1, b.idle);  // chip select high
    b.irqNub->enableInterrupt(0);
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

int submitRequest(unsigned bus, tegra_spi_request *req, bool syncThread)
{
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.initialized, __ATOMIC_ACQUIRE) || !__atomic_load_n(&b.ready, __ATOMIC_ACQUIRE))
        return TEGRA_SPI_ENOTREADY;
    req->next = nullptr;
    req->status = TEGRA_SPI_OK;
    req->internal_done = 0;

    bool startInline = false;
    bool startFast = false;
    bool wakePump = false;
    const IOInterruptState s = lockBus(b);
    if (!__atomic_load_n(&b.ready, __ATOMIC_RELAXED) || b.suspended) {
        unlockBus(b, s);
        return TEGRA_SPI_ENOTREADY;
    }
    switch_bus_fifo_push(b.head, b.tail, req);
    if (b.phase == kSwitchBusIdle) {
        switch_bus_pop_next_locked(b);
        if (syncThread) {
            b.pumpOwnsStart = false;
            startInline = true;
        } else if (fifoIsClean(b)) {
            b.pumpOwnsStart = false;
            startFast = true;
        } else {
            b.pumpOwnsStart = true;
            wakePump = true;
        }
    }
    unlockBus(b, s);

    if (startFast) {
        launchActiveBlock(b);
    } else if (startInline) {
        if (!startActiveBlock(b)) {
            const IOInterruptState s2 = lockBus(b);
            b.pendingResult = TEGRA_SPI_ETIMEDOUT;
            b.phase = kSwitchBusFinishing;
            b.pumpOwnsFinish = true;
            unlockBus(b, s2);
            (void)thread_call_enter(b.pumpCall);
        }
    } else if (wakePump) {
        (void)thread_call_enter(b.pumpCall);
    }
    return TEGRA_SPI_OK;
}

int waitSyncRequest(Bus &b, tegra_spi_request &req)
{
    return switch_bus_wait_sync(b, req, lockBus, unlockBus, assertWaitEvent);
}

void waitBusIdle(Bus &b)
{
    switch_bus_wait_idle(b, lockBus, unlockBus, cancelCall, assertWaitEvent);
}

IOLock *setupLock()
{
    return switch_lazy_lock(gSetupLock);
}

bool mapRegisters()
{
    if (!gCar)
        gCar = switch_mmio_map(kCarPA, kCarSize);
    if (!gPinmux)
        gPinmux = switch_mmio_map(kPinmuxPA, kPinmuxSize);
    if (!__atomic_load_n(&gSpi, __ATOMIC_ACQUIRE) && gCar && gPinmux)
        __atomic_store_n(&gSpi, switch_mmio_map(kSpiPA, kSpiSize), __ATOMIC_RELEASE);
    return __atomic_load_n(&gSpi, __ATOMIC_RELAXED) != nullptr;
}

bool allocBusResources(Bus &b)
{
    if (!b.qLock)
        b.qLock = IOSimpleLockAlloc();
    if (!b.powerLock)
        b.powerLock = IOLockAlloc();
    if (!b.pumpCall) {
        b.pumpCall = thread_call_allocate_with_options(&pumpCallEntry, &b, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                       THREAD_CALL_OPTIONS_ONCE);
    }
    if (!b.timeoutCall) {
        b.timeoutCall = thread_call_allocate_with_options(&timeoutCallEntry, &b, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                          THREAD_CALL_OPTIONS_ONCE);
    }
    if (!b.completeCall) {
        b.completeCall = thread_call_allocate_with_options(&completeCallEntry, &b, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                           THREAD_CALL_OPTIONS_ONCE);
    }
    return b.qLock && b.powerLock && b.pumpCall && b.timeoutCall && b.completeCall;
}

int bringUp(unsigned bus, Bus &b)
{
    const BusInfo &info = kBus[bus - 1];
    b.regs = __atomic_load_n(&gSpi, __ATOMIC_RELAXED) + info.regs;
    b.hz = kPllP * 2 / (info.divider + 2u);
    clockEnable(info);
    pinmux(info);
    const int result = configure(b, info);
    if (result != TEGRA_SPI_OK)
        return result;
    switch_mmio_write32(b.regs, INTR_MASK,
                        switch_mmio_read32(b.regs, INTR_MASK) | INTR_ALL);  // quiet until the interrupt is in place
    IOService *const nub = switch_interrupt_nub(intid(bus), false);
    if (!nub || nub->registerInterrupt(0, nullptr, &spiInterrupt, &b) != kIOReturnSuccess)
        panic("TegraSPI: cannot attach the SPI%u interrupt (INTID %u)", bus, intid(bus));
    __atomic_store_n(&b.irqNub, nub, __ATOMIC_RELEASE);
    b.irqNub->enableInterrupt(0);
    switch_mmio_write32(b.regs, INTR_MASK, switch_mmio_read32(b.regs, INTR_MASK) & ~INTR_ALL);
    return TEGRA_SPI_OK;
}
}  // namespace

extern "C" int tegra_spi_init(unsigned bus)
{
    if (bus < 1 || bus > kBuses || !kBus[bus - 1].regs)
        return TEGRA_SPI_EINVAL;
    Bus &b = gBus[bus - 1];
    if (__atomic_load_n(&b.initialized, __ATOMIC_ACQUIRE))
        return TEGRA_SPI_OK;
    IOLock *const setup = setupLock();
    if (!setup)
        return TEGRA_SPI_ENOMEM;
    IOLockLock(setup);
    int result = TEGRA_SPI_OK;
    if (!mapRegisters()) {
        result = TEGRA_SPI_ENOMEM;
    } else if (!__atomic_load_n(&b.initialized, __ATOMIC_RELAXED)) {
        if (!allocBusResources(b)) {
            result = TEGRA_SPI_ENOMEM;
        } else {
            b.busNumber = bus;
            IOLockLock(b.powerLock);
            result = bringUp(bus, b);  // claims the bus's interrupt (sleeps until the GIC is up)
            if (result == TEGRA_SPI_OK) {
                b.clocked = true;
                __atomic_store_n(&b.ready, true, __ATOMIC_RELEASE);
                __atomic_store_n(&b.initialized, true, __ATOMIC_RELEASE);
            }
            IOLockUnlock(b.powerLock);
        }
    }
    IOLockUnlock(setup);
    if (result != TEGRA_SPI_OK)
        IOLog("TegraSPI: SPI%u init failed (%d)\n", bus, result);
    return result;
}

extern "C" int tegra_spi_submit_async(unsigned bus, struct tegra_spi_request *req)
{
    if (bus < 1 || bus > kBuses || !kBus[bus - 1].regs || !req || !req->complete || req->cs > 3 || !req->len ||
        req->len > TEGRA_SPI_MAX_TRANSFER) {
        return TEGRA_SPI_EINVAL;
    }
    req->internal_flags = 0;
    return submitRequest(bus, req, false);
}

extern "C" int tegra_spi_transfer(unsigned bus, unsigned cs, const void *tx, void *rx, size_t len)
{
    if (bus < 1 || bus > kBuses || !kBus[bus - 1].regs || cs > 3 || !len || len > TEGRA_SPI_MAX_TRANSFER)
        return TEGRA_SPI_EINVAL;
    tegra_spi_request req = {};
    req.cs = cs;
    req.tx = tx;
    req.rx = rx;
    req.len = len;
    req.internal_flags = kReqSync;
    const int queued = submitRequest(bus, &req, true);
    if (queued != TEGRA_SPI_OK)
        return queued;
    return waitSyncRequest(gBus[bus - 1], req);
}

extern "C" void tegra_spi_suspend(unsigned bus)
{
    if (bus < 1 || bus > kBuses || !kBus[bus - 1].regs)
        return;
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.initialized, __ATOMIC_ACQUIRE))
        return;
    const BusInfo &info = kBus[bus - 1];
    IOLockLock(b.powerLock);
    if (b.clocked) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(b.qLock);
        b.suspended = true;
        __atomic_store_n(&b.ready, false, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(b.qLock, s);
        waitBusIdle(b);
        if (b.timeoutCall)
            (void)thread_call_cancel_wait(b.timeoutCall);
        if (b.pumpCall)
            (void)thread_call_cancel_wait(b.pumpCall);
        if (b.completeCall)
            (void)thread_call_cancel_wait(b.completeCall);
        b.irqNub->disableInterrupt(0);
        switch_mmio_write32(b.regs, INTR_MASK, switch_mmio_read32(b.regs, INTR_MASK) | INTR_ALL);
        (void)switch_mmio_read32(b.regs, TRANS_STATUS);
        switch_mmio_write32(gCar, info.enable + 4, 1u << info.bit);  // clock off
        b.clocked = false;
    }
    IOLockUnlock(b.powerLock);
}

extern "C" void tegra_spi_resume(unsigned bus)
{
    if (bus < 1 || bus > kBuses || !kBus[bus - 1].regs)
        return;
    Bus &b = gBus[bus - 1];
    if (!__atomic_load_n(&b.initialized, __ATOMIC_ACQUIRE))
        return;
    const BusInfo &info = kBus[bus - 1];
    IOLockLock(b.powerLock);
    if (!b.clocked) {
        clockEnable(info);
        pinmux(info);
        const int result = configure(b, info);
        if (result != TEGRA_SPI_OK)
            panic("TegraSPI: SPI%u did not come back after sleep (%d)", bus, result);
        b.irqNub->enableInterrupt(0);
        b.clocked = true;
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(b.qLock);
        b.suspended = false;
        __atomic_store_n(&b.ready, true, __ATOMIC_RELEASE);
        const bool wakePump = (b.head != nullptr && b.phase == kSwitchBusIdle);
        const bool wakeComplete = (b.doneHead != nullptr);
        IOSimpleLockUnlockEnableInterrupt(b.qLock, s);
        if (wakePump)
            (void)thread_call_enter(b.pumpCall);
        if (wakeComplete)
            (void)thread_call_enter(b.completeCall);
    }
    IOLockUnlock(b.powerLock);
}
