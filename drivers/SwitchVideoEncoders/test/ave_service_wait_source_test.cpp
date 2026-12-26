// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;

// VideoToolbox fills a process's encoder registry once: H264H7EncoderRegister decides after waiting for TegraNVENC, or
// for the kernel's word that it will not come (kits/SwitchServiceWait, whose own test runs the wait against IOKit).
TEST(AVEServiceWait, RegistrationWaitsForTheServiceOrItsAbsence)
{
    EXPECT_THAT(Body(SourceText("../AVE/AVEEncoder.c"), "void H264H7EncoderRegister(void)"),
                HasSubstr("const bool published = nvenc_service_wait();"));
    EXPECT_THAT(Body(SourceText("../AVE/NVENCClient.c"), "bool nvenc_service_wait(void)"),
                HasSubstr("switch_service_wait(\"TegraNVENC\", TEGRA_NVENC_ABSENT_RESOURCE, 20000)"));
}

// A bring-up that ends without the service (failed, or switch-no-nvdec) says so, so no process waits out the bound.
TEST(AVEServiceWait, TheKernelPublishesTheAbsenceWhenItsBringUpEndsWithoutTheService)
{
    const std::string source = SourceText("../../TegraNVENC/TegraNVENC.cpp");
    EXPECT_THAT(Body(source, "void bringUp(void *, wait_result_t)"),
                HasSubstr("if (!gPublished)\n        IOService::publishResource(TEGRA_NVENC_ABSENT_RESOURCE);"));
    EXPECT_THAT(Body(source, "extern \"C\" int tegra_nvenc_probe(void)"),
                HasSubstr("IOService::publishResource(TEGRA_NVENC_ABSENT_RESOURCE);"));
}

TEST(AVEServiceWait, ClientHardeningAndAsyncFramePipelineWiring)
{
    const std::string client = SourceText("../AVE/NVENCClient.c");
    EXPECT_THAT(Body(client, "NVENCClient *nvenc_open(int *error)"), HasSubstr("static _Atomic uint32_t admitted"));
    EXPECT_THAT(Body(client, "kern_return_t nvenc_tunnel("), HasSubstr("switch_media_tunnel("));
    EXPECT_THAT(Body(client, "int nvenc_submit("), HasSubstr("switch_media_call_packet("));

    const std::string mediaClient = SourceText("../../../kits/SwitchMediaClient/SwitchMediaClient.c");
    EXPECT_THAT(Body(mediaClient, "kern_return_t switch_media_call_packet("), HasSubstr("size != outSize"));

    const std::string listener = SourceText("../AVE/NVENCListener.c");
    EXPECT_THAT(Body(listener, "NVENCListener *nvenc_listener_start("), HasSubstr("switch_media_listener_start("));

    const std::string mediaListener = SourceText("../../../kits/SwitchMediaClient/SwitchMediaListener.c");
    const std::string start = Body(mediaListener, "SwitchMediaListener *switch_media_listener_start(");
    const auto elseBranch = start.find("} else {");
    ASSERT_NE(elseBranch, std::string::npos);
    EXPECT_THAT(start.substr(elseBranch),
                HasSubstr("mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1)"));

    const std::string encoder = SourceText("../AVE/AVEEncoder.c");
    EXPECT_THAT(Body(encoder, "static OSStatus encodeFrame("), HasSubstr("encodePictureAsync("));
    EXPECT_THAT(Body(encoder, "static OSStatus completeFrames("), HasSubstr("ave_flush_frames(e);"));

    const std::string emitter = SourceText("../AVE/AVEEmitter.c");
    EXPECT_THAT(Body(emitter, "static int waitCondTimedLocked("), HasSubstr("pthread_cond_timedwait_relative_np("));
    EXPECT_THAT(Body(emitter, "static void settleFenceUnlocked("), HasSubstr("nvenc_wait("));
    EXPECT_THAT(Body(emitter, "bool ave_emitter_await("), HasSubstr("waitCondTimedLocked(e) == ETIMEDOUT"));
    EXPECT_THAT(Body(emitter, "void ave_emitter_flush_tiles("), HasSubstr("settleFirstPendingLocked(e)"));
    EXPECT_THAT(Body(emitter, "bool ave_emitter_flush_frames("), HasSubstr("settleFirstPendingLocked(e)"));
}
}  // namespace
