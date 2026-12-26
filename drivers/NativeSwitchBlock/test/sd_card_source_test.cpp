// Guards on NativeSwitchBlock.cpp's use of the SD card's registers (sd_card_test.cpp tests the decoders and encodings;
// the driver is not built for the host): identification reads the card's registers once at boot and writes nothing,
// and auto CMD23 is used only where the card lists it (r14-sdcq).
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"
#include "source_checks.h"

using switch_ios::test::Body;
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

// identify() reads the card's registers once at boot and writes nothing: no CMD49, no data written.
TEST(SdCardSource, IdentificationIsReadOnly)
{
    const std::string identify = body("void NativeSwitchBlock::identify()");
    for (const char *command : {"appCommand(51,", "appCommand(13,", "extRead(0, 0, kSector, regs)"})
        EXPECT_THAT(identify, HasSubstr(command));
    EXPECT_THAT(identify, Not(HasSubstr("cardCommand(49")));
    EXPECT_THAT(identify, Not(HasSubstr("w16(COMMAND")));
    const std::string ext = body("bool NativeSwitchBlock::extRead(");
    EXPECT_THAT(ext, HasSubstr("cardCommand(48, switchSdExtArgument(fno, address, length)"));
    EXPECT_THAT(ext, HasSubstr("if (!switchSdExtRange(address, length))\n        return false;"));
    // Once at boot, right after the bus is up (so the identification lines come first), never on resume.
    const std::string setup = body("bool NativeSwitchBlock::setup()");
    EXPECT_LT(Index(setup, "raiseBusSpeed()"), Index(setup, "identify();"));
    EXPECT_LT(Index(setup, "identify();"), Index(setup, "setupAdma()"));
    EXPECT_THAT(body("void NativeSwitchBlock::resume()"), Not(HasSubstr("identify();")));
    const std::string reinit = body("bool NativeSwitchBlock::reinitialize(");
    EXPECT_THAT(reinit, HasSubstr("if (!resume && !cardCommand(9, rca << 16, RSP_R2, nullptr))"));
    EXPECT_LT(Index(reinit, "cardCommand(9, rca << 16"), Index(reinit, "cardCommand(7, rca << 16"));
}

// Auto CMD23 only for multi-block ADMA2 commands when the SCR lists CMD23; retries and every SDMA command (bounce path,
// proofs, setup reads) stop by CMD12 as before.
TEST(SdCardSource, Cmd23FramingIsGated)
{
    const std::string &source = driver();
    const std::string issue = body("int NativeSwitchBlock::issue(");
    EXPECT_THAT(issue, HasSubstr("switchSdBlockFrame(sectors, write, cmd23)"));
    // Argument 2 before the command that uses it, and the partition guard still first.
    EXPECT_LT(Index(issue, "outside its partition"), Index(issue, "w32(ARGUMENT2, frame.argument2)"));
    EXPECT_LT(Index(issue, "w32(ARGUMENT2, frame.argument2)"), Index(issue, "w16(COMMAND, frame.command)"));
    const std::string complete = body("int NativeSwitchBlock::complete(");
    EXPECT_THAT(complete, HasSubstr("if (r16(AUTO_CMD_ERROR) & 0x9f)\n            return 8;"));
    EXPECT_THAT(complete, HasSubstr("if (!cmd23 && (r32(STOP_RESPONSE) & R1_STOP_ERRORS))\n            return 9;"));
    // The data path: direct (ADMA2) multi-block commands only.
    EXPECT_THAT(body("void NativeSwitchBlock::prepareAndPublishSlot("),
                HasSubstr("b.cmd23 = b.direct && sectors > 1 && autoCmd23;"));
    // Retries go back to CMD12 (command()'s default), as do transfer()/run() (the bounce path and the proofs).
    EXPECT_THAT(body("int NativeSwitchBlock::retry("),
                HasSubstr("step = command(static_cast<uint32_t>(lba), sectors, write, descriptors, &status, false, "
                          "window, descPA);"));
    EXPECT_THAT(body("int NativeSwitchBlock::run("),
                HasSubstr("command(static_cast<uint32_t>(lba), sectors, write, descriptors, &status, false, window);"));
    EXPECT_TRUE(Search(source, R"(int command\(uint32_t lba, uint32_t sectors, bool write, unsigned descriptors, )"
                               R"(uint32_t \*status, bool cmd23 = false,\s*const SwitchSdWindow \*window = nullptr,\s*)"
                               R"(uint64_t descPA = 0\);)"));
    // setup(): from the registers (switchSdPath: ADMA2, and the SCR listing CMD23).
    EXPECT_THAT(body("bool NativeSwitchBlock::setup()"),
                HasSubstr("autoCmd23 = switchSdPath(r32(CAPABILITIES), r16(HOST_CONTROL2), haveScr ? &scr : nullptr)"));
}

