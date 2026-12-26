// kits/SwitchIdle's state choice over a 19.2 MHz model clock, and the hooks that run it in both XNU trees.
#include "kits/SwitchIdle/switch_idle_governor.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

namespace {

constexpr uint64_t kMs = SWITCH_IDLE_TICKS_US(1000);
constexpr uint64_t kFrame = SWITCH_IDLE_TICKS_US(16667);
constexpr uint64_t kTmrMax = UINT64_C(1) << 29;

std::string Text(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

std::string Body(const std::string &source, const std::string &signature)
{
    const size_t at = source.find(signature);
    if (at == std::string::npos)
        return {};
    return source.substr(at, source.find("\n}\n", at) - at);
}

// One core's idle periods: each ends at its timer (`deadline` after it starts) or, sooner, at `woken`.
struct Core {
    uint64_t predicted = 0, now = 1'000 * kMs, frame_at = 0, lead = switch_idle_c7_lead(0, 0);
    unsigned c7 = 0, wfi = 0;

    uint32_t idle(uint64_t deadline, uint64_t woken = UINT64_MAX)
    {
        const uint64_t until = now + deadline;
        const uint32_t state = switch_idle_choose(predicted, now, until, frame_at);
        const uint64_t wake_at = state == SWITCH_IDLE_C7 ? switch_idle_c7_wake_at(until, lead) : until;
        const uint64_t end = woken < wake_at - now ? now + woken : wake_at;
        predicted = switch_idle_learn(predicted, end - now, switch_idle_timer_bound(end, wake_at));
        now = end;
        (state == SWITCH_IDLE_C7 ? c7 : wfi)++;
        return state;
    }
};

TEST(SwitchIdleGovernor, TheConsolesC7Numbers)
{
    EXPECT_EQ(SWITCH_IDLE_C7_RESIDENCY, 19200u);
    EXPECT_EQ(SWITCH_IDLE_C7_WAKE_LATENCY, 2496u);
    EXPECT_EQ(SWITCH_IDLE_FRAME_RESIDENCY, 640012u);
}

TEST(SwitchIdleGovernor, AQuietCoreLearnsC7WithinAFewPeriods)
{
    Core core;
    unsigned first = 0;
    for (unsigned i = 0; i < 20; ++i) {
        if (core.idle(100 * kMs) == SWITCH_IDLE_C7 && !first)
            first = i + 1;
    }
    EXPECT_GT(first, 0u);
    EXPECT_LE(first, 2u);
    EXPECT_EQ(core.c7, 20u - first + 1);
}

TEST(SwitchIdleGovernor, NeverC7BeforeTheBreakEven)
{
    Core core;
    core.predicted = 1000 * kMs;
    EXPECT_EQ(core.idle(SWITCH_IDLE_C7_RESIDENCY - 1), SWITCH_IDLE_WFI);
    EXPECT_EQ(core.idle(SWITCH_IDLE_C7_RESIDENCY), SWITCH_IDLE_C7);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, 50, 50, 0), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, 50, 10, 0), SWITCH_IDLE_WFI);
}

TEST(SwitchIdleGovernor, AnEarlyWakeTurnsC7OffAtOnce)
{
    Core core;
    core.predicted = 1000 * kMs;
    EXPECT_EQ(core.idle(100 * kMs, 200), SWITCH_IDLE_C7);
    EXPECT_EQ(core.predicted, 200u);
    for (unsigned i = 0; i < 50; ++i)
        EXPECT_EQ(core.idle(100 * kMs, kMs / 2), SWITCH_IDLE_WFI) << i;
}

TEST(SwitchIdleGovernor, TheRestOfAPeriodAfterAnEarlyC7WakeKeepsThePrediction)
{
    Core core;
    core.predicted = 1000 * kMs;
    const uint64_t before = core.predicted;
    core.idle(SWITCH_IDLE_C7_WAKE_LATENCY);
    EXPECT_GE(core.predicted, before);
}

TEST(SwitchIdleGovernor, ACoreInEveryFrameStaysInWfiWhileFramesFlow)
{
    Core core;
    for (unsigned i = 0; i < 600; ++i) {
        core.frame_at = core.now;
        core.idle(100 * kMs, kFrame - 4 * kMs);
        core.now += 4 * kMs;
    }
    EXPECT_EQ(core.c7, 0u);
}

// The frame core (ArmGIC's frameTarget: DC A, GPU stall/nonstall, host1x syncpoint all on the last core) from a cold
// start: per refresh period a V_BLANK wake and a GPU-done wake `gpu` later, each handled for `work`, the frame line
// noted only once the wake has happened (switch_idle_note_frame runs in the interrupt). Counts the frame lines that
// found the core in C7.
struct FrameCore : Core {
    unsigned frameWakes = 0;

