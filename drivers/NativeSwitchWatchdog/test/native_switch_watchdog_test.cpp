// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>

#include "bazel/testing/source_text.h"
// NOLINTNEXTLINE(bugprone-suspicious-include): host test compiles the driver translation unit against stubs
#include "../NativeSwitchWatchdog.cpp"

namespace {
namespace wd_test {
IOPMrootDomain gRootDomain;
#if DEVELOPMENT || DEBUG
IOService gInterruptNub;
#endif
bool gOriginalStartSucceeds = true;
bool gWillShutdown = false;
bool gHeartbeatArmResult = true;
bool gObservedGlobalAtRegister = false;
bool gObservedIokitOffAtRegister = false;
IOServiceInterestHandler gPowerHandler = nullptr;
void *gPowerTarget = nullptr;

std::mutex gSensorMu;
std::condition_variable gSensorCv;
bool gSensorHold = false;
bool gSensorEntered = false;
bool gSensorResult = true;
const char *gSensorWhy = "missing sensor";
unsigned gSensorWaitCalls = 0;

void reset()
{
    watchdog_stub::gFailAddEventSource = false;
    watchdog_stub::gRemoveEventSourceCalls = 0;
    watchdog_stub::gDoubleRemoveCalls = 0;
    watchdog_stub::gPowerRegisterInGate = 0;
    watchdog_stub::gPowerRemoveInGate = 0;
    watchdog_stub::gNubLookupInGate = 0;
    watchdog_stub::gPowerRemoveCalls = 0;
    watchdog_stub::gLastTimer = nullptr;
    watchdog_stub::gOnRegisterService = nullptr;
    {
        const std::lock_guard<std::mutex> guard(watchdog_stub::gThreadCallDoneMu);
        watchdog_stub::gThreadCallCompletions = 0;
    }
    gOriginalStartSucceeds = true;
    gWillShutdown = false;
    gHeartbeatArmResult = true;
    gObservedGlobalAtRegister = false;
    gObservedIokitOffAtRegister = false;
    gPowerHandler = nullptr;
    gPowerTarget = nullptr;
    __atomic_store_n(&gWatchdog, nullptr, __ATOMIC_RELEASE);
    {
        const std::lock_guard<std::mutex> guard(gSensorMu);
        gSensorHold = false;
        gSensorEntered = false;
        gSensorResult = true;
        gSensorWhy = "missing sensor";
        gSensorWaitCalls = 0;
    }
}

void waitThreadCallCompletions(unsigned target)
{
    std::unique_lock<std::mutex> lock(watchdog_stub::gThreadCallDoneMu);
    watchdog_stub::gThreadCallDoneCv.wait(lock, [target] {
        return watchdog_stub::gThreadCallCompletions >= target;
    });
}

void releaseSensorWait(bool ok, const char *why = "")
{
    {
        const std::lock_guard<std::mutex> guard(gSensorMu);
        gSensorResult = ok;
        gSensorWhy = why;
        gSensorHold = false;
    }
    gSensorCv.notify_all();
}
}  // namespace wd_test
}  // namespace

IOPMrootDomain *IOService::getPMRootDomain()
{
    return &wd_test::gRootDomain;
}

extern "C" {
bool switch_original_watchdog_start(IOWatchdog *watchdog, IOService *, void *, uint32_t)
{
    if (!wd_test::gOriginalStartSucceeds)
        return false;
    watchdog->setUserspaceMonitoring(true);
    watchdog->setIOKitMonitoring(true);
    watchdog->setCheckinDeadline(mach_absolute_time() + 600ULL * kSecondScale);
    watchdog_stub::gOnRegisterService = [](IOService *svc) {
        const auto *wd = static_cast<const IOWatchdog *>(svc);
        wd_test::gObservedGlobalAtRegister = (__atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE) == wd);
        wd_test::gObservedIokitOffAtRegister = !wd->ioKitMonitoring();
    };
    watchdog->registerService();
    watchdog_stub::gOnRegisterService = nullptr;
    watchdog->enableWatchdog();
    return true;
}

void switch_original_watchdog_check(IOWatchdog *)
{}

boolean_t IOPMRootDomainGetWillShutdown(void)
{
    return wd_test::gWillShutdown ? 1 : 0;
}

IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler handler, void *self, void *)
{
    if (watchdog_stub::gGateDepth > 0)
        ++watchdog_stub::gPowerRegisterInGate;
    wd_test::gPowerHandler = handler;
    wd_test::gPowerTarget = self;
    auto *notifier = new IONotifier;
    notifier->heapOwned_ = true;
    return notifier;
}

