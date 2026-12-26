// SPDX-License-Identifier: GPL-2.0-only
// Tegra wrapper: Linux v4.9 sound/pci/hda/hda_tegra.c; rings and streams: Intel HD Audio 1.0a chapters 3 and 4.
#include "SwitchHDA.h"
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchDMAOrder.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../TegraSMMU/TegraSMMU.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>

namespace {
constexpr uint64_t kHdaPA = 0x70030000;
constexpr uint32_t kBar = 0x8000, kRingBytes = SWITCH_AUDIO_RING_FRAMES * 8;
constexpr uint32_t kRirbOffset = 1024, kBdlOffset = 3072;

constexpr unsigned kClockHda = 125, kClockHda2Codec2x = 111, kClockHda2Hdmi = 128, kClockMaud = 202;
constexpr uint32_t CLK_SOURCE_HDA2CODEC_2X = 0x3e4, CLK_SOURCE_HDA = 0x428, CLK_SOURCE_MAUD = 0x6d4;

constexpr uint32_t HDA_FPCI_BAR0 = 0x80, kFpciBar0Start = 0x40;
constexpr uint32_t HDA_IPFS_CONFIG = 0x180, HDA_IPFS_INTR_MASK = 0x188;
constexpr uint32_t kIpfsEnFpci = 1u << 0, kIpfsCl2FastIo = 1u << 2, kIpfsEnSnoop = 1u << 6, kIpfsEnIntr = 1u << 16;
constexpr uint32_t HDA_CFG_CMD = 0x1004, HDA_CFG_BAR0 = 0x1010;
constexpr uint32_t kCfgCmdEnable = 0x107u, kCfgCmdIntDisable = 1u << 10, kCfgBar0Start = 1u << 14;

constexpr uint32_t GCAP = 0x00, GCTL = 0x08, INTCTL = 0x20, INTSTS = 0x24;
constexpr uint32_t CORBLBASE = 0x40, CORBUBASE = 0x44, CORBWP = 0x48, CORBRP = 0x4a;
constexpr uint32_t CORBCTL = 0x4c, CORBSTS = 0x4d, CORBSIZE = 0x4e;
constexpr uint32_t RIRBLBASE = 0x50, RIRBUBASE = 0x54, RIRBWP = 0x58, RINTCNT = 0x5a;
constexpr uint32_t RIRBCTL = 0x5c, RIRBSTS = 0x5d, RIRBSIZE = 0x5e;
constexpr uint32_t SD_BASE = 0x80, SD_STRIDE = 0x20;
constexpr uint32_t SD_LPIB = 0x04, SD_CBL = 0x08, SD_LVI = 0x0c, SD_FMT = 0x12, SD_BDPL = 0x18, SD_BDPU = 0x1c;

constexpr uint32_t kGctlCrst = 1u << 0;
constexpr uint32_t kIntGie = 1u << 31, kIntCie = 1u << 30;
constexpr uint32_t kCorbRpReset = 0x8000u, kRirbWpReset = 0x8000u;
constexpr uint32_t kCorbStsError = 1u << 0, kRirbStsInt = 1u << 0, kRirbStsOverflow = 1u << 2;
constexpr uint32_t kRirbResponseUnsol = 1u << 4;
constexpr uint32_t kCorbCtlEnable = 0x03u, kRirbCtlEnable = 0x07u;
constexpr uint32_t kStreamReset = 1u << 0, kRun = 1u << 1, kStreamInterrupts = 0x1cu, kStreamErrors = 0x18u;
constexpr uint32_t kStreamStripeShift = 16, kStreamTag1 = 1u << 20;
constexpr uint32_t kPeriods = SWITCH_AUDIO_RING_FRAMES / SWITCH_HDA_PERIOD_FRAMES;
static_assert(kPeriods * 16 <= 1024);

uint32_t ringSize(uint32_t capabilities)
{
    if (capabilities & 0x40)
        return 2;
    if (capabilities & 0x20)
        return 1;
    return 0;
}

constexpr bool validDma32(uint64_t pa, uint64_t size)
{
    return pa != 0 && size != 0 && pa <= (1ULL << 32) && size <= (1ULL << 32) - pa;
}

uint64_t physicalDma32(IOBufferMemoryDescriptor *buffer, uint64_t requiredBytes)
{
    if (!buffer)
        return 0;
    IOByteCount length = 0;
    const uint64_t pa = buffer->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (length < requiredBytes || !validDma32(pa, requiredBytes))
        return 0;
    return pa;
}
}  // namespace

