// SPDX-License-Identifier: BSD-2-Clause-Patent
// SDMMC1 PLLC4 and SDR104/DDR200 clock ladder definitions and validation helpers.
// Header-only and free of kernel types so host tests verify every divider stays within T210B01 VCO and SD 3.01/6.0 limits.
#ifndef SWITCH_SD_CLOCK_H
#define SWITCH_SD_CLOCK_H

#include <stdint.h>

constexpr uint32_t kSwitchSdPllc4RefKHz = 38400u;
constexpr uint32_t kSwitchSdPllc4DivM = 4u;
constexpr uint32_t kSwitchSdPllc4DivN200 = 104u;
constexpr uint32_t kSwitchSdPllc4DivN208 = 108u;

// PLLC4 = 38.4 MHz / M * N, P = 1:
//   N = 104 -> VCO 998.40 MHz, OUT2 (VCO/5) = 199.68 MHz, DDR200 (OUT0/2.5/2) = 199.68 MHz
//   N = 108 -> VCO 1036.80 MHz, OUT2 (VCO/5) = 207.36 MHz, DDR200 (OUT0/2.5/2) = 207.36 MHz (< 208 MHz SD spec max)
constexpr uint32_t kSwitchSdPllc4Config200 = (kSwitchSdPllc4DivN200 << 8) | kSwitchSdPllc4DivM;
constexpr uint32_t kSwitchSdPllc4Config208 = (kSwitchSdPllc4DivN208 << 8) | kSwitchSdPllc4DivM;
constexpr uint32_t kSwitchSdPllc4DividersMask = 0x00f8ffffu;

constexpr uint32_t kSwitchSdPllc4VcoMinKHz = 500000u;
constexpr uint32_t kSwitchSdPllc4VcoMaxKHz = 1100000u;
constexpr uint32_t kSwitchSdSpecMaxKHz = 208000u;

constexpr uint32_t kSwitchSdSourcePllp = 0u;
constexpr uint32_t kSwitchSdSourcePllc4Out2 = 3u;
constexpr uint32_t kSwitchSdSourcePllc4Out0 = 7u;

constexpr uint32_t kSwitchSdDdr200KHz200 = 199680u;
constexpr uint32_t kSwitchSdDdr200KHz208 = 207360u;
constexpr uint32_t kSwitchSdEmcBurstSectors = 512u;

struct SwitchSdSpeedStep {
    uint32_t source;
    uint32_t carDivider;
    uint32_t divider;
    uint32_t kHz;
    uint32_t pllc4Config;
};

constexpr SwitchSdSpeedStep kSwitchSdSpeeds[] = {
    {kSwitchSdSourcePllc4Out2, 0u, 0u, 207360u, kSwitchSdPllc4Config208},
    {kSwitchSdSourcePllc4Out2, 0u, 0u, 199680u, kSwitchSdPllc4Config200},
    {kSwitchSdSourcePllp, 3u, 0u, 163200u, 0u},
    {kSwitchSdSourcePllc4Out2, 0u, 1u, 99840u, kSwitchSdPllc4Config200},
    {kSwitchSdSourcePllc4Out2, 0u, 2u, 49920u, kSwitchSdPllc4Config200},
};
constexpr unsigned kSwitchSdSpeedCount = sizeof(kSwitchSdSpeeds) / sizeof(kSwitchSdSpeeds[0]);

constexpr uint32_t switchSdPllc4VcoKHz(uint32_t config)
{
    const uint32_t m = config & 0xffu;
    const uint32_t n = (config >> 8) & 0xffu;
    return m ? (kSwitchSdPllc4RefKHz / m) * n : 0u;
}

constexpr uint32_t switchSdPllc4Out2KHz(uint32_t config)
{
    return switchSdPllc4VcoKHz(config) / 5u;
}

// DDR200 uses PLLC4_OUT0 (VCO / 1) / CAR 2.5 / SDHCI 2 = VCO / 5.
constexpr uint32_t switchSdPllc4Ddr200KHz(uint32_t config)
{
    return switchSdPllc4VcoKHz(config) / 5u;
}

constexpr bool switchSdPllc4ConfigRecognized(uint32_t dividers)
{
    return dividers == kSwitchSdPllc4Config200 || dividers == kSwitchSdPllc4Config208;
}

constexpr uint32_t switchSdTargetPllc4Config(bool allow208)
{
    return allow208 ? kSwitchSdPllc4Config208 : kSwitchSdPllc4Config200;
}

static_assert(switchSdPllc4VcoKHz(kSwitchSdPllc4Config200) >= kSwitchSdPllc4VcoMinKHz &&
                  switchSdPllc4VcoKHz(kSwitchSdPllc4Config200) <= kSwitchSdPllc4VcoMaxKHz,
              "PLLC4 N=104 VCO must remain within T210B01 limits");
static_assert(switchSdPllc4VcoKHz(kSwitchSdPllc4Config208) >= kSwitchSdPllc4VcoMinKHz &&
                  switchSdPllc4VcoKHz(kSwitchSdPllc4Config208) <= kSwitchSdPllc4VcoMaxKHz,
              "PLLC4 N=108 VCO must remain within T210B01 limits");
static_assert(switchSdPllc4Out2KHz(kSwitchSdPllc4Config208) == 207360u &&
                  switchSdPllc4Out2KHz(kSwitchSdPllc4Config208) <= kSwitchSdSpecMaxKHz,
              "PLLC4 N=108 OUT2 must stay within 208 MHz SD specification");
static_assert(switchSdPllc4Out2KHz(kSwitchSdPllc4Config200) == 199680u, "PLLC4 N=104 OUT2 must remain 199.68 MHz");

#endif
