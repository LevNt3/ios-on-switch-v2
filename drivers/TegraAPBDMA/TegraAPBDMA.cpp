// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tegra210 APB DMA controller (TegraAPBDMA.h). Register use follows Linux drivers/dma/tegra20-apb-dma.c with the
// tegra148 chip data T210 uses (separate WCOUNT and WORD_TRANSFER registers, per-channel pause): tegra_dma_probe's
// bring-up, tegra_dma_prep_slave_sg / tegra_dma_prep_dma_cyclic's channel programming for a UART (8-bit APB side,
// 32-bit AHB side, APB address fixed, flow control on the UART's request line), tegra_dma_start, tegra_dma_stop and
// tegra_dma_isr's acknowledge. Progress is the WORD_TRANSFER down-counter: bytes moved = length - (count & 0xfffc) - 4
// (get_current_xferred_count); in continuous mode it reloads at the wrap a little before STATUS shows the end of count
// (tegra_dma_sg_bytes_xferred), which tegra_apbdma_moved's callers resolve against their own count.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <string.h>
#include "TegraAPBDMA.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

extern "C" {
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern task_t kernel_task;
}

namespace {
constexpr uint64_t kDmaPA = 0x60020000, kDmaSize = 0x2000;
constexpr uint32_t kChannelBase = 0x1000, kChannelStride = 0x40;

// Controller (tegra20-apb-dma.c TEGRA_APBDMA_*).
enum : uint32_t {
    GENERAL = 0x000,
    CONTROL = 0x010,
    IRQ_MASK = 0x01c,
    IRQ_MASK_SET = 0x020
};

constexpr uint32_t kGeneralEnable = 1u << 31;

// Channel registers and bits.
enum : uint32_t {
    CSR = 0x00,
    STATUS = 0x04,
    CSRE = 0x0c,
    AHB_PTR = 0x10,
    AHB_SEQ = 0x14,
    APB_PTR = 0x18,
    APB_SEQ = 0x1c,
    WCOUNT = 0x20,
    WORD_TRANSFER = 0x24,
};

enum : uint32_t {
    CSR_ENB = 1u << 31,
    CSR_IE_EOC = 1u << 30,
    CSR_DIR = 1u << 28,  // memory (AHB) to device (APB)
    CSR_ONCE = 1u << 27,
    CSR_FLOW = 1u << 21,
    CSR_REQ_SEL_SHIFT = 16,
    STATUS_BUSY = 1u << 31,
    STATUS_ISE_EOC = 1u << 30,
    AHBSEQ_INTR_ENB = 1u << 31,
    AHBSEQ_BUS_WIDTH_32 = 2u << 28,
    AHBSEQ_BURST_1 = 4u << 24,  // one word: one APB read
    AHBSEQ_BURST_4 = 5u << 24,  // four words: the 16-byte TX trigger
    APBSEQ_BUS_WIDTH_8 = 0u << 28,
    APBSEQ_BUS_WIDTH_32 = 2u << 28,  // one 32-bit read of the register per word (a UART's RBR: one byte)
    APBSEQ_WRAP_WORD_1 = 1u << 16,   // the APB address stays on the one register
    COUNT_MASK = 0xfffc,
};

constexpr unsigned kClock = 34;  // TEGRA210_CLK_APBDMA: CAR bank H bit 2, also its reset
constexpr uint32_t kStopTimeoutUs = 500;

inline uint32_t intidOf(unsigned channel)
{
    return 32 + (channel < 16 ? 104 + channel : 128 + channel - 16);
}

inline bool validTransferSize(uint32_t size)
{
    return size >= 4 && size <= TEGRA_APBDMA_MAX_BYTES && (size & 3) == 0;
}

volatile uint8_t *gDma;
IOSimpleLock *gHwLock;  // serializes controller bring-up and suspend/resume; ordered before ch->lock
bool gTried, gUp;
volatile bool gSuspended;
char gWhy[96];

IOLock *openLock()
{
    static IOLock *created = nullptr;
    return switch_lazy_lock(created);
}
}  // namespace

struct tegra_apbdma_channel {
    unsigned number;
    volatile uint8_t *regs;
    IOService *nub;
    IOSimpleLock *lock;
    tegra_apbdma_handler handler;
    void *context;
    uint32_t size;  // of the transfer last started
    bool active;
    bool once;
    volatile uint32_t interrupts;
    volatile uint32_t generation;
};