// Volatile write cache: enabled only with Power Off Notification support, FUA advertised only when cache is off
// (async CMD49 FUA flush remains as fallback), doSynchronize flushes, suspend/shutdown flush before PON, and resume
// re-enables cache.
TEST(SdCardSource, WriteCacheContract)
{
    const std::string configure = body("bool NativeSwitchBlockDevice::configure(");
    EXPECT_THAT(configure, HasSubstr("if (!provider->writeCacheEnabled())"));
    EXPECT_THAT(configure, HasSubstr("features->setObject(kIOStorageFeatureForceUnitAccess, kOSBooleanTrue);"));
    const std::string io = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_THAT(io, HasSubstr("kIOStorageOptionForceUnitAccess"));
    const std::string complete = body("void NativeSwitchBlock::completeSlot(");
    EXPECT_THAT(complete, HasSubstr("r->fua"));
    EXPECT_THAT(complete, HasSubstr("fuaPending"));
    EXPECT_THAT(driver(), Not(HasSubstr("admaSelected")));
    EXPECT_THAT(body("IOReturn NativeSwitchBlockDevice::doSynchronize("),
                HasSubstr("owner->synchronize(window, options)"));
    EXPECT_THAT(body("IOReturn NativeSwitchBlockDevice::doSynchronizeCache()"),
                HasSubstr("owner->synchronize(window)"));
    EXPECT_THAT(body("IOReturn NativeSwitchBlock::synchronize("), HasSubstr("syncLocked(window, true, klass)"));
    EXPECT_THAT(body("IOReturn NativeSwitchBlockDevice::getWriteCacheState("), HasSubstr("owner->writeCacheEnabled()"));
    const std::string setup = body("bool NativeSwitchBlock::setup()");
    EXPECT_LT(Index(setup, "identify();"), Index(setup, "configureCache();"));
    const std::string cfgCache = body("void NativeSwitchBlock::configureCache()");
    EXPECT_THAT(cfgCache, HasSubstr("perf.cache && havePower && power.offNotification"));
    EXPECT_THAT(cfgCache, HasSubstr("disableFoundCache();"));
    const std::string suspend = body("void NativeSwitchBlock::suspend()");
    EXPECT_LT(Index(suspend, "flushCache()"), Index(suspend, "powerOffNotify();"));
    EXPECT_LT(Index(suspend, "powerOffNotify();"), Index(suspend, "powerOffCard();"));
    const std::string shutdown = body("void NativeSwitchBlock::shutdown()");
    EXPECT_LT(Index(shutdown, "flushCache()"), Index(shutdown, "powerOffNotify();"));
    const std::string resume = body("void NativeSwitchBlock::resume()");
    EXPECT_LT(Index(resume, "dmaResume();"), Index(resume, "enableCache(true)"));
}

// UHS DDR200 uses PLLC4_OUT0 / 2.5 with SDHCI /2 in UHS_DDR50 mode, manual 128-tap tuning (>= 8 taps), and falls back
// cleanly to SDR104 (with power-cycle at boot, or CMD6 step-down at runtime).
TEST(SdCardSource, Ddr200HasFallbackToSdr104)
{
    const std::string reinit = body("bool NativeSwitchBlock::reinitialize(");
    EXPECT_THAT(reinit,
                HasSubstr("setTiming(UHS_DDR50, false, SOURCE_PLLC4_OUT0, kDdr200CarDivider, kDdr200SdhciDivider)"));
    EXPECT_THAT(reinit, HasSubstr("tuneDdr200(&ddr200Window)"));
    EXPECT_THAT(reinit, HasSubstr("powerOffCard();"));
    EXPECT_THAT(reinit, HasSubstr("powerOnController();"));
    EXPECT_THAT(body("void NativeSwitchBlock::retune("), HasSubstr("switchFunction(true, 1, 0)"));
    EXPECT_THAT(body("bool NativeSwitchBlock::raiseBusSpeed()"), HasSubstr("switch-no-sd-ddr200"));
}

TEST(SdCardSource, ControlCommandsUseDedicatedCommandBuffer)
{
    EXPECT_THAT(body("bool NativeSwitchBlock::setup()"), HasSubstr("switch_dma_alloc(&cmdMemory, kCmdBytes,"));
    for (const char *fn : {"int NativeSwitchBlock::cardCommand(", "int NativeSwitchBlock::controlCommand(",
                           "bool NativeSwitchBlock::extRead(", "void NativeSwitchBlock::identify()",
                           "int NativeSwitchBlock::ExtRegBus::writeByte(",
                           "int NativeSwitchBlock::ExtRegBus::readBytes(", "bool NativeSwitchBlock::reinitialize("}) {
        const std::string text = body(fn);
        EXPECT_THAT(text, Not(HasSubstr("bounce"))) << fn;
        EXPECT_THAT(text, HasSubstr("cmdBuf")) << fn;
    }
}

TEST(SdCardSource, TuneStepClearsFull32BitStatus)
{
    const std::string step = body("void NativeSwitchBlock::tuneStep(");
    EXPECT_THAT(step, Not(HasSubstr("w16(STATUS, r16(STATUS))")));
    const size_t firstClear = Index(step, "w32(STATUS, 0xffffffff);");
    const size_t cmd = Index(step, "w16(COMMAND,");
    const size_t secondClear = Index(step, "w32(STATUS, 0xffffffff);", cmd);
    EXPECT_LT(firstClear, cmd);
    EXPECT_LT(cmd, secondClear);
}