uint32_t SwitchHDA::read(uint32_t offset) const
{
    return switch_mmio_read32(registers, offset);
}

void SwitchHDA::write(uint32_t offset, uint32_t value)
{
    switch_mmio_write32(registers, offset, value);
}

uint32_t SwitchHDA::core(uint32_t offset) const
{
    const uint32_t value = read(kBar + (offset & ~3u));
    return value >> (8 * (offset & 3));
}

void SwitchHDA::coreWrite(uint32_t offset, uint32_t value)
{
    write(kBar + offset, value);
}

// Tegra's wrapper accepts DWORD accesses only. Control writes keep adjacent RW1C status bits zero.
void SwitchHDA::field(uint32_t offset, uint32_t mask, uint32_t value)
{
    const uint32_t shift = 8 * (offset & 3), aligned = offset & ~3u;
    uint32_t word = core(aligned);
    if (aligned == CORBCTL || aligned == RIRBCTL)
        word &= ~0xff00u;
    if (aligned == stream)
        word &= 0xffffffu;
    coreWrite(aligned, (word & ~(mask << shift)) | ((value & mask) << shift));
}

bool SwitchHDA::initialize(IOWorkLoop *loop, IOCommandGate *commandGate, IOTimerEventSource *offTimer,
                           SwitchAudioControl *page, uint64_t hz)
{
    workLoop = loop;
    gate = commandGate;
    powerOffTimer = offTimer;
    control = page;
    hostHz = hz;
    control->magic = SWITCH_AUDIO_MAGIC;
    control->version = SWITCH_AUDIO_VERSION;
    control->rates[0] = 48000;
    control->out_channels = 2;
    control->ring_frames = SWITCH_AUDIO_RING_FRAMES;
    control->period_frames = SWITCH_HDA_PERIOD_FRAMES;
    control->lead_frames = 2 * SWITCH_AUDIO_PERIOD_FRAMES;
    control->backend = SwitchAudioBackendTegraHDA;
    setClock(48000);
    return true;
}

void SwitchHDA::setClock(uint32_t rate)
{
    control->rate = rate;
    control->ticks_per_frame_q32 = (hostHz << 32) / rate;
}

// The converter's format verb sleeps on the gate, so it is sent here and in discover() and never from start(): after
// the verb this touches no hardware, and a sink that went away in the meantime is re-programmed by its next discover().
IOReturn SwitchHDA::setRate(uint32_t rate)
{
    if (!gate || !control)
        return kIOReturnNotReady;
    const BusyGuard guard(this);
    if (control->state & SwitchAudioOutputRunning)
        return kIOReturnBusy;
    bool offered = false;
    for (uint32_t i = 0; i < SWITCH_AUDIO_MAX_RATES && control->rates[i]; ++i)
        offered = offered || control->rates[i] == rate;
    if (!offered)
        return kIOReturnUnsupported;
    if (rate == control->rate)
        return kIOReturnSuccess;
    const uint32_t gen = stateGen;
    if (ready) {
        if (!programFormat(switch_hda_stream_format(control->sample_bits, rate)))
            return kIOReturnNotReady;
        if (!ready || !attached || stateGen != gen || (control->state & SwitchAudioOutputRunning))
            return kIOReturnAborted;
    }
    setClock(rate);
    return kIOReturnSuccess;
}