    void line(uint64_t gap, uint64_t work)
    {
        const bool c7 = idle(1000 * kMs, gap) == SWITCH_IDLE_C7;
        frameWakes += c7 ? 1 : 0;
        frame_at = now;
        now += work;
    }

    void frames(unsigned count, uint64_t period, uint64_t gpu, uint64_t work)
    {
        for (unsigned i = 0; i < count; ++i) {
            line(period - gpu - work, work);
            line(gpu - work, work);
        }
    }
};

TEST(SwitchIdleGovernor, OnlyTheFirstFrameLineAfterAQuietSpellFindsTheFrameCoreInC7)
{
    constexpr uint64_t kWork = SWITCH_IDLE_TICKS_US(60);
    for (const uint64_t period : {SWITCH_IDLE_TICKS_US(8333), kFrame, SWITCH_IDLE_TICKS_US(20833),
                                  SWITCH_IDLE_TICKS_US(25000), SWITCH_IDLE_TICKS_US(33333)}) {
        FrameCore core;
        core.predicted = 2000 * kMs;
        core.frames(600, period, period * 3 / 5, kWork);
        EXPECT_EQ(core.frameWakes, 1u) << period;
        EXPECT_EQ(core.c7, 1u) << period;
    }
}

TEST(SwitchIdleGovernor, TheFrameCoreAtSixtyHertzWithOnlyVblankNeverPowersDown)
{
    FrameCore core;
    core.predicted = 2000 * kMs;
    for (unsigned i = 0; i < 600; ++i)
        core.line(kFrame - SWITCH_IDLE_TICKS_US(60), SWITCH_IDLE_TICKS_US(60));
    EXPECT_EQ(core.frameWakes, 1u);
}

TEST(SwitchIdleGovernor, BelowThirtyHertzTheFrameCorePowersDownBetweenFrames)
{
    FrameCore core;
    core.predicted = 2000 * kMs;
    constexpr uint64_t kPeriod24 = SWITCH_IDLE_TICKS_US(41667);
    for (unsigned i = 0; i < 240; ++i)
        core.line(kPeriod24 - SWITCH_IDLE_TICKS_US(60), SWITCH_IDLE_TICKS_US(60));
    EXPECT_GT(core.frameWakes, 200u);
}

TEST(SwitchIdleGovernor, AC7ExitCostsUnderOnePercentOfAFrame)
{
    EXPECT_EQ(SWITCH_IDLE_C7_WAKE_LATENCY * 1000 / kFrame, 7u);
}

TEST(SwitchIdleGovernor, OnlyATimerEndedC7ExitIsMeasured)
{
    const uint64_t wakeAt = 500 * kMs;
    EXPECT_EQ(switch_idle_c7_exit(wakeAt - kMs, wakeAt), 0u);
    EXPECT_EQ(switch_idle_c7_exit(wakeAt, wakeAt), 0u);
    EXPECT_EQ(switch_idle_c7_exit(wakeAt + SWITCH_IDLE_TICKS_US(90), wakeAt), SWITCH_IDLE_TICKS_US(90));
    EXPECT_GT(switch_idle_c7_exit(wakeAt + SWITCH_IDLE_TICKS_US(140), wakeAt), SWITCH_IDLE_C7_WAKE_LATENCY);
}

TEST(SwitchIdleGovernor, AnIdleCoreStillTakesC7WhileFramesFlowElsewhere)
{
    Core core;
    for (unsigned i = 0; i < 20; ++i) {
        core.frame_at = core.now - kFrame;
        core.idle(250 * kMs);
    }
    EXPECT_GE(core.c7, 15u);
}

TEST(SwitchIdleGovernor, FramesStopAndTheGuardLiftsAfterTheWindow)
{
    const uint64_t now = 10'000 * kMs;
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 20 * kMs, now - 99 * kMs), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 20 * kMs, now - 101 * kMs), SWITCH_IDLE_C7);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 40 * kMs, now - kMs), SWITCH_IDLE_C7);
}

TEST(SwitchIdleGovernor, AFrameStampAheadOfNowStillBlocksC7)
{
    const uint64_t now = 10'000 * kMs;
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 20 * kMs, now), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 20 * kMs, now + 10), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 20 * kMs, now + 500 * kMs), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose(1000 * kMs, now, now + 40 * kMs, now + 10), SWITCH_IDLE_C7);
}

