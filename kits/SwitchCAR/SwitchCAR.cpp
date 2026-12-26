// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchCAR.h"
#include "SwitchPMC.h"
#include <IOKit/IOLib.h>
#include "../SwitchMMIO/SwitchMMIOKernel.h"

namespace {
struct Bank {
    uint32_t clockOut, clockSet, clockClear, reset, resetSet, resetClear;
};

// Linux drivers/clk/tegra/clk.c periph_regs, banks L H U V W X Y.
constexpr Bank kBanks[SWITCH_CAR_BANKS] = {
    {0x010, 0x320, 0x324, 0x004, 0x300, 0x304}, {0x014, 0x328, 0x32c, 0x008, 0x308, 0x30c},
    {0x018, 0x330, 0x334, 0x00c, 0x310, 0x314}, {0x360, 0x440, 0x444, 0x358, 0x430, 0x434},
    {0x364, 0x448, 0x44c, 0x35c, 0x438, 0x43c}, {0x280, 0x284, 0x288, 0x28c, 0x290, 0x294},
    {0x298, 0x29c, 0x2a0, 0x2a4, 0x2a8, 0x2ac},
};

enum : uint32_t {
    APB_MISC_GP_HIDREV = 0x804,
    DPD_SAMPLE = 0x20,
    PWRGATE_TOGGLE = 0x30,
    REMOVE_CLAMPING = 0x34,
    PWRGATE_STATUS = 0x38,
    IO_DPD_REQ = 0x1b8,
    IO_DPD_STATUS = 0x1bc,
    IO_DPD2_REQ = 0x1c0,
    IO_DPD2_STATUS = 0x1c4,
    SEL_DPD_TIM = 0x1c8,
};

enum : uint32_t {
    CLK_SYSTEM_RATE = 0x030,
    MISC_CLK_ENB = 0x048,
    CFG_ALL_VISIBLE = 1u << 28,
};

constexpr unsigned kFuseClock = 39;  // TEGRA210_CLK_FUSE: bank H bit 7
constexpr uint32_t kToggleStart = 1u << 8;
constexpr uint32_t kDpdCodeOff = 1u << 30, kDpdCodeOn = 2u << 30;
// PWRGATE_TOGGLE's START clearing, PWRGATE_STATUS following it, REMOVE_CLAMPING_CMD's bit clearing ("automatically
// reset to 0b when the clamping has been removed"; CLAMP_STATUS is "kept for backward code compatibility", Tegra X1 TRM
// 12.6.12-14, p.464-466) and IO_DPD(2)_STATUS following a request (read once its settle time is out, dpdSettleUs) raise
// no PMC interrupt. The TRM prescribes polling each (12.6.13 p.465; 12.6.111 p.494). Each is read until it is done
// (switch_mmio_wait32) within these bounds, as L4T does (powergate-t21x.c tegra_powergate_set 719-756 and
// tegra210_powergate_remove_clamping 1036-1041: udelay(1) up to 100 times; pmc.c tegra_pmc_io_pad_poll 2530-2548). A
// deliberate exception to the no-polling rule: they finish in microseconds on the media engines' power-up path, where a
// sleep would cost milliseconds and a fixed busy wait more CPU than leaving as soon as the bit says so.
constexpr uint32_t kToggleUs = 5000, kDpdUs = 250, kSequenceStepUs = 10, kClampUs = 100;
constexpr uint32_t kSlowestSclkKHz = 38400;  // CLK_M: SCLK runs from it or from a faster source

volatile uint8_t *gCar, *gPmc, *gApbMisc;
IOLock *gLock, *gPowerGateLock, *gDpdLock, *gMapLock;

IOLock *lockOnce(IOLock **slot)
{
    IOLock *value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(value != nullptr, 1))
        return value;
    IOLock *made = IOLockAlloc();
    if (!made) {
        value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (value)
            return value;
        panic("SwitchCAR: no memory for lock");
    }
    if (__atomic_compare_exchange_n(slot, &value, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return made;
    IOLockFree(made);
    return value;
}

IOLock *lock()
{
    return lockOnce(&gLock);
}

IOLock *powerGateLock()
{
    return lockOnce(&gPowerGateLock);
}

IOLock *dpdLock()
{
    return lockOnce(&gDpdLock);
}

template <typename Make> volatile uint8_t *mapOnce(volatile uint8_t **slot, Make make)
{
    volatile uint8_t *value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(value != nullptr, 1))
        return value;
    IOLock *guard = lockOnce(&gMapLock);
    IOLockLock(guard);
    value = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (!value) {
        value = make();
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    }
    IOLockUnlock(guard);
    return value;
}

volatile uint8_t *car()
{
    return mapOnce(&gCar, [] {
        return switch_mmio_map(SWITCH_CAR_PA, 0x1000);
    });
}

volatile uint8_t *pmc()
{
    return mapOnce(
        &gPmc, []()->volatile uint8_t * {
            volatile uint8_t *base = switch_mmio_map(SWITCH_PMC_PA & ~0xfffULL, 0x1000);
            return base ? base + 0x400 : nullptr;
        });
}

volatile uint8_t *apbMisc()
{
    return mapOnce(&gApbMisc, [] {
        return switch_mmio_map(0x70000000, 0x1000);
    });
}

const Bank &bankOf(unsigned id)
{
    if (id >= SWITCH_CAR_MAX_ID)
        panic("SwitchCAR: clock or reset %u is past bank Y", id);
    return kBanks[id / 32];
}

uint32_t bitOf(unsigned id)
{
    return 1u << (id % 32);
}

bool toggle(unsigned partition, bool on)
{
    volatile uint8_t *p = pmc();
    IOLock *pgLock = powerGateLock();
    IOLockLock(pgLock);
    if ((((switch_mmio_read32(p, PWRGATE_STATUS) >> partition) & 1) != 0) == on) {
        IOLockUnlock(pgLock);
        return true;
    }
    if (!switch_mmio_wait32(p, PWRGATE_TOGGLE, kToggleStart, 0, kToggleUs)) {
        IOLockUnlock(pgLock);
        return false;
    }
    switch_mmio_write32(p, PWRGATE_TOGGLE, partition | kToggleStart);
    const bool done = switch_mmio_wait32(p, PWRGATE_STATUS, 1u << partition, on ? 1u << partition : 0, kToggleUs);
    IOLockUnlock(pgLock);
    return done;
}

// REMOVE_CLAMPING_CMD numbers PCX bit 4, while PWRGATE_TOGGLE, PWRGATE_STATUS and CLAMP_STATUS number it 3 (Tegra X1
// TRM 12.6.12-15, p.465-467; Linux's tegra_powergate_remove_clamping swaps the same pair). Every other partition's
// command bit is its number.
uint32_t clampCommandBit(unsigned partition)
{
    constexpr unsigned kPartitionPcx = 3;
    constexpr unsigned kPcxClampCommandBit = 4;
    return 1u << (partition == kPartitionPcx ? kPcxClampCommandBit : partition);
}

// TRM 12.6.111: IO_DPD_REQ and IO_DPD2_REQ share one state machine, which drops a request written before the previous
// one finished, SEL_DPD_TIM APB clocks plus five after it was written, and STATUS reads valid only after that. The APB
// clock is SCLK / (AHB_RATE + 1) / (APB_RATE + 1) (TRM 5.2.11).
uint32_t dpdSettleUs(const volatile uint8_t *p)
{
    const uint32_t rate = switch_mmio_read32(car(), CLK_SYSTEM_RATE);
    const uint32_t divider = (((rate >> 4) & 3) + 1) * ((rate & 3) + 1);
    const uint32_t clocks = (switch_mmio_read32(p, SEL_DPD_TIM) & 0x7f) + 5;
    return (clocks * divider * 1000 + kSlowestSclkKHz - 1) / kSlowestSclkKHz;
}

// "Setting IO_DPD_REQ should be preceded by writing to the DPD_SAMPLE registers" (TRM 12.6.111, p.494); the sample is
// released again once the request is done, as L4T's tegra_pmc_io_pad_prepare/unprepare. SEL_DPD_TIM keeps its reset
// value, which the TRM calls safe.
bool pad(unsigned dpd, uint32_t code)
{
    const bool second = dpd >= 32;
    const uint32_t mask = 1u << (dpd % 32);
    volatile uint8_t *p = pmc();
    IOLock *guard = dpdLock();
    IOLockLock(guard);
    switch_mmio_write32(p, DPD_SAMPLE, 1);
    switch_mmio_write32(p, second ? IO_DPD2_REQ : IO_DPD_REQ, code | mask);
    IODelay(dpdSettleUs(p));
    const bool done =
        switch_mmio_wait32(p, second ? IO_DPD2_STATUS : IO_DPD_STATUS, mask, code == kDpdCodeOn ? mask : 0, kDpdUs);
    switch_mmio_write32(p, DPD_SAMPLE, 0);
    IOLockUnlock(guard);
    return done;
}
}  // namespace

