// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <string>

#include "../ArmCpuAffinity.h"

namespace {

TEST(ArmCpuAffinity, MasksMpidrStatusBitsAndPreservesAffFields)
{
    EXPECT_EQ(armcpu::mpidrAffinity(0x80000000ULL), 0ULL);
    EXPECT_EQ(armcpu::mpidrAffinity(0x80000001ULL), 1ULL);
    EXPECT_EQ(armcpu::mpidrAffinity(0x80000002ULL), 2ULL);
    EXPECT_EQ(armcpu::mpidrAffinity(0x80000003ULL), 3ULL);
    EXPECT_EQ(armcpu::mpidrAffinity(0xc1000102ULL), 0x000102ULL);
    EXPECT_EQ(armcpu::mpidrAffinity(0xab80cdef01ULL), 0xab00cdef01ULL);
}

TEST(ArmCpuAffinity, RejectsRawMpidrWithRes1OrStatusBits)
{
    for (uint64_t cpu = 0; cpu < 4; ++cpu) {
        EXPECT_TRUE(armcpu::isCanonicalAffinity(cpu));
        EXPECT_FALSE(armcpu::isCanonicalAffinity(0x80000000ULL | cpu));
        EXPECT_FALSE(armcpu::isCanonicalAffinity(0x40000000ULL | cpu));
        EXPECT_FALSE(armcpu::isCanonicalAffinity(0x01000000ULL | cpu));
    }
    EXPECT_TRUE(armcpu::isCanonicalAffinity(0xff00ffffffULL));
    EXPECT_FALSE(armcpu::isCanonicalAffinity(0x00ff000000ULL));
}

TEST(ArmCpuAffinity, FlowCtrlOffsetsMatchTegra210Layout)
{
    EXPECT_EQ(armcpu::flowCtrlCpuCsrOffset(0), 0x08u);
    EXPECT_EQ(armcpu::flowCtrlCpuCsrOffset(1), 0x18u);
    EXPECT_EQ(armcpu::flowCtrlCpuCsrOffset(2), 0x20u);
    EXPECT_EQ(armcpu::flowCtrlCpuCsrOffset(3), 0x28u);

    EXPECT_EQ(armcpu::flowCtrlCpuHaltOffset(0), 0x00u);
    EXPECT_EQ(armcpu::flowCtrlCpuHaltOffset(1), 0x14u);
    EXPECT_EQ(armcpu::flowCtrlCpuHaltOffset(2), 0x1cu);
    EXPECT_EQ(armcpu::flowCtrlCpuHaltOffset(3), 0x24u);
}

TEST(ArmCpuAffinity, FormatsFullAndPartialTimeoutSnapshotsSafely)
{
    armcpu::SmpStartTimeoutSnapshot snap;
    snap.hasSmp = true;
    snap.psciRc = 0;
    snap.step = 8;
    snap.fail = 0;
    snap.hasAffinityInfo = true;
    snap.affinityInfo = 2;
    snap.hasRecord = true;
    snap.stage = 255;
    snap.error = 256;
    snap.esr = 0x96000004ULL;
    snap.elr = 0x80123456ULL;
    snap.far = 0xdeadbeefULL;
    snap.sctlr = 0x30d00800ULL;
    snap.hasSoc = true;
    snap.pmcPwrgateStatus = 0xc201u;
    snap.flowCsr = 0x1u;
    snap.flowHalt = 0x48000000u;
    snap.carCpuCmplxStatus = 0xdu;
    snap.carCclkgBurst = 0x20004444u;

    char full[384] = {};
    armcpu::formatSmpTimeoutDetail(snap, full, sizeof(full));
    EXPECT_EQ(std::string(full),
              "; smp rc=0 step=8 fail=0 aff=2 stg=255 err=256 esr=0x96000004 elr=0x80123456 far=0xdeadbeef "
              "sctlr=0x30d00800; soc pg=0xc201 fc=0x1/0x48000000 car=0xd/0x20004444");

    snap.hasAffinityInfo = false;
    snap.hasRecord = false;
    snap.hasSoc = false;
    snap.psciRc = -1002;
    char minimal[128] = {};
    armcpu::formatSmpTimeoutDetail(snap, minimal, sizeof(minimal));
    EXPECT_EQ(std::string(minimal), "; smp rc=-1002 step=8 fail=0");

    char tiny[12] = {};
    armcpu::formatSmpTimeoutDetail(snap, tiny, sizeof(tiny));
    EXPECT_EQ(tiny[sizeof(tiny) - 1], '\0');
    EXPECT_EQ(std::string(tiny), "; smp rc=-1");

    armcpu::formatSmpTimeoutDetail(snap, nullptr, 16);
    armcpu::formatSmpTimeoutDetail(snap, tiny, 0);
}

}  // namespace