namespace {
tegra_apbdma_channel gChannels[TEGRA_APBDMA_CHANNELS];
bool gClaimed[TEGRA_APBDMA_CHANNELS];
bool gOpen[TEGRA_APBDMA_CHANNELS];

inline uint32_t rd(const tegra_apbdma_channel *ch, uint32_t reg)
{
    return switch_mmio_read32(ch->regs, reg);
}

inline void wr(const tegra_apbdma_channel *ch, uint32_t reg, uint32_t value)
{
    switch_mmio_write32(ch->regs, reg, value);
}

inline uint32_t grd(uint32_t reg)
{
    return switch_mmio_read32(gDma, reg);
}

inline void gwr(uint32_t reg, uint32_t value)
{
    switch_mmio_write32(gDma, reg, value);
}

// tegra_dma_probe: clock on, reset pulse, enable, no control bits, every channel's interrupt unmasked. Also after SC7,
// which leaves the controller in reset with its clock off (ensureUp). A controller someone else already runs (clocked,
// out of reset, a channel enabled) is left alone.
bool bringUp()
{
    const bool clocked = switch_car_clock_enabled(kClock) && !switch_car_reset_asserted(kClock);
    if (clocked) {
        for (unsigned c = 0; c < 32; ++c) {
            if (grd(kChannelBase + c * kChannelStride + CSR) & CSR_ENB) {
                snprintf(gWhy, sizeof(gWhy), "channel %u already enabled by someone else", c);
                return false;
            }
        }
    }
    switch_car_clock_enable(kClock);
    switch_car_reset_assert(kClock);
    (void)switch_car_reset_asserted(kClock);
    IODelay(2);
    switch_car_reset_deassert(kClock);
    (void)switch_car_reset_asserted(kClock);
    gwr(GENERAL, kGeneralEnable);
    gwr(CONTROL, 0);
    gwr(IRQ_MASK_SET, 0xffffffffu);
    const uint32_t general = grd(GENERAL);
    const uint32_t mask = grd(IRQ_MASK);
    if (!(general & kGeneralEnable) || mask != 0xffffffffu) {
        snprintf(gWhy, sizeof(gWhy), "controller did not take its set-up (GENERAL %#x IRQ_MASK %#x)", general, mask);
        return false;
    }
    return true;
}

inline bool hwClocked()
{
    return gDma != nullptr && !__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) && switch_car_clock_enabled(kClock) &&
           !switch_car_reset_asserted(kClock);
}

void ensureUp()
{
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) || !gDma)
        return;
    const IOInterruptState s = gHwLock ? IOSimpleLockLockDisableInterrupt(gHwLock) : 0;
    if (!__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) &&
        (!switch_car_clock_enabled(kClock) || switch_car_reset_asserted(kClock) || !(grd(GENERAL) & kGeneralEnable))) {
        switch_car_clock_enable(kClock);
        switch_car_reset_assert(kClock);
        (void)switch_car_reset_asserted(kClock);
        IODelay(2);
        switch_car_reset_deassert(kClock);
        (void)switch_car_reset_asserted(kClock);
        gwr(GENERAL, kGeneralEnable);
        gwr(CONTROL, 0);
        gwr(IRQ_MASK_SET, 0xffffffffu);
    }
    if (gHwLock)
        IOSimpleLockUnlockEnableInterrupt(gHwLock, s);
}

void stopChannelHwLocked(tegra_apbdma_channel *ch)
{
    const uint32_t csr = rd(ch, CSR) & ~CSR_IE_EOC;
    wr(ch, CSR, csr);
    wr(ch, CSR, csr & ~CSR_ENB);
    (void)switch_mmio_wait32(ch->regs, STATUS, STATUS_BUSY, 0, kStopTimeoutUs);
    const uint32_t status = rd(ch, STATUS);
    if (status & STATUS_ISE_EOC) {
        wr(ch, STATUS, status);
        (void)rd(ch, STATUS);
    }
    __atomic_fetch_add(&ch->generation, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ch->active, false, __ATOMIC_RELEASE);
}

void stopLocked(tegra_apbdma_channel *ch)
{
    if (!hwClocked()) {
        __atomic_fetch_add(&ch->generation, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ch->active, false, __ATOMIC_RELEASE);
        return;
    }
    stopChannelHwLocked(ch);
}