bool SwitchHDA::prepareHardware()
{
    registers = switch_mmio_map(kHdaPA, 0x10000);
    if (!registers || !switch_dma_alloc(&commands, 4096, kSwitchDMABelow4G, kIOMapWriteCombineCache) ||
        !switch_dma_alloc(&tables, 4 * 4096))
        return false;
    const uint64_t outputPA = physicalDma32(output, kRingBytes);
    if (!outputPA || !validDma32(commands.pa, commands.size) || !validDma32(tables.pa, tables.size))
        return false;
    if (!domain.init(tables.va, tables.pa, 4) || !domain.identity(commands.pa, commands.size, true) ||
        !domain.identity(outputPA, kRingBytes, false))
        return false;
    switch_dcache_clean(tables.va, tables.size);
    char why[160];
    if (!(tegra_smmu_read(TEGRA_SMMU_TRANSLATION_ENABLE_1) & (1u << 21)) ||
        tegra_smmu_attach_wide(TEGRA_SMMU_ASID_HDA, domain.ptb(), TEGRA_SMMU_HDA_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_0,
                               1u << 21, why, sizeof(why))) {
        IOLog("SwitchAudio: HDA SMMU attachment failed\n");
        return false;
    }
    mapped = true;
    power(true);
    prepared = true;
    return true;
}

bool SwitchHDA::waitCoreBit(uint32_t offset, uint32_t mask, uint32_t value, uint32_t timeoutUs, uint32_t gen)
{
    constexpr uint32_t kFastSpinUs = 50u;
    constexpr uint32_t kSleepSliceUs = 200u;
    const uint32_t aligned = offset & ~3u;
    const uint32_t shift = 8u * (offset & 3u);
    const uint32_t shiftedMask = mask << shift;
    const uint32_t shiftedVal = (value & mask) << shift;
    const uint32_t fastUs = timeoutUs < kFastSpinUs ? timeoutUs : kFastSpinUs;
    if (switch_mmio_wait32(registers, kBar + aligned, shiftedMask, shiftedVal, fastUs))
        return true;
    if (timeoutUs <= kFastSpinUs)
        return false;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutUs - kFastSpinUs, NSEC_PER_USEC, &deadline);
    while (mach_absolute_time() < deadline) {
        if (!powered || stateGen != gen)
            return false;
        uint64_t next = 0;
        clock_interval_to_deadline(kSleepSliceUs, NSEC_PER_USEC, &next);
        if (next > deadline)
            next = deadline;
        if (gate && (!workLoop || workLoop->inGate()))
            gate->commandSleep(&waitToken, next, THREAD_UNINT);
        else
            delay_for_interval(kSleepSliceUs, NSEC_PER_USEC);
        if (!powered || stateGen != gen)
            return false;
        if ((core(offset) & mask) == (value & mask))
            return true;
    }
    return powered && stateGen == gen && (core(offset) & mask) == (value & mask);
}

bool SwitchHDA::sleepOnGateUs(uint32_t us, uint32_t gen)
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
    while (mach_absolute_time() < deadline) {
        if (!powered || stateGen != gen)
            return false;
        if (gate && (!workLoop || workLoop->inGate()))
            gate->commandSleep(&waitToken, deadline, THREAD_UNINT);
        else
            delay_for_interval(us, NSEC_PER_USEC);
    }
    return powered && stateGen == gen;
}

void SwitchHDA::finishPowerOff()
{
    if (powerOffTimer)
        powerOffTimer->cancelTimeout();
    powerOffPending = false;
    if (!powered)
        return;
    constexpr unsigned clocks[] = {kClockHda, kClockHda2Codec2x, kClockHda2Hdmi};
    switch_car_clock_disable(kClockMaud);
    for (const unsigned id : clocks)
        switch_car_clock_disable(id);
    powered = false;
}

void SwitchHDA::powerOffTimerFired()
{
    if (powerOffPending)
        finishPowerOff();
}

