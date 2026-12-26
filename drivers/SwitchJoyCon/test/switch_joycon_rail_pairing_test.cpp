// The pairing opens every rail session (SwitchJoyConRail.cpp, "Pairing"): a Joy-Con paired 2-3 s into a session a
// console boot had handshaken never paged the console when pulled off (boots 16 and 18), one paired right after its
// handshake did. So the handshake is the one place a pairing starts, a Joy-Con that ran unpaired until the address came
// has its session ended (91/11) and is handshaken again, and the session sends what Horizon's attach does before the
// pairing request. Every attach pairs, whatever the Joy-Con's pairing log holds (reading it is a debug build's
// diagnostic), and joyconpaird hands every rail record's key to bluetoothd.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::Block;
using switch_ios::test::Body;
using switch_ios::test::CodeText;
using switch_ios::test::Count;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(SwitchJoyConRailPairing, ThePairingOpensTheSession)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    EXPECT_EQ(Count(rail, "startPairing(s);"), 1u);
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::handshakeReply("), HasSubstr("startPairing(s);"));
    const std::string address = Body(rail, "void SwitchJoyConRail::bluetoothAddress(");
    EXPECT_THAT(address, Not(HasSubstr("startPairing")));
    EXPECT_THAT(address, Not(HasSubstr("endSession")));
    EXPECT_THAT(address, HasSubstr("s.pairPending |="));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::tick("),
                HasSubstr("if (s.pairPending && hostKnown && s.unanswered == 0) {\n        endSession(s);"));
    const std::string end = Body(rail, "void SwitchJoyConRail::endSession(");
    EXPECT_THAT(end, HasSubstr("stopDma(s);"));
    EXPECT_THAT(end, HasSubstr("sendCommand(s, kInitHidDisconnect);"));
    // Its answer, or none, leads to detection, which handshakes a seated Joy-Con as on an attach.
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::received("),
                HasSubstr("if (cmd == kCmdInitRet && packet[6] == kInitHidDisconnect)\n            detach(s);"));
}

