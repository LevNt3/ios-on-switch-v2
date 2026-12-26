// Guards on NativeSwitchBlock.cpp's use of SwitchSdBus.h (sd_bus_test.cpp tests the tracker against the spec's model;
// the driver is not built for the host): every command claims the bus by one PRESENT_STATE read and never waits for it,
// a card still holding DAT0 is released by interrupt, and the one bounded PRESENT_STATE spin left is SDR104 tuning's.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"
#include "source_checks.h"

using switch_ios::test::Body;
using switch_ios::test::Count;
using switch_ios::test::Index;
using switch_ios::test::Search;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

namespace {
const std::string &driver()
{
    static const std::string source = SourceText("../NativeSwitchBlock.cpp");
    return source;
}

std::string body(const char *signature)
{
    return Body(driver(), signature);
}
}  // namespace

// The claim is one read: no loop, no clock, no sleep. A write finding the card busy waits by interrupt (awaitRelease).
TEST(SdBusSource, ClaimNeverWaits)
{
    const std::string claim = body("bool NativeSwitchBlock::claimBus(");
    EXPECT_FALSE(Search(claim, R"(\b(for|while|IOSleep|IODelay|switch_now_ns|awaitTuningIdle)\b)"));
    EXPECT_EQ(Count(claim, "r32(PRESENT)"), 2u);  // the claim, and again only after a release
    EXPECT_THAT(claim, HasSubstr("state == SwitchSdBusState::kCardBusy && awaitRelease() == 0"));
    const std::string release = body("int NativeSwitchBlock::awaitRelease()");
    EXPECT_THAT(release, HasSubstr("w16(COMMAND, 13u << 8 | RSP_R1B);"));
    EXPECT_THAT(release, HasSubstr("awaitStatus(INT_TRANSFER, kReleaseLimitNs)"));
    EXPECT_FALSE(Search(release, R"(\b(for|while|IOSleep|IODelay)\b)"));
    EXPECT_THAT(driver(), Not(HasSubstr("waitIdle(")));
}

// Every path that writes COMMAND claims the bus first and records the end it took; resets clear the tracker.
TEST(SdBusSource, EveryCommandClaimsAndEnds)
{
    for (const char *signature : {"int NativeSwitchBlock::issue(", "int NativeSwitchBlock::controlCommand(",
                                  "int NativeSwitchBlock::cardCommand(", "void NativeSwitchBlock::recover("}) {
        const std::string text = body(signature);
        EXPECT_LT(Index(text, "claimBus("), Index(text, "w16(COMMAND")) << signature;
    }
    // The release claims the tracker directly: claimBus calls it for a busy card.
    const std::string release = body("int NativeSwitchBlock::awaitRelease()");
    EXPECT_LT(Index(release, "bus.claim(r32(PRESENT), SwitchSdUse::kBusy)"), Index(release, "w16(COMMAND"));
    EXPECT_THAT(release, Not(HasSubstr("claimBus(")));
    for (const char *signature : {"int NativeSwitchBlock::complete(", "int NativeSwitchBlock::controlCommand(",
                                  "int NativeSwitchBlock::cardCommand(", "void NativeSwitchBlock::recover(",
                                  "int NativeSwitchBlock::awaitRelease()"}) {
        EXPECT_THAT(body(signature), HasSubstr("ended(s);")) << signature;
    }
    EXPECT_THAT(body("int NativeSwitchBlock::complete("),
                HasSubstr("if (!bus.idle() && awaitRelease())\n        return 10;"));
    EXPECT_THAT(body("void NativeSwitchBlock::resetLines()"), HasSubstr("bus.reset();"));
    EXPECT_THAT(body("void NativeSwitchBlock::powerOnController()"), HasSubstr("bus.reset();"));
    // COMMAND is written by those five, emitSlotCommand (guarded by bus.claim/pipe.onIrq under hwLock), and tuning.
    EXPECT_LT(Index(body("void NativeSwitchBlock::launchSlot("), "bus.claim(r32(PRESENT), use)"),
              Index(body("void NativeSwitchBlock::launchSlot("), "emitSlotCommand(slot)"));
    EXPECT_EQ(Count(driver(), "w16(COMMAND,"), 7u);
}

// SDR104/DDR200 tuning raises no transfer complete, so its PRESENT_STATE wait stays; nothing on the I/O path reaches it.
TEST(SdBusSource, TuningWaitStaysInTuning)
{
    EXPECT_EQ(Count(driver(), "awaitTuningIdle("), 5u);  // declaration, definition, tuneStep, tune, tuneDdr200
    EXPECT_THAT(body("void NativeSwitchBlock::tuneStep("), HasSubstr("awaitTuningIdle("));
    EXPECT_THAT(body("bool NativeSwitchBlock::tune()"), HasSubstr("awaitTuningIdle("));
    EXPECT_THAT(body("bool NativeSwitchBlock::tuneDdr200("), HasSubstr("awaitTuningIdle("));
    for (const char *signature :
         {"int NativeSwitchBlock::issue(", "int NativeSwitchBlock::complete(",
          "void NativeSwitchBlock::emitSlotCommand(", "void NativeSwitchBlock::launchSlot(",
          "void NativeSwitchBlock::prepareAndPublishSlot(", "void NativeSwitchBlock::completeSlot(",
          "int NativeSwitchBlock::controlCommand(", "void NativeSwitchBlock::worker("}) {
        EXPECT_FALSE(Search(body(signature), R"(\b(IOSleep|IODelay|awaitTuningIdle)\b)")) << signature;
    }
}

