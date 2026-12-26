// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

TEST(NativeKeyStoreEventsSource, SeProbeMasksInterruptsAndNeverPanicsOnTimeout)
{
    const std::string se = SourceText("../TegraSecurityEngine.cpp");
    const CodeText claim = Block(se, "ProbeClaim(const Engine &engine, uint32_t engineId)");
    EXPECT_TRUE(
        claim.before("tegra_se_claim(id, TEGRA_SE_OWNER_AKS_PROBE, 1000)", "savedIntEnable = se.r(kIntEnable);"));
    EXPECT_TRUE(claim.before("savedIntEnable = se.r(kIntEnable);", "se.w(kIntEnable, 0);"));
    EXPECT_TRUE(claim.before("se.w(kIntEnable, 0);", "se.w(kIntStatus, se.r(kIntStatus));"));

    const CodeText release = Block(se, "~ProbeClaim()");
    EXPECT_TRUE(release.before("se.w(kIntStatus, se.r(kIntStatus));", "se.w(kIntEnable, savedIntEnable);"));
    EXPECT_TRUE(release.before("se.w(kIntEnable, savedIntEnable);", "tegra_se_release(id, TEGRA_SE_OWNER_AKS_PROBE);"));

    const CodeText wait = Block(se, "bool waitFor(Block &b, uint64_t deadline, const char *what, Done done)");
    EXPECT_FALSE(wait.has("panic("));

    const CodeText probe = Block(se, "extern \"C\" void native_aks_se_probe(void)");
    EXPECT_TRUE(probe.has("__atomic_exchange_n(&probed, true, __ATOMIC_ACQ_REL)"));
}

TEST(NativeKeyStoreEventsSource, DeviceKeyStartSerializesAndBagUuidWipesMac)
{
    const std::string key = SourceText("../AKSDeviceKey.cpp");
    const CodeText start = Block(key, "extern \"C\" void native_aks_device_key_start(void)");
    EXPECT_TRUE(start.has("IOLockSleep(lock, &gDeviceKeyState, THREAD_UNINT)"));
    EXPECT_TRUE(start.has("__atomic_store_n(&gDeviceKeyReady, true, __ATOMIC_RELEASE)"));
    EXPECT_TRUE(start.has("IOLockWakeup(lock, &gDeviceKeyState, false)"));
    EXPECT_FALSE(start.has("native_aks_se_probe"));

    const CodeText ready = Block(key, "bool deviceKeyReady()");
    EXPECT_TRUE(ready.has("__atomic_load_n(&gDeviceKeyReady, __ATOMIC_ACQUIRE)"));

    const CodeText uuid = Block(key, "extern \"C\" IOReturn native_aks_bag_uuid(uint32_t keybag, uint8_t uuid[16])");
    EXPECT_TRUE(uuid.before("memcpy(uuid, mac, 16);", "aks::wipe(mac, sizeof mac);"));
}

TEST(NativeKeyStoreEventsSource, UserClientChecksInactivePreparesDescriptorAndSchedulesProbeAsync)
{
    const std::string events = SourceText("../NativeKeyStoreEvents.cpp");
    const CodeText external = Block(events, "IOReturn externalMethod(");
    EXPECT_TRUE(external.startsWith("if (isInactive()) return kIOReturnNotAttached;"));

    const CodeText write = Block(events, "static IOReturn writeStructure(");
    EXPECT_TRUE(write.before("desc->prepare(kIODirectionIn)", "desc->writeBytes(0, bytes, n)"));
    EXPECT_TRUE(write.before("desc->writeBytes(0, bytes, n)", "desc->complete(kIODirectionIn)"));
    EXPECT_TRUE(write.before("desc->complete(kIODirectionIn)", "if (wrote != n) return kIOReturnVMError;"));

    const CodeText start = Block(events, "bool start(IOService *provider) override");
    EXPECT_TRUE(start.before("registerService();", "scheduleSeProbe();"));

    const CodeText schedule = Block(events, "void scheduleSeProbe()");
    EXPECT_TRUE(schedule.before("thread_call_allocate_with_options(", "thread_call_enter(call);"));
}
