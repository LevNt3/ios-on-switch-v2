// Architectural source guards on drivers/SwitchWLAN: lock in the event-driven IOKit design, SC7 quiescing,
// release-build hygiene, and multi-client IO80211UserClient wiring.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

constexpr const char *kWlanSources[] = {
    "../SwitchWLAN.cpp",
    "../SwitchWLANStationFsm.cpp",
    "../SwitchWLANOffloads.cpp",
    "../SwitchWLANAwdlBridge.cpp",
    "../TegraPCIe.cpp",
    "../SwitchWLANChip.cpp",
    "../SwitchWLANMsgbuf.cpp",
    "../../../kits/SwitchLock/SwitchWorkSignal.cpp",
    "../SwitchWLANUserClient.cpp",
    "../SwitchWLANNet.cpp",
    "../SwitchWLANFamily.cpp",
    "../SwitchWLANApple80211.cpp",
    "../SwitchWLANAwdl.cpp",
    "../SwitchWLANAddrMonitor.c",
    "../SwitchWLANA3Radio.cpp",
    "../SwitchWLANA3Data.cpp",
    "../SwitchWLANA3Lifecycle.cpp",
    "../SwitchWLANA3Schedule.cpp",
    "../SwitchWLANA3Clock.cpp",
};

TEST(SwitchWlanSource, EventDrivenNoLocksSleepsOrThreadCalls)
{
    for (const char *path : kWlanSources) {
        SCOPED_TRACE(path);
        const std::string source = SourceText(path);
        // Leaf cross-context handoff locks are only permitted in the BSD/UserClient/AWDL boundary files.
        const bool allowsLeafHandoffLock =
            std::strcmp(path, "../SwitchWLANUserClient.cpp") == 0 || std::strcmp(path, "../SwitchWLANNet.cpp") == 0 ||
            std::strcmp(path, "../SwitchWLANApple80211.cpp") == 0 || std::strcmp(path, "../SwitchWLANAwdl.cpp") == 0;
        if (!allowsLeafHandoffLock) {
            EXPECT_THAT(source, Not(HasSubstr("IOLockAlloc(")));
            EXPECT_THAT(source, Not(HasSubstr("IOLockLock(")));
        }
        EXPECT_THAT(source, Not(HasSubstr("IOLockSleep")));
        EXPECT_THAT(source, Not(HasSubstr("IOSleep(")));
        EXPECT_THAT(source, Not(HasSubstr("thread_block(")));
        EXPECT_THAT(source, Not(HasSubstr("kernel_thread_start")));
        if (std::strcmp(path, "../SwitchWLAN.cpp") == 0) {
            // SwitchWLAN.cpp uses one THREAD_CALL_OPTIONS_ONCE bootPublishCall_ to keep kext loading off loop_.
            EXPECT_THAT(source, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
            EXPECT_THAT(source, HasSubstr("thread_call_cancel_wait(bootPublishCall_)"));
            EXPECT_THAT(source, HasSubstr("thread_call_free(bootPublishCall_)"));
        } else if (std::strcmp(path, "../SwitchWLANAwdl.cpp") == 0) {
            EXPECT_THAT(source, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
        } else {
            EXPECT_THAT(source, Not(HasSubstr("thread_call_allocate")));
        }
    }
}

TEST(SwitchWlanSource, MsgbufUsesInterruptsAndTimerNotBusySpin)
{
    const std::string msgbuf = SourceText("../SwitchWLANMsgbuf.cpp");
    EXPECT_THAT(msgbuf, Not(HasSubstr("IODelay(")));
    EXPECT_THAT(msgbuf, HasSubstr("if (length && data)"));
    EXPECT_THAT(msgbuf, HasSubstr("chip_->liveFlags() == 0xFFFFFFFFu"));
    EXPECT_THAT(msgbuf, HasSubstr("#if SWITCH_WLAN_MSGBUF_STATS"));
}

TEST(SwitchWlanSource, En0AndAwdlExposeMultiClientUserClientWithSandboxGrant)
{
    const std::string family = SourceText("../SwitchWLANFamily.cpp");
    EXPECT_THAT(family, HasSubstr("NativeSandboxGrantProcess"));
    EXPECT_THAT(family, HasSubstr("newUserClient"));
    EXPECT_THAT(family, HasSubstr("swlan::net::en0_new_user_client"));

    const std::string awdl = SourceText("../SwitchWLANAwdl.cpp");
    EXPECT_THAT(awdl, HasSubstr("SwitchIO80211UserClient::openClient"));
    EXPECT_THAT(awdl, HasSubstr("SWITCH_A80211_AWDL_CLIENT_PROCESS"));
}

TEST(SwitchWlanSource, BootPublishOffloadedLifecycleCleanAndPublishReleasesRef)
{
    const std::string core = SourceText("../SwitchWLAN.cpp");
    const std::string finishBoot = Body(core, "void SwitchWLAN::finishBootSuccess()");
    ASSERT_FALSE(finishBoot.empty());
    EXPECT_THAT(finishBoot, Not(HasSubstr("switch_wlan_net_start(")));
    EXPECT_THAT(finishBoot, Not(HasSubstr("switch_wlan_awdl_capable(")));
    EXPECT_THAT(finishBoot, HasSubstr("thread_call_enter(bootPublishCall_)"));

    EXPECT_THAT(core, HasSubstr("void SwitchWLAN::stop(IOService *provider)"));
    EXPECT_THAT(core, HasSubstr("void SwitchWLAN::free()"));
    EXPECT_THAT(core, HasSubstr("mb_.detach();"));
    EXPECT_THAT(core, HasSubstr("chip_.cancelBoot();"));

    const std::string publish = Body(core, "extern \"C\" int switch_wlan_publish(void)");
    ASSERT_FALSE(publish.empty());
    EXPECT_THAT(publish, HasSubstr("candidate->release();\n    return 0;"));
}

TEST(SwitchWlanSource, Sc7SuspendQuiescesInterruptsTimersKeepalivesAndBar0Window)
{
    const std::string core = SourceText("../SwitchWLAN.cpp");
    const std::string offloads = SourceText("../SwitchWLANOffloads.cpp");

    const std::string svc = Body(core, "void SwitchWLAN::serviceInterrupt(bool fromMsi)");
    ASSERT_FALSE(svc.empty());
    const size_t d3Ack = svc.find("onWowD3Acked();");
    const size_t rearm = svc.find("mb_.rearmInterrupts();");
    ASSERT_NE(d3Ack, std::string::npos);
    ASSERT_NE(rearm, std::string::npos);
    EXPECT_NE(svc.find("if (sleepPhase_ == SleepPhase::kParked)\n                return;", d3Ack), std::string::npos);

    const std::string sleepFsm = Body(offloads, "void SwitchWLAN::startSleepFsm(");
    ASSERT_FALSE(sleepFsm.empty());
    EXPECT_THAT(sleepFsm, Not(HasSubstr("collect_keepalives(")));
    EXPECT_THAT(sleepFsm, HasSubstr("a3ExpiryTimer_->cancelTimeout();"));
    EXPECT_THAT(sleepFsm, HasSubstr("awdlTimer_->cancelTimeout();"));

    const std::string sysSleep = Body(offloads, "bool SwitchWLAN::systemSleep()");
    ASSERT_FALSE(sysSleep.empty());
    EXPECT_THAT(sysSleep, HasSubstr("swlan::net::collect_keepalives("));
    EXPECT_THAT(sysSleep, HasSubstr("if (!sleepDone_)"));
    EXPECT_THAT(sysSleep, HasSubstr("parkFinish(false);"));

    const std::string park = Body(offloads, "void SwitchWLAN::parkFinish(bool wow)");
    ASSERT_FALSE(park.empty());
    EXPECT_THAT(park, HasSubstr("ioctlTimer_->cancelTimeout();"));

    const std::string resume = Body(offloads, "void SwitchWLAN::stepResumeFromWowPcie()");
    ASSERT_FALSE(resume.empty());
    const size_t invPos = resume.find("chip_.invalidateWindow();");
    const size_t enPos = resume.find("mb_.enableInterrupts();");
    ASSERT_NE(invPos, std::string::npos);
    ASSERT_NE(enPos, std::string::npos);
    EXPECT_LT(invPos, enPos);
}

TEST(SwitchWlanSource, PadctlLockReleasedAcrossDelaysAndAddrMonitorBounded)
{
    const std::string pcie = SourceText("../TegraPCIe.cpp");
    const std::string uphy = Body(pcie, "bool TegraPcie::uphy(");
    ASSERT_FALSE(uphy.empty());
    const size_t loopPos = uphy.find("for (const uint32_t bit : kAuxMuxLp0)");
    ASSERT_NE(loopPos, std::string::npos);
    const size_t delayPos = uphy.find("IODelay(200);", loopPos);
    const size_t lockPos = uphy.find("SwitchPadctlLocked", loopPos);
    const size_t closeBrace = uphy.find('}', lockPos);
    ASSERT_NE(lockPos, std::string::npos);
    ASSERT_NE(delayPos, std::string::npos);
    ASSERT_NE(closeBrace, std::string::npos);
    EXPECT_LT(closeBrace, delayPos);

    const std::string addrMon = SourceText("../SwitchWLANAddrMonitor.c");
    EXPECT_THAT(addrMon, HasSubstr("ADDR_MAX_MSGS_PER_SYNC"));
    EXPECT_THAT(addrMon, Not(HasSubstr("printf(")));
    EXPECT_THAT(addrMon, HasSubstr("IOLog("));
    EXPECT_THAT(addrMon, HasSubstr("IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV6"));

    const std::string pads = Body(pcie, "void TegraPcie::pads()");
    EXPECT_THAT(pads, HasSubstr("PIN_WIFI_WAKE"));
    EXPECT_THAT(pads, HasSubstr("kPinPullDown | kPinTristate | kPinInput"));
    EXPECT_THAT(Body(pcie, "void TegraPcie::moduleResetLow()"),
                HasSubstr("pinmux_.modify(PIN_WIFI_RST, kPinPupd, kPinPullDown);"));
    EXPECT_THAT(Body(pcie, "void TegraPcie::moduleResetHigh()"),
                HasSubstr("pinmux_.modify(PIN_WIFI_RST, kPinPupd, kPinPullUp);"));

    const std::string chip = SourceText("../SwitchWLANChip.cpp");
    const std::string macFn = Body(chip, "extern \"C\" int switch_wlan_mac(");
    ASSERT_FALSE(macFn.empty());
    EXPECT_THAT(macFn, HasSubstr("__ATOMIC_ACQUIRE"));
    EXPECT_THAT(macFn, HasSubstr("__ATOMIC_RELEASE"));
}

TEST(SwitchWlanSource, ReleaseStripsDiagnosticIoctlsAndIdleStatsWakeups)
{
    const std::string offloads = SourceText("../SwitchWLANOffloads.cpp");
    const std::string core = SourceText("../SwitchWLAN.cpp");

    const std::string onStats = Body(offloads, "void SwitchWLAN::onStatsTimer(");
    ASSERT_FALSE(onStats.empty());
    EXPECT_THAT(onStats, Not(HasSubstr("statsTimer_->setTimeoutMS(")));
    EXPECT_THAT(core, HasSubstr("kIdleWatchdogMs"));
    EXPECT_THAT(core, HasSubstr("#if DEVELOPMENT || DEBUG\n        self->coexBringUpAsync();"));

    const std::string logLink = Body(offloads, "void SwitchWLAN::logLinkAsync()");
    ASSERT_FALSE(logLink.empty());
    EXPECT_THAT(logLink, HasSubstr("#if DEVELOPMENT || DEBUG"));
    EXPECT_THAT(logLink, HasSubstr("WLC_GET_RATE"));
}

TEST(SwitchWlanSource, En0TxStartAndPassthroughStayOffNetGate)
{
    const std::string net = SourceText("../SwitchWLANNet.cpp");
    const std::string txReady = Body(net, "void on_tx_ready()");
    ASSERT_FALSE(txReady.empty());
    EXPECT_THAT(txReady, HasSubstr("ifnet_start(ifp);"));
    EXPECT_THAT(txReady, Not(HasSubstr("signal_en0_tx_start(")));

    const std::string output = Body(net, "IOReturn swlan::net::output(");
    ASSERT_FALSE(output.empty());
    EXPECT_THAT(output, HasSubstr("ifnet_start(ifp);"));
    EXPECT_THAT(output, Not(HasSubstr("signal_en0_tx_start(")));

    const std::string uc = SourceText("../SwitchWLANUserClient.cpp");
    const std::string getFn = Body(uc, "int en0PassthroughGet(");
    const std::string setFn = Body(uc, "int en0PassthroughSet(");
    const std::string scanFn = Body(uc, "void schedule_cached_scan(");
    ASSERT_FALSE(getFn.empty());
    ASSERT_FALSE(setFn.empty());
    ASSERT_FALSE(scanFn.empty());
    EXPECT_THAT(getFn, Not(HasSubstr("runAction(")));
    EXPECT_THAT(getFn, Not(HasSubstr("net_gate()")));
    EXPECT_THAT(setFn, Not(HasSubstr("runAction(")));
    EXPECT_THAT(setFn, Not(HasSubstr("net_gate()")));
    EXPECT_THAT(scanFn, Not(HasSubstr("setTimeoutMS(")));
    EXPECT_THAT(scanFn, HasSubstr("kNetBitCachedScan"));
}

TEST(SwitchWlanSource, ShutdownEarlySleepNonWowAndWowResumeInvariants)
{
    const std::string stationHdr = SourceText("../SwitchWLANStation.h");
    EXPECT_THAT(stationHdr, HasSubstr("void switch_wlan_shutdown(void);"));

    const std::string bridge = SourceText("../SwitchWLANAwdlBridge.cpp");
    EXPECT_THAT(bridge, HasSubstr("extern \"C\" void switch_wlan_shutdown(void)"));
    EXPECT_THAT(Body(bridge, "extern \"C\" void switch_wlan_shutdown(void)"), HasSubstr("systemShutdown();"));

    const std::string offloads = SourceText("../SwitchWLANOffloads.cpp");
    const std::string shutdown = Body(offloads, "void SwitchWLAN::systemShutdown()");
    ASSERT_FALSE(shutdown.empty());
    EXPECT_THAT(shutdown, HasSubstr("__atomic_exchange_n(&shutdownDone_, 1u, __ATOMIC_ACQ_REL)"));
    EXPECT_THAT(shutdown, HasSubstr("cancelAllTimersLocked();"));
    EXPECT_THAT(shutdown, HasSubstr("mb_.disableInterrupts();"));
    EXPECT_THAT(shutdown, HasSubstr("disableMsi();"));
    EXPECT_THAT(shutdown, HasSubstr("pcie_.disableBusMaster();"));
    EXPECT_THAT(shutdown, HasSubstr("pcie_.suspendForWow();"));
    EXPECT_THAT(shutdown, HasSubstr("pcie_.moduleResetLow();"));
    EXPECT_LT(shutdown.find("pcie_.disableBusMaster();"), shutdown.find("pcie_.suspendForWow();"));
    EXPECT_LT(shutdown.find("pcie_.suspendForWow();"), shutdown.find("pcie_.moduleResetLow();"));

    const std::string sysSleep = Body(offloads, "bool SwitchWLAN::systemSleep()");
    ASSERT_FALSE(sysSleep.empty());
    EXPECT_THAT(sysSleep, HasSubstr("if (!bootReadyOnce_)"));
    EXPECT_THAT(sysSleep, HasSubstr("pcie_.disableBusMaster();"));
    EXPECT_THAT(sysSleep, HasSubstr("pcie_.suspendForWow();"));
    EXPECT_THAT(sysSleep, HasSubstr("pcie_.moduleResetLow();"));
    EXPECT_THAT(sysSleep, HasSubstr("sleepPhase_ = SleepPhase::kParked;"));

    const std::string sysWake = Body(offloads, "void SwitchWLAN::systemWake()");
    ASSERT_FALSE(sysWake.empty());
    EXPECT_THAT(sysWake, HasSubstr("if (!bootReadyOnce_)"));
    EXPECT_THAT(sysWake, HasSubstr("startBringUp();"));
    EXPECT_LT(sysWake.find("startBringUp();"), sysWake.find("startRecover(true);"));

    const std::string park = Body(offloads, "void SwitchWLAN::parkFinish(bool wow)");
    ASSERT_FALSE(park.empty());
    EXPECT_THAT(park, HasSubstr("mb_.disableInterrupts();"));
    EXPECT_THAT(park, HasSubstr("pcie_.disableBusMaster();"));
    EXPECT_THAT(park, HasSubstr("pcie_.suspendForWow();"));
    EXPECT_THAT(park, HasSubstr("pcie_.moduleResetLow();"));
    EXPECT_LT(park.find("lost(\"system sleep\");"), park.find("pcie_.disableBusMaster();"));
    EXPECT_LT(park.find("pcie_.disableBusMaster();"), park.find("pcie_.suspendForWow();"));
    EXPECT_LT(park.find("pcie_.suspendForWow();"), park.find("pcie_.moduleResetLow();"));

    const std::string fallback = Body(offloads, "void SwitchWLAN::fallbackWowResume(");
    ASSERT_FALSE(fallback.empty());
    EXPECT_LT(fallback.find("lost(why);"), fallback.find("sleepPhase_ = SleepPhase::kAwake;"));
    EXPECT_LT(fallback.find("sleepPhase_ = SleepPhase::kAwake;"), fallback.find("startRecover(true);"));

    const std::string startWow = Body(offloads, "void SwitchWLAN::startResumeFromWow()");
    const std::string stepWow = Body(offloads, "void SwitchWLAN::stepResumeFromWowPcie()");
    const std::string finishWow = Body(offloads, "void SwitchWLAN::resumeWowFinishIovars()");
    ASSERT_FALSE(startWow.empty());
    ASSERT_FALSE(stepWow.empty());
    ASSERT_FALSE(finishWow.empty());
    EXPECT_THAT(startWow, Not(HasSubstr("startRecover(true)")));
    EXPECT_THAT(stepWow, Not(HasSubstr("startRecover(true)")));
    EXPECT_THAT(finishWow, Not(HasSubstr("startRecover(true)")));
    EXPECT_THAT(startWow, HasSubstr("fallbackWowResume("));
    EXPECT_THAT(stepWow, HasSubstr("fallbackWowResume("));
    EXPECT_THAT(finishWow, HasSubstr("fallbackWowResume("));
    EXPECT_THAT(finishWow, Not(HasSubstr("en0OffloadApplyAsync()")));

    // Every switch_wlan_awdl_set_wake(false, 0, 0) site must sit inside SleepIoctlScope at an allowed sleepPhase_.
    size_t pos = 0;
    unsigned wakeClearSites = 0;
    while ((pos = offloads.find("switch_wlan_awdl_set_wake(false, 0, 0)", pos)) != std::string::npos) {
        ++wakeClearSites;
        const size_t windowStart = pos > 120 ? pos - 120 : 0;
        EXPECT_THAT(offloads.substr(windowStart, pos - windowStart), HasSubstr("SleepIoctlScope"))
            << "site " << wakeClearSites;
        pos += 38;
    }
    EXPECT_EQ(wakeClearSites, 1u);
    const std::string clearWake = Body(offloads, "void SwitchWLAN::clearAwdlWake()");
    EXPECT_THAT(clearWake, HasSubstr("SleepIoctlScope"));
    EXPECT_THAT(clearWake, HasSubstr("switch_wlan_awdl_set_wake(false, 0, 0);"));
    EXPECT_THAT(Body(offloads, "void SwitchWLAN::armWowFinalize()"), HasSubstr("clearAwdlWake();"));
    EXPECT_THAT(Body(offloads, "void SwitchWLAN::onWowD3Acked()"), HasSubstr("clearAwdlWake();"));
    EXPECT_THAT(park, HasSubstr("clearAwdlWake();"));
    EXPECT_LT(stepWow.find("sleepPhase_ = SleepPhase::kResumeIovars;"), stepWow.find("clearAwdlWake();"));

    const std::string sleepFsm = Body(offloads, "void SwitchWLAN::startSleepFsm(");
    EXPECT_THAT(sleepFsm, HasSubstr("cancelStationOpsForSleep();"));
    const std::string cancelOps = Body(offloads, "void SwitchWLAN::cancelStationOpsForSleep()");
    ASSERT_FALSE(cancelOps.empty());
    EXPECT_THAT(cancelOps, HasSubstr("scanning_ = false;"));
    EXPECT_THAT(cancelOps, HasSubstr("joinFsm_->phase = JoinFsm::Phase::kIdle;"));
    EXPECT_THAT(cancelOps, HasSubstr("macOp_ = {};"));

    const std::string stationFsm = SourceText("../SwitchWLANStationFsm.cpp");
    const std::string linkDown = Body(stationFsm, "void SwitchWLAN::linkDown(");
    ASSERT_FALSE(linkDown.empty());
    EXPECT_THAT(linkDown, HasSubstr("SleepPhase::kArmWow"));
    EXPECT_THAT(linkDown, HasSubstr("parkFinish(false);"));

    const std::string pcie = SourceText("../TegraPCIe.cpp");
    EXPECT_THAT(pcie, HasSubstr("switch_car_rmw("));
    EXPECT_THAT(pcie, Not(HasSubstr("car_.")));
    EXPECT_THAT(pcie, Not(HasSubstr("kCarPA")));
    const std::string disableBme = Body(pcie, "void TegraPcie::disableBusMaster()");
    ASSERT_FALSE(disableBme.empty());
    EXPECT_THAT(disableBme, HasSubstr("~kCmdMaster"));
    EXPECT_THAT(disableBme, HasSubstr("AFI_PEX1_CTRL, kPexRst, 0"));
    const std::string desc = Body(pcie, "void TegraPcie::describe(");
    EXPECT_THAT(desc, HasSubstr("!controllerUp_"));
    const std::string pcieUp = Body(pcie, "bool TegraPcie::powerUp(");
    ASSERT_FALSE(pcieUp.empty());
    EXPECT_THAT(pcieUp, HasSubstr("switch_car_write(CLK_ENB_W_SET, kWXusb);"));
    EXPECT_THAT(pcieUp, HasSubstr("switch_car_write(RST_DEV_W_CLR, kWPadctl | kWXusb);"));
    EXPECT_LT(pcieUp.find("switch_car_write(CLK_ENB_W_SET, kWXusb);"),
              pcieUp.find("switch_car_write(RST_DEV_W_CLR, kWPadctl | kWXusb);"));
    EXPECT_THAT(pcieUp, HasSubstr("tegra_mc_hot_reset(kMcHotResetCtrl, kMcHotResetAfi, false);"));

    const std::string pcieSuspend = Body(pcie, "void TegraPcie::suspendForWow()");
    ASSERT_FALSE(pcieSuspend.empty());
    EXPECT_THAT(pcieSuspend, HasSubstr("kPmcsrD3Hot"));
    EXPECT_THAT(pcieSuspend, HasSubstr("AFI_PCIE_PME"));
    EXPECT_THAT(pcieSuspend, HasSubstr("kAfiPmeTurnoffP1"));
    EXPECT_THAT(pcieSuspend, HasSubstr("kAfiPmeAckP1"));
    EXPECT_THAT(pcieSuspend, HasSubstr("pinmux_.modify(PIN_PEX_L1_RST, kPinPupd, kPinPullDown);"));
    EXPECT_THAT(pcieSuspend, HasSubstr("tegra_mc_hot_reset(kMcHotResetCtrl, kMcHotResetAfi, true);"));
    EXPECT_THAT(pcieSuspend, HasSubstr("switch_pmc_partition_off(kPartPcie)"));

    EXPECT_THAT(sleepFsm, HasSubstr("SWLAN_PM_MAX"));
    const std::string offResume = Body(offloads, "void SwitchWLAN::offloadsResumeFromWowAsync()");
    ASSERT_FALSE(offResume.empty());
    EXPECT_THAT(offResume, HasSubstr("wowPmSlept_"));
    EXPECT_THAT(offResume, HasSubstr("coexApplyAsync();"));
    EXPECT_THAT(offResume, HasSubstr("wowKeepAliveSlept_"));

    const std::string core = SourceText("../SwitchWLAN.cpp");
    const std::string radioInit = Body(core, "void SwitchWLAN::startRadioInit()");
    ASSERT_FALSE(radioInit.empty());
    EXPECT_THAT(radioInit, HasSubstr("\"sr_enable\""));
    EXPECT_THAT(radioInit, HasSubstr("\"rxchain_pwrsave_enable\""));
    EXPECT_LT(radioInit.find("\"sr_enable\""), radioInit.find("cmdIntAsync(WLC_UP, 1"));

    const std::string msgbuf = SourceText("../SwitchWLANMsgbuf.cpp");
    const std::string mbSvc = Body(msgbuf, "uint32_t Msgbuf::service(");
    ASSERT_FALSE(mbSvc.empty());
    ASSERT_NE(mbSvc.find("dsState_ == DS_D3_ACKED"), std::string::npos);
    ASSERT_NE(mbSvc.find("drain();"), std::string::npos);
    EXPECT_LT(mbSvc.find("dsState_ == DS_D3_ACKED"), mbSvc.find("drain();"));
}

}  // namespace