void SwitchHDA::power(bool on)
{
    constexpr unsigned clocks[] = {kClockHda, kClockHda2Codec2x, kClockHda2Hdmi};
    if (!on) {
        if (!powered)
            return;
        if (!powerOffPending)
            coreWrite(GCTL, 0);
        if (switch_mmio_wait32(registers, kBar + GCTL, kGctlCrst, 0, 50)) {
            finishPowerOff();
            return;
        }
        if (workLoop && workLoop->onThread() && powerOffTimer) {
            powerOffPending = true;
            powerOffTimer->setTimeoutMS(1);
            return;
        }
        const uint32_t gen = stateGen;
        (void)waitCoreBit(GCTL, kGctlCrst, 0, 1000, gen);
        if (stateGen == gen)
            finishPowerOff();
        return;
    }
    if (powerOffTimer)
        powerOffTimer->cancelTimeout();
    if (powered && !powerOffPending)
        return;
    powerOffPending = false;
    // SOR1 derives DP's Maud from a 102 MHz MAUD that tracks the 48 MHz HDA2CODEC_2X from the same PLL (TRM 27.6.5).
    // MAUD's divisor is 7.1 like the others: TRM 5.2.277 calls it integer, but L4T's working DP audio sets 102 MHz
    // from PLLP as 6 (clk-tegra-periph.c MUX8), where 3 gives 163.2 MHz and a Maud 1.6x off.
    switch_car_write(CLK_SOURCE_HDA, 6);
    switch_car_write(CLK_SOURCE_HDA2CODEC_2X, 15);
    switch_car_write(CLK_SOURCE_MAUD, 6);
    for (const unsigned id : clocks) {
        switch_car_clock_enable(id);
        switch_car_reset_deassert(id);
    }
    switch_car_clock_enable(kClockMaud);
    write(HDA_IPFS_CONFIG, (read(HDA_IPFS_CONFIG) & ~kIpfsCl2FastIo) | kIpfsEnFpci | kIpfsEnSnoop);
    write(HDA_CFG_CMD, (read(HDA_CFG_CMD) & ~kCfgCmdIntDisable) | kCfgCmdEnable);
    write(HDA_CFG_BAR0, 0xffffffffu);
    write(HDA_CFG_BAR0, kCfgBar0Start);
    write(HDA_FPCI_BAR0, kFpciBar0Start);
    write(HDA_IPFS_INTR_MASK, read(HDA_IPFS_INTR_MASK) | kIpfsEnIntr);
    powered = true;
}

bool SwitchHDA::reset()
{
    if (!stop() || !stopCommands())
        return false;
    const uint32_t gen = stateGen;
    coreWrite(GCTL, 0);
    // CRST and stream reset have no completion interrupt (Intel HD Audio 1.0a 4.2.2, 4.5.1.2).
    if (!waitCoreBit(GCTL, kGctlCrst, 0, 1000, gen))
        return false;
    coreWrite(GCTL, kGctlCrst);
    if (!waitCoreBit(GCTL, kGctlCrst, kGctlCrst, 1000, gen))
        return false;
    // Codecs have 521 us after CRST to register (Intel 4.3).
    if (!sleepOnGateUs(600, gen))
        return false;
    const uint32_t capabilities = core(GCAP) & 0xffff;
    if (!((capabilities >> 12) & 15))
        return false;
    const uint32_t inputs = (capabilities >> 8) & 15;
    stream = SD_BASE + inputs * SD_STRIDE;
    streamBit = 1u << inputs;
    const uint32_t corbSize = ringSize(core(CORBSIZE) & 0xff);
    const uint32_t rirbSize = ringSize(core(RIRBSIZE) & 0xff);
    corbMask = corbSize == 2 ? 255 : corbSize == 1 ? 15 : 1;
    rirbMask = rirbSize == 2 ? 255 : rirbSize == 1 ? 15 : 1;
    field(CORBCTL, 0xff, 0);
    field(RIRBCTL, 0xff, 0);
    field(CORBSIZE, 3, corbSize);
    field(RIRBSIZE, 3, rirbSize);
    bzero(commands.va, commands.size);
    switch_dma_publish();
    coreWrite(CORBLBASE, static_cast<uint32_t>(commands.pa));
    coreWrite(CORBUBASE, 0);
    field(CORBWP, 0xffff, 0);
    field(CORBRP, 0xffff, kCorbRpReset);
    // Tegra's CORBRP reset is self-clearing (Linux AZX_DCAPS_CORBRP_SELF_CLEAR).
    if (!waitCoreBit(CORBRP, 0xffff, 0, 1000, gen))
        return false;
    coreWrite(RIRBLBASE, static_cast<uint32_t>(commands.pa + kRirbOffset));
    coreWrite(RIRBUBASE, 0);
    field(RIRBWP, 0xffff, kRirbWpReset);
    field(RINTCNT, 0xffff, 1);
    corbWrite = rirbRead = 0;
    field(RIRBSTS, 0xff, kRirbStsInt | kRirbStsOverflow);
    field(RIRBCTL, 0xff, kRirbCtlEnable);
    field(CORBCTL, 0xff, kCorbCtlEnable);
    coreWrite(INTCTL, kIntGie | kIntCie);
    return true;
}

