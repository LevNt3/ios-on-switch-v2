// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(ArmGICSource, SerializesSteeringAndPreservesLicOnSuspend)
{
    const std::string gic = SourceText("../ArmGIC.cpp");

    const std::string init = Body(gic, "void ArmGIC::initVector(");
    const size_t initLock = init.find("IOSimpleLockLockDisableInterrupt(controllerLock)");
    const size_t initTarget = init.find("targetFor(intid)");
    const size_t initWrite = init.find("write8(GICD_ITARGETSR + intid, target)");
    ASSERT_NE(initLock, std::string::npos);
    ASSERT_NE(initTarget, std::string::npos);
    ASSERT_NE(initWrite, std::string::npos);
    EXPECT_LT(initLock, initTarget);
    EXPECT_LT(initTarget, initWrite);
    EXPECT_THAT(init, HasSubstr("programmedTarget[intid] = target;"));
    EXPECT_THAT(init, HasSubstr("licEnabled[bank] |= bit;"));

    const std::string enable = Body(gic, "void ArmGIC::enableVector(");
    EXPECT_THAT(enable, HasSubstr("IOSimpleLockLockDisableInterrupt(controllerLock)"));
    EXPECT_THAT(enable, HasSubstr("programmedTarget[intid]"));
    EXPECT_THAT(enable, HasSubstr("desiredTarget[intid]"));

    const std::string online = Body(gic, "void ArmGIC::cpuOnline(");
    const size_t onlineLock = online.find("IOSimpleLockLockDisableInterrupt(controllerLock)");
    const size_t onlineFrame = online.find("frameTarget()");
    ASSERT_NE(onlineLock, std::string::npos);
    ASSERT_NE(onlineFrame, std::string::npos);
    EXPECT_LT(onlineLock, onlineFrame);
    EXPECT_THAT(online, HasSubstr("applySteerLocked("));

    const std::string apply = Between(gic, "bool applySteerLocked(", "\n    }\n");
    EXPECT_THAT(apply, HasSubstr("isLiveLevelLocked(intid)"));

    const std::string suspend = Body(gic, "void ArmGIC::suspend()");
    EXPECT_THAT(suspend, HasSubstr("licRead(bank, ICTLR_CPU_IER)"));
    EXPECT_THAT(suspend, Not(HasSubstr("savedEnable[kFirstSpi / 32 + bank]")));

    const std::string resume = Body(gic, "void ArmGIC::resume()");
    EXPECT_THAT(resume, HasSubstr("~(savedEnable[i] & edge[i])"));
    EXPECT_THAT(resume, Not(HasSubstr("write32(GICD_ICPENDR + i * 4, 0xffffffffu)")));
    EXPECT_THAT(resume, HasSubstr("write8(GICD_ITARGETSR + intid, cpu0Target);"));
    EXPECT_THAT(resume, HasSubstr("setSteerPendingLocked(intid);"));
    EXPECT_THAT(resume, HasSubstr("isPerCoreSpi(intid)"));
}

TEST(ArmGICSource, SideEffectFreeReadyWaitQueueSharedAcquireDispatchAndFreeNubs)
{
    const std::string gic = SourceText("../ArmGIC.cpp");

    const std::string ready = Body(gic, "bool switch_interrupts_ready()");
    EXPECT_THAT(ready, HasSubstr("__atomic_load_n(&gGic, __ATOMIC_ACQUIRE) != nullptr"));
    EXPECT_THAT(ready, Not(HasSubstr("ArmGIC::shared()")));

    const std::string shared = Body(gic, "ArmGIC *ArmGIC::shared()");
    EXPECT_THAT(shared, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(shared, HasSubstr("assert_wait("));
    EXPECT_THAT(shared, HasSubstr("thread_wakeup("));

    const std::string dispatch = Body(gic, "extern \"C\" bool switch_gic_dispatch(");
    EXPECT_THAT(dispatch, HasSubstr("__atomic_load_n(&gGic, __ATOMIC_ACQUIRE)"));

    const std::string freeFn = Body(gic, "void ArmGIC::free()");
    const size_t detachPos = freeFn.find("nubs[intid]->detach(this)");
    const size_t releasePos = freeFn.find("OSSafeReleaseNULL(nubs[intid])");
    const size_t deletePos = freeFn.find("IODelete(nubs");
    ASSERT_NE(detachPos, std::string::npos);
    ASSERT_NE(releasePos, std::string::npos);
    ASSERT_NE(deletePos, std::string::npos);
    EXPECT_LT(detachPos, deletePos);
    EXPECT_LT(releasePos, deletePos);
}