int switch_sensors_wait_ready(unsigned int, char *why, unsigned long len)
{
    std::unique_lock<std::mutex> lock(wd_test::gSensorMu);
    ++wd_test::gSensorWaitCalls;
    wd_test::gSensorEntered = true;
    wd_test::gSensorCv.notify_all();
    wd_test::gSensorCv.wait(lock, [] {
        return !wd_test::gSensorHold;
    });
    if (!wd_test::gSensorResult && why && len)
        snprintf(why, len, "%s", wd_test::gSensorWhy);
    return wd_test::gSensorResult ? 1 : 0;
}

#if DEVELOPMENT || DEBUG
const char *switch_heartbeat_arm(bool *armed)
{
    *armed = wd_test::gHeartbeatArmResult;
    return *armed ? "heartbeat armed" : "heartbeat not armed";
}

void switch_heartbeat_interrupt(void)
{}
#endif
}

#if DEVELOPMENT || DEBUG
IOService *switch_interrupt_nub(uint32_t, bool)
{
    if (watchdog_stub::gGateDepth > 0)
        ++watchdog_stub::gNubLookupInGate;
    return &wd_test::gInterruptNub;
}
#endif

namespace {

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

TEST(NativeSwitchWatchdogTest, StartPublishesGlobalAndDisablesIOKitMonitoringBeforeRegisterService)
{
    wd_test::reset();
    NativeSwitchWatchdog wd;
    IOService provider;
    ASSERT_TRUE(wd.start(&provider));
    EXPECT_TRUE(wd_test::gObservedGlobalAtRegister);
    EXPECT_TRUE(wd_test::gObservedIokitOffAtRegister);
    EXPECT_EQ(wd.registerCalls, 1u);
    EXPECT_EQ(__atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE), &wd);
    wd.stop(&provider);
    EXPECT_EQ(__atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE), nullptr);
    EXPECT_EQ(wd.watchdogStopCalls, 1u);
    wd.free();
}

TEST(NativeSwitchWatchdogTest, NewUserClientDoesNotBlockAndArmsOnlyAfterAsyncVerdictReady)
{
    wd_test::reset();
    {
        const std::lock_guard<std::mutex> guard(wd_test::gSensorMu);
        wd_test::gSensorHold = true;
    }

    NativeSwitchWatchdog wd;
    IOService provider;
    ASSERT_TRUE(wd.start(&provider));

    IOUserClient *client = nullptr;
    ASSERT_EQ(wd.newUserClient(nullptr, nullptr, 0, nullptr, &client), kIOReturnSuccess);
    EXPECT_EQ(watchdog_stub::gPowerRegisterInGate, 0u);
    EXPECT_EQ(watchdog_stub::gNubLookupInGate, 0u);

    // Wait until background worker has entered switch_sensors_wait_ready().
    {
        std::unique_lock<std::mutex> lock(wd_test::gSensorMu);
        wd_test::gSensorCv.wait(lock, [] {
            return wd_test::gSensorEntered;
        });
    }
    // Timer must stay disarmed while verdict is pending.
    ASSERT_NE(watchdog_stub::gLastTimer, nullptr);
    {
        const std::lock_guard<std::mutex> guard(watchdog_stub::gLastTimer->mu);
        EXPECT_FALSE(watchdog_stub::gLastTimer->armed);
    }
    EXPECT_EQ(wd_test::gSensorWaitCalls, 1u);

    // Release sensors as ready and wait for the async verdict worker to arm the timer.
    wd_test::releaseSensorWait(true);
    wd_test::waitThreadCallCompletions(1);
    {
        const std::lock_guard<std::mutex> guard(watchdog_stub::gLastTimer->mu);
        EXPECT_TRUE(watchdog_stub::gLastTimer->armed);
    }
    ASSERT_NE(wd_test::gPowerHandler, nullptr);
    wd_test::gPowerHandler(wd_test::gPowerTarget, nullptr, kIOMessageSystemWillSleep, nullptr, nullptr, 0);
    {
        const std::lock_guard<std::mutex> guard(watchdog_stub::gLastTimer->mu);
        EXPECT_FALSE(watchdog_stub::gLastTimer->armed);
    }
    wd_test::gPowerHandler(wd_test::gPowerTarget, nullptr, kIOMessageSystemHasPoweredOn, nullptr, nullptr, 0);
    {
        const std::lock_guard<std::mutex> guard(watchdog_stub::gLastTimer->mu);
        EXPECT_TRUE(watchdog_stub::gLastTimer->armed);
    }

    wd.stop(&provider);
    EXPECT_EQ(watchdog_stub::gPowerRemoveInGate, 0u);
    EXPECT_EQ(watchdog_stub::gPowerRemoveCalls, 1u);
    EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
    wd.free();
    EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
}