TEST(SdCardSource, BarrierRingCacheAndFxEventContract)
{
    const std::string &source = driver();
    EXPECT_THAT(source, HasSubstr("#include \"SwitchSdRing.h\""));
    EXPECT_THAT(source, HasSubstr("#include \"SwitchSdFlushPolicy.h\""));
    EXPECT_THAT(source, HasSubstr("#include \"SwitchSdCacheHost.h\""));

    const std::string configure = body("bool NativeSwitchBlockDevice::configure(");
    EXPECT_THAT(configure, HasSubstr("features->setObject(kIOStorageFeatureBarrier, kOSBooleanTrue);"));

    const std::string perf = body("void NativeSwitchBlock::configurePerfFeatures(");
    EXPECT_THAT(perf, HasSubstr("switchSdEnableFxEvent("));
    EXPECT_THAT(perf, HasSubstr("switchSdEnableCardMaintenance("));
    EXPECT_THAT(perf, HasSubstr("switchSdEnableHostMaintenance("));

    const std::string maint = body("void NativeSwitchBlock::stepHostMaintLocked(");
    EXPECT_THAT(maint, HasSubstr("switchSdReadMaintUrgency("));
    EXPECT_THAT(maint, HasSubstr("switchSdStartHostMaintenance("));
    EXPECT_THAT(body("void NativeSwitchBlock::pollHostMaintLocked("), HasSubstr("switchSdPollHostMaintenance("));

    EXPECT_THAT(body("extern \"C\" void switch_sd_cache_pressure_shrink("), HasSubstr("shrinkCacheForPressure()"));

    for (const char *fn :
         {"void NativeSwitchBlock::stop(", "void NativeSwitchBlock::suspend()", "void NativeSwitchBlock::shutdown()"}) {
        EXPECT_THAT(body(fn), HasSubstr("thread_call_cancel_wait(cacheFlushCall)")) << fn;
        EXPECT_THAT(body(fn), HasSubstr("thread_call_cancel_wait(cacheShrinkCall)")) << fn;
    }

    const std::string setupCache = body("void NativeSwitchBlock::setupHostCache()");
    EXPECT_THAT(setupCache, Not(HasSubstr("thread_call_allocate(")));
    EXPECT_THAT(setupCache, HasSubstr("THREAD_CALL_PRIORITY_KERNEL"));
    EXPECT_THAT(setupCache, HasSubstr("cacheShrinkCall = thread_call_allocate_with_options("));

    const std::string shrink = body("void NativeSwitchBlock::shrinkCacheForPressure()");
    EXPECT_THAT(shrink, HasSubstr("thread_call_enter(cacheShrinkCall)"));

    const std::string express = body("bool NativeSwitchBlockDevice::submitExpress(");
    EXPECT_THAT(express, HasSubstr("SWITCH_EXPRESS_IO_PAGEIO"));
    EXPECT_THAT(express, HasSubstr("SWITCH_EXPRESS_IO_STREAM"));
    EXPECT_THAT(express, HasSubstr("SWITCH_EXPRESS_IO_PASSIVE"));

    const std::string completeSlot = body("void NativeSwitchBlock::completeSlot(");
    EXPECT_THAT(completeSlot, HasSubstr("const bool allowIngest = !r->replay && !r->noCacheIngest;"));

    const std::string cacheHost = SourceText("../SwitchSdCacheHost.h");
    EXPECT_THAT(cacheHost, HasSubstr("kSwitchSdCacheMaxIngestSectors"));
    EXPECT_THAT(cacheHost, HasSubstr("ingestCleanBlockWith("));
    EXPECT_THAT(cacheHost, HasSubstr("!wantIngest && __atomic_load_n(&approxDirty, __ATOMIC_ACQUIRE) == 0"));

    for (const char *pageoutPath : {"../../../kernel/xnu-10063.141.1/osfmk/vm/vm_pageout.c",
                                    "../../../kernel/xnu-12377.121.6/osfmk/vm/vm_pageout.c"}) {
        const std::string pageout = SourceText(pageoutPath);
        EXPECT_THAT(pageout, HasSubstr("switch_sd_cache_pressure_shrink")) << pageoutPath;
    }
}

TEST(SdCardSource, Pllc4SpecMaxMarginingAndEmcBurstContract)
{
    const std::string &source = driver();
    EXPECT_THAT(source, HasSubstr("#include \"SwitchSdClock.h\""));
    EXPECT_THAT(body("bool NativeSwitchBlock::raiseBusSpeed()"), HasSubstr("switch-no-sd-208"));

    const std::string reprog = body("bool NativeSwitchBlock::reprogramPllc4(");
    EXPECT_THAT(reprog, HasSubstr("if (!pllc4Owned)"));
    EXPECT_LT(Index(reprog, "setTiming(parkUhs, false, SOURCE_PLLP"), Index(reprog, "& ~PLL_ENABLE"));

    const std::string issue = body("int NativeSwitchBlock::issue(");
    EXPECT_THAT(issue, HasSubstr("switch_emc_io_burst()"));
}
