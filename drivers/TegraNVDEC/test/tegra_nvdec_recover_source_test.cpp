// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

// TegraNVDEC.cpp builds in no host test: these guard the wiring the queue and gate scenarios of
// switch_nvdec_submit_test rely on. A wedged engine goes back to the idle gate once its cancelled jobs have ended, and
// the gate powers it on at a later decode; nothing keeps refusing work for the boot.
TEST(NVDECRecoverWiring, AWedgedEngineIsHandedBackToTheIdleGate)
{
    const std::string source = SourceText("../TegraNVDEC.cpp");
    EXPECT_THAT(Body(source, "void switch_nvdec_power_lost()"), HasSubstr("gGate.lost();"));
    EXPECT_THAT(Body(SourceText("../SwitchNVDECJobs.cpp"), "void renumberLocked()"),
                HasSubstr("if (!resumed)\n        switch_nvdec_power_lost();"));
    EXPECT_THAT(Body(source, "extern \"C\" bool tegra_nvdec_ready(void)"), Not(HasSubstr("gWedged")));
}

TEST(NVDECRecoverWiring, APowerOnThatWorksClearsTheWedgeAndAttachesWhatAResumeCouldNot)
{
    const std::string gateOn = Body(SourceText("../TegraNVDEC.cpp"), "int gateOn(void *)\n{");
    EXPECT_THAT(gateOn, HasSubstr("__atomic_store_n(&gWedged, !answered, __ATOMIC_RELEASE);"));
    EXPECT_THAT(gateOn, HasSubstr("gAttached = !tegra_nvdec_memory_attach(gLine, sizeof(gLine));"));
    const size_t unlock = gateOn.find("IOLockUnlock(power);");
    const size_t boot = gateOn.find("switch_nvdec_engine_boot()");
    ASSERT_NE(unlock, std::string::npos);
    ASSERT_NE(boot, std::string::npos);
    EXPECT_LT(unlock, boot) << "falcon boot and proof must not hold the shared power lock";
}

TEST(NVDECRecoverWiring, SuspendDrainsQueueAndCompletionsBeforeGateSuspendAndBringUpUnwinds)
{
    const std::string source = SourceText("../TegraNVDEC.cpp");
    const std::string susp = Body(source, "void engineSuspend()\n{");
    const size_t park = susp.find("switch_nvdec_jobs_park(true);");
    const size_t settle = susp.find("switch_nvdec_jobs_settle();");
    const size_t drainComp = susp.find("switch_nvdec_completions_drain();");
    const size_t gateSusp = susp.find("gGate.drainAndSuspend();");
    ASSERT_NE(park, std::string::npos);
    ASSERT_NE(settle, std::string::npos);
    ASSERT_NE(drainComp, std::string::npos);
    ASSERT_NE(gateSusp, std::string::npos);
    EXPECT_LT(park, settle);
    EXPECT_LT(settle, drainComp);
    EXPECT_LT(drainComp, gateSusp);
    EXPECT_THAT(Body(source, "bool powerUp(bool *wasOn)"),
                HasSubstr("tegra_nvjpg_partition_acquire(TEGRA_NVJPG_OWNER_NVDEC);"));
    EXPECT_THAT(Body(source, "int gateOff(void *, bool drain)\n{"),
                HasSubstr("tegra_nvjpg_partition_release(TEGRA_NVJPG_OWNER_NVDEC)"));
    EXPECT_THAT(susp, HasSubstr("tegra_nvjpg_partition_release(TEGRA_NVJPG_OWNER_NVDEC)"));

    const std::string bringUp = Body(source, "void bringUpStages()\n{");
    EXPECT_THAT(bringUp, HasSubstr("gGate.stop();"));
    EXPECT_THAT(bringUp, HasSubstr("gErrors.stop();"));
    EXPECT_THAT(bringUp, HasSubstr("tegra_host1x_syncpt_free(id);"));
    EXPECT_THAT(bringUp, HasSubstr("switch_dma_free(&gFirmware);"));

    const std::string filter =
        Body(SourceText("../SwitchNVDECJobs.cpp"), "extern \"C\" int switch_nvdec_token_filter_status(");
    EXPECT_THAT(filter, Not(HasSubstr("job.semantics")));
    EXPECT_THAT(filter, Not(HasSubstr("switch_gpu_event_waits_settled_status")));
}

// A connection closing while NVDEC is wedged waits for nothing: the parked engine touches no memory.
TEST(NVDECRecoverWiring, QuiesceAsksWhetherTheEngineIsWedged)
{
    const std::string quiesce = Body(SourceText("../TegraNVDECUserClient.cpp"), "bool AppleD5500UserClient::quiesce() const");
    EXPECT_THAT(quiesce, HasSubstr("switch_engine_quiesce_fence("));
    EXPECT_THAT(quiesce, HasSubstr("tegra_nvdec_wedged"));
    EXPECT_THAT(Body(SourceText("../../../kits/SwitchEngineIO/SwitchEngineBufferTable.h"),
                     "inline bool switch_engine_quiesce_fence("),
                HasSubstr("wedged()"));
}
}  // namespace
