// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;

TEST(NVDECLockScopeWiring, SubmitBufferFreeAndCloseDropClientLockAcrossSleeps)
{
    const std::string client = SourceText("../TegraNVDECUserClient.cpp");
    const std::string ext = Body(client, "IOReturn AppleD5500UserClient::externalMethod(");
    EXPECT_THAT(ext, HasSubstr("if (isInactive())"));
    EXPECT_THAT(ext, HasSubstr("else if (method == TegraNVDECMethodBufferAlloc)"));
    EXPECT_THAT(ext, HasSubstr("else if (method == SwitchNVDECMethodBufferRecycle)"));
    EXPECT_THAT(ext, HasSubstr("else if (method == TegraNVDECMethodBufferFree)"));
    EXPECT_THAT(ext, HasSubstr("else if (method == TegraNVDECMethodSubmit)"));
    EXPECT_THAT(ext, HasSubstr("if (closing_)"));

    const std::string shared = SourceText("../../../kits/SwitchEngineIO/SwitchEngineUserClient.h");
    const std::string alloc = Body(client, "IOReturn AppleD5500UserClient::bufferAllocMethod(");
    EXPECT_THAT(alloc, HasSubstr("switch_engine_buffer_alloc_method<"));
    EXPECT_THAT(alloc, HasSubstr("tegra_nvdec_buffer_alloc"));
    const std::string sharedAlloc = Body(shared, "inline IOReturn switch_engine_buffer_alloc_method(");
    const size_t allocUnlock = sharedAlloc.find("IOLockUnlock(lock);");
    const size_t allocCall = sharedAlloc.find("alloc(size, &block)");
    ASSERT_NE(allocUnlock, std::string::npos);
    ASSERT_NE(allocCall, std::string::npos);
    EXPECT_LT(allocUnlock, allocCall);

    const std::string recycle = Body(client, "IOReturn AppleD5500UserClient::bufferRecycleMethod(");
    const size_t recycleCall = recycle.find("tegra_nvdec_buffer_alloc(");
    const size_t recycleUnlock = recycle.rfind("IOLockUnlock(lock_);", recycleCall);
    ASSERT_NE(recycleCall, std::string::npos);
    ASSERT_NE(recycleUnlock, std::string::npos);
    EXPECT_LT(recycleUnlock, recycleCall);

    const std::string submit = Body(client, "IOReturn AppleD5500UserClient::submitMethod(");
    const size_t submitUnlock = submit.find("IOLockUnlock(lock_);");
    const size_t runCall = submit.find("tegra_nvdec_run(");
    ASSERT_NE(submitUnlock, std::string::npos);
    ASSERT_NE(runCall, std::string::npos);
    EXPECT_LT(submitUnlock, runCall);
    EXPECT_THAT(submit, HasSubstr("snapshotSubmitLocked();"));
    EXPECT_EQ(submit.find("memcpy(&scratch_->submit"), std::string::npos);

    const std::string bufferFree = Body(client, "IOReturn AppleD5500UserClient::bufferFreeMethod(");
    EXPECT_THAT(bufferFree, HasSubstr("switch_engine_buffer_free_method<"));
    EXPECT_THAT(bufferFree, HasSubstr("quiesceFence"));
    const std::string sharedFree = Body(shared, "switch_engine_buffer_free_method(");
    const size_t freeUnlock = sharedFree.find("IOLockUnlock(lock);");
    const size_t freeQuiesce = sharedFree.find("quiesceFence(");
    ASSERT_NE(freeUnlock, std::string::npos);
    ASSERT_NE(freeQuiesce, std::string::npos);
    EXPECT_LT(freeUnlock, freeQuiesce);

    const std::string close = Body(client, "IOReturn AppleD5500UserClient::clientClose()");
    const size_t closeUnlock = close.find("IOLockUnlock(lock_);");
    const size_t closeQuiesce = close.find("quiesceFence(");
    ASSERT_NE(closeUnlock, std::string::npos);
    ASSERT_NE(closeQuiesce, std::string::npos);
    EXPECT_LT(closeUnlock, closeQuiesce);
}

TEST(NVDECLockScopeWiring, ExportPresentAndWaitDropClientLockAndUseInvalidate)
{
    const std::string client = SourceText("../TegraNVDECUserClient.cpp");
    const std::string ext = Body(client, "IOReturn AppleD5500UserClient::externalMethod(");
    EXPECT_THAT(ext, HasSubstr("else if (method == SwitchNVDECMethodExport)"));
    EXPECT_THAT(ext, HasSubstr("else if (method == TegraNVDECMethodPresent)"));

    const std::string exp = Body(client, "IOReturn AppleD5500UserClient::exportMethod(");
    EXPECT_THAT(exp, HasSubstr("retainBlock("));
    EXPECT_THAT(exp, HasSubstr("switch_nvdec_output_export("));
    EXPECT_EQ(exp.find("IOLockLock(lock_);"), std::string::npos);

    const std::string pres = Body(client, "IOReturn AppleD5500UserClient::presentMethod(");
    EXPECT_THAT(pres, HasSubstr("retainBlock("));
    EXPECT_THAT(pres, HasSubstr("tegra_vic_present("));
    EXPECT_EQ(pres.find("switch_dcache_invalidate("), std::string::npos);
    EXPECT_EQ(pres.find("switch_dcache_clean_invalidate("), std::string::npos);
    EXPECT_EQ(pres.find("IOLockLock(lock_);"), std::string::npos);

    const std::string runBody = Body(client, "IOReturn AppleD5500UserClient::run(");
    EXPECT_THAT(runBody, HasSubstr("switch_dcache_invalidate_lines("));
    EXPECT_THAT(runBody, HasSubstr("switch_dcache_sync();"));
    EXPECT_EQ(runBody.find("switch_dcache_clean_invalidate("), std::string::npos);
}
}  // namespace
