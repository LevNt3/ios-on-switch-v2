// kernel/switch/idle/idle.c in a recorder kernel: a WFI period writes no event, and each power-down's end writes one
// saying how it ended and what it cost.
#include "kits/SwitchIdle/switch_idle_governor.h"
#include "kits/SwitchIdle/test/switch_idle_recorder_stubs.h"

#include <switch/idle.h>
#include <switch/recorder.h>

#include <gtest/gtest.h>

#include <csetjmp>
#include <vector>

#include "kits/SwitchIdle/test/switch_idle_test_runtime.h"

namespace {
constexpr uint64_t kMs = SWITCH_IDLE_TICKS_US(1000);
constexpr uint64_t kRequest = SWITCH_IDLE_TICKS_US(40);
constexpr uint32_t kCode = SWITCH_RECORDER_KDBG(SWITCH_RECORDER_KDBG_IDLE);

enum : uint64_t {
    kInterrupt,
    kTimer,
    kReturned
};

struct Event {
    uint32_t code;
    uint64_t how, idle, lead, cost;
};

cpu_data gCurrent;
std::vector<Event> gEvents;
std::jmp_buf gPoweredDown;
bool gPowersDown;
uint64_t gTimerTicks;

int64_t powerDown(uint32_t, uint64_t ticks)
{
    gTimerTicks = ticks;
    if (gPowersDown)
        std::longjmp(gPoweredDown, 1);
    idle_test_now += kRequest;
    return 0;
}

void resumed(uint32_t)
{}

const switch_idle_platform kPlatform = {powerDown, resumed, uint64_t{1} << 29};

// One idle of core 1 whose timer is 100 ms off. True when the core powered down: it never returns from the request.
bool idle()
{
    gCurrent = {1, idle_test_now + 100 * kMs};
    idle_test_wfi_until = gCurrent.rtcPop;
    if (setjmp(gPoweredDown))  // NOLINT(cert-err52-cpp): the firmware never returns from a power-down either
        return true;
    switch_idle_wfi(&gCurrent);
    return false;
}

// Idles until one asks for C7; whether that one powered down, and when it began.
bool idleUntilC7(uint64_t *entered)
{
    for (unsigned i = 0; i < 100'000; ++i) {
        gTimerTicks = 0;
        *entered = idle_test_now;
        const bool down = idle();
        if (down || gTimerTicks != 0)
            return down;
    }
    ADD_FAILURE() << "no idle chose C7";
    return false;
}
}  // namespace

extern "C" {
void idle_test_kdbg(uint32_t code, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    gEvents.push_back({code, a, b, c, d});
}

cpu_data_t *getCpuDatap(void)
{
    return &gCurrent;
}
}

TEST(SwitchIdleRecorder, EachPowerDownsEndIsOneEventAndWfiWritesNone)
{
    uint64_t entered = 0;
    EXPECT_FALSE(idle());
    switch_idle_start(&kPlatform);
    EXPECT_FALSE(idleUntilC7(&entered));
    ASSERT_EQ(gEvents.size(), 1u) << "one event for the C7 request, none for the WFI idles before it";
    EXPECT_EQ(gEvents[0].code, kCode);
    EXPECT_EQ(gEvents[0].how, kReturned);
    EXPECT_EQ(gEvents[0].cost, kRequest);
    EXPECT_EQ(gEvents[0].idle, kRequest);

    gEvents.clear();
    gPowersDown = true;
    ASSERT_TRUE(idleUntilC7(&entered));
    EXPECT_TRUE(gEvents.empty());
    const uint64_t late = SWITCH_IDLE_TICKS_US(200);
    idle_test_now = entered + gTimerTicks + late;
    switch_idle_resumed(&gCurrent);
    ASSERT_EQ(gEvents.size(), 1u);
    EXPECT_EQ(gEvents[0].how, kTimer);
    EXPECT_EQ(gEvents[0].cost, late);
    EXPECT_EQ(gEvents[0].idle, gTimerTicks + late);
    EXPECT_EQ(gEvents[0].lead, SWITCH_IDLE_C7_WAKE_LATENCY) << "the lead that wake used, not the one it learned";

    gEvents.clear();
    ASSERT_TRUE(idleUntilC7(&entered));
    idle_test_now = entered + gTimerTicks / 2;
    switch_idle_resumed(&gCurrent);
    ASSERT_EQ(gEvents.size(), 1u);
    EXPECT_EQ(gEvents[0].how, kInterrupt);
    EXPECT_EQ(gEvents[0].cost, 0u);
    EXPECT_EQ(gEvents[0].idle, gTimerTicks / 2);
}
