// XNU takes ml_processor_info_t's powergate_latency as cpu_idle_latency (both trees' machine_routines.c), and
// ml_delay_should_spin() spins short IODelay() calls shorter than cpu_idle_latency instead of timer-sleeping.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <regex>
#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(ArmCpuSource, RegistersEachCoreWithShortSpinLatency)
{
    const std::string source = SourceText("../ArmCpu.cpp");
    EXPECT_THAT(source, HasSubstr("ml_processor_register(&info"));
    const std::regex latency(R"(info\.powergate_latency = 25000;)");
    EXPECT_EQ(std::distance(std::sregex_iterator(source.begin(), source.end(), latency), std::sregex_iterator()), 2);
}

TEST(ArmCpuSource, UsesMmioHelpersEventWaitsAndAtomics)
{
    const std::string cpu = SourceText("../ArmCpu.cpp");
    const std::string idle = SourceText("../ArmCpuIdle.cpp");

    EXPECT_THAT(cpu, Not(HasSubstr("*reinterpret_cast<volatile uint8_t *>")));
    EXPECT_THAT(idle, Not(HasSubstr("*reinterpret_cast<volatile uint8_t *>")));
    EXPECT_THAT(Body(cpu, "void ArmCpu::registerPmuInterrupt()"), HasSubstr("switch_mmio_read8("));

    const std::string claim = Body(idle, "bool claimTimers(");
    EXPECT_THAT(claim, HasSubstr("switch_mmio_read8("));
    const size_t readPos = claim.find("switch_mmio_read8(");
    const size_t enablePos = claim.find("nub->enableInterrupt(0)");
    ASSERT_NE(readPos, std::string::npos);
    ASSERT_NE(enablePos, std::string::npos);
    EXPECT_LT(readPos, enablePos);
    EXPECT_THAT(claim, HasSubstr("disableInterrupt(0)"));
    EXPECT_THAT(claim, HasSubstr("unregisterInterrupt(0)"));

    EXPECT_THAT(Body(cpu, "void ArmCpu::drainPending()"), HasSubstr("cpu->release();"));
    EXPECT_THAT(Body(cpu, "bool ArmCpu::start("), HasSubstr("__atomic_load_n(&gBootRegistered, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(Body(cpu, "void ArmCpu::otherInterrupt("),
                HasSubstr("__atomic_add_fetch(&armcpu_spi_unhandled, 1u, __ATOMIC_RELAXED)"));

    const std::string observe = Body(cpu, "void ArmCpu::observeThread(");
    const std::string observeAll = Body(cpu, "void ArmCpu::observeAllThread(");
    EXPECT_THAT(observe, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(observeAll, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(observe, HasSubstr("clock_interval_to_deadline("));
    EXPECT_THAT(observeAll, HasSubstr("clock_interval_to_deadline("));
    EXPECT_THAT(observe, HasSubstr("assert_wait_deadline("));
    EXPECT_THAT(observeAll, HasSubstr("assert_wait_deadline("));
    EXPECT_THAT(observe, HasSubstr("thread_wakeup("));
    EXPECT_THAT(Body(cpu, "void ArmCpu::startThread("), HasSubstr("thread_wakeup("));
    EXPECT_THAT(Body(cpu, "static void gicV2IpiObserved("), HasSubstr("thread_wakeup("));
}

TEST(ArmCpuSource, TunesA57AndMselectAcrossBootSecondaryC7AndSc7WithoutHotPathLogs)
{
    const std::string cpu = SourceText("../ArmCpu.cpp");
    const std::string idle = SourceText("../ArmCpuIdle.cpp");
    const std::string tune = SourceText("../ArmCpuTune.cpp");

    EXPECT_THAT(Body(cpu, "bool ArmCpu::start("), HasSubstr("armcpu::tune::initBoot("));
    EXPECT_THAT(Body(cpu, "void ArmCpu::initCPU("), HasSubstr("armcpu::tune::applyCore("));
    const std::string resume = Body(cpu, "void ArmCpu::resumeCPU()");
    EXPECT_THAT(resume, HasSubstr("armcpu::tune::applyCore("));
    EXPECT_THAT(resume, HasSubstr("armcpu::tune::restoreMselect("));
    EXPECT_THAT(Body(idle, "void resumed("), HasSubstr("armcpu::tune::applyCore("));

    EXPECT_THAT(tune, HasSubstr("switch_boot_flag(\"switch-no-a57-tune\")"));
    EXPECT_THAT(tune, Not(HasSubstr("*reinterpret_cast<volatile")));
    EXPECT_THAT(Body(tune, "void applyCore()"), Not(HasSubstr("IOLog")));
    EXPECT_THAT(Body(tune, "void restoreMselect()"), Not(HasSubstr("IOLog")));
    EXPECT_THAT(Body(tune, "bool applyCoreRegisters("), Not(HasSubstr("IOLog")));
    EXPECT_THAT(Body(tune, "void applyMselectRegisters("), Not(HasSubstr("IOLog")));
}

TEST(ArmCpuSource, Sc7EntryAbortAndXnu12377BootInvariantsHold)
{
    const std::string cpu = SourceText("../ArmCpu.cpp");

    const std::string start = Body(cpu, "bool ArmCpu::start(");
    EXPECT_LT(start.find("setCPUNumber(logicalId);"), start.find("ml_processor_register(&info"));
    EXPECT_THAT(start, HasSubstr("if (getCPUState() != kIOCPUStateRunning)"));

    const std::string finish = Body(cpu, "bool ArmCpu::finishSecondary()");
    EXPECT_LT(finish.find("setCPUNumber(logicalId);"), finish.find("ml_processor_register(&info"));

    const std::string quiesce = Body(cpu, "void ArmCpu::quiesceCPU()");
    EXPECT_THAT(quiesce, HasSubstr("write32(dist, 0x280, 1U << 27);"));
    EXPECT_THAT(quiesce, HasSubstr("write32(dist, 0xf10, 0xffU);"));
    EXPECT_THAT(quiesce, HasSubstr("__atomic_store_n(&armcpu_gic_targets[logicalId], 0U, __ATOMIC_RELEASE);"));

    const std::string resume = Body(cpu, "void ArmCpu::resumeCPU()");
    EXPECT_THAT(resume, HasSubstr("publishGicTarget(logicalId, gicV2TargetBit);"));

    const std::string psci = Body(cpu, "static void psciSleep(");
    EXPECT_THAT(psci, Not(HasSubstr("switch_power_trail_mark_now(")));
    EXPECT_THAT(psci, HasSubstr("switch_suspend_sc7_aborted()"));
    EXPECT_THAT(psci, HasSubstr("switch_cpu_abort_sleep();"));

    const std::string startCpu = Body(cpu, "kern_return_t ArmCpu::startCPU(");
    EXPECT_LT(startCpu.find("if (result != 0)"), startCpu.find("&armcpu_smp_step[logicalId]"));

    const std::string complete = Body(cpu, "static void completeCpuInit()");
    EXPECT_THAT(complete, HasSubstr("__atomic_exchange_n(&gCpuInitStarted, true, __ATOMIC_ACQ_REL)"));
    EXPECT_THAT(complete, HasSubstr("ml_cpu_init_completed();"));
    EXPECT_THAT(complete, HasSubstr("IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);"));
    EXPECT_LT(complete.find("ml_cpu_init_completed();"), complete.find("gCpuInitCompleted"));

    const std::string observeAll = Body(cpu, "void ArmCpu::observeAllThread(");
    EXPECT_LT(observeAll.find("completeCpuInit();"), observeAll.find("armcpu_idle_start();"));
    EXPECT_THAT(start, HasSubstr("completeCpuInit();"));

    const std::string sleepEnable = Body(cpu, "extern \"C\" int armcpu_system_sleep_enable(");
    EXPECT_THAT(sleepEnable, HasSubstr("gCpuInitCompleted"));
}

TEST(ArmCpuSource, StoresCanonicalMpidrAffinityAndFailsLoudlyOnSc7Resume)
{
    const std::string cpu = SourceText("../ArmCpu.cpp");

    EXPECT_THAT(cpu, Not(HasSubstr("\"mrs %0, mpidr_el1\" : \"=r\"(affinity)")));
    EXPECT_THAT(Body(cpu, "bool ArmCpu::prepareGicV2Local()"), HasSubstr("affinity = readAffinity();"));
    EXPECT_THAT(Body(cpu, "bool ArmCpu::wakeRedistributor("), HasSubstr("affinity = readAffinity();"));
    EXPECT_THAT(Body(cpu, "bool ArmCpu::start("), HasSubstr("affinity = armcpu::mpidrAffinity(physical);"));
    EXPECT_THAT(Body(cpu, "static bool qualifyNativePsci("), HasSubstr("armcpu::isCanonicalAffinity(target)"));

    const std::string startCpu = Body(cpu, "kern_return_t ArmCpu::startCPU(");
    EXPECT_THAT(startCpu, HasSubstr("resume start failed (-1001)"));
    EXPECT_THAT(startCpu, HasSubstr("resume start failed (-1002)"));
    EXPECT_THAT(startCpu, HasSubstr("resume start failed (-1003)"));
    EXPECT_THAT(startCpu, HasSubstr("resume start failed (-1004)"));
    EXPECT_THAT(startCpu, HasSubstr("resume PSCI CPU_ON failed"));
}

TEST(ArmCpuSource, ProcessorStartTimeoutCarriesReleaseSafeDiagnostics)
{
    const std::string cpu = SourceText("../ArmCpu.cpp");
    const std::string describe = Body(cpu, "extern \"C\" void armcpu_smp_timeout_describe(");
    EXPECT_THAT(describe, HasSubstr("invalidateSecondaryStatus(record)"));
    EXPECT_THAT(describe, HasSubstr("armcpu::formatSmpTimeoutDetail("));
    EXPECT_THAT(describe, HasSubstr("armcpu::flowCtrlCpuCsrOffset(cpu)"));

    for (const char *tree : {"xnu-12377.121.6", "xnu-10063.141.1"}) {
        const std::string proc = SourceText(std::string("../../../kernel/") + tree + "/osfmk/kern/processor.c");
        const std::string armCpuC = SourceText(std::string("../../../kernel/") + tree + "/osfmk/arm64/cpu.c");
        EXPECT_THAT(Body(proc, "processor_wait_for_start("), HasSubstr("switch_cpu_start_timeout_describe(")) << tree;
        const std::string helper = Body(armCpuC, "switch_cpu_start_timeout_describe(");
        EXPECT_THAT(helper, HasSubstr("armcpu_smp_timeout_describe(")) << tree;
        EXPECT_THAT(helper, HasSubstr("cpu_sleep_token")) << tree;
    }
}
