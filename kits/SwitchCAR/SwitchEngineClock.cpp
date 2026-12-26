// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchEngineClock.h"
#include "SwitchCAR.h"
#include <IOKit/IOLib.h>
#include "../SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

namespace {
constexpr uint64_t kFusePA = 0x7000F800;
constexpr uint32_t FUSE_SOC_SPEEDO_0 = 0x134;

struct Pll {
    uint32_t base, misc0, misc1, misc2, misc3;
    const char *name, *engines;
};

constexpr Pll kPllC2 = {0x4e8, 0x4ec, 0x4f0, 0x4f4, 0x4f8, "PLLC2", "NVJPG and VIC"};
constexpr Pll kPllC3 = {0x4fc, 0x500, 0x504, 0x508, 0x50c, "PLLC3", "NVDEC and NVENC"};

enum : uint32_t {
    PLL_BYPASS = 1u << 31,
    PLL_ENABLE = 1u << 30,
    PLLCX_LOCK = 1u << 26,
    PLLCX_MNP = 0x1f3fcff,
    PLLCX_MISC0_RESET = 1u << 30,
    PLLCX_MISC1_IDDQ = 1u << 27,
    PLLCX_MISC0_DEFAULT = 0x40080000,  // clk-tegra210.c PLLCX_MISC*_DEFAULT_VALUE
    PLLCX_MISC1_DEFAULT = 0x08000000,
    PLLCX_MISC2_DEFAULT = 0x1f720f05,
    PLLCX_MISC3_DEFAULT = 0x000000c4,
};

constexpr uint32_t kLockUs = 600;

IOLock *gLock;
const volatile uint8_t *gFuse;
bool gSpeedoCached;
int32_t gCachedSpeedo;

enum Outcome {
    kRate,
    kPllp,
    kBusy,
    kNoLock,
    kOutcomes
};

bool gLogged[4][kOutcomes];

IOLock *lock()
{
    IOLock *lock = switch_lazy_lock(gLock);
    if (__builtin_expect(!lock, 0))
        panic("SwitchCAR: no memory for engine clock lock");
    return lock;
}

// FUSE_SOC_SPEEDO_0 on a T210B01; -1 elsewhere: the table is T210B01's.
int32_t socSpeedo()
{
    if (gSpeedoCached)
        return gCachedSpeedo;
    int32_t speedo = -1;
    if (switch_car_soc_t210b01()) {
        if (!gFuse)
            gFuse = switch_mmio_map(kFusePA, 0x400);
        if (!gFuse)
            return -1;
        switch_car_fuse_readable();
        speedo = static_cast<int32_t>(switch_mmio_read32(gFuse, FUSE_SOC_SPEEDO_0));
    }
    gCachedSpeedo = speedo;
    gSpeedoCached = true;
    return speedo;
}

void flush(uint32_t offset, uint32_t value, uint32_t settleUs)
{
    switch_car_write(offset, value);
    (void)switch_car_read(offset);
    IODelay(settleUs);
}

bool bringUp(const Pll &pll, uint32_t base)
{
    flush(pll.misc0, PLLCX_MISC0_DEFAULT, 0);
    flush(pll.misc1, PLLCX_MISC1_DEFAULT, 0);
    flush(pll.misc2, PLLCX_MISC2_DEFAULT, 0);
    flush(pll.misc3, PLLCX_MISC3_DEFAULT, 1);
    flush(pll.base, base, 0);
    flush(pll.misc1, PLLCX_MISC1_DEFAULT & ~PLLCX_MISC1_IDDQ, 5);
    flush(pll.misc0, PLLCX_MISC0_DEFAULT & ~PLLCX_MISC0_RESET, 1);
    flush(pll.base, base | PLL_ENABLE, 1);
    if (switch_car_wait(pll.base, PLLCX_LOCK, PLLCX_LOCK, kLockUs)) {
        IODelay(2);
        return true;
    }
    flush(pll.base, base, 1);
    flush(pll.misc0, PLLCX_MISC0_DEFAULT, 1);
    flush(pll.misc1, PLLCX_MISC1_DEFAULT, 0);
    return false;
}

// One line per bus and outcome a boot: a PLL the engines could not use is an error line in every build, the rate they
// run at a DEVELOPMENT one.
bool claimLog(unsigned bus, Outcome outcome, const Pll &pll, uint32_t *now)
{
    if (gLogged[bus][outcome])
        return false;
    gLogged[bus][outcome] = true;
    *now = switch_car_read(pll.base);
    return true;
}
}  // namespace

extern "C" uint32_t switch_engine_clock_source(unsigned bus, uint32_t *khz)
{
    const Pll &pll = bus == SWITCH_ENGINE_BUS_C3 ? kPllC3 : kPllC2;
    bus = bus == SWITCH_ENGINE_BUS_C3 ? SWITCH_ENGINE_BUS_C3 : SWITCH_ENGINE_BUS_C2;
    IOLock *guard = lock();
    IOLockLock(guard);
    const int32_t speedo = socSpeedo();
    const switch_engine_clock_plan plan = switch_engine_clock_plan_for(bus, speedo);
    const uint32_t found = switch_car_read(pll.base);
    const uint32_t ours = bus == SWITCH_ENGINE_BUS_C3 ? SWITCH_ENGINE_SOURCE_PLLC3 : SWITCH_ENGINE_SOURCE_PLLC2;
    uint32_t source = SWITCH_ENGINE_SOURCE_PLLP;
    uint32_t rate = SWITCH_ENGINE_PLLP_KHZ;
    const char *logWhat = nullptr;
    uint32_t logNow = 0;
#if DEVELOPMENT || DEBUG
    uint32_t logRate = 0;
#endif
    if (!plan.pll_base) {
#if DEVELOPMENT || DEBUG
        if (claimLog(bus, kPllp, pll, &logNow))
            logWhat = "408000 kHz from PLLP, no faster rate at 637 mV";
#endif
    } else if (found & PLL_ENABLE) {
        if ((found & (PLLCX_MNP | PLL_BYPASS | PLLCX_LOCK)) == (plan.pll_base | PLLCX_LOCK)) {
            source = ours;
            rate = plan.khz;
        } else if (claimLog(bus, kBusy, pll, &logNow)) {
            logWhat = "running with dividers that are not ours, 408000 kHz from PLLP";
        }
    } else if (bringUp(pll, plan.pll_base)) {
        source = ours;
        rate = plan.khz;
#if DEVELOPMENT || DEBUG
        if (claimLog(bus, kRate, pll, &logNow))
            logRate = plan.khz;
#endif
    } else if (claimLog(bus, kNoLock, pll, &logNow)) {
        logWhat = "no lock in 600 us, put back off, 408000 kHz from PLLP";
    }
    IOLockUnlock(guard);
#if DEVELOPMENT || DEBUG
    char rateBuf[64] = {};
    if (logRate) {
        snprintf(rateBuf, sizeof(rateBuf), "%u kHz, L4T's 637 mV point", logRate);
        logWhat = rateBuf;
    }
#endif
    if (logWhat) {
        IOLog("SwitchCAR: %s for %s: %s (BASE %#x as found, now %#x; SoC speedo %d, process %d)\n", pll.name,
              pll.engines, logWhat, found, logNow, speedo, switch_engine_soc_process(speedo));
    }
    if (khz)
        *khz = rate;
    return source;
}
