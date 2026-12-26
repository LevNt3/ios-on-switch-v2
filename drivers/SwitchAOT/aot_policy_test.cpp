// SPDX-License-Identifier: GPL-2.0-only
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "aot_policy.h"
#include "bazel/testing/source_text.h"

namespace {

struct switch_aot_cpu_ticks MakeCpu(uint32_t user, uint32_t sys, uint32_t idle, uint32_t nice)
{
    struct switch_aot_cpu_ticks t = {};
    t.ticks[0] = user;
    t.ticks[1] = sys;
    t.ticks[SWITCH_AOT_CPU_STATE_IDLE] = idle;
    t.ticks[3] = nice;
    return t;
}

TEST(SwitchAotPolicy, BootGraceAndBurstDelays)
{
    const auto cfg = switch_aot_policy_default_config();

    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 10000u, 0u), 80000u);
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 10000u, 5000u), 80000u);

    // Near the end of boot grace, a foreground launch burst still gets the full settle window.
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 87000u, 2000u), cfg.launch_settle_ms);
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 87000u, 0u), 3000u);

    // Post-boot: idle gap triggers launch settle; back-to-back misses use inter-miss pacing.
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 120000u, cfg.idle_burst_gap_ms), cfg.launch_settle_ms);
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 120000u, cfg.idle_burst_gap_ms - 1u), cfg.inter_miss_pace_ms);
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(&cfg, 120000u, 0u), cfg.inter_miss_pace_ms);
    EXPECT_EQ(switch_aot_policy_initial_delay_ms(nullptr, 0u, 0u), 0u);
}

TEST(SwitchAotPolicy, CpuDeltaHandles32BitWrap)
{
    const auto before = MakeCpu(UINT32_MAX - 9u, 100u, UINT32_MAX - 39u, 50u);
    const auto after = MakeCpu(10u, 105u, 40u, 50u);

    uint64_t busy = 0;
    uint64_t total = 0;
    switch_aot_policy_cpu_delta(&before, &after, &busy, &total);
    EXPECT_EQ(busy, 25u);
    EXPECT_EQ(total, 105u);
}

TEST(SwitchAotPolicy, QuietThresholdsForCpuAndVm)
{
    const auto cfg = switch_aot_policy_default_config();
    const auto cpu0 = MakeCpu(100u, 50u, 1000u, 10u);
    const auto cpu_edge_quiet = MakeCpu(300u, 100u, 1750u, 10u);  // 250 busy / 1000 total = 250 permille
    const auto cpu_edge_busy = MakeCpu(301u, 100u, 1749u, 10u);   // 251 busy / 1000 total = 251 permille

    const struct switch_aot_vm_sample vm0 = {1000u, 200u, 300u};
    const struct switch_aot_vm_sample vm_quiet = {1032u, 232u, 332u};
    const struct switch_aot_vm_sample vm_high_pageins = {1033u, 200u, 300u};
    const struct switch_aot_vm_sample vm_high_comp = {1000u, 240u, 325u};

    EXPECT_TRUE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu_edge_quiet, true, &vm0, &vm_quiet));
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu_edge_busy, true, &vm0, &vm_quiet));
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu_edge_quiet, true, &vm0, &vm_high_pageins));
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu_edge_quiet, true, &vm0, &vm_high_comp));

    // Identical CPU counters (e.g. rate-limited cached sample) are treated as not quiet.
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu0, true, &vm0, &vm_quiet));
}

TEST(SwitchAotPolicy, SensorFailureAndCounterSafety)
{
    const auto cfg = switch_aot_policy_default_config();
    const auto cpu0 = MakeCpu(0u, 0u, 0u, 0u);
    const auto cpu_busy = MakeCpu(90u, 10u, 0u, 0u);
    const struct switch_aot_vm_sample vm_hi = {500u, 500u, 500u};
    const struct switch_aot_vm_sample vm_lo = {100u, 100u, 100u};
    const struct switch_aot_vm_sample vm_overflow = {500u, UINT64_MAX, UINT64_MAX};

    // Both sensors unavailable falls back to quiet so pacing alone still permits progress.
    EXPECT_TRUE(switch_aot_policy_sample_is_quiet(&cfg, false, nullptr, nullptr, false, nullptr, nullptr));

    // Single working sensor still enforces its own threshold.
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, true, &cpu0, &cpu_busy, false, nullptr, nullptr));
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, false, nullptr, nullptr, true, &vm_lo, &vm_hi));

    // Backward VM counters clamp to zero; saturating compression sum does not wrap.
    EXPECT_TRUE(switch_aot_policy_sample_is_quiet(&cfg, false, nullptr, nullptr, true, &vm_hi, &vm_lo));
    EXPECT_FALSE(switch_aot_policy_sample_is_quiet(&cfg, false, nullptr, nullptr, true, &vm_lo, &vm_overflow));
}

TEST(SwitchAotPolicy, ExponentialBackoffCapsAtMax)
{
    const auto cfg = switch_aot_policy_default_config();

    uint64_t b = switch_aot_policy_next_backoff_ms(&cfg, 0u);
    EXPECT_EQ(b, 2000u);
    b = switch_aot_policy_next_backoff_ms(&cfg, b);
    EXPECT_EQ(b, 4000u);
    b = switch_aot_policy_next_backoff_ms(&cfg, b);
    EXPECT_EQ(b, 8000u);
    b = switch_aot_policy_next_backoff_ms(&cfg, b);
    EXPECT_EQ(b, 8000u);
    EXPECT_EQ(switch_aot_policy_next_backoff_ms(&cfg, UINT64_MAX), 8000u);
    EXPECT_EQ(switch_aot_policy_next_backoff_ms(nullptr, 0u), 0u);
}

TEST(SwitchAotDaemonSource, BackgroundPriorityQuietWindowAndZeroCopyGuards)
{
    const std::string aotd = switch_ios::test::SourceText("aotd.c");
    const auto main_body = switch_ios::test::Block(aotd, "int main(void)");
    EXPECT_TRUE(main_body.has("setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG)"));
    EXPECT_FALSE(main_body.has("setpriority(PRIO_DARWIN_BG,"));
    EXPECT_TRUE(main_body.has("setpriority(PRIO_PROCESS, 0, PRIO_MAX)"));
    EXPECT_TRUE(main_body.before("wait_for_quiet_window(", "process_miss("));
    EXPECT_TRUE(main_body.before("process_miss(", "malloc_zone_pressure_relief("));

    const auto miss_body = switch_ios::test::Block(aotd, "static void process_miss(");
    EXPECT_TRUE(miss_body.has("map_binary_file("));
    EXPECT_TRUE(miss_body.has("MAP_PRIVATE | MAP_ANON"));
    EXPECT_FALSE(miss_body.has("malloc("));

    const auto write_body = switch_ios::test::Block(aotd, "static bool write_atomic_file(");
    EXPECT_TRUE(write_body.has("fcntl(fd, F_NOCACHE, 1)"));

    const switch_ios::test::CodeText plist(switch_ios::test::SourceText("com.brunostjohn.switch.aotd.plist"));
    EXPECT_TRUE(plist.has("<key>ProcessType</key><string>Background</string>"));
    EXPECT_TRUE(plist.has("<key>LowPriorityIO</key><true/>"));
    EXPECT_FALSE(plist.has("LowPriorityBackgroundIO"));
    EXPECT_TRUE(plist.has("<key>Nice</key><integer>20</integer>"));
}

}  // namespace
