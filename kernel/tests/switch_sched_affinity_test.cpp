// <switch/sched_affinity.h> on the host: IPI deduplication, equal-priority first-timeslice suppression,
// warm last-CPU preference, UI-warm idle core filtering, and bounded steal deferral, plus source guards
// checking both XNU trees wire every hook.
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "bazel/testing/source_text.h"
#include "switch/sched_affinity.h"

namespace {
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

constexpr int kFgPri = 47;
constexpr uint64_t kUs = 19u;

TEST(SwitchSchedAffinity, DeduplicatesRedundantPreemptIpisToRunningCores)
{
    EXPECT_FALSE(switch_sched_ipi_redundant(true, true, true, true, false));
    EXPECT_FALSE(switch_sched_ipi_redundant(false, false, true, true, false));
    EXPECT_FALSE(switch_sched_ipi_redundant(false, true, false, false, false));

    EXPECT_TRUE(switch_sched_ipi_redundant(false, true, true, false, true));
    EXPECT_TRUE(switch_sched_ipi_redundant(false, true, true, true, true));

    EXPECT_TRUE(switch_sched_ipi_redundant(false, true, false, true, false));
    EXPECT_FALSE(switch_sched_ipi_redundant(false, true, false, true, true));
}

TEST(SwitchSchedAffinity, SuppressesEqualPriorityFirstTimesliceIpiStorms)
{
    EXPECT_TRUE(switch_sched_should_ipi_running(32, 31, true, false, false, false, false, false));
    EXPECT_FALSE(switch_sched_should_ipi_running(30, 31, true, false, false, false, false, false));

    EXPECT_FALSE(switch_sched_should_ipi_running(31, 31, true, false, false, false, false, false));
    EXPECT_FALSE(switch_sched_should_ipi_running(47, 47, true, false, false, false, true, true));

    EXPECT_TRUE(switch_sched_should_ipi_running(31, 31, false, false, false, false, false, false));
    EXPECT_TRUE(switch_sched_should_ipi_running(31, 31, true, true, false, false, false, false));
    EXPECT_TRUE(switch_sched_should_ipi_running(31, 31, true, false, true, false, false, false));
    EXPECT_TRUE(switch_sched_should_ipi_running(31, 31, true, false, false, true, false, false));
    EXPECT_TRUE(switch_sched_should_ipi_running(47, 47, true, false, false, false, true, false));
}

TEST(SwitchSchedAffinity, PrefersWarmLastCpuWithoutPreemptingForegroundOrUiPeers)
{
    EXPECT_TRUE(switch_sched_prefer_last_cpu(true, false, 54, 31, true, false, true, kFgPri));
    EXPECT_TRUE(switch_sched_prefer_last_cpu(true, false, 47, 31, true, false, true, kFgPri));
    EXPECT_FALSE(switch_sched_prefer_last_cpu(true, false, 47, 31, false, false, true, kFgPri));

    EXPECT_TRUE(switch_sched_prefer_last_cpu(true, false, 47, 31, false, false, false, kFgPri));
    EXPECT_TRUE(switch_sched_prefer_last_cpu(true, false, 54, 31, true, false, false, kFgPri));
    EXPECT_FALSE(switch_sched_prefer_last_cpu(true, false, 31, 20, false, false, false, kFgPri));

    EXPECT_FALSE(switch_sched_prefer_last_cpu(true, false, 54, 47, true, false, false, kFgPri));
    EXPECT_FALSE(switch_sched_prefer_last_cpu(true, false, 54, 31, true, true, false, kFgPri));
    EXPECT_FALSE(switch_sched_prefer_last_cpu(true, true, 54, 31, true, false, false, kFgPri));
    EXPECT_FALSE(switch_sched_prefer_last_cpu(false, false, 54, 31, true, false, false, kFgPri));
}

TEST(SwitchSchedAffinity, FiltersBackgroundWakeupsOffUiWarmIdleCoresWithFallback)
{
    constexpr uint64_t kHold = 16667u * kUs;
    EXPECT_FALSE(switch_sched_cpu_ui_warm(0u, 1000u * kUs, kHold));
    EXPECT_TRUE(switch_sched_cpu_ui_warm(1000u * kUs, 1000u * kUs + kHold - 1u, kHold));
    EXPECT_FALSE(switch_sched_cpu_ui_warm(1000u * kUs, 1000u * kUs + kHold, kHold));

    const uint64_t idle = 0b1111u;
    const uint64_t uiWarm = 0b0100u;
    EXPECT_EQ(switch_sched_filter_idle_map(idle, uiWarm, false, 31, kFgPri), 0b1011u);
    EXPECT_EQ(switch_sched_filter_idle_map(idle, uiWarm, false, 47, kFgPri), idle);
    EXPECT_EQ(switch_sched_filter_idle_map(idle, uiWarm, true, 31, kFgPri), idle);
    EXPECT_EQ(switch_sched_filter_idle_map(uiWarm, uiWarm, false, 31, kFgPri), uiWarm);
}

TEST(SwitchSchedAffinity, DefersStealingWithinGraceWindowAndNeverBeyond)
{
    constexpr uint64_t kGrace = 40u * kUs;
    constexpr uint64_t kEnq = 10000u * kUs;
    constexpr uint64_t kFresh = kEnq + 10u * kUs;
    constexpr uint64_t kExpired = kEnq + kGrace;

    EXPECT_TRUE(switch_sched_defer_steal(1, 0, 2, true, false, 0, 47, 81, false, true, 1, kFresh, kEnq, kGrace));
    EXPECT_FALSE(switch_sched_defer_steal(1, 0, 2, true, false, 0, 47, 81, false, true, 1, kExpired, kEnq, kGrace));
    EXPECT_FALSE(switch_sched_defer_steal(0, 0, 2, true, false, 0, 47, 81, false, true, 1, kFresh, kEnq, kGrace));

    EXPECT_TRUE(switch_sched_defer_steal(1, 3, 2, false, true, 20, 47, 81, false, true, 2, kFresh, kEnq, kGrace));
    EXPECT_FALSE(switch_sched_defer_steal(1, 3, 2, false, true, 47, 31, 81, false, true, 2, kFresh, kEnq, kGrace));
    EXPECT_TRUE(switch_sched_defer_steal(1, 2, 2, false, true, 31, 20, 54, true, true, 2, kFresh, kEnq, kGrace));

    EXPECT_TRUE(switch_sched_defer_steal(3, 2, 2, false, true, 31, 0, 54, true, false, 1, kFresh, kEnq, kGrace));
    EXPECT_FALSE(switch_sched_defer_steal(3, 2, 2, false, true, 31, 0, 54, true, false, 2, kFresh, kEnq, kGrace));
    EXPECT_FALSE(switch_sched_defer_steal(3, 2, 2, false, true, 54, 0, 54, true, false, 1, kFresh, kEnq, kGrace));
}

TEST(SwitchSchedAffinity, BothXnuTreesWireIpiAffinityAndInteractiveIdleHooks)
{
    for (const char *tree : {"../xnu-10063.141.1", "../xnu-12377.121.6"}) {
        SCOPED_TRACE(tree);
        const std::string sp = SourceText(std::string(tree) + "/osfmk/kern/sched_prim.c");
        EXPECT_TRUE(CodeText(sp).has("#include <switch/sched_affinity.h>"));

        const CodeText ipi(Block(sp, "sched_ipi_action("));
        EXPECT_TRUE(ipi.has("switch_sched_ipi_redundant("));

        const CodeText setrun(Block(sp, "processor_setrun("));
        EXPECT_TRUE(setrun.has("switch_sched_should_ipi_running("));

        const CodeText choose(Block(sp, "\nchoose_processor("));
        EXPECT_TRUE(choose.has("switch_sched_prefer_last_cpu("));
        EXPECT_TRUE(choose.has("switch_sched_filter_idle_map("));

        const CodeText csw(Block(sp, "\ncsw_check("));
        EXPECT_TRUE(csw.has("SCHED_IPI_EVENT_REBALANCE"));

        const std::string clutch = SourceText(std::string(tree) + "/osfmk/kern/sched_clutch.c");
        EXPECT_TRUE(CodeText(clutch).has("#include <switch/sched_affinity.h>"));
        EXPECT_TRUE(CodeText(clutch).has("switch_sched_defer_steal("));

        const std::string sfi = SourceText(std::string(tree) + "/osfmk/kern/sfi.c");
        const CodeText setWin(Block(sfi, "\nswitch_sfi_set_windows("));
        EXPECT_TRUE(setWin.has("switch_idle_set_interactive("));
    }
}

}  // namespace