TEST(SdBusSource, FailedWaitCapturesTheInterruptBeforeDeassertingItsSource)
{
    const std::string wait = body("bool NativeSwitchBlock::waitSignal(");
    const size_t returned = Index(wait, "thread_block(THREAD_CONTINUE_NULL)");
    const size_t status = Index(wait, "waitFailure.status = r32(STATUS)");
    const size_t snapshot = Index(wait, "switch_interrupt_describe(kInterrupt, waitFailure.controller");
    const size_t masked = Index(wait, "w32(SIGNAL_ENABLE, 0)");
    EXPECT_LT(returned, status);
    EXPECT_LT(status, snapshot);
    EXPECT_LT(snapshot, masked);
    EXPECT_THAT(wait, HasSubstr("if (result != THREAD_AWAKENED)"));
    const std::string panic = body("void NativeSwitchBlock::interruptLost(");
    EXPECT_THAT(panic, HasSubstr("before-mask %#x/%#x"));
    const size_t development = Index(panic, "#if DEVELOPMENT || DEBUG");
    const size_t mc = Index(panic, "tegra_mc_error_latest(&mcInterrupts, &mcStatus, &mcAddress)");
    const size_t release = Index(panic, "#else");
    EXPECT_LT(development, mc);
    EXPECT_LT(mc, release);
    EXPECT_THAT(panic, HasSubstr("MC %u intstatus %#x status %#x "));
    EXPECT_EQ(panic.substr(release),
              "#else\n    panic(\"SwitchSD: SDMMC1 interrupt lost: STATUS %#x awaited %#x, %s\", r32(STATUS), "
              "awaited, gic);\n#endif");
    EXPECT_EQ(Count(driver(), "tegra_mc_error_latest("), 1u);
    EXPECT_THAT(driver(), Not(HasSubstr("tegra_mc_errors_start(")));
    EXPECT_EQ(Count(driver(), "interruptLost(signals);"), 1u);
    EXPECT_EQ(Count(driver(), "interruptLost(awaited);"), 2u);
}

TEST(SdBusSource, WaitSignalAndPipelineGuardAndGraceWait)
{
    const std::string isr = body("void NativeSwitchBlock::interruptHandler(");
    EXPECT_LT(Index(isr, "if (!self->pipe.active)"), Index(isr, "self->irqFired = true;"));

    const std::string wait = body("bool NativeSwitchBlock::waitSignal(");
    EXPECT_LT(Index(wait, "IOSimpleLockLockDisableInterrupt(hwLock)"), Index(wait, "irqFired = false;"));
    EXPECT_LT(Index(wait, "irqFired = false;"), Index(wait, "assert_wait_deadline(&irqEvent"));
    EXPECT_LT(Index(wait, "assert_wait_deadline(&irqEvent"), Index(wait, "IOSimpleLockUnlockEnableInterrupt(hwLock"));
    EXPECT_THAT(wait, HasSubstr("kInterruptGraceNs"));

    const std::string pipeWait = body("void NativeSwitchBlock::waitForPipeline(");
    EXPECT_LT(Index(pipeWait, "kInterruptGraceNs"), Index(pipeWait, "interruptLost(awaited);"));
    EXPECT_THAT(pipeWait, HasSubstr("logShutdownIrqLost("));
    EXPECT_THAT(body("int NativeSwitchBlock::complete("), HasSubstr("logShutdownIrqLost("));
    EXPECT_THAT(body("int NativeSwitchBlock::retry("), HasSubstr("__atomic_load_n(&inShutdown"));
}

TEST(SdBusSource, ControllerWaitsYieldAndRecheckAfterDeadline)
{
    EXPECT_FALSE(Search(driver(), R"(IODelay\(\s*1000\b)"));
    const std::string wait = body("bool waitControllerCondition(");
    EXPECT_THAT(wait, HasSubstr("\"yield\""));
    EXPECT_THAT(wait, HasSubstr("IOSleep(1);"));
    EXPECT_LT(Index(wait, "if (elapsed >= timeoutNs)"), Index(wait, "return ready();"));
    for (const char *fn : {"bool NativeSwitchBlock::awaitTuningIdle(", "void NativeSwitchBlock::resetLines()",
                           "void NativeSwitchBlock::setTiming(", "bool NativeSwitchBlock::calibratePads()",
                           "void NativeSwitchBlock::powerOnController()"}) {
        EXPECT_THAT(body(fn), HasSubstr("waitControllerCondition(")) << fn;
    }
}