TEST(SwitchIdleGovernor, TheWakeTimerLeadsTheDeadlineByTheLead)
{
    for (const uint64_t lead : {SWITCH_IDLE_C7_WAKE_LATENCY, SWITCH_IDLE_C7_LEAD_MAX}) {
        for (const uint64_t deadline : {SWITCH_IDLE_C7_RESIDENCY, 5 * kMs, 100 * kMs, 27'000 * kMs}) {
            const uint64_t now = 77 * kMs;
            const uint64_t at = switch_idle_c7_wake_at(now + deadline, lead);
            const uint64_t ticks = switch_idle_timer_ticks(now, at, kTmrMax);
            EXPECT_EQ(now + ticks + lead, now + deadline) << deadline;
        }
    }
}

// Boot 15's C7 timer exits (SwitchPower lines): means of 79-129 us, the longest 428 us, and up to 585 of 1026 a window
// back after their deadline with the device tree's 130 us lead.
TEST(SwitchIdleGovernor, TheLeadFollowsTheLongestRecentExit)
{
    const uint64_t floor = SWITCH_IDLE_C7_WAKE_LATENCY;
    EXPECT_EQ(switch_idle_c7_lead(0, 0), floor);
    EXPECT_EQ(switch_idle_c7_lead(floor, SWITCH_IDLE_TICKS_US(428)), SWITCH_IDLE_TICKS_US(428));
    EXPECT_EQ(switch_idle_c7_lead(floor, 50 * kMs), SWITCH_IDLE_C7_LEAD_MAX);
    EXPECT_EQ(switch_idle_c7_lead(SWITCH_IDLE_TICKS_US(428), 0), SWITCH_IDLE_TICKS_US(428));

    uint64_t lead = switch_idle_c7_lead(floor, SWITCH_IDLE_TICKS_US(428));
    unsigned late = 0;
    std::mt19937 random(15);
    std::uniform_int_distribution<unsigned> exitUs(80, 430);
    for (unsigned i = 0; i < 1000; ++i) {
        const uint64_t exit = SWITCH_IDLE_TICKS_US(exitUs(random));
        late += exit > lead ? 1 : 0;
        lead = switch_idle_c7_lead(lead, exit);
        ASSERT_GE(lead, floor);
        ASSERT_LE(lead, SWITCH_IDLE_C7_LEAD_MAX);
    }
    EXPECT_LT(late, 80u);

    for (unsigned i = 0; i < 2000; ++i)
        lead = switch_idle_c7_lead(lead, SWITCH_IDLE_TICKS_US(90));
    EXPECT_EQ(lead, floor);
}

TEST(SwitchIdleGovernor, ADeadlineBeyondTheTimerWakesAtItsReach)
{
    EXPECT_EQ(switch_idle_timer_ticks(0, 120'000 * kMs, kTmrMax), kTmrMax);
    EXPECT_EQ(switch_idle_timer_ticks(500, 400, kTmrMax), 1u);
}

TEST(SwitchIdleGovernor, FrameCoreStaysInWfiWhileGpuIsActiveThenResumesC7)
{
    const uint64_t now = 10'000 * kMs;
    const uint64_t far = now + 200 * kMs;
    EXPECT_EQ(switch_idle_choose_core(1000 * kMs, now, far, 0, true, 1u, 0), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose_core(1000 * kMs, now, far, 0, true, 0u, now - kMs), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose_core(1000 * kMs, now, far, 0, true, 0u, now + 10), SWITCH_IDLE_WFI);
    EXPECT_EQ(switch_idle_choose_core(1000 * kMs, now, far, 0, true, 0u, now - SWITCH_IDLE_GPU_HOLD), SWITCH_IDLE_C7);
    EXPECT_EQ(switch_idle_choose_core(1000 * kMs, now, far, 0, false, 1u, now), SWITCH_IDLE_C7);
}

TEST(SwitchIdleHooks, BothTreesIdleAndResumeThroughTheHooks)
{
    for (const auto &[cpu, init] : {std::pair{CPU_10063, INIT_10063}, {CPU_12377, INIT_12377}}) {
        const std::string idle = Body(Text(cpu), "\ncpu_idle(void)\n");
        ASSERT_FALSE(idle.empty()) << cpu;
        EXPECT_NE(idle.find("#else\n\t\tswitch_idle_wfi(cpu_data_ptr);\n#endif"), std::string::npos) << cpu;
        EXPECT_EQ(idle.find("__builtin_arm_wfi()"), std::string::npos) << cpu;
        EXPECT_NE(Text(cpu).find("#include <switch/idle.h>\n"), std::string::npos) << cpu;

        const std::string resume = Body(Text(init), "\narm_init_idle_cpu(");
        ASSERT_FALSE(resume.empty()) << init;
        EXPECT_NE(resume.find("\tfiq_context_init(FALSE);\n\n\tswitch_idle_resumed(cpu_data_ptr);\n"
                              "\tcpu_idle_exit(TRUE);"),
                  std::string::npos)
            << init;
        EXPECT_NE(Text(init).find("#endif /* HIBERNATION */\n#include <switch/idle.h>\n"), std::string::npos) << init;
    }
}

}  // namespace
