// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

// TegraNVENC.cpp builds in no host test: these guard the wiring by which an engine a stall's reset, a power-on or a
// resume lost is handed to the idle gate (kits/SwitchEngineGate, whose retry the gate's own test drives) and powered on
// by a later encode, instead of refusing work for the boot.
TEST(NVENCRecoverWiring, AStallTheResetDoesNotEndParksTheEngineAndHandsItToTheGate)
{
    const std::string stalled = Body(SourceText("../TegraNVENC.cpp"), "int stalled(uint32_t fence)");
    EXPECT_THAT(stalled, HasSubstr("if (!back) {\n        park();\n        gGate.lost();"));
    EXPECT_THAT(stalled, Not(HasSubstr("refuses work")));
}

TEST(NVENCRecoverWiring, APowerOnNoLongerSkipsAWedgedEngineAndClearsTheWedgeWhenItWorks)
{
    const std::string gateOn = Body(SourceText("../TegraNVENC.cpp"), "int gateOn(void *)\n{");
    EXPECT_THAT(gateOn, Not(HasSubstr("!gWedged &&")));
    EXPECT_THAT(gateOn, HasSubstr("__atomic_store_n(&gWedged, !answered, __ATOMIC_RELEASE);"));
    EXPECT_THAT(gateOn, HasSubstr("tegra_nvenc_memory_attach(gLine, sizeof(gLine))"));
    EXPECT_LT(gateOn.find("IOLockUnlock(gEngineLock);"), gateOn.find("powerUp(&wasOn)"));
}

// The service keeps taking clients and jobs while the engine is wedged, so a job reaches the gate's retry.
TEST(NVENCRecoverWiring, ReadyIsPublishedAndQuiesceAsksWhetherTheEngineIsWedged)
{
    EXPECT_THAT(Body(SourceText("../TegraNVENC.cpp"), "extern \"C\" bool tegra_nvenc_ready(void)"),
                Not(HasSubstr("gWedged")));
    const std::string quiesce =
        Body(SourceText("../TegraNVENCUserClient.cpp"), "bool AppleAVE2UserClient::quiesce() const");
    EXPECT_THAT(quiesce, HasSubstr("switch_engine_quiesce_fence("));
    EXPECT_THAT(quiesce, HasSubstr("tegra_nvenc_wedged"));
    EXPECT_THAT(Body(SourceText("../../../kits/SwitchEngineIO/SwitchEngineBufferTable.h"),
                     "inline bool switch_engine_quiesce_fence("),
                HasSubstr("wedged()"));
}

TEST(NVENCRecoverWiring, RunAndSuspendDropLocksAndAbortUnarmedFences)
{
    const std::string engine = SourceText("../TegraNVENC.cpp");
    const std::string run = Body(engine, "int run(");
    const size_t beginCall = run.find("switch_host1x_job_begin(TEGRA_HOST1X_CHANNEL_NVENC, kWords, &words)");
    ASSERT_NE(beginCall, std::string::npos);
    EXPECT_LT(run.rfind("IOLockUnlock(gEngineLock);", beginCall), beginCall);
    const size_t fenceAdd = run.find("switch_host1x_fence_add(&flight->fence, kWaitBoundUs)");
    ASSERT_NE(fenceAdd, std::string::npos);
    EXPECT_NE(run.find("stalled(gBase + job)", fenceAdd), std::string::npos);

    const std::string stalled = Body(engine, "int stalled(uint32_t fence)");
    EXPECT_LT(stalled.find("IOLockUnlock(gEngineLock);"), stalled.find("switch_engine_power::flush(kPower)"));
    EXPECT_THAT(Body(engine, "extern \"C\" int tegra_nvenc_wait("), HasSubstr("holdGate()"));
    EXPECT_THAT(Body(engine, "void watchdog("), HasSubstr("holdGate()"));

    const std::string suspend = Body(engine, "void engineSuspend()\n{");
    const size_t drainComp = suspend.find("switch_nvenc_completions_drain();");
    const size_t drainGate = suspend.find("gGate.drainAndSuspend();");
    ASSERT_NE(drainComp, std::string::npos);
    ASSERT_NE(drainGate, std::string::npos);
    EXPECT_LT(drainComp, drainGate);
    EXPECT_THAT(suspend, HasSubstr("thread_call_cancel_wait(gWatchdog);"));
    EXPECT_THAT(suspend, HasSubstr("gFlight.abortActiveLocked(switch_host1x_fence_remove);"));
    EXPECT_NE(suspend.find("switch_nvenc_completions_drain();", drainGate), std::string::npos);

    const std::string client = SourceText("../TegraNVENCUserClient.cpp");
    EXPECT_THAT(Body(client, "IOReturn AppleAVE2UserClient::externalMethod("), HasSubstr("isInactive()"));
    EXPECT_THAT(Body(client, "IOReturn AppleAVE2UserClient::registerNotificationPort("), HasSubstr("isInactive()"));
    const std::string alloc = Body(client, "IOReturn AppleAVE2UserClient::bufferAllocMethod(");
    EXPECT_THAT(alloc, HasSubstr("switch_engine_buffer_alloc_method<"));
    EXPECT_THAT(alloc, HasSubstr("tegra_nvenc_buffer_alloc"));
    const std::string sharedAlloc = Body(SourceText("../../../kits/SwitchEngineIO/SwitchEngineUserClient.h"),
                                         "inline IOReturn switch_engine_buffer_alloc_method(");
    EXPECT_LT(sharedAlloc.find("IOLockUnlock(lock);"), sharedAlloc.find("alloc(size, &block)"));
    const std::string wait = Body(client, "IOReturn AppleAVE2UserClient::waitMethod(");
    EXPECT_LT(wait.find("IOLockUnlock(lock_);"), wait.find("switch_dcache_invalidate_lines("));
    EXPECT_LT(wait.find("IOLockUnlock(lock_);"), wait.find("switch_nvenc_invalidate_output("));
}
}  // namespace
