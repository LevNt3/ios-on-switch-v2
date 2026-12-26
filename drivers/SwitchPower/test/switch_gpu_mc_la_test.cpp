// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include "../SwitchGpuMcLa.h"

namespace {
struct MockMcRegs {
    std::array<uint32_t, 1024> values{};
    unsigned writes = 0;

    struct Word {
        MockMcRegs *regs;
        unsigned index;

        operator uint32_t() const
        {
            return regs->values[index];
        }

        void operator=(uint32_t value)
        {
            regs->values[index] = value;
            ++regs->writes;
        }
    };

    Word operator[](unsigned index)
    {
        return {this, index};
    }
};

std::string readText(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

TEST(SwitchGpuMcLa, AllowanceMatchesL4tTegra21xScalingAcrossRates)
{
    EXPECT_EQ(switch_mc::dramKhzToEmcMhz(2133000), 1066u);
    EXPECT_EQ(switch_mc::dramKhzToEmcMhz(1600000), 800u);
    EXPECT_EQ(switch_mc::dramKhzToEmcMhz(1331200), 665u);
    EXPECT_EQ(switch_mc::dramKhzToEmcMhz(816000), 408u);
    EXPECT_EQ(switch_mc::dramKhzToEmcMhz(204000), 102u);

    const auto at2133 = switch_mc::gpuMcPlan(2133000);
    EXPECT_EQ(at2133.gpusrd, 19u);
    EXPECT_EQ(at2133.gpuswr, 96u);
    EXPECT_EQ(at2133.ptsaMin, 0x3eu);
    EXPECT_EQ(at2133.ptsaMax, 0u);

    const auto at1600 = switch_mc::gpuMcPlan(1600000);
    EXPECT_EQ(at1600.gpusrd, 25u);
    EXPECT_EQ(at1600.gpuswr, 128u);
    EXPECT_EQ(at1600.ptsaMin, 0x3eu);
    EXPECT_EQ(at1600.ptsaMax, 0u);

    const auto at1331 = switch_mc::gpuMcPlan(1331200);
    EXPECT_EQ(at1331.gpusrd, 30u);
    EXPECT_EQ(at1331.gpuswr, 154u);

    const auto at816 = switch_mc::gpuMcPlan(816000);
    EXPECT_EQ(at816.gpusrd, 49u);
    EXPECT_EQ(at816.gpuswr, 251u);

    const auto at204 = switch_mc::gpuMcPlan(204000);
    EXPECT_EQ(at204.gpusrd, 196u);
    EXPECT_EQ(at204.gpuswr, 255u);

    EXPECT_EQ(switch_mc::scaleAllowance(1u, 800u, 4000u), switch_mc::kLaMinValue);
    EXPECT_EQ(switch_mc::scaleAllowance(0u, 800u, 1066u), 0u);
    EXPECT_EQ(switch_mc::scaleAllowance(25u, 800u, 0u), 25u);
}

TEST(SwitchGpuMcLa, ProgramWritesGpu0Gpu2AndGkPtsaWhilePreservingGk2AndOtherRegs)
{
    MockMcRegs regs;
    regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4] = 0xaa00bb00u;
    regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4] = 0xcc00dd00u;
    regs.values[switch_mc::kMcGkPtsaRate / 4] = 0x123u;
    regs.values[switch_mc::kMcGkPtsaMin / 4] = 0x11u;
    regs.values[switch_mc::kMcGkPtsaMax / 4] = 0x22u;
    regs.values[switch_mc::kMcGk2PtsaRate / 4] = 0x456u;
    regs.values[switch_mc::kMcGk2PtsaMin / 4] = 0x3fu;
    regs.values[switch_mc::kMcGk2PtsaMax / 4] = 0x3fu;
    regs.values[switch_mc::kMcEmemArbOutstandingReq / 4] = 0x80000040u;
    regs.values[switch_mc::kMcPtsaGrantDecrement / 4] = 0x1040u;

    switch_mc::programGpuMc(regs, 1600000);
    EXPECT_EQ(regs.writes, 4u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4], 0xaa80bb19u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4], 0xcc80dd19u);
    EXPECT_EQ(regs.values[switch_mc::kMcGkPtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcGkPtsaMax / 4], 0u);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMin / 4], 0x3fu);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMax / 4], 0x3fu);
    EXPECT_EQ(regs.values[switch_mc::kMcGkPtsaRate / 4], 0x123u);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaRate / 4], 0x456u);
    EXPECT_EQ(regs.values[switch_mc::kMcEmemArbOutstandingReq / 4], 0x80000040u);
    EXPECT_EQ(regs.values[switch_mc::kMcPtsaGrantDecrement / 4], 0x1040u);

    switch_mc::programGpuMc(regs, 816000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4], 0xaafbbb31u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4], 0xccfbdd31u);

    switch_mc::programGpuMc(regs, 1331200);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4], 0xaa9abb1eu);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4], 0xcc9add1eu);

    switch_mc::programGpuMc(regs, 204000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4], 0xaaffbbc4u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4], 0xccffddc4u);

    switch_mc::programGpuMc(regs, 2133000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4], 0xaa60bb13u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4], 0xcc60dd13u);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMin / 4], 0x3fu);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMax / 4], 0x3fu);
}