// Device to memory, one 32-bit APB read per request, each stored as one word (tegra_apbdma_start_rx_words).
bool startRxWords(tegra_apbdma_channel *ch, uint32_t apb, unsigned req, uint32_t pa, uint32_t bytes, uint32_t once)
{
    if (!ch || !validTransferSize(bytes))
        return false;
    ensureUp();
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    if (!hwClocked()) {
        IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
        return false;
    }
    if (__atomic_load_n(&ch->active, __ATOMIC_ACQUIRE))
        stopChannelHwLocked(ch);
    ch->size = bytes;
    ch->once = (once != 0u);
    __atomic_fetch_add(&ch->generation, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ch->active, true, __ATOMIC_RELEASE);
    wr(ch, APB_PTR, apb);
    wr(ch, APB_SEQ, APBSEQ_BUS_WIDTH_32 | APBSEQ_WRAP_WORD_1);
    wr(ch, AHB_PTR, pa);
    wr(ch, AHB_SEQ, AHBSEQ_INTR_ENB | AHBSEQ_BUS_WIDTH_32 | AHBSEQ_BURST_1);
    wr(ch, WCOUNT, (bytes - 4) & COUNT_MASK);
    const uint32_t csr = CSR_IE_EOC | once | CSR_FLOW | (req & 0x1f) << CSR_REQ_SEL_SHIFT;  // device to memory
    wr(ch, CSR, csr);
    switch_mmio_write32_publish(ch->regs, CSR, csr | CSR_ENB);
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    return true;
}

bool startOnce(tegra_apbdma_channel *ch, uint32_t apb, unsigned req, uint32_t pa, uint32_t size)
{
    if (!ch || !validTransferSize(size))
        return false;
    ensureUp();
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    if (!hwClocked()) {
        IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
        return false;
    }
    if (__atomic_load_n(&ch->active, __ATOMIC_ACQUIRE))
        stopChannelHwLocked(ch);
    ch->size = size;
    ch->once = true;
    __atomic_fetch_add(&ch->generation, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ch->active, true, __ATOMIC_RELEASE);
    wr(ch, APB_PTR, apb);
    wr(ch, APB_SEQ, APBSEQ_BUS_WIDTH_8 | APBSEQ_WRAP_WORD_1);
    wr(ch, AHB_PTR, pa);
    wr(ch, AHB_SEQ, AHBSEQ_INTR_ENB | AHBSEQ_BUS_WIDTH_32 | AHBSEQ_BURST_4);
    wr(ch, WCOUNT, (size - 4) & COUNT_MASK);
    const uint32_t csr = CSR_IE_EOC | CSR_DIR | CSR_ONCE | CSR_FLOW | (req & 0x1f) << CSR_REQ_SEL_SHIFT;
    wr(ch, CSR, csr);
    switch_mmio_write32_publish(ch->regs, CSR, csr | CSR_ENB);
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    return true;
}

// Primary interrupt context: acknowledge end-of-count, read back STATUS so the level line drops before GICC_EOIR,
// then call the owner.
// NOLINTNEXTLINE(misc-const-correctness): IOInterruptAction's signature
void dmaInterrupt(OSObject *, void *refCon, IOService *, int)
{
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) || !gDma)
        return;
    auto *ch = static_cast<tegra_apbdma_channel *>(refCon);
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)) {
        IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
        return;
    }
    const uint32_t status = rd(ch, STATUS);
    if (!(status & STATUS_ISE_EOC)) {
        IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
        return;
    }
    wr(ch, STATUS, status);
    (void)rd(ch, STATUS);
    if (ch->once)
        __atomic_store_n(&ch->active, false, __ATOMIC_RELEASE);
    __atomic_fetch_add(&ch->interrupts, 1u, __ATOMIC_RELEASE);
    const tegra_apbdma_handler handler = ch->handler;
    void *context = ch->context;
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    if (handler)
        handler(context);
}

const char *probeChannelLocked(unsigned channel, tegra_apbdma_channel *ch)
{
    if (!gUp)
        return gWhy;
    if (gClaimed[channel])
        return "channel already open";
    if (!ch->lock) {
        ch->lock = IOSimpleLockAlloc();
        if (!ch->lock)
            return "no memory for the channel lock";
    }
    ch->number = channel;
    ch->regs = gDma + kChannelBase + static_cast<size_t>(channel) * kChannelStride;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    stopLocked(ch);
    wr(ch, AHB_PTR, 0x8badf00c);
    const uint32_t back = rd(ch, AHB_PTR);
    wr(ch, AHB_PTR, 0);
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    if (back != 0x8badf00c) {
        snprintf(gWhy, sizeof(gWhy), "channel %u AHB_PTR read back %#x", channel, back);
        return gWhy;
    }
    return nullptr;
}
}  // namespace

