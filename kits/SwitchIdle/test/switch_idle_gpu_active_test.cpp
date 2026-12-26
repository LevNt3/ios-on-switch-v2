// SPDX-License-Identifier: BSD-2-Clause-Patent
// kernel/switch/idle/idle.c's GPU activity tracking on the host: keeps the frame core (CPU 3) in WFI while GPU fence
// waiters or a post-kick/rail-wake window are active, wakes CPU 3 out of C7 via SIGPnop if already powered down,
// leaves non-frame cores free to take C7, and resumes C7 on CPU 3 once the GPU drains idle.
#include "kits/SwitchIdle/switch_idle_governor.h"
#include "kits/SwitchIdle/test/switch_idle_kernel_stubs.h"

#include <switch/idle.h>

#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>

#include <cstdint>

#define SWITCH_IDLE_TEST_CUSTOM_CPU_DATAP  1
#define SWITCH_IDLE_TEST_CUSTOM_CPU_SIGNAL 1
#define SWITCH_IDLE_TEST_CUSTOM_WFI        1
#include "kits/SwitchIdle/test/switch_idle_test_runtime.h"

namespace {
constexpr uint64_t kMs = SWITCH_IDLE_TICKS_US(1000);

cpu_data gCpus[SWITCH_SMP_CORE_COUNT] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
cpu_data *gCurrent = &gCpus[3];
unsigned gPowerDowns[SWITCH_SMP_CORE_COUNT];
unsigned gWfis[SWITCH_SMP_CORE_COUNT];
unsigned gSignals[SWITCH_SMP_CORE_COUNT];
bool gHoldInC7;
bool gSignalSeenInC7;
void (*gOnPowerDown)(uint32_t cpu);

int64_t powerDown(uint32_t cpu, uint64_t)
{
    ++gPowerDowns[cpu];
    if (gOnPowerDown)
        gOnPowerDown(cpu);
    idle_test_now += 1;
    return 0;
}

void resumed(uint32_t)
{}

const switch_idle_platform kPlatform = {powerDown, resumed, uint64_t{1} << 29};

void idle(uint32_t cpu, uint64_t away = 100 * kMs)
{
    gCurrent = &gCpus[cpu];
    gCpus[cpu].rtcPop = idle_test_now + away;
    idle_test_wfi_until = gCpus[cpu].rtcPop;
    idle_test_masked = 1;
    switch_idle_wfi(&gCpus[cpu]);
    idle_test_masked = 0;
}

void primeForC7(uint32_t cpu)
{
    // One long WFI (100 ms) lifts core->predicted to 12.5 ms (>= SWITCH_IDLE_C7_RESIDENCY) so the next idle chooses C7.
    const unsigned before = gPowerDowns[cpu];
    idle(cpu, 100 * kMs);
    ASSERT_EQ(gPowerDowns[cpu], before) << "first idle should train prediction via WFI";
}
}  // namespace

extern "C" {
cpu_data_t *getCpuDatap(void)
{
    return gCurrent;
}

cpu_data_t *cpu_datap(int cpu)
{
    return cpu >= 0 && cpu < SWITCH_SMP_CORE_COUNT ? &gCpus[cpu] : nullptr;
}

int cpu_signal(cpu_data_t *target, unsigned int signal, void *, void *)
{
    EXPECT_EQ(signal, SIGPnop);
    if (target && target->cpu_number >= 0 && target->cpu_number < SWITCH_SMP_CORE_COUNT) {
        ++gSignals[target->cpu_number];
        if (gHoldInC7 && target->cpu_number == 3)
            gSignalSeenInC7 = true;
    }
    return 0;
}

void idle_test_wfi(void)
{
    ++gWfis[gCurrent->cpu_number];
    if (idle_test_wfi_until > idle_test_now)
        idle_test_now = idle_test_wfi_until;
}
}

TEST(SwitchIdleGpuActive, FrameCoreTakesWfiDuringKickWindowAndWaiterThenReturnsToC7)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        switch_idle_start(&kPlatform);
        primeForC7(3);
        primeForC7(0);

        // Rail wake / job kick from CPU 0 keeps CPU 3 in WFI inside SWITCH_IDLE_GPU_HOLD while CPU 0 still takes C7.
        gCurrent = &gCpus[0];
        switch_idle_note_gpu_kick();
        const unsigned c7Before3 = gPowerDowns[3];
        const unsigned wfiBefore3 = gWfis[3];
        idle(3, 2 * kMs);
        EXPECT_EQ(gPowerDowns[3], c7Before3);
        EXPECT_EQ(gWfis[3], wfiBefore3 + 1u);

        const unsigned c7Before0 = gPowerDowns[0];
        idle(0, 100 * kMs);
        EXPECT_EQ(gPowerDowns[0], c7Before0 + 1u);

        // Even past SWITCH_IDLE_GPU_HOLD, an active fence waiter keeps CPU 3 in WFI.
        gCurrent = &gCpus[0];
        switch_idle_note_gpu_wait(true);
        idle_test_now += SWITCH_IDLE_GPU_HOLD + kMs;
        idle(3, 100 * kMs);
        EXPECT_EQ(gPowerDowns[3], c7Before3);

        // Once the waiter drains and the kick hold has elapsed, CPU 3 resumes C7.
        gCurrent = &gCpus[0];
        switch_idle_note_gpu_wait(false);
        idle(3, 100 * kMs);
        EXPECT_EQ(gPowerDowns[3], c7Before3 + 1u);
        EXPECT_EQ(gSignals[3], 0u);
    });
}

TEST(SwitchIdleGpuActive, GpuKickAndWaitWakeFrameCoreAlreadyInC7ViaSigpNop)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        switch_idle_start(&kPlatform);
        primeForC7(3);

        // While CPU 3 is powered down inside power_down(), CPU 0 issues a rail wake / GPU kick: CPU 3 gets SIGPnop.
        gHoldInC7 = true;
        gSignalSeenInC7 = false;
        gOnPowerDown = [](uint32_t cpu) {
            if (cpu != 3)
                return;
            gOnPowerDown = nullptr;
            cpu_data *saved = gCurrent;
            gCurrent = &gCpus[0];
            switch_idle_note_gpu_kick();
            gCurrent = saved;
        };
        idle(3, 100 * kMs);
        EXPECT_TRUE(gSignalSeenInC7);
        EXPECT_EQ(gSignals[3], 1u);

        // Immediately after waking, CPU 3 chooses WFI until SWITCH_IDLE_GPU_HOLD expires.
        const unsigned c7AfterWake = gPowerDowns[3];
        idle(3, 100 * kMs);
        EXPECT_EQ(gPowerDowns[3], c7AfterWake);

        // Past the hold (with predicted now >= 12.5 ms again), CPU 3 enters C7 and a waiter starting sends SIGPnop.
        idle_test_now += SWITCH_IDLE_GPU_HOLD + kMs;
        gSignalSeenInC7 = false;
        gOnPowerDown = [](uint32_t cpu) {
            if (cpu != 3)
                return;
            gOnPowerDown = nullptr;
            cpu_data *saved = gCurrent;
            gCurrent = &gCpus[1];
            switch_idle_note_gpu_wait(true);
            gCurrent = saved;
        };
        idle(3, 100 * kMs);
        EXPECT_TRUE(gSignalSeenInC7);
        EXPECT_EQ(gSignals[3], 2u);

        gCurrent = &gCpus[1];
        switch_idle_note_gpu_wait(false);
        EXPECT_EQ(idle_test_violations, 0u);
    });
}
