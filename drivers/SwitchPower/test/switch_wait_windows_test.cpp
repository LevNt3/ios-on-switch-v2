// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "drivers/SwitchPower/SwitchWaitWindows.h"

namespace {
constexpr uint64_t kMs = 1'000'000;
constexpr uint32_t kBusy = 3200, kLight = 1200, kQuiet = 400;

switch_wait_tunables defaultTunables()
{
    return {
        .enter_busy_permille = 1600,
        .quiet_busy_permille = 800,
        .enter_windows = 2,
        .min_hold = 500 * kMs,
        .quiet_hold = 600 * kMs,
    };
}

struct Windows {
    switch_wait_windows s{};
    switch_wait_open open{};

    Windows()
    {
        switch_wait_windows_init(&s, defaultTunables());
    }

    uint32_t step(uint64_t now, uint32_t busy)
    {
        return switch_wait_windows_step(&s, now, &open, busy);
    }
};

TEST(SwitchWaitWindows, NothingIsHeldWithNoWindowOpenOrOnUncontendedCores)
{
    Windows w;
    for (uint64_t t = 0; t < 200 * kMs; t += 8 * kMs)
        EXPECT_EQ(w.step(t, 4000), 0u) << "busy cores, no window";
    w.open.touch_until = 2000 * kMs;
    w.open.boot = true;
    w.open.launch_until = 2000 * kMs;
    for (uint64_t t = 200 * kMs; t < 400 * kMs; t += 8 * kMs)
        EXPECT_EQ(w.step(t, kLight), 0u) << "every window open, light load";
}

TEST(SwitchWaitWindows, ATouchHoldsToItsDeadlineWithoutFlapping)
{
    Windows w;
    uint64_t now = 1000 * kMs;
    w.open.touch_until = now + 600 * kMs;
    EXPECT_EQ(w.step(now, kBusy), 0u);
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, kBusy), unsigned{SWITCH_WAIT_TOUCH});

    // Parking the background work drops the load under the entry threshold, and under the quiet one: the hold stays.
    for (unsigned i = 0; i < 60; ++i) {
        now += 8 * kMs;
        EXPECT_EQ(w.step(now, i & 1 ? kLight : kQuiet), unsigned{SWITCH_WAIT_TOUCH});
    }
    now = w.open.touch_until;
    EXPECT_EQ(w.step(now, 3800), 0u);
}

TEST(SwitchWaitWindows, TheBootWindowHoldsFromTheShellsStartToBootDoneAndCannotReopen)
{
    Windows w;
    uint64_t now = 0;
    // Before SpringBoard's exec the boot is as busy and nothing is held.
    for (; now < 400 * kMs; now += 8 * kMs)
        EXPECT_EQ(w.step(now, 4000), 0u);
    w.open.boot = true;
    EXPECT_EQ(w.step(now, 4000), 0u);
    now += 8 * kMs;
    for (unsigned i = 0; i < 6000; ++i, now += 8 * kMs)
        ASSERT_EQ(w.step(now, 4000), unsigned{SWITCH_WAIT_BOOT}) << "48 s of boot, held throughout";

    // System Boot Complete: the mask stays for what is left of the minimum hold, at most, then nothing is held.
    w.open.boot = false;
    const uint64_t done = now;
    while (w.step(now, 4000) != 0)
        now += 8 * kMs;
    EXPECT_LE(now - done, 500 * kMs);
    for (unsigned i = 0; i < 100; ++i, now += 8 * kMs)
        EXPECT_EQ(w.step(now, 4000), 0u);
}

TEST(SwitchWaitWindows, ALaunchHoldsUntilTheCoresGoQuietOrItsBoundPasses)
{
    Windows w;
    uint64_t now = 5000 * kMs;
    w.open.launch_until = now + 3000 * kMs;
    EXPECT_EQ(w.step(now, kBusy), 0u);
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, kBusy), unsigned{SWITCH_WAIT_LAUNCH});

    // The app's first frame is up and the cores go quiet 1 s in: released 600 ms later, 1.4 s before the bound.
    for (; now < 6000 * kMs; now += 8 * kMs)
        ASSERT_EQ(w.step(now, kBusy), unsigned{SWITCH_WAIT_LAUNCH});
    const uint64_t quiet = now;
    while (w.step(now, kQuiet) != 0)
        now += 8 * kMs;
    EXPECT_GE(now - quiet, 600 * kMs);
    EXPECT_LE(now - quiet, 616 * kMs);

    // Under a load that never ends the bound ends it, within the minimum hold.
    Windows loaded;
    now = 5000 * kMs;
    loaded.open.launch_until = now + 3000 * kMs;
    loaded.step(now, kBusy);
    for (now += 8 * kMs; now < 8000 * kMs; now += 8 * kMs)
        ASSERT_EQ(loaded.step(now, kBusy), unsigned{SWITCH_WAIT_LAUNCH});
    while (loaded.step(now, kBusy) != 0)
        now += 8 * kMs;
    EXPECT_LE(now, 8500 * kMs + 8 * kMs);
}

TEST(SwitchWaitWindows, TheMaskNamesEveryOpenWindowAndFollowsThem)
{
    Windows w;
    uint64_t now = 0;
    w.open.boot = true;
    w.step(now, 4000);
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, 4000), unsigned{SWITCH_WAIT_BOOT});
    w.open.touch_until = now + 600 * kMs;
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, 4000), unsigned{SWITCH_WAIT_BOOT | SWITCH_WAIT_TOUCH});
    w.open.launch_until = now + 3000 * kMs;
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, 4000), unsigned{SWITCH_WAIT_ALL});
    now = w.open.touch_until;
    EXPECT_EQ(w.step(now, 4000), unsigned{SWITCH_WAIT_BOOT | SWITCH_WAIT_LAUNCH});
}

TEST(SwitchWaitWindows, GameModeHoldsWithoutTouchesAndReleasesWhenQuiet)
{
    Windows w;
    uint64_t now = 0;
    w.open.game_mode = true;
    EXPECT_EQ(w.step(now, 2400), 0u);
    now += 8 * kMs;
    EXPECT_EQ(w.step(now, 2400), unsigned{SWITCH_WAIT_TOUCH});
    for (unsigned i = 0; i < 100; ++i) {
        now += 8 * kMs;
        EXPECT_EQ(w.step(now, kLight), unsigned{SWITCH_WAIT_TOUCH});
    }
    const uint64_t quietStart = now + 8 * kMs;
    for (now = quietStart; now < quietStart + 592 * kMs; now += 8 * kMs)
        EXPECT_EQ(w.step(now, kQuiet), unsigned{SWITCH_WAIT_TOUCH});
    now = quietStart + 600 * kMs;
    EXPECT_EQ(w.step(now, kQuiet), 0u);
}

TEST(SwitchWaitWindows, RequiresConsecutiveBusyWindowsToEngage)
{
    Windows w;
    w.open.touch_until = 2000 * kMs;
    EXPECT_EQ(w.step(0, kBusy), 0u);
    EXPECT_EQ(w.step(8 * kMs, 1000), 0u);
    EXPECT_EQ(w.step(16 * kMs, kBusy), 0u);
    EXPECT_EQ(w.step(24 * kMs, kBusy), unsigned{SWITCH_WAIT_TOUCH});
}
}  // namespace