extern "C" void tegra_apbdma_suspend(void)
{
    if (!__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || !gDma || !gHwLock)
        return;
    for (unsigned c = 0; c < TEGRA_APBDMA_CHANNELS; ++c) {
        if (__atomic_load_n(&gOpen[c], __ATOMIC_ACQUIRE) && gChannels[c].nub)
            gChannels[c].nub->disableInterrupt(0);
    }
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(gHwLock);
    __atomic_store_n(&gSuspended, true, __ATOMIC_RELEASE);
    const bool clocked = switch_car_clock_enabled(kClock) && !switch_car_reset_asserted(kClock);
    for (unsigned c = 0; c < TEGRA_APBDMA_CHANNELS; ++c) {
        if (!__atomic_load_n(&gOpen[c], __ATOMIC_ACQUIRE))
            continue;
        tegra_apbdma_channel *ch = &gChannels[c];
        IOSimpleLockLock(ch->lock);
        if (clocked) {
            stopChannelHwLocked(ch);
        } else {
            __atomic_fetch_add(&ch->generation, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&ch->active, false, __ATOMIC_RELEASE);
        }
        IOSimpleLockUnlock(ch->lock);
    }
    switch_car_reset_assert(kClock);
    (void)switch_car_reset_asserted(kClock);
    switch_car_clock_disable(kClock);
    IOSimpleLockUnlockEnableInterrupt(gHwLock, s);
}

extern "C" void tegra_apbdma_resume(void)
{
    if (!__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || !gDma || !gHwLock)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(gHwLock);
    const bool ok = bringUp();
    for (unsigned c = 0; c < TEGRA_APBDMA_CHANNELS; ++c) {
        if (!__atomic_load_n(&gOpen[c], __ATOMIC_ACQUIRE))
            continue;
        IOSimpleLockLock(gChannels[c].lock);
        __atomic_store_n(&gChannels[c].active, false, __ATOMIC_RELEASE);
        IOSimpleLockUnlock(gChannels[c].lock);
    }
    __atomic_store_n(&gSuspended, false, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(gHwLock, s);
    if (!ok)
        IOLog("TegraAPBDMA: resume bring-up failed (%s)\n", gWhy);
    for (unsigned c = 0; c < TEGRA_APBDMA_CHANNELS; ++c) {
        if (__atomic_load_n(&gOpen[c], __ATOMIC_ACQUIRE) && gChannels[c].nub)
            gChannels[c].nub->enableInterrupt(0);
    }
}

bool tegra_apbdma_alloc(uint32_t size, tegra_apbdma_buffer *out)
{
    switch_dma_buffer buffer;
    if (!switch_dma_alloc(&buffer, size))
        return false;
    out->va = buffer.va;
    out->pa = static_cast<uint32_t>(buffer.pa);
    out->size = size;
    out->memory = buffer.memory;
    return true;
}

void tegra_apbdma_free(tegra_apbdma_buffer *buf)
{
    if (!buf)
        return;
    switch_dma_buffer buffer = {
        static_cast<IOBufferMemoryDescriptor *>(buf->memory),
        buf->va,
        buf->pa,
        buf->size,
    };
    switch_dma_free(&buffer);
    *buf = {};
}

tegra_apbdma_channel *tegra_apbdma_open(unsigned channel, IOWorkLoop *, tegra_apbdma_handler handler, void *context,
                                        char *why, size_t whySize)
{
    if (channel >= TEGRA_APBDMA_CHANNELS) {
        snprintf(why, whySize, "channel %u invalid", channel);
        return nullptr;
    }
    IOLock *lock = openLock();
    if (!lock) {
        snprintf(why, whySize, "no memory for the lock");
        return nullptr;
    }
    IOLockLock(lock);
    if (!gTried) {
        gTried = true;
        gHwLock = IOSimpleLockAlloc();
        gDma = switch_mmio_map(kDmaPA, kDmaSize);
        if (!gDma || !gHwLock) {
            snprintf(gWhy, sizeof(gWhy), "cannot map the controller or CAR");
        } else {
            __atomic_store_n(&gUp, bringUp(), __ATOMIC_RELEASE);
        }
    }
    tegra_apbdma_channel *ch = &gChannels[channel];
    const char *fail = probeChannelLocked(channel, ch);
    if (!fail) {
        ch->handler = handler;
        ch->context = context;
        gClaimed[channel] = true;
    }
    IOLockUnlock(lock);
    if (fail) {
        snprintf(why, whySize, "%s", fail);
        return nullptr;
    }
    IOService *nub = switch_interrupt_nub(intidOf(channel), false);
    // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): ArmGIC owns its interrupt nubs
    if (!nub || nub->registerInterrupt(0, nullptr, &dmaInterrupt, ch) != kIOReturnSuccess ||
        nub->enableInterrupt(0) != kIOReturnSuccess) {
        char gic[160];
        switch_interrupt_describe(intidOf(channel), gic, sizeof(gic));
        panic("TegraAPBDMA: cannot attach channel %u's interrupt (INTID %u): %s", channel, intidOf(channel), gic);
    }
    ch->nub = nub;
    __atomic_store_n(&gOpen[channel], true, __ATOMIC_RELEASE);
    return ch;
}

void tegra_apbdma_start_once(tegra_apbdma_channel *ch, uint32_t apb, unsigned req, uint32_t pa, uint32_t size)
{
    (void)startOnce(ch, apb, req, pa, size);
}

bool tegra_apbdma_start_rx_words(tegra_apbdma_channel *ch, uint32_t apb, unsigned req, uint32_t pa, uint32_t words)
{
    if (words == 0 || words > TEGRA_APBDMA_MAX_BYTES / 4)
        return false;
    return startRxWords(ch, apb, req, pa, words * 4, CSR_ONCE);
}

void tegra_apbdma_start_rx_words_ring(tegra_apbdma_channel *ch, uint32_t apb, unsigned req, uint32_t pa, uint32_t size)
{
    (void)startRxWords(ch, apb, req, pa, size, 0);  // continuous: no ONCE
}

uint32_t tegra_apbdma_moved(const tegra_apbdma_channel *ch, bool *endPending)
{
    if (!ch || !hwClocked()) {
        if (endPending)
            *endPending = false;
        return 0;
    }
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)) {
        IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
        if (endPending)
            *endPending = false;
        return 0;
    }
    const uint32_t count = rd(ch, WORD_TRANSFER) & COUNT_MASK;
    if (endPending)
        *endPending = ((rd(ch, STATUS) & STATUS_ISE_EOC) != 0u);
    const uint32_t size = ch->size;
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    const uint32_t left = count + 4;
    return left >= size ? 0 : size - left;
}

