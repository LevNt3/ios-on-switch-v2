// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchFalcon.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "../SwitchMMIO/SwitchMMIOKernel.h"

namespace {
constexpr uint32_t kDmactlScrubbing = (1u << 1) | (1u << 2);  // IMEM, DMEM
constexpr uint32_t kDmatrfFull = 1u << 0, kDmatrfIdle = 1u << 1, kDmatrfImem = 1u << 4, kDmatrfSize256 = 6u << 8;
constexpr uint32_t kChunk = 256;
constexpr uint32_t kIrqmsetBoot = (1u << 1) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (0xffu << 8);
constexpr uint32_t kIrqdestBoot = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (0xffu << 8);
constexpr uint32_t kItfenCtx = 1u << 0, kItfenMethods = 1u << 1;
constexpr uint32_t kCpuctlStart = 1u << 1;
constexpr uint32_t kScrubUs = 10000, kDmaUs = 100000;
constexpr uint32_t kFastSpinUs = 50, kSleepStartUs = 25, kSleepMaxUs = 500;

bool waitReg(const volatile uint8_t *engine, uint32_t offset, uint32_t mask, uint32_t value, uint32_t timeoutUs)
{
    if ((switch_mmio_read32(engine, offset) & mask) == value)
        return true;
    const uint32_t fastUs = timeoutUs < kFastSpinUs ? timeoutUs : kFastSpinUs;
    uint64_t fastDeadline = 0;
    clock_interval_to_deadline(fastUs, NSEC_PER_USEC, &fastDeadline);
    for (;;) {
        if ((switch_mmio_read32(engine, offset) & mask) == value)
            return true;
        if (mach_absolute_time() >= fastDeadline)
            break;
#if defined(__aarch64__) && !defined(SWITCH_MMIO_HOST_MODEL)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
    if ((switch_mmio_read32(engine, offset) & mask) == value)
        return true;
    if (timeoutUs <= kFastSpinUs)
        return false;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutUs - kFastSpinUs, NSEC_PER_USEC, &deadline);
    uint32_t sleepUs = kSleepStartUs;
    while (mach_absolute_time() < deadline) {
        delay_for_interval(sleepUs, NSEC_PER_USEC);
        if ((switch_mmio_read32(engine, offset) & mask) == value)
            return true;
        if (sleepUs < kSleepMaxUs)
            sleepUs = sleepUs * 2 > kSleepMaxUs ? kSleepMaxUs : sleepUs * 2;
    }
    return (switch_mmio_read32(engine, offset) & mask) == value;
}

bool queue(volatile uint8_t *engine, uint32_t from, uint32_t to, bool code)
{
    if (!waitReg(engine, SWITCH_FALCON_DMATRFCMD, kDmatrfFull, 0, kDmaUs))
        return false;
    switch_mmio_write32(engine, SWITCH_FALCON_DMATRFMOFFS, to);
    switch_mmio_write32(engine, SWITCH_FALCON_DMATRFFBOFFS, from);
    switch_mmio_write32(engine, SWITCH_FALCON_DMATRFCMD, kDmatrfSize256 | (code ? kDmatrfImem : 0));
    return true;
}
}  // namespace

switch_falcon_result switch_falcon_load(volatile uint8_t *engine, uint64_t firmware_pa,
                                        const switch_falcon_image *image)
{
    if ((firmware_pa & 0xffu) != 0 || (image->bin_data & 0xffu) != 0)
        return SWITCH_FALCON_DMA;
    if (!waitReg(engine, SWITCH_FALCON_DMACTL, kDmactlScrubbing, 0, kScrubUs))
        return SWITCH_FALCON_SCRUBBING;
    switch_mmio_write32(engine, SWITCH_FALCON_DMACTL, 0);
    switch_mmio_write32(engine, SWITCH_FALCON_DMATRFBASE, static_cast<uint32_t>((firmware_pa + image->bin_data) >> 8));
    bool queued = true;
    for (uint32_t offset = 0; queued && offset < image->data_size; offset += kChunk)
        queued = queue(engine, image->data + offset, offset, false);
    for (uint32_t offset = 0; queued && offset < image->code_size; offset += kChunk)
        queued = queue(engine, image->code + offset, offset, true);
    if (!queued || !waitReg(engine, SWITCH_FALCON_DMATRFCMD, kDmatrfIdle, kDmatrfIdle, kDmaUs))
        return SWITCH_FALCON_DMA;
    return SWITCH_FALCON_OK;
}