TEST(NativeSwitchWatchdogTest, AsyncVerdictFailureTurnsUserspaceMonitoringOff)
{
    wd_test::reset();
    {
        const std::lock_guard<std::mutex> guard(wd_test::gSensorMu);
        wd_test::gSensorHold = true;
    }

    NativeSwitchWatchdog wd;
    IOService provider;
    ASSERT_TRUE(wd.start(&provider));

    IOUserClient *client = nullptr;
    ASSERT_EQ(wd.newUserClient(nullptr, nullptr, 0, nullptr, &client), kIOReturnSuccess);
    {
        std::unique_lock<std::mutex> lock(wd_test::gSensorMu);
        wd_test::gSensorCv.wait(lock, [] {
            return wd_test::gSensorEntered;
        });
    }
    EXPECT_TRUE(wd.userspaceMonitoring());
    wd_test::releaseSensorWait(false, "SOC_THERM");
    wd_test::waitThreadCallCompletions(1);

    EXPECT_FALSE(wd.userspaceMonitoring());
    EXPECT_EQ(wd.checkinDeadline(), 0ULL);
    wd.stop(&provider);
    EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
    wd.free();
}

TEST(NativeSwitchWatchdogTest, HeartbeatArmFailureDoesNotDoubleRemoveEventSource)
{
    wd_test::reset();
    wd_test::gHeartbeatArmResult = false;
    NativeSwitchWatchdog wd;
    IOService provider;
    ASSERT_TRUE(wd.start(&provider));

    IOUserClient *client = nullptr;
    ASSERT_EQ(wd.newUserClient(nullptr, nullptr, 0, nullptr, &client), kIOReturnSuccess);
    wd.stop(&provider);
    wd.free();
    EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
}

TEST(NativeSwitchWatchdogTest, StartFailureCleansUpWithoutLeaks)
{
    wd_test::reset();
    watchdog_stub::gFailAddEventSource = true;
    {
        NativeSwitchWatchdog wd;
        IOService provider;
        EXPECT_FALSE(wd.start(&provider));
        EXPECT_EQ(__atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE), nullptr);
        wd.free();
        EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
    }

    wd_test::reset();
    wd_test::gOriginalStartSucceeds = false;
    {
        NativeSwitchWatchdog wd;
        IOService provider;
        EXPECT_FALSE(wd.start(&provider));
        EXPECT_EQ(__atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE), nullptr);
        wd.free();
        EXPECT_EQ(watchdog_stub::gDoubleRemoveCalls, 0u);
    }
}

TEST(NativeSwitchWatchdogSource, AuditInvariantsHold)
{
    const std::string src = SourceText("../NativeSwitchWatchdog.cpp");
    const CodeText newUc = Block(src, "IOReturn NativeSwitchWatchdog::newUserClient(");
    EXPECT_FALSE(newUc.has("switch_sensors_wait_ready("));
    EXPECT_FALSE(newUc.has("IOLockSleep("));

    const CodeText conn = Block(src, "IOReturn NativeSwitchWatchdog::connectedGated(");
    EXPECT_FALSE(conn.has("registerPrioritySleepWakeInterest("));
    EXPECT_FALSE(conn.has("switch_interrupt_nub("));

    const CodeText hb = Block(src, "const char *NativeSwitchWatchdog::armHeartbeat(");
    EXPECT_FALSE(hb.has("switch_interrupt_nub("));

    const CodeText reg = Block(src, "void NativeSwitchWatchdog::registerService(");
    EXPECT_TRUE(reg.before("setIOKitMonitoring(false);", "IOWatchdog::registerService("));
    EXPECT_TRUE(reg.before("__atomic_store_n(&gWatchdog, this, __ATOMIC_RELEASE);", "IOWatchdog::registerService("));

    const std::string pub = SourceText("../NativeSwitchWatchdogPublish.cpp");
    const CodeText pubFn = Block(pub, "int switch_watchdog_publish(");
    EXPECT_TRUE(pubFn.has("watchdog->detach(provider);"));
}

TEST(NativeSwitchWatchdogTest, ShutdownSignalsDuringWillShutdownDoNotDisableWatchdog)
{
    wd_test::reset();
    NativeSwitchWatchdog wd;
    IOService provider;
    ASSERT_TRUE(wd.start(&provider));
    EXPECT_TRUE(wd.userspaceMonitoring());

    wd_test::gWillShutdown = true;
    switch_watchdogd_crashed(42, 15);
    EXPECT_TRUE(wd.userspaceMonitoring());
    switch_watchdogd_crashed(42, 9);
    EXPECT_TRUE(wd.userspaceMonitoring());

    switch_watchdogd_crashed(42, 6);
    EXPECT_FALSE(wd.userspaceMonitoring());

    wd.stop(&provider);
    wd.free();
}

}  // namespace