bool SwitchHDA::verb(uint32_t node, uint32_t operation, uint32_t payload, uint32_t *value)
{
    if (!gate)
        return false;
    const uint32_t gen = stateGen;
    while (attached && pending && stateGen == gen)
        gate->commandSleep(&pending, THREAD_UNINT);
    if (!attached || stateGen != gen)
        return false;
    pending = true;
    responseValid = false;
    corbWrite = (corbWrite + 1) & corbMask;
    auto *const corb = reinterpret_cast<volatile uint32_t *>(commands.va);
    corb[corbWrite] = switch_hda_verb(codec, node, operation, payload);
    switch_dma_publish();
    field(CORBWP, 0xffff, corbWrite);
    uint64_t deadline = 0;
    clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
    gate->commandSleep(&pending, deadline, THREAD_UNINT);
    if (pending) {
        pending = false;
        responseValid = false;
        gate->commandWakeup(&pending, false);
        IOLog("SwitchAudio: HDA response interrupt lost, INTID %u INTSTS %#x RIRB %#x\n", kIntid, core(INTSTS),
              core(RIRBCTL));
        return false;
    }
    const bool ok = responseValid && attached && stateGen == gen;
    const uint32_t answer = response;
    gate->commandWakeup(&pending, false);
    if (!ok)
        return false;
    if (value)
        *value = answer;
    return true;
}

void SwitchHDA::interrupt()
{
    if (!powered || powerOffPending)
        return;
    const uint32_t status = core(INTSTS);  // Flushes preceding HDA DMA writes (T210 TRM 27.7.8.5).
    if (status & kIntCie) {
        const uint32_t rirbStatus = core(RIRBSTS) & 0xff;
        if (rirbStatus & kRirbStsOverflow) {
            IOLog("SwitchAudio: HDA RIRB overflow, INTID %u\n", kIntid);
            field(RIRBSTS, 0xff, rirbStatus);
            disconnect();
            return;
        }
        const uint32_t written = core(RIRBWP) & rirbMask;
        switch_dma_consume();
        const auto *const rirb = reinterpret_cast<volatile uint32_t *>(commands.va + kRirbOffset);
        for (; rirbRead != written;) {
            rirbRead = (rirbRead + 1) & rirbMask;
            const uint32_t answer = rirb[rirbRead * 2], flags = rirb[rirbRead * 2 + 1];
            if (!(flags & kRirbResponseUnsol) && (flags & 15) == codec && pending) {
                response = answer;
                responseValid = true;
                pending = false;
                gate->commandWakeup(&pending, false);
            }
        }
        field(RIRBSTS, 0xff, rirbStatus);
        if (core(CORBSTS) & kCorbStsError) {
            IOLog("SwitchAudio: HDA CORB DMA error, INTID %u\n", kIntid);
            field(CORBSTS, 0xff, kCorbStsError);
            disconnect();
            return;
        }
    }
    if (!(status & streamBit) || !stream)
        return;
    const uint32_t streamStatus = core(stream) >> 24;
    coreWrite(stream, (core(stream) & 0xffffffu) | streamStatus << 24);
    if (streamStatus & kStreamErrors) {
        stop();
        IOLog("SwitchAudio: HDA stream DMA error %#x\n", streamStatus);
        return;
    }
    if (!(control->state & SwitchAudioOutputRunning))
        return;
    const uint32_t frameBytes = control->sample_bits == 16 ? 4 : 8;
    const uint32_t periodBytes = SWITCH_HDA_PERIOD_FRAMES * frameBytes;
    const uint32_t position = core(stream + SD_LPIB);
    const uint32_t at = position / periodBytes;
    const uint32_t done = (at - lastPeriod) & (kPeriods - 1);
#if DEVELOPMENT || DEBUG
    if (!periodsRun)
        IOLog("SwitchAudio: HDA display stream running: first period done, LPIB %u, SD %#x\n", position, core(stream));
    periodsRun += done;
#endif
    if (done && output) {
        auto *const samples = static_cast<uint8_t *>(output->getBytesNoCopy());
        for (uint32_t n = 0; n < done; ++n) {
            uint8_t *const period = samples + lastPeriod * periodBytes;
            bzero(period, periodBytes);
            switch_dcache_clean_lines(period, periodBytes);
            lastPeriod = (lastPeriod + 1) & (kPeriods - 1);
        }
        switch_dcache_sync();
        const uint64_t nextFrames = __atomic_load_n(&control->out_frames, __ATOMIC_ACQUIRE) +
                                    static_cast<uint64_t>(done) * SWITCH_HDA_PERIOD_FRAMES;
        __atomic_store_n(&control->out_frames, nextFrames, __ATOMIC_RELEASE);
    }
}

