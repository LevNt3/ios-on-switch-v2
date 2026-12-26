// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

// TegraVIC.cpp builds in no host test: these guard the wiring switch_vic_jobs_test's gate scenarios rely on. An engine
// a cancellation's reset did not bring back goes to the idle gate once its cancelled jobs have ended, and the gate
// powers it on at a later job; nothing keeps refusing work for the boot.
TEST(VICRecoverWiring, ALostEngineIsHandedBackToTheIdleGate)
{
    const std::string source = SourceText("../TegraVIC.cpp");
    EXPECT_THAT(Body(source, "extern \"C\" void switch_vic_power_lost(void)"), HasSubstr("gGate.lost();"));
    EXPECT_THAT(Body(SourceText("../SwitchVICJobs.cpp"), "void renumberLocked()"),
                HasSubstr("if (!resumed)\n        switch_vic_power_lost();"));
    EXPECT_THAT(Body(source, "extern \"C\" bool tegra_vic_ready(void)"), HasSubstr("return gUp;"));
    EXPECT_THAT(Body(source, "const char *switch_vic_engine_wedge()"), Not(HasSubstr("lost")));
}

// A power-on attaches the SMMU domain a resume could not; a resume that could not leaves the next job to try.
TEST(VICRecoverWiring, APowerOnAttachesWhatAResumeCouldNot)
{
    const std::string source = SourceText("../TegraVIC.cpp");
    const std::string gateOn = Body(source, "int gateOn(void *)\n{");
    EXPECT_THAT(gateOn, HasSubstr("if (!gAttached)\n        gAttached = smmuAttach(line, sizeof(line));"));
    EXPECT_THAT(gateOn, HasSubstr("const bool powered = gAttached && powerUp(&wasOn, line, sizeof(line));"));
    EXPECT_THAT(gateOn,
                HasSubstr("IOLockUnlock(gPowerLock);\n    const bool answered = powered && switch_vic_engine_boot();"));
    EXPECT_THAT(gateOn, HasSubstr("this job fails, the next one powers VIC on again"));
    const std::string resume = Body(source, "void engineResume()\n{");
    EXPECT_THAT(resume, HasSubstr("gAttached = attached;"));
    EXPECT_THAT(resume, HasSubstr("the next job tries again"));
    EXPECT_THAT(resume, HasSubstr("switch_vic_jobs_unsuspend();"));
    const std::string suspend = Body(source, "void engineSuspend()\n{");
    EXPECT_THAT(suspend, HasSubstr("gAttached = false;"));
}

TEST(VICRecoverWiring, SuspendParksAndDrainsBeforeGateSuspendAndCancelDropsPowerLock)
{
    const std::string vic = SourceText("../TegraVIC.cpp");
    const std::string suspend = Body(vic, "void engineSuspend()\n{");
    const size_t park = suspend.find("switch_vic_jobs_park(true);");
    const size_t settle = suspend.find("switch_vic_jobs_settle();");
    const size_t drain = suspend.find("switch_vic_jobs_drain_completions();");
    const size_t gate = suspend.find("gGate.drainAndSuspend();");
    ASSERT_NE(park, std::string::npos);
    ASSERT_NE(settle, std::string::npos);
    ASSERT_NE(drain, std::string::npos);
    ASSERT_NE(gate, std::string::npos);
    EXPECT_LT(park, settle);
    EXPECT_LT(settle, drain);
    EXPECT_LT(drain, gate);

    const std::string falcon = Body(vic, "const char *falconState(char *text, size_t size)\n{");
    EXPECT_THAT(falcon, Not(HasSubstr("static char")));
    EXPECT_THAT(Body(vic, "void bringUp(void *, wait_result_t)\n{"), HasSubstr("cleanupBringUp("));

    const std::string cancel = SourceText("../TegraVICCancel.cpp");
    EXPECT_THAT(
        cancel,
        HasSubstr("false,\n    switch_vic_power_hold,\n    switch_vic_power_release,\n    switch_vic_power_lock,"));
    EXPECT_THAT(cancel, HasSubstr("switch_vic_engine_boot,"));
    const std::string sharedCancel = SourceText("../../../kits/SwitchEngineIO/SwitchEngineCancel.h");
    const std::string cancelBody = Body(sharedCancel, "void run() const\n    {");
    EXPECT_THAT(cancelBody, HasSubstr("cfg->powerHold()"));
    EXPECT_THAT(cancelBody, HasSubstr("cfg->powerRelease()"));
    EXPECT_LT(cancelBody.find("cfg->engineBoot()"), cancelBody.find("wedgeLock = power ? power : cfg->powerLock()"));
}

TEST(VICRecoverWiring, UserClientWiresServiceFreeValidatesSelectorsAndBoundsCloseDrain)
{
    const std::string client = SourceText("../TegraVICUserClient.cpp");
    EXPECT_THAT(client, HasSubstr("__ZN9IOService4freeEv"));
    EXPECT_THAT(client, HasSubstr("{(const void *)ios_free, (const void *)tegra_vic_service_free}"));
    EXPECT_THAT(client, HasSubstr("{(const void *)ios_stop, (const void *)tegra_vic_service_stop}"));

    const std::string method = Body(client, "IOReturn tegra_vic_external_method(");
    EXPECT_THAT(method, HasSubstr("self->isInactive()"));
    EXPECT_THAT(method, HasSubstr("const bool closing = conn->closing;"));
    EXPECT_THAT(method, HasSubstr("a->structureInputSize != 0x18"));
    EXPECT_THAT(method, HasSubstr("a->structureInputSize != 0x20"));

    const std::string close = Body(client, "IOReturn tegra_vic_client_close(IOUserClient *self)\n{");
    EXPECT_THAT(close, HasSubstr("IOLockSleepDeadline(conn->lock, &conn->pending, deadline, THREAD_UNINT)"));

    const std::string publish = Body(client, "extern \"C\" int tegra_vic_publish(void)\n{");
    EXPECT_LT(publish.find("service->start(resources)"), publish.find("kernel_thread_start(engineThread"));
}
}  // namespace