TEST(SwitchGpuMcLa, InitClientPtsaAndRateScaledClientLaPreserveCalibratedBoundsAndRates)
{
    MockMcRegs regs;
    regs.values[switch_mc::kMcMllMpcorerPtsaRate / 4] = 0x100u;
    regs.values[switch_mc::kMcSmmuPtsaRate / 4] = 0x20u;
    regs.values[switch_mc::kMcFtopPtsaRate / 4] = 0x10u;
    regs.values[switch_mc::kMcPtsaGrantDecrement / 4] = 0x1555u;

    switch_mc::initClientMcPtsa(regs);
    EXPECT_EQ(regs.values[switch_mc::kMcRing2PtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcRing2PtsaMax / 4], 0u);
    EXPECT_EQ(regs.values[switch_mc::kMcMllMpcorerPtsaMin / 4], 0x3cu);
    EXPECT_EQ(regs.values[switch_mc::kMcMllMpcorerPtsaMax / 4], 0x04u);
    EXPECT_EQ(regs.values[switch_mc::kMcSmmuPtsaMin / 4], 0x01u);
    EXPECT_EQ(regs.values[switch_mc::kMcSmmuPtsaMax / 4], 0x01u);
    EXPECT_EQ(regs.values[switch_mc::kMcMsePtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcSdPtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcVicpcPtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcJpgPtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcGkPtsaMin / 4], 0x3eu);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMin / 4], 0x3fu);
    EXPECT_EQ(regs.values[switch_mc::kMcGk2PtsaMax / 4], 0x3fu);
    EXPECT_EQ(regs.values[switch_mc::kMcMllMpcorerPtsaRate / 4], 0x100u);
    EXPECT_EQ(regs.values[switch_mc::kMcSmmuPtsaRate / 4], 0x20u);
    EXPECT_EQ(regs.values[switch_mc::kMcFtopPtsaRate / 4], 0x10u);
    EXPECT_EQ(regs.values[switch_mc::kMcPtsaGrantDecrement / 4], 0x1555u);

    // Pre-calibrated non-zero BPMP bounds are left untouched.
    MockMcRegs bpmp;
    bpmp.values[switch_mc::kMcRing2PtsaMin / 4] = 0x3du;
    bpmp.values[switch_mc::kMcRing2PtsaMax / 4] = 0x02u;
    bpmp.values[switch_mc::kMcMllMpcorerPtsaMin / 4] = 0x3bu;
    bpmp.values[switch_mc::kMcMllMpcorerPtsaMax / 4] = 0x06u;
    bpmp.values[switch_mc::kMcSmmuPtsaMin / 4] = 0x02u;
    bpmp.values[switch_mc::kMcSmmuPtsaMax / 4] = 0x03u;
    bpmp.values[switch_mc::kMcGkPtsaMin / 4] = 0x3eu;
    bpmp.values[switch_mc::kMcGkPtsaMax / 4] = 0x00u;
    bpmp.values[switch_mc::kMcGk2PtsaMin / 4] = 0x3fu;
    bpmp.values[switch_mc::kMcGk2PtsaMax / 4] = 0x3fu;
    switch_mc::initClientMcPtsa(bpmp);
    EXPECT_EQ(bpmp.values[switch_mc::kMcRing2PtsaMin / 4], 0x3du);
    EXPECT_EQ(bpmp.values[switch_mc::kMcRing2PtsaMax / 4], 0x02u);
    EXPECT_EQ(bpmp.values[switch_mc::kMcMllMpcorerPtsaMin / 4], 0x3bu);
    EXPECT_EQ(bpmp.values[switch_mc::kMcMllMpcorerPtsaMax / 4], 0x06u);
    EXPECT_EQ(bpmp.values[switch_mc::kMcSmmuPtsaMin / 4], 0x02u);
    EXPECT_EQ(bpmp.values[switch_mc::kMcSmmuPtsaMax / 4], 0x03u);
    EXPECT_EQ(bpmp.values[switch_mc::kMcGk2PtsaMin / 4], 0x3fu);
    EXPECT_EQ(bpmp.values[switch_mc::kMcGk2PtsaMax / 4], 0x3fu);

    switch_mc::programClientMcLa(regs, 1600000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceMpcore0 / 4], 0x00800004u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvenc0 / 4], 0x00800023u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceVic0 / 4], 0x0080001au);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceSdmmca0 / 4], 0x00800049u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvdec0 / 4], 0x00800023u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvjpg0 / 4], 0x00800023u);

    switch_mc::programClientMcLa(regs, 816000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceMpcore0 / 4], 0x00fb0008u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvenc0 / 4], 0x00fb0045u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceVic0 / 4], 0x00fb0033u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceSdmmca0 / 4], 0x00fb008fu);

    switch_mc::programClientMcLa(regs, 2133000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceMpcore0 / 4], 0x00600003u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvenc0 / 4], 0x0060001au);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceVic0 / 4], 0x00600014u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceSdmmca0 / 4], 0x00600037u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvdec0 / 4], 0x0060001au);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceNvjpg0 / 4], 0x0060001au);

    switch_mc::programClientMcLa(regs, 204000);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceMpcore0 / 4], (255u << 16) | 31u);
    EXPECT_EQ(regs.values[switch_mc::kMcLatencyAllowanceSdmmca0 / 4], (255u << 16) | 255u);
}