bool SwitchHDA::stop()
{
    bool stopped = true;
    if (stream && powered) {
#if DEVELOPMENT || DEBUG
        if (control && control->state)
            IOLog("SwitchAudio: HDA display stream stopped after %u periods, LPIB %u, SD %#x\n", periodsRun,
                  core(stream + SD_LPIB), core(stream));
#endif
        coreWrite(stream, core(stream) & 0xffffe1u);
        // SD RUN clears after pending DMA is idle, within 40 us (Intel HD Audio 1.0a 4.5.4).
        if (!switch_mmio_wait32(registers, kBar + stream, kRun, 0, 40)) {
            IOLog("SwitchAudio: HDA stream DMA did not stop\n");
            stopped = false;
        }
    }
    if (control)
        control->state = 0;
    return stopped;
}

bool SwitchHDA::stopCommands()
{
    if (!powered)
        return true;
    const uint32_t gen = stateGen;
    coreWrite(INTCTL, 0);
    field(CORBCTL, 0xff, 0);
    field(RIRBCTL, 0xff, 0);
    // Command engines have no stop interrupt; both RUN bits must read zero before CRST (Intel 3.3.7).
    if (!waitCoreBit(CORBCTL, kRun, 0, 1000, gen) || !waitCoreBit(RIRBCTL, kRun, 0, 1000, gen)) {
        IOLog("SwitchAudio: HDA command DMA did not stop\n");
        return false;
    }
    return true;
}

void SwitchHDA::disconnect()
{
    ++stateGen;
    attached = ready = false;
    if (gate) {
        gate->commandWakeup(&waitToken, false);
        gate->commandWakeup(&busy, false);
    }
    stop();
    stopCommands();
    if (control)
        __atomic_store_n(&control->jack, 0, __ATOMIC_RELEASE);
    responseValid = false;
    if (pending) {
        pending = false;
        if (gate)
            gate->commandWakeup(&pending, false);
    }
}

bool SwitchHDA::prepare(IOBufferMemoryDescriptor *ring)
{
    if (!ring || !gate)
        return false;
    if (output != ring) {
        ring->retain();
        OSSafeReleaseNULL(output);
        output = ring;
    }
    if (!prepared && !prepareHardware()) {
        releaseHardware();
        IOLog("SwitchAudio: HDA initialization failed\n");
        return false;
    }
    power(true);
    attached = reset();
    return attached;
}

