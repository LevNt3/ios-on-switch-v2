// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "SwitchDisplayMemoryMath.h"

namespace switch_mc {
using switch_display::dramKhzToEmcMhz;

constexpr uint32_t kMcEmemArbOutstandingReq = 0x094;
constexpr uint32_t kMcEmemArbMisc0 = 0x0d8;
constexpr uint32_t kMcEmemArbRing3Throttle = 0x0e4;
constexpr uint32_t kMcLatencyAllowanceMpcore0 = 0x320;
constexpr uint32_t kMcLatencyAllowanceNvenc0 = 0x328;
constexpr uint32_t kMcLatencyAllowanceVic0 = 0x394;
constexpr uint32_t kMcLatencyAllowanceGpu0 = 0x3ac;
constexpr uint32_t kMcLatencyAllowanceSdmmca0 = 0x3b8;
constexpr uint32_t kMcLatencyAllowanceNvdec0 = 0x3d8;
constexpr uint32_t kMcLatencyAllowanceNvjpg0 = 0x3e4;
constexpr uint32_t kMcLatencyAllowanceGpu20 = 0x3e8;
constexpr uint32_t kMcRing2PtsaRate = 0x440;
constexpr uint32_t kMcRing2PtsaMin = 0x444;
constexpr uint32_t kMcRing2PtsaMax = 0x448;
constexpr uint32_t kMcMllMpcorerPtsaRate = 0x44c;
constexpr uint32_t kMcMllMpcorerPtsaMin = 0x450;
constexpr uint32_t kMcMllMpcorerPtsaMax = 0x454;
constexpr uint32_t kMcSmmuPtsaRate = 0x458;
constexpr uint32_t kMcSmmuPtsaMin = 0x45c;
constexpr uint32_t kMcSmmuPtsaMax = 0x460;
constexpr uint32_t kMcMsePtsaMin = 0x4c8;
constexpr uint32_t kMcMsePtsaMax = 0x4cc;
constexpr uint32_t kMcSdPtsaMin = 0x4d4;
constexpr uint32_t kMcSdPtsaMax = 0x4d8;
constexpr uint32_t kMcFtopPtsaRate = 0x50c;
constexpr uint32_t kMcFtopPtsaMin = 0x510;
constexpr uint32_t kMcFtopPtsaMax = 0x514;
constexpr uint32_t kMcGkPtsaRate = 0x53c;
constexpr uint32_t kMcGkPtsaMin = 0x540;
constexpr uint32_t kMcGkPtsaMax = 0x544;
constexpr uint32_t kMcVicpcPtsaMin = 0x558;
constexpr uint32_t kMcVicpcPtsaMax = 0x55c;
constexpr uint32_t kMcJpgPtsaMin = 0x588;
constexpr uint32_t kMcJpgPtsaMax = 0x58c;
constexpr uint32_t kMcGk2PtsaRate = 0x610;
constexpr uint32_t kMcGk2PtsaMin = 0x614;
constexpr uint32_t kMcGk2PtsaMax = 0x618;
constexpr uint32_t kMcEmemArbOutstandingReqRing3 = 0x66c;
constexpr uint32_t kMcEmemArbNisoThrottle = 0x6b0;
constexpr uint32_t kMcEmemArbOutstandingReqNiso = 0x6b4;
constexpr uint32_t kMcPtsaGrantDecrement = 0x960;

constexpr uint32_t kMcLaRefClkMhz = 800u;
constexpr uint32_t kGpuReadInitLa = 25u;
constexpr uint32_t kGpuReadRefClkMhz = kMcLaRefClkMhz;
constexpr uint32_t kGpuWriteInitLa = 128u;
constexpr uint32_t kGpuWriteRefClkMhz = kMcLaRefClkMhz;
constexpr uint32_t kMpcoreReadInitLa = 0x04u;
constexpr uint32_t kNvencReadInitLa = 0x23u;
constexpr uint32_t kVicReadInitLa = 0x1au;
constexpr uint32_t kSdmmcaReadInitLa = 0x49u;
constexpr uint32_t kNvdecReadInitLa = 0x23u;
constexpr uint32_t kNvjpgReadInitLa = 0x23u;
constexpr uint32_t kClientWriteInitLa = 0x80u;
constexpr uint32_t kLaMinValue = 1u;
constexpr uint32_t kLaMaxValue = 255u;
constexpr uint32_t kGpuReadMask = 0x000000ffu;
constexpr uint32_t kGpuWriteShift = 16u;
constexpr uint32_t kGpuWriteMask = 0x00ff0000u;
constexpr uint32_t kGkPtsaMin = 0x3eu;  // (-2) & 0x3f in tegra21x_la.c t21x_init_ptsa
constexpr uint32_t kGkPtsaMax = 0x00u;
constexpr uint32_t kGk2PtsaMin = 0x3fu;
constexpr uint32_t kGk2PtsaMax = 0x3fu;
constexpr uint32_t kMllMpcorerPtsaMin = 0x3cu;  // (-4) & 0x3f in tegra21x_la.c t21x_init_ptsa
constexpr uint32_t kMllMpcorerPtsaMax = 0x04u;
constexpr uint32_t kSmmuPtsaMin = 0x01u;
constexpr uint32_t kSmmuPtsaMax = 0x01u;

struct GpuMcPlan {
    uint32_t gpusrd;
    uint32_t gpuswr;
    uint32_t ptsaMin;
    uint32_t ptsaMax;
};

struct GpuMcSnapshot {
    uint32_t gpu0;
    uint32_t gpu2;
    uint32_t gkRate;
    uint32_t gkMin;
    uint32_t gkMax;
    uint32_t gk2Rate;
    uint32_t gk2Min;
    uint32_t gk2Max;
    uint32_t outstandingReq;
    uint32_t outstandingRing3;
    uint32_t outstandingNiso;
    uint32_t arbMisc0;
    uint32_t ring3Throttle;
    uint32_t nisoThrottle;
    uint32_t grantDec;
};

struct ClientLaSpec {
    uint32_t reg;
    uint32_t readInitLa;
    uint32_t writeInitLa;
};

constexpr ClientLaSpec kClientLaSpecs[] = {
    {kMcLatencyAllowanceMpcore0, kMpcoreReadInitLa, kClientWriteInitLa},
    {kMcLatencyAllowanceNvenc0, kNvencReadInitLa, kClientWriteInitLa},
    {kMcLatencyAllowanceVic0, kVicReadInitLa, kClientWriteInitLa},
    {kMcLatencyAllowanceSdmmca0, kSdmmcaReadInitLa, kClientWriteInitLa},
    {kMcLatencyAllowanceNvdec0, kNvdecReadInitLa, kClientWriteInitLa},
    {kMcLatencyAllowanceNvjpg0, kNvjpgReadInitLa, kClientWriteInitLa},
};

struct ClientPtsaSpec {
    uint32_t minReg;
    uint32_t maxReg;
    uint32_t minVal;
    uint32_t maxVal;
};

// L4T tegra21x_la.c t21x_init_ptsa() baseline min/max; preserves MLL_MPCORER/FTOP/SMMU rates.
constexpr ClientPtsaSpec kInitClientPtsa[] = {
    {kMcRing2PtsaMin, kMcRing2PtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcMllMpcorerPtsaMin, kMcMllMpcorerPtsaMax, kMllMpcorerPtsaMin, kMllMpcorerPtsaMax},
    {kMcSmmuPtsaMin, kMcSmmuPtsaMax, kSmmuPtsaMin, kSmmuPtsaMax},
    {kMcMsePtsaMin, kMcMsePtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcSdPtsaMin, kMcSdPtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcVicpcPtsaMin, kMcVicpcPtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcJpgPtsaMin, kMcJpgPtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcGkPtsaMin, kMcGkPtsaMax, kGkPtsaMin, kGkPtsaMax},
    {kMcGk2PtsaMin, kMcGk2PtsaMax, kGk2PtsaMin, kGk2PtsaMax},
};

// Inverse EMC-clock scaling across all rates including >800 MHz (2133 MT/s -> 1066 MHz),
// rounded to nearest so 1066 MHz reproduces BPMP's calibrated 0x600013 (rd=19, wr=96).
inline uint32_t scaleAllowance(uint32_t initLa, uint32_t refClkMhz, uint32_t emcFreqMhz)
{
    if (!initLa)
        return 0u;
    if (!emcFreqMhz)
        return initLa > kLaMaxValue ? kLaMaxValue : initLa;
    const uint64_t scaled = (uint64_t{initLa} * refClkMhz + emcFreqMhz / 2u) / emcFreqMhz;
    if (scaled < kLaMinValue)
        return kLaMinValue;
    return scaled > kLaMaxValue ? kLaMaxValue : uint32_t(scaled);
}

inline GpuMcPlan gpuMcPlan(uint32_t dramKhz)
{
    const uint32_t emcFreqMhz = dramKhzToEmcMhz(dramKhz);
    return {
        scaleAllowance(kGpuReadInitLa, kGpuReadRefClkMhz, emcFreqMhz),
        scaleAllowance(kGpuWriteInitLa, kGpuWriteRefClkMhz, emcFreqMhz),
        kGkPtsaMin,
        kGkPtsaMax,
    };
}

template <class Registers> void writeLaPair(Registers &regs, uint32_t reg, uint32_t readLa, uint32_t writeLa)
{
    const uint32_t cur = uint32_t(regs[reg / 4]);
    regs[reg / 4] = (cur & ~(kGpuReadMask | kGpuWriteMask)) | readLa | (writeLa << kGpuWriteShift);
}

template <class Registers> void programGpuMc(Registers &regs, uint32_t dramKhz)
{
    const GpuMcPlan plan = gpuMcPlan(dramKhz);
    writeLaPair(regs, kMcLatencyAllowanceGpu0, plan.gpusrd, plan.gpuswr);
    writeLaPair(regs, kMcLatencyAllowanceGpu20, plan.gpusrd, plan.gpuswr);
    regs[kMcGkPtsaMin / 4] = plan.ptsaMin;
    regs[kMcGkPtsaMax / 4] = plan.ptsaMax;
}

// Preserves non-zero BPMP-calibrated client PTSA bounds while initializing reset-zeroed (0/0) pairs.
template <class Registers> void initClientMcPtsa(Registers &regs)
{
    for (const ClientPtsaSpec &spec : kInitClientPtsa) {
        if (uint32_t(regs[spec.minReg / 4]) != 0u || uint32_t(regs[spec.maxReg / 4]) != 0u)
            continue;
        regs[spec.minReg / 4] = spec.minVal;
        regs[spec.maxReg / 4] = spec.maxVal;
    }
}

template <class Registers> void programClientMcLa(Registers &regs, uint32_t dramKhz)
{
    const uint32_t emcFreqMhz = dramKhzToEmcMhz(dramKhz);
    for (const ClientLaSpec &spec : kClientLaSpecs) {
        writeLaPair(regs, spec.reg, scaleAllowance(spec.readInitLa, kMcLaRefClkMhz, emcFreqMhz),
                    scaleAllowance(spec.writeInitLa, kMcLaRefClkMhz, emcFreqMhz));
    }
}

template <class Registers> GpuMcSnapshot captureGpuMc(Registers &regs)
{
    return {
        uint32_t(regs[kMcLatencyAllowanceGpu0 / 4]),
        uint32_t(regs[kMcLatencyAllowanceGpu20 / 4]),
        uint32_t(regs[kMcGkPtsaRate / 4]),
        uint32_t(regs[kMcGkPtsaMin / 4]),
        uint32_t(regs[kMcGkPtsaMax / 4]),
        uint32_t(regs[kMcGk2PtsaRate / 4]),
        uint32_t(regs[kMcGk2PtsaMin / 4]),
        uint32_t(regs[kMcGk2PtsaMax / 4]),
        uint32_t(regs[kMcEmemArbOutstandingReq / 4]),
        uint32_t(regs[kMcEmemArbOutstandingReqRing3 / 4]),
        uint32_t(regs[kMcEmemArbOutstandingReqNiso / 4]),
        uint32_t(regs[kMcEmemArbMisc0 / 4]),
        uint32_t(regs[kMcEmemArbRing3Throttle / 4]),
        uint32_t(regs[kMcEmemArbNisoThrottle / 4]),
        uint32_t(regs[kMcPtsaGrantDecrement / 4]),
    };
}
}  // namespace switch_mc