TEST(SwitchGpuMcLa, CaptureReadsAllAuditRegisters)
{
    MockMcRegs regs;
    regs.values[switch_mc::kMcLatencyAllowanceGpu0 / 4] = 0x00800019u;
    regs.values[switch_mc::kMcLatencyAllowanceGpu20 / 4] = 0x00800019u;
    regs.values[switch_mc::kMcGkPtsaRate / 4] = 0x10u;
    regs.values[switch_mc::kMcGkPtsaMin / 4] = 0x3eu;
    regs.values[switch_mc::kMcGkPtsaMax / 4] = 0x00u;
    regs.values[switch_mc::kMcGk2PtsaRate / 4] = 0x20u;
    regs.values[switch_mc::kMcGk2PtsaMin / 4] = 0x3eu;
    regs.values[switch_mc::kMcGk2PtsaMax / 4] = 0x00u;
    regs.values[switch_mc::kMcEmemArbOutstandingReq / 4] = 0x800000c0u;
    regs.values[switch_mc::kMcEmemArbOutstandingReqRing3 / 4] = 0x80000040u;
    regs.values[switch_mc::kMcEmemArbOutstandingReqNiso / 4] = 0x80000080u;
    regs.values[switch_mc::kMcEmemArbMisc0 / 4] = 0x70000001u;
    regs.values[switch_mc::kMcEmemArbRing3Throttle / 4] = 0x001f001fu;
    regs.values[switch_mc::kMcEmemArbNisoThrottle / 4] = 0x00000000u;
    regs.values[switch_mc::kMcPtsaGrantDecrement / 4] = 0x1555u;

    const auto snap = switch_mc::captureGpuMc(regs);
    EXPECT_EQ(snap.gpu0, 0x00800019u);
    EXPECT_EQ(snap.gpu2, 0x00800019u);
    EXPECT_EQ(snap.gkRate, 0x10u);
    EXPECT_EQ(snap.gkMin, 0x3eu);
    EXPECT_EQ(snap.gkMax, 0x00u);
    EXPECT_EQ(snap.gk2Rate, 0x20u);
    EXPECT_EQ(snap.gk2Min, 0x3eu);
    EXPECT_EQ(snap.gk2Max, 0x00u);
    EXPECT_EQ(snap.outstandingReq, 0x800000c0u);
    EXPECT_EQ(snap.outstandingRing3, 0x80000040u);
    EXPECT_EQ(snap.outstandingNiso, 0x80000080u);
    EXPECT_EQ(snap.arbMisc0, 0x70000001u);
    EXPECT_EQ(snap.ring3Throttle, 0x001f001fu);
    EXPECT_EQ(snap.nisoThrottle, 0x00000000u);
    EXPECT_EQ(snap.grantDec, 0x1555u);
}

TEST(SwitchGpuMcLa, SwitchEmcWiresGpuMcSetupAndTransitions)
{
    const std::string emc = readText(SWITCH_EMC_CPP);
    EXPECT_NE(emc.find("#include \"SwitchGpuMcLa.h\""), std::string::npos);
    EXPECT_NE(emc.find("programGpuMc(khz[cur], true);"), std::string::npos);
    EXPECT_NE(emc.find("switch_mc::programGpuMc(mcRegs, dramKhz);"), std::string::npos);

    const std::string clk = readText(SWITCH_EMC_CLOCK_H);
    EXPECT_NE(clk.find("programGpuMc(khz[cur]);"), std::string::npos);
    EXPECT_NE(clk.find("self->programGpuMc(self->khz[self->cur]);"), std::string::npos);
    EXPECT_NE(clk.find("switch_mc::initClientMcPtsa(self->mcRegs);"), std::string::npos);

    const std::string fixed = readText(SWITCH_EMC_FIXED_H);
    EXPECT_NE(fixed.find("programGpuMc(now);"), std::string::npos);
}
}  // namespace
