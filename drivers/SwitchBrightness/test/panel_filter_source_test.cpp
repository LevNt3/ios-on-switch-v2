// SPDX-License-Identifier: BSD-2-Clause-Patent
// tegra_panel_frame_end_filter runs in the display's DC A filter (primary interrupt context) at every frame end: no lock,
// mutex, sleep, log or allocation, and no read-modify-write on its frame count, which only that filter writes. Its
// step timer is a timer_call (XNU's own spinlock), which a filter may arm.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

namespace {
const std::string &panel()
{
    static const std::string source = SourceText("../TegraPanel.cpp");
    return source;
}
}  // namespace

TEST(PanelFilterSource, TheFrameEndStepTakesNothingThatBlocksOrSpins)
{
    const CodeText filter = Block(panel(), "extern \"C\" void tegra_panel_frame_end_filter(void)");
    ASSERT_TRUE(filter.has("__atomic_"));
    // Idle frames must return locklessly before touching gCmdLock.
    EXPECT_TRUE(filter.before("if (!__atomic_load_n(&gCommandActive, __ATOMIC_ACQUIRE)) return;",
                              "IOSimpleLockLockDisableInterrupt(cmdLock)"));

    for (const char *signature :
         {"extern \"C\" void tegra_panel_frame_end_filter(void)",
          "void stepTimerFired(timer_call_param_t, timer_call_param_t)", "void advanceLocked(Move move)"}) {
        const CodeText body = Block(panel(), signature);
        ASSERT_TRUE(body.has("__atomic_")) << signature;
        for (const char *banned : {"IOLock", "IOMalloc", "IONew", "IOLog", "IOSleep", "thread_block", "assert_wait",
                                   "__atomic_fetch_", "__atomic_exchange", "__atomic_compare_exchange"})
            EXPECT_FALSE(body.has(banned)) << signature << " has " << banned;
    }
    EXPECT_TRUE(
        filter.has("__atomic_store_n(&gFrames, __atomic_load_n(&gFrames, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);"));
}

TEST(PanelFilterSource, OnlyTheFilterWritesTheFrameCount)
{
    const CodeText code(panel());
    EXPECT_EQ(code.count("&gFrames, __atomic_load_n(&gFrames"), 1u);
    EXPECT_EQ(code.count("__atomic_store_n(&gFrames"), 1u);
}

TEST(PanelFilterSource, AsyncSequencesNoShutdownPollingAndAtomicLevelOrdering)
{
    const CodeText code(panel());
    EXPECT_FALSE(code.has("IOSleep("));
    EXPECT_TRUE(code.has("tegra_panel_set_brightness_async("));
    EXPECT_TRUE(code.has("THREAD_CALL_OPTIONS_ONCE"));

    const CodeText shutdown = Block(panel(), "extern \"C\" int tegra_panel_shutdown_off(void)");
    EXPECT_FALSE(shutdown.has("IOLockTryLock"));
    EXPECT_FALSE(shutdown.has("IOSleep"));
    EXPECT_FALSE(shutdown.has("thread_call_cancel("));
    EXPECT_TRUE(shutdown.has("gShuttingDown = true;"));
    EXPECT_TRUE(shutdown.has("while (gSeq.active || !drained)"));
    EXPECT_TRUE(shutdown.has("drainSeqCalls("));
    EXPECT_TRUE(shutdown.has("cancelPacketLocked()"));
    EXPECT_TRUE(shutdown.has("IOLockSleepDeadline("));
    const CodeText drain = Block(panel(), "void drainSeqCalls(");
    EXPECT_TRUE(drain.has("thread_call_cancel_wait(watchdog)"));
    EXPECT_TRUE(drain.has("thread_call_cancel_wait(seq)"));

    EXPECT_TRUE(Block(panel(), "void publishLevel(unsigned level)")
                    .has("__atomic_store_n(&gHaveLevel, true, __ATOMIC_RELEASE);"));
    EXPECT_TRUE(Block(panel(), "extern \"C\" int tegra_panel_brightness(void)")
                    .has("__atomic_load_n(&gHaveLevel, __ATOMIC_ACQUIRE)"));

    const CodeText running = Block(panel(), "bool displayRunning()");
    EXPECT_TRUE(running.has("if (!gDc)"));
    EXPECT_TRUE(running.has("if (!gDsi)"));
    EXPECT_TRUE(running.has("if (!gCar)"));
}