const char *switch_falcon_stall(volatile uint8_t *engine, char *text, size_t size)
{
    if (!text || !size)
        return text;
    constexpr uint32_t kIcdReadRegister = 0x8, kRegisterSp = 20, kRegisterPc = 21;
    size_t pos = 0;
    const auto advance = [&](int written) {
        if (written < 0 || static_cast<size_t>(written) >= size - pos)
            pos = size - 1;
        else
            pos += static_cast<size_t>(written);
    };
    const uint32_t cpuctl = switch_mmio_read32(engine, SWITCH_FALCON_CPUCTL);
    advance(snprintf(
        text, size,
        "falcon CPUCTL %#x IDLESTATE %#x IRQSTAT %#x MAILBOX %#x %#x EXCI %#x OS %#x DEBUGINFO %#x "
        "DMATRFCMD %#x EXTERR %#x@%#x",
        cpuctl, switch_mmio_read32(engine, SWITCH_FALCON_IDLESTATE), switch_mmio_read32(engine, SWITCH_FALCON_IRQSTAT),
        switch_mmio_read32(engine, SWITCH_FALCON_MAILBOX0), switch_mmio_read32(engine, SWITCH_FALCON_MAILBOX1),
        switch_mmio_read32(engine, SWITCH_FALCON_EXCI), switch_mmio_read32(engine, SWITCH_FALCON_OS),
        switch_mmio_read32(engine, SWITCH_FALCON_DEBUGINFO), switch_mmio_read32(engine, SWITCH_FALCON_DMATRFCMD),
        switch_mmio_read32(engine, SWITCH_FALCON_EXTERRSTAT), switch_mmio_read32(engine, SWITCH_FALCON_EXTERRADDR)));
    const uint32_t traced = (switch_mmio_read32(engine, SWITCH_FALCON_TRACEIDX) >> 16) & 0xff;
    if (pos + 1 < size)
        advance(snprintf(text + pos, size - pos, " trace(%u)", traced));
    for (uint32_t i = 0; i < traced && i < 6 && pos + 1 < size; i++) {
        switch_mmio_write32(engine, SWITCH_FALCON_TRACEIDX, i);
        advance(snprintf(text + pos, size - pos, " %#x", switch_mmio_read32(engine, SWITCH_FALCON_TRACEPC) & 0xffffff));
    }
    if (pos + 1 < size)
        advance(snprintf(text + pos, size - pos, " PC/SP"));
    for (int i = 0; i < 3 && pos + 1 < size; i++) {
        switch_mmio_write32(engine, SWITCH_FALCON_ICD_CMD, kIcdReadRegister | kRegisterPc << 8);
        const uint32_t pc = switch_mmio_read32(engine, SWITCH_FALCON_ICD_RDATA);
        switch_mmio_write32(engine, SWITCH_FALCON_ICD_CMD, kIcdReadRegister | kRegisterSp << 8);
        advance(snprintf(text + pos, size - pos, " %#x/%#x", pc, switch_mmio_read32(engine, SWITCH_FALCON_ICD_RDATA)));
    }
    return text;
}

void switch_falcon_start(volatile uint8_t *engine)
{
    switch_mmio_write32(engine, SWITCH_FALCON_IRQMSET, kIrqmsetBoot);
    switch_mmio_write32(engine, SWITCH_FALCON_IRQDEST, kIrqdestBoot);
    switch_mmio_write32(engine, SWITCH_FALCON_ITFEN, kItfenMethods | kItfenCtx);
    switch_mmio_write32(engine, SWITCH_FALCON_BOOTVEC, 0);
    switch_mmio_write32(engine, SWITCH_FALCON_CPUCTL, kCpuctlStart);
}

const char *switch_falcon_state(const volatile uint8_t *engine, char *text, size_t size)
{
    snprintf(text, size, "falcon CPUCTL %#x IDLESTATE %#x IRQSTAT %#x MAILBOX0 %#x DEBUGINFO %#x",
             switch_mmio_read32(engine, SWITCH_FALCON_CPUCTL), switch_mmio_read32(engine, SWITCH_FALCON_IDLESTATE),
             switch_mmio_read32(engine, SWITCH_FALCON_IRQSTAT), switch_mmio_read32(engine, SWITCH_FALCON_MAILBOX0),
             switch_mmio_read32(engine, SWITCH_FALCON_DEBUGINFO));
    return text;
}