TEST(SwitchJoyConRailPairing, EverySessionSendsHorizonsAttachSequence)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    EXPECT_THAT(rail, HasSubstr("        kReadSlot,\n        kReadSlotTail,\n        kDeviceInfo,\n        kShipment,\n"
                                "        kSendHost,\n        kGetKey,\n        kSave\n"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::startPairing("),
                HasSubstr("s.step = kReportSlot ? kReadSlot : kDeviceInfo;"));
    EXPECT_THAT(rail, HasSubstr("#if DEVELOPMENT || DEBUG\nconstexpr bool kReportSlot = true;\n#else\nconstexpr bool "
                                "kReportSlot = false;"));
    const std::string walk = Body(rail, "void SwitchJoyConRail::pairingSlotReply(");
    EXPECT_THAT(walk, Not(HasSubstr("finishPairing(s, true")));
    EXPECT_THAT(walk, HasSubstr("s.step = kDeviceInfo;\n    sendPairStep(s);"));
    const std::string steps = Body(rail, "void SwitchJoyConRail::sendPairStep(");
    EXPECT_THAT(steps, HasSubstr("sendSubcommand(s, kSubShipment, &off, 1);"));
    EXPECT_THAT(steps, HasSubstr("switch_joycon_pairing_request(request, types[s.step - kSendHost], host)"));
    // Every subcommand of the rail's own is Horizon's 0x31-byte report.
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::sendSubcommand("),
                HasSubstr("switch_joycon_subcommand_report(report, s.counter++, id, data, length);"));
    EXPECT_EQ(Count(rail, "finishPairing(s, true,"), 1u);
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::pairingReply("), HasSubstr("finishPairing(s, true, \"rail\");"));
}

TEST(SwitchJoyConRailPairing, JoyconpairdHandsEveryRailKeyToBluetoothd)
{
    const std::string helper = SourceText("../helper/joyconpaird.c");
    EXPECT_THAT(helper, Not(HasSubstr("HostCapability")));
    EXPECT_THAT(Body(helper, "static void import("), HasSubstr("pair(address, name, classOfDevice,"));
    EXPECT_THAT(helper, HasSubstr("if (data)"));
}

TEST(SwitchJoyConRailLifecycle, OffloadsHidAndPairingServicesOffRailWorkLoop)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    EXPECT_THAT(rail, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::hidWorker("), HasSubstr("switch_joycon_hid_create("));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::hidWorker("), HasSubstr("switch_joycon_hid_destroy("));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::dropGamepad("), Not(HasSubstr("switch_joycon_hid_destroy(")));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::dropGamepad("), HasSubstr("switch_joycon_hid_detach("));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::publishPairing("), Not(HasSubstr("registerService(")));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::publishPairing("), HasSubstr("thread_call_enter(s.hidCall)"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::stop("), HasSubstr("IOService::stop(provider);"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::free()"), HasSubstr("IOService::free();"));
}

TEST(SwitchJoyConRailLifecycle, SuspendNonBlockingHidTxIdleAndUnboundedRetireQueue)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    const std::string suspend = Body(rail, "void SwitchJoyConRail::suspend()");
    ASSERT_FALSE(suspend.empty());
    EXPECT_THAT(suspend, Not(HasSubstr("drainHidWork(")));
    EXPECT_THAT(suspend, Not(HasSubstr("thread_call_cancel_wait(")));
    EXPECT_THAT(suspend, HasSubstr("quiesceHidWork(s);"));
    EXPECT_THAT(suspend, HasSubstr("if (txIdle(*side))"));
    EXPECT_THAT(suspend, HasSubstr("!txIdle(s)"));
    EXPECT_LT(suspend.find("if (txIdle(*side))"), suspend.find("sendSubcommand(*side, kSubHciState"));

    const std::string quiesceHid = Body(rail, "void SwitchJoyConRail::quiesceHidWork(");
    ASSERT_FALSE(quiesceHid.empty());
    EXPECT_THAT(quiesceHid, Not(HasSubstr("thread_call_cancel_wait(")));
    EXPECT_THAT(quiesceHid, Not(HasSubstr("switch_joycon_hid_destroy(")));
    EXPECT_THAT(quiesceHid, HasSubstr("thread_call_enter(s.hidCall)"));

    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::teardown()"), HasSubstr("drainHidWork(s, true);"));
    EXPECT_THAT(rail, Not(HasSubstr("kRetireCapacity")));
    EXPECT_THAT(rail, Not(HasSubstr("hidRetire[")));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::retireHidDevice("), HasSubstr("pushRetireNodeLocked(s, node);"));
}

TEST(SwitchJoyConRailLifecycle, SerializesUartMmioBoundsDrainsAndUsesAsyncSettle)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    EXPECT_THAT(Body(rail, "bool SwitchJoyConRail::filter("), HasSubstr("IOSimpleLockLockDisableInterrupt(s.hwLock)"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::send("), HasSubstr("IOSimpleLockLockDisableInterrupt(s.hwLock)"));
    EXPECT_THAT(Body(rail, "bool SwitchJoyConRail::deliveryPending("),
                HasSubstr("IOSimpleLockLockDisableInterrupt(s.hwLock)"));
    EXPECT_THAT(Body(rail, "bool SwitchJoyConRail::drainRx("), HasSubstr("count < kMaxRxDrain"));
    EXPECT_THAT(Body(rail, "bool SwitchJoyConRail::takeDma("), HasSubstr("switch_joycon_rx_ring_snapshot("));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::startDma("), HasSubstr("tegra_apbdma_generation(s.dma)"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::beginConfigureUart("), Not(HasSubstr("delay_for_interval")));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::stopDma("), Not(HasSubstr("delay_for_interval")));
    EXPECT_THAT(Body(rail, "bool SwitchJoyConRail::quiesce("), Not(HasSubstr("delay_for_interval")));
    EXPECT_THAT(Body(rail, "uint32_t SwitchJoyConRail::pollCadence("), HasSubstr("kScreenOffPollMS"));
    EXPECT_THAT(rail, HasSubstr("#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO"));
    EXPECT_THAT(Body(rail, "void SwitchJoyConRail::bluetoothAddress("), HasSubstr("__atomic_exchange_n(&hostPacked"));
}

TEST(SwitchJoyConRailLifecycle, HidReportCopyButtonsKickAndHelperCleanup)
{
    const std::string hid = SourceText("../SwitchJoyConHID.cpp");
    EXPECT_EQ(Block(hid, "IOReturn sendReport(").count("readBytes("), 1u);
    const CodeText buttonsUpdate = Block(hid, "void update(bool isLeft, bool down, uint64_t timestamp)");
    EXPECT_FALSE(buttonsUpdate.has("runAction"));
    EXPECT_TRUE(buttonsUpdate.has("interruptOccurred(nullptr, nullptr, 0)"));
    const std::string nfc = SourceText("../helper/joyconnfc.c");
    EXPECT_THAT(nfc, HasSubstr("dispatch_release(pad->arrived)"));
    EXPECT_THAT(nfc, HasSubstr("dispatch_release(cancelled)"));
    EXPECT_THAT(nfc, HasSubstr("dispatch_release(group)"));
}

TEST(SwitchJoyConRailPairing, RailKeysHandedToBluetoothAndSupersededRecordsSkipped)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    const std::string finish = Body(rail, "void SwitchJoyConRail::finishPairing(");
    const size_t notify = finish.find("switch_bluetooth_rail_link_key(s.mac, s.key);");
    const size_t publish = finish.find("publishPairing(s, how);");
    ASSERT_NE(notify, std::string::npos);
    ASSERT_NE(publish, std::string::npos);
    EXPECT_LT(notify, publish);

    const std::string worker = Body(rail, "void SwitchJoyConRail::hidWorker(");
    const size_t mark = worker.find("oldRecord->setProperty(\"Superseded\", true);");
    const size_t term = worker.find("oldRecord->terminate();");
    ASSERT_NE(mark, std::string::npos);
    ASSERT_NE(term, std::string::npos);
    EXPECT_LT(mark, term);

    const std::string pubRecord = Body(rail, "void SwitchJoyConRail::publishPairingRecord(");
    const size_t dropMark = pubRecord.find("drop->setProperty(\"Superseded\", true);");
    const size_t dropTerm = pubRecord.find("drop->terminate();");
    ASSERT_NE(dropMark, std::string::npos);
    ASSERT_NE(dropTerm, std::string::npos);
    EXPECT_LT(dropMark, dropTerm);

    const std::string helper = SourceText("../helper/joyconpaird.c");
    EXPECT_THAT(Body(helper, "static void sessionEvent("), HasSubstr("bluetoothReady()"));
    EXPECT_THAT(Body(helper, "static bool bluetoothReady("), HasSubstr("BTLocalDeviceGetModulePower"));
    EXPECT_THAT(Body(helper, "static bool bluetoothReady("), HasSubstr("bluetoothPowerIsOn(power)"));
    EXPECT_THAT(Body(helper, "static bool bluetoothPowerIsOn("), HasSubstr("kPowerStateOn"));
    EXPECT_THAT(Body(helper, "static bool bluetoothPowerIsOn("), HasSubstr("kPowerStateUnknown"));
    EXPECT_THAT(helper, HasSubstr("0xcafebabe"));
    EXPECT_THAT(Body(helper, "static void matched("), HasSubstr("recordSuperseded("));
    EXPECT_THAT(Body(helper, "int main("), HasSubstr("QOS_CLASS_USER_INITIATED"));

    const std::string plist = SourceText("../helper/com.brunostjohn.switch.joyconpaird.plist");
    EXPECT_THAT(plist, HasSubstr("<key>ProcessType</key>\n\t<string>Interactive</string>"));
}

TEST(SwitchJoyConRailLifecycle, DisplayOffSleepsLeftRailAndPollsRightFastEnoughForHome)
{
    const std::string rail = SourceText("../SwitchJoyConRail.cpp");
    EXPECT_THAT(rail, HasSubstr("constexpr uint32_t kScreenOffPollMS = 50, kScreenOffLeewayMS = 10;"));

    const std::string displayPower = Body(rail, "void SwitchJoyConRail::displayPower(");
    ASSERT_FALSE(displayPower.empty());
    EXPECT_THAT(displayPower, HasSubstr("sendSubcommand(*side, kSubHciState"));
    EXPECT_THAT(displayPower, HasSubstr("uartTemt(s)"));
    EXPECT_LT(displayPower.find("sendSubcommand(*side, kSubHciState"), displayPower.rfind("SwitchJoyConRail::pause(*side);"));

    const std::string suspend = Body(rail, "void SwitchJoyConRail::suspend()");
    EXPECT_THAT(suspend, HasSubstr("tegra_gpio_sample(s.cfg->txPin + 3"));
    EXPECT_LT(suspend.find("SwitchJoyConRail::quiesce(*side)"), suspend.find("tegra_gpio_sample(s.cfg->txPin + 3"));
}

}  // namespace