void tegra_apbdma_stop(const tegra_apbdma_channel *ch)
{
    if (!ch)
        return;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): header keeps const for callers
    auto *mutableCh = const_cast<tegra_apbdma_channel *>(ch);
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(mutableCh->lock);
    stopLocked(mutableCh);
    IOSimpleLockUnlockEnableInterrupt(mutableCh->lock, s);
}

bool tegra_apbdma_running(const tegra_apbdma_channel *ch)
{
    if (!ch || !hwClocked())
        return false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(ch->lock);
    const bool running = !__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) && (rd(ch, CSR) & CSR_ENB) != 0u;
    IOSimpleLockUnlockEnableInterrupt(ch->lock, s);
    return running;
}

uint32_t tegra_apbdma_interrupts(const tegra_apbdma_channel *ch)
{
    return ch ? __atomic_load_n(&ch->interrupts, __ATOMIC_ACQUIRE) : 0;
}

uint32_t tegra_apbdma_generation(const tegra_apbdma_channel *ch)
{
    return ch ? __atomic_load_n(&ch->generation, __ATOMIC_ACQUIRE) : 0;
}

void tegra_apbdma_describe(const tegra_apbdma_channel *ch, char *buffer, size_t size)
{
    char gic[160];
    switch_interrupt_describe(intidOf(ch->number), gic, sizeof(gic));
    const uint32_t irqs = tegra_apbdma_interrupts(ch);
    if (!hwClocked()) {
        snprintf(buffer, size, "APB DMA ch%u suspended/unclocked, irqs %u, %s", ch->number, irqs, gic);
        return;
    }
    snprintf(buffer, size, "APB DMA ch%u csr %#x status %#x count %#x ahb %#x/%#x apb %#x irqs %u, %s", ch->number,
             rd(ch, CSR), rd(ch, STATUS), rd(ch, WORD_TRANSFER), rd(ch, AHB_PTR), rd(ch, AHB_SEQ), rd(ch, APB_PTR),
             irqs, gic);
}