void switch_car_clock_enable(unsigned id)
{
    switch_mmio_write32(car(), bankOf(id).clockSet, bitOf(id));
}

void switch_car_clock_disable(unsigned id)
{
    switch_mmio_write32(car(), bankOf(id).clockClear, bitOf(id));
}

bool switch_car_clock_enabled(unsigned id)
{
    return (switch_mmio_read32(car(), bankOf(id).clockOut) & bitOf(id)) != 0;
}

void switch_car_reset_assert(unsigned id)
{
    switch_mmio_write32(car(), bankOf(id).resetSet, bitOf(id));
}

void switch_car_reset_deassert(unsigned id)
{
    switch_mmio_write32(car(), bankOf(id).resetClear, bitOf(id));
}

bool switch_car_reset_asserted(unsigned id)
{
    return (switch_mmio_read32(car(), bankOf(id).reset) & bitOf(id)) != 0;
}

uint32_t switch_car_read(uint32_t offset)
{
    return switch_mmio_read32(car(), offset);
}

void switch_car_write(uint32_t offset, uint32_t value)
{
    switch_mmio_write32(car(), offset, value);
}

void switch_car_rmw(uint32_t offset, uint32_t clear, uint32_t set)
{
    IOLockLock(lock());
    switch_mmio_rmw32(car(), offset, clear, set);
    IOLockUnlock(lock());
}