bool SwitchHDA::connect(uint32_t formats)
{
    if (!attached)
        return false;
    ready = discover(formats);
    if (!ready && attached)
        IOLog("SwitchAudio: HDA display codec not ready\n");
    return ready;
}

IOReturn SwitchHDA::start()
{
    if (!gate || !control)
        return kIOReturnNotReady;
    const BusyGuard guard(this);
    if (!ready || !attached)
        return kIOReturnNotReady;
    if (control->state)
        return kIOReturnSuccess;
    if (!stop())
        return kIOReturnTimeout;
    const uint32_t gen = stateGen;
    const uint16_t format = switch_hda_stream_format(control->sample_bits, control->rate);
    const uint32_t frameBytes = control->sample_bits == 16 ? 4 : 8;
    const uint32_t bytes = SWITCH_AUDIO_RING_FRAMES * frameBytes;
    const uint32_t periodBytes = SWITCH_HDA_PERIOD_FRAMES * frameBytes;
    const uint64_t outputPA = physicalDma32(output, bytes);
    if (!outputPA || !validDma32(commands.pa, commands.size))
        return kIOReturnNoMemory;
    if (!ringEmpty) {
        bzero(output->getBytesNoCopy(), bytes);
        switch_dcache_clean(output->getBytesNoCopy(), bytes);
    }
    coreWrite(stream, kStreamReset);
    if (!waitCoreBit(stream, kStreamReset, kStreamReset, 1000, gen))
        return stateGen != gen ? kIOReturnAborted : kIOReturnTimeout;
    coreWrite(stream, 0);
    if (!waitCoreBit(stream, kStreamReset, 0, 1000, gen))
        return stateGen != gen ? kIOReturnAborted : kIOReturnTimeout;
    if (!ready || !attached || !powered || stateGen != gen)
        return kIOReturnAborted;
    auto *const bdl = reinterpret_cast<volatile uint32_t *>(commands.va + kBdlOffset);
    for (uint32_t i = 0; i < kPeriods; ++i) {
        bdl[i * 4] = static_cast<uint32_t>(outputPA + i * periodBytes);
        bdl[i * 4 + 1] = 0;
        bdl[i * 4 + 2] = periodBytes;
        bdl[i * 4 + 3] = 1;
    }
    switch_dma_publish();
    coreWrite(stream + SD_CBL, bytes);
    field(stream + SD_LVI, 0xffff, kPeriods - 1);
    field(stream + SD_FMT, 0xffff, format);
    coreWrite(stream + SD_BDPL, static_cast<uint32_t>(commands.pa + kBdlOffset));
    coreWrite(stream + SD_BDPU, 0);
    lastPeriod = 0;
    __atomic_store_n(&control->out_frames, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&control->out_written, 0, __ATOMIC_RELEASE);
    control->anchor_host = mach_absolute_time();
    control->state = SwitchAudioOutputRunning;
    coreWrite(INTCTL, core(INTCTL) | streamBit);
    ringEmpty = false;
#if DEVELOPMENT || DEBUG
    periodsRun = 0;
#endif
    coreWrite(stream, kStreamTag1 | stripe << kStreamStripeShift | kStreamInterrupts | kRun);
    return kIOReturnSuccess;
}

void SwitchHDA::sleep(bool entering)
{
    disconnect();
    if (entering && powered)
        power(false);
}

void SwitchHDA::releaseHardware()
{
    disconnect();
    if (powered)
        power(false);
    if (mapped)
        tegra_smmu_detach(TEGRA_SMMU_ASID_HDA, TEGRA_SMMU_HDA_ASID);
    mapped = false;
    switch_dma_free(&commands);
    switch_dma_free(&tables);
    prepared = false;
    registers = nullptr;
    OSSafeReleaseNULL(output);
}

void SwitchHDA::release()
{
    releaseHardware();
    powerOffTimer = nullptr;
    workLoop = nullptr;
    gate = nullptr;
    control = nullptr;
}