bool switch_car_wait(uint32_t offset, uint32_t mask, uint32_t value, uint32_t timeout_us)
{
    return switch_mmio_wait32(car(), offset, mask, value, timeout_us);
}

bool switch_car_soc_t210b01(void)
{
    const uint32_t hidrev = switch_mmio_read32(apbMisc(), APB_MISC_GP_HIDREV);
    return ((hidrev >> 8) & 0xff) == 0x21 && ((hidrev >> 4) & 0xf) >= 2;
}

void switch_car_fuse_readable(void)
{
    switch_car_clock_enable(kFuseClock);
    switch_car_rmw(MISC_CLK_ENB, 0, CFG_ALL_VISIBLE);
    (void)switch_car_read(MISC_CLK_ENB);
}

bool switch_pmc_partition_is_on(unsigned partition)
{
    return ((switch_mmio_read32(pmc(), PWRGATE_STATUS) >> partition) & 1) != 0;
}

bool switch_pmc_partition_on(unsigned partition)
{
    return toggle(partition, true);
}

bool switch_pmc_partition_off(unsigned partition)
{
    return toggle(partition, false);
}

void switch_pmc_remove_clamping(unsigned partition)
{
    switch_mmio_write32(pmc(), REMOVE_CLAMPING, clampCommandBit(partition));
}

bool switch_pmc_unclamp(unsigned partition)
{
    switch_pmc_remove_clamping(partition);
    return switch_mmio_wait32(pmc(), REMOVE_CLAMPING, clampCommandBit(partition), 0, kClampUs);
}

bool switch_pmc_power_up(unsigned partition, unsigned clock_id, unsigned reset_id,
                         const struct switch_pmc_mc_client *client)
{
    if (!switch_pmc_partition_on(partition))
        return false;
    IODelay(kSequenceStepUs);
    switch_car_clock_enable(clock_id);
    switch_car_reset_assert(reset_id);
    IODelay(kSequenceStepUs);
    if (!switch_pmc_unclamp(partition)) {
        (void)switch_pmc_power_down(partition, clock_id, reset_id);
        return false;
    }
    IODelay(kSequenceStepUs);
    switch_car_reset_deassert(reset_id);
    IODelay(kSequenceStepUs);
    if (client)
        client->hot_reset(client->ctrl, client->bit, false);
    IODelay(kSequenceStepUs);
    return true;
}

bool switch_pmc_power_down(unsigned partition, unsigned clock_id, unsigned reset_id)
{
    switch_car_clock_enable(clock_id);
    IODelay(kSequenceStepUs);
    switch_car_reset_assert(reset_id);
    IODelay(kSequenceStepUs);
    switch_car_clock_disable(clock_id);
    IODelay(kSequenceStepUs);
    return switch_pmc_partition_off(partition);
}

bool switch_pmc_io_pad_on(unsigned dpd)
{
    return pad(dpd, kDpdCodeOff);
}

bool switch_pmc_io_pad_off(unsigned dpd)
{
    return pad(dpd, kDpdCodeOn);
}

uint32_t switch_pmc_read(uint32_t offset)
{
    return switch_mmio_read32(pmc(), offset);
}

void switch_pmc_write(uint32_t offset, uint32_t value)
{
    switch_mmio_write32(pmc(), offset, value);
}

void switch_pmc_rmw(uint32_t offset, uint32_t clear, uint32_t set)
{
    IOLockLock(lock());
    switch_mmio_rmw32(pmc(), offset, clear, set);
    IOLockUnlock(lock());
}
