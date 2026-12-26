// Guards on NativeLegacyDisplay.cpp for how it drives the code the other tests here and in TegraDisplayFlip/test
// exercise: those tests run TegraScanoutRing.h and DisplaySmmuProbe.h against models of DC A, but the display's own
// wiring (when direct scanout starts, where swaps retire, how the probe is held and aborted) only exists in the
// driver's source.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;

namespace {
// NativeLegacyDisplay.cpp with the headers its class body includes for scanout, retirement, resume and the frame end.
const std::string &display()
{
    static const std::string source =
        SourceText("../NativeLegacyDisplay.cpp") + SourceText("../SwitchScanoutStart.h") +
        SourceText("../SwitchDirectSlots.h") + SourceText("../SwitchRetireDisplay.h") +
        SourceText("../SwitchDisplayResume.h") + SourceText("../SwitchFrameEndDisplay.h") +
        SourceText("../SwitchGpuDoneDisplay.h") + SourceText("../SwitchFlipDeadlineDisplay.h") +
        SourceText("../SwitchAsyncPresentDisplay.h");
    return source;
}

const CodeText &code()
{
    static const CodeText text(display());
    return text;
}

CodeText method(const char *signature)
{
    return Block(display(), signature);
}
}  // namespace

// Direct scanout follows the policy TegraDisplayFlip/test:direct_policy_test proves safe: a fence-only GPU present
// per frame, retirement at the latch in queue order never
// past the frame in flight, no early retire or collapse once direct scanout is on, layouts never replaced across pitch
// and block-linear.
TEST(DirectScanoutSource, ProductionInitializesBeforeEnablingScanout)
{
    const CodeText setup(SourceText("../SwitchScanoutSetup.h"));
    EXPECT_TRUE(code().before("startGpuCopy();", "->initializeScanout();"));
    EXPECT_TRUE(setup.before("captureDisplayMemory()", "applyUiMemoryPlan();"));
    EXPECT_TRUE(setup.before("SwitchDisplayPriority::initialize(dc);", "landscapeMemfetchReset();"));
    EXPECT_TRUE(method("static void tapeShow(void *owner, uint32_t line)")
                    .has("dc[kWinbufMemfetchControl] = kWinbufMemfetchReset;"));
    EXPECT_TRUE(setup.before("otherWindowEnabled()", "tegra_smmu_attach("));
    EXPECT_TRUE(setup.before("probeDomain.identity(", "tegra_smmu_attach("));
    EXPECT_TRUE(setup.before("probeDomain.reserve(kPlaneSlot0", "tegra_smmu_attach("));
    EXPECT_TRUE(setup.before("tegra_smmu_attach(", "directAttached = planesAttached = latchRetire = true;"));
    EXPECT_TRUE(setup.has("probeRan = planeProbeRan = true;"));
    EXPECT_FALSE(setup.has("probe.start()"));
    EXPECT_TRUE(
        method("void probeFrameEnd()").has("#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)"));
}

TEST(DirectScanoutSource, FenceOnlyPresentNoRetireAtTheOffer)
{
    const CodeText offer = method("bool offerDirect(");
    EXPECT_TRUE(offer.has("TEGRA_SCANOUT_COPY_FENCE_ONLY"));
    EXPECT_TRUE(offer.has("tegra_gm20b_scanout_presented(ticksNs(kickAt));"));
    EXPECT_TRUE(offer.has("sourceUnshown(snapError, request, \"direct\")"));
    EXPECT_TRUE(offer.has("offered == kIOReturnBusy && tegra_gm20b_scanout_outstanding(nullptr)"));
    EXPECT_FALSE(offer.has("retireSwap("));
}

TEST(DirectScanoutSource, RetireAtTheLatchInQueueOrder)
{
    const CodeText retire = method("void retireThrough(uint64_t seq, uint64_t shownAt)");
    EXPECT_TRUE(retire.has("at > seq"));
    EXPECT_TRUE(retire.has("head == gpuRequest"));
    EXPECT_TRUE(code().has("retireThrough(entrySeq[asked], stamp)"));
    EXPECT_TRUE(code().has("retireThrough(entrySeq[replaced], stamp)"));
}

// Every present of a swap reaches its frame-info clients in both retire modes, with tickets recorded before retireSwap
// drops them and frame_info queued after retireSwap sends relbuf info.
TEST(DirectScanoutSource, FrameInfoAtEveryPresent)
{
    const CodeText retire = method("void retireThrough(uint64_t seq, uint64_t shownAt)");
    EXPECT_TRUE(
        retire.before("recordFrameShown(ready[i].sequence, ready[i].shownAt);", "retireSwap(head, true, retireAt)"));
    EXPECT_TRUE(retire.before("recordFrameShown(seq, shownAt);", "retireSwap(head, true, retireAt)"));
    EXPECT_TRUE(retire.before("retireSwap(head, true, retireAt)", "frameShown(ready[i].sequence, ready[i].shownAt);"));
    EXPECT_TRUE(retire.before("retireSwap(head, true, retireAt)", "frameShown(seq, shownAt);"));
    EXPECT_TRUE(method("void noteTaken(").has("noteFrameInfoTaken(request)"));
    EXPECT_TRUE(method("void frameShown(").has("native_legacy_frame_info_notify(this, &frame)"));
    EXPECT_TRUE(
        method("IOReturn sendFrameInfo(").has("native_legacy_frame_info_enqueue(owner, words, n * sizeof(words[0]))"));
}

TEST(DirectScanoutSource, NoEarlyRetireOrCollapseOnceRetiringAtTheLatch)
{
    EXPECT_TRUE(code().has("if (!latchRetire && retireSwap(request, true))"));
    EXPECT_TRUE(code().has("asyncCopy == 2 && !latchRetire && sourceWait->read.lease && retireSwap"));
    EXPECT_TRUE(code().has("if (!latchRetire) {"));
    EXPECT_TRUE(method("void finishTransfer(").before("if (latchRetire)", "retireSwap"));
}

// The GPU driver owns an accepted offer's deadline (TegraScanoutCopy.h): the display's one deadline names whether the driver
// still holds it.
TEST(DirectScanoutSource, LateOffersAreTheDrivers)
{
    const CodeText deadline = method("void gpuDeadlineCheck()");
    EXPECT_TRUE(deadline.before("tegra_gm20b_scanout_outstanding(this)", "panic("));
    EXPECT_TRUE(deadline.has("fence only, direct slot"));
}

// A direct slot keeps what window A may scan from it until the slot is dropped: the surface, its wired memory and its
// layout (the GPU driver moves a released surface's texels back to rows otherwise, under the window).
TEST(DirectScanoutSource, SlotsHoldTheSurfaceTheyScan)
{
    const CodeText make = method("int directSlotFor(");
    EXPECT_TRUE(make.has("surface->retain();"));
    EXPECT_TRUE(make.has("holdLayout(slot, tiled)"));
    EXPECT_TRUE(make.has("*slot.read = snapshot;"));
    EXPECT_TRUE(method("void checkFlip(bool atFrameEnd)")
                    .before("releaseIdleDirectReads();", "retireThrough(entrySeq[asked], stamp);"));
    EXPECT_TRUE(method("static bool holdLayout(").has("tegra_gm20b_surface_hold("));
    const CodeText drop = method("void dropSlotInternal(unsigned k, bool publish)");
    EXPECT_TRUE(drop.before("detachSlot(k);", "cleanDomainGranules();"));
    EXPECT_TRUE(drop.before("cleanDomainGranules();", "releaseEvictedDirectSlot(evicted);"));
    const CodeText rel = method("static void releaseEvictedDirectSlot(EvictedDirectSlot &evicted)");
    EXPECT_TRUE(rel.before("tegra_gm20b_surface_unhold(evicted.layout);", "OSSafeReleaseNULL(evicted.surface);"));
    EXPECT_TRUE(method("void dropSlot(unsigned k)").has("dropSlotInternal(k, true);"));
    // Built-in LCD stays the <main> display (no IOMFBUUID) so backboardd binds Switch Touch Screen to it.
    EXPECT_FALSE(method("void publishRefreshProperties()").has("IOMFBUUID"));
    EXPECT_TRUE(code().has("static constexpr bool frameHists = SWITCH_FRAME_LINES;"));
}

TEST(DirectScanoutSource, NeverReplacedAcrossLayouts)
{
    EXPECT_TRUE(method("void presentEntry(int i)").has("sameLayout(i, ring.pending)"));
}

// A surface the GPU renders tiled is scanned block-linear in place, or copied as a block-linear source; never as pitch.
TEST(DirectScanoutSource, TiledSurfacesScanBlockLinear)
{
    EXPECT_TRUE(method("void layoutOf(int i, uint32_t &kind, uint32_t &stride, uint32_t &hOffset) const")
                    .has("kind = slots[i - kSlot0].tiled ? kBlockSurfaceKind : 0;"));
    const CodeText copy = method("bool offerGpuCopy(");
    EXPECT_TRUE(copy.has("copy.flags = blockLog2 >= 0 ? TEGRA_SCANOUT_COPY_SOURCE_BLOCK : 0;"));
    EXPECT_TRUE(copy.has("copy.sourceBlockHeightLog2 = blockLog2 >= 0 ? static_cast<uint32_t>(blockLog2) : 0;"));
    const CodeText kick = method("void kickOnce()");
    EXPECT_TRUE(
        kick.before("const addr64_t firstPa = directFirstPa(memory);",
                    "offerDirect(request, surface, memory, sourceStride, allocation, width, height, tiled, kickAt)"));
    EXPECT_TRUE(kick.before("const int blockLog2 = surfaceBlockLog2Pa(firstPa);",
                            "const bool compressed = tiled && surfaceCompressedPa(firstPa);"));
    // window A scans, and the CPU's fallback copies as it is, only a frame in window A's own blocks; a frame tiled in
    // other blocks takes the GPU copy (which reads its layout) or is not shown
    EXPECT_TRUE(kick.before("const bool asScanned = !tiled || blockLog2 == static_cast<int>(kScanBlockLog2);",
                            "if (direct && asScanned &&"));
    EXPECT_TRUE(kick.before("offerGpuCopy(request, memory, sourceStride, allocation, width, height, blockLog2, kickAt)",
                            "kickCpuOrVicFallback("));
    const CodeText fallback = method("bool kickCpuOrVicFallback(");
    EXPECT_TRUE(
        fallback.before("offerVicCopy(request, surface, sourceStride, allocation, width, height, blockLog2, kickAt)",
                        "native_legacy_transfer_observed(kIOReturnUnsupported, request, 0);"));
    EXPECT_TRUE(
        fallback.before("if (!asScanned) {", "native_legacy_gpu_offer(this, memory, sourceStride, width, height)"));
    EXPECT_TRUE(method("static Swizzled swizzle(").has("memcpy(out, source, kNativeBlockBytes);"));
    EXPECT_TRUE(
        fallback.has("swizzle(drawSurface(), sourceAddress, source->getLength(), sourceStride, width, height, tiled)"));
}

TEST(AsyncPresentSource, OffloadsSmmuAndGpuOfferFromWorkLoopAndOffloadsInteractionLog)
{
    const CodeText kick = method("void kickOnce()");
    EXPECT_TRUE(kick.before("drainPresentResults();", "if (transferred) {"));
    EXPECT_TRUE(kick.before("tryPipelineNextSwap();", "dispatchPreparedResult()"));
    EXPECT_TRUE(kick.before("queueAsyncPrepare(", "const addr64_t firstPa = directFirstPa(memory);"));
    const CodeText worker = method("void presentWorkerRun()");
    EXPECT_TRUE(worker.has("tegra_gm20b_scanout_copy(&work.copy)"));
    EXPECT_TRUE(worker.has("directSlotFor("));
    const CodeText startWorker = method("void startPresentWorker()");
    EXPECT_TRUE(startWorker.has("SwitchDisplayPresent"));
    EXPECT_TRUE(startWorker.has("importance = 4"));
    const CodeText closeInt = method("void closeInteraction(uint64_t lastDownUs)");
    EXPECT_FALSE(closeInt.has("os_log("));
    EXPECT_TRUE(closeInt.has("thread_call_enter(interactionCall);"));
    const std::string presentSrc = SourceText("../../TegraGM20B/TegraGM20BUserClientPresent.cpp");
    const CodeText present(presentSrc);
    EXPECT_TRUE(present.has("kPresentSurfaces = 32"));
    EXPECT_TRUE(present.has("kPresentSurface = 0x60000000"));
    EXPECT_TRUE(present.has("presentFenceBacking("));
    EXPECT_TRUE(present.has("retireSurfacesWork"));
    const CodeText copyFn = Block(presentSrc, "extern \"C\" int tegra_gm20b_scanout_copy(");
    EXPECT_TRUE(copyFn.before("if (fenceOnly && !needSurfaceVa)", "presentSurface("));
}

// Every flip, latch check and copy target goes through TegraScanoutRing (TegraDisplayFlip/test:scanout_ring_test): the
// two-buffer state is gone.
TEST(ScanoutRingSource, DisplayUsesTheRing)
{
    EXPECT_TRUE(code().has("#include \"../TegraDisplayFlip/TegraScanoutRing.h\""));
    for (const char *gone : {"flipPending", "front ^ 1", "front ^= 1"})
        EXPECT_FALSE(code().has(gone));
    // r14-direct: scan buffers and direct slots share presentEntry.
    EXPECT_TRUE(method("void flip()").has("presentEntry(target)"));
    EXPECT_TRUE(method("void presentEntry(int i)").has("ring.ready("));
    const CodeText check = method("void checkFlip(bool atFrameEnd)");
    EXPECT_TRUE(check.has("ring.latch("));
    // A flip never taken (a lost frame end) is still one line and a panic.
    EXPECT_TRUE(check.has("panic("));
    // A START_ADDR the model does not explain while flips are replaced is one line and a fallback (never-booted rule);
    // only once double-buffered again is it the old panic.
    EXPECT_TRUE(check.has("recoverFlip("));
    EXPECT_TRUE(check.has("if (!ring.replace)"));
}

// A failed change of mode, a refused completion flip or an underflow run holds no route off: whether landscape, direct
// scanout and completion flips are tried reads no failure state.
TEST(DisplayRoutesSource, NoFailureHoldsARouteOff)
{
    const CodeText selection(SourceText("../SwitchLandscapeSelection.h"));
    EXPECT_TRUE(selection.has("return planesReady() && directAttached && !landscapeRunHoldsPortrait();"));
    EXPECT_TRUE(
        CodeText(SourceText("../SwitchScanoutStart.h")).has("bool directScanChosen() const { return directOn; }"));
    EXPECT_FALSE(code().has("Hold.on()"));
}

// The display's SMMU probe runs through the same DisplaySmmuProbe::perform that display_probe_test drives, is held but
// bounded, aborted when the display suspends, stops or goes off, and stays under the flip deadline.
TEST(DisplayProbeSource, Wiring)
{
    EXPECT_TRUE(code().has("probe.perform("));
    EXPECT_TRUE(code().has("abortProbe(\"the display suspended (SC7)\")"));
    EXPECT_TRUE(code().has("abortProbe(\"the display stopped\")"));
    const CodeText kick = method("void kickOnce()");
    EXPECT_TRUE(kick.has("(probe.active() || probeRequest) && !releaseProbeHold()"));  // held, but bounded
    const CodeText release = method("bool releaseProbeHold()");
    EXPECT_TRUE(release.has("kProbeHoldMs"));
    EXPECT_TRUE(release.has("abortProbe("));
    // No frame end comes with the scan stopped.
    EXPECT_TRUE(method("bool setScanout(bool on)").has("abortProbe(\"the display went off\")"));
}

TEST(DisplayProbeSource, AcceptedSwapTableNeverDropsThePendingHead)
{
    const CodeText add = method("int addValidated(");
    EXPECT_FALSE(add.has("if (slot == 8) slot = 0;"));
    EXPECT_TRUE(add.has("validatedAt[i] < validatedAt[slot]"));
    EXPECT_TRUE(method("void kickOnce()").has("pruneValidated();"));
}

TEST(DisplayProbeSource, ProbeRequestUnderTheFlipDeadline)
{
    // A probe START_ADDR request is under the flip deadline like a flip: a lost DC A interrupt panics, never freezes.
    EXPECT_TRUE(method("void checkFlipDeadline()").has("!probeRequest"));
    EXPECT_TRUE(method("struct ProbeIo").has("d->armFlipDeadline();"));
}

// The panic-time screen restore works in every kernel config: PE_arm_debug_panic_hook is a const NULL outside DEVELOPMENT
// and DEBUG, so the driver hangs it on SwitchDiag's switch_display_panic_hook, which switch_diag_panic calls before
// anything draws the panic screen (the first call blacks the pitch area) and switch_panic_halted calls again.
TEST(PanicRestoreSource, EveryKernelConfig)
{
    EXPECT_FALSE(code().has("PE_arm_debug_panic_hook"));
    EXPECT_FALSE(code().between("PanicRestore gPanicRestore;", "inline uint64_t counterNow()").has("DEVELOPMENT"));
    const CodeText chain = method("void chainPanicHook()");
    EXPECT_FALSE(chain.has("DEVELOPMENT"));
    EXPECT_TRUE(chain.before("gPanicRestore.start = surfaceAddress(0);", "dmb ish"));
    EXPECT_TRUE(chain.before("dmb ish", "switch_display_panic_hook = restorePitchOnPanic;"));
    const CodeText panic =
        Block(SourceText("../../../diagnostics/switch/SwitchDiag.c"), "void switch_diag_panic(const char *format");
    EXPECT_TRUE(panic.before("if (display) display(format);", "switch_panic_begin("));
    EXPECT_TRUE(panic.before("if (display) display(format);", "switch_diag_pixel("));
    const CodeText halted =
        Block(SourceText("../../../diagnostics/switch/SwitchPanicSave.c"), "void switch_panic_halted(void)");
    EXPECT_TRUE(halted.has("if (display) display(\"\");"));
    EXPECT_FALSE(halted.has("PE_panic_hook"));
}

// A window with vsyncs sent and nothing swapped or presented is logged every time, before the window's counters are
// reset: the quiet-window suppression would otherwise hide a hung render-server client after its first window.
TEST(DisplayStatsSource, QuietDisplayWindowsAreLogged)
{
    const CodeText stats = method("void noteStatsWindow()");
    EXPECT_TRUE(stats.has("s.quietDisplay = stVsyncs && !stSwaps && !stPresents;"));
    EXPECT_TRUE(stats.before("s.quietDisplay = stVsyncs && !stSwaps && !stPresents;", "stSwaps = stVsyncs = "));
    const CodeText log = method("void logStatsWindow(const StatsSnapshot &s) const");
    EXPECT_TRUE(log.has("if (s.quietDisplay)"));
    EXPECT_TRUE(log.before("SwitchDisplay: quiet display: ", "if (s.logged) os_log("));
}

// An idle display wakes no core: FRAME_END reaches the CPU only while something waits for a frame end. Holders outside the
// gate (TegraPanel, the colour unit) write INT_MASK too, so every INT_MASK write is one of the three under its lock; a kick
// unmasks it before any work that waits for a frame end, through the lock only when the gate's shadow says masked; the
// last frame end with nothing waiting masks it.
TEST(FrameEndSource, MaskedWhileNothingWaits)
{
    EXPECT_EQ(code().count("dc[kDcIntMask] ="), 3u);
    for (const char *helper :
         {"void writeIntMask(uint32_t clear, uint32_t set)", "void unmaskFrameEnd()", "void maskIdleFrameEnd()",
          "void suspendIntMask()", "void resumeIntMask(uint32_t mask)", "void intMaskDead()"})
        EXPECT_TRUE(method(helper).has("IOSimpleLockLockDisableInterrupt(intMaskLock)")) << helper;
    EXPECT_FALSE(code().has("IOLockLock(intMaskLock)"));
    EXPECT_TRUE(method("void kickSwapQueue() override").startsWith("if (primary) kickUnmaskFrameEnd();"));
    EXPECT_TRUE(method("void vblankTick()")
                    .endsWith("if ((status & kFrameEndInt) && !frameEndNeeded() && tegra_panel_holds_frame_end()) { "
                              "maskIdleFrameEnd(); idleFlipDeadline(); } if ((status & kFrameEndInt) && stats) "
                              "noteFrameEndRouted();"));
    EXPECT_TRUE(method("void maskIdleFrameEnd()").has("if (!__atomic_load_n(&gFrameEndHolds"));
    // The kick's shadow: set with the lock held, cleared only by the gate.
    EXPECT_TRUE(method("void kickUnmaskFrameEnd()")
                    .has("if (!__atomic_load_n(&frameEndUnmasked, __ATOMIC_RELAXED)) unmaskFrameEnd();"));
    EXPECT_TRUE(method("void syncIntMaskStateLocked()").has("__atomic_store_n(&frameEndUnmasked, unmasked,"));
    EXPECT_TRUE(method("void maskIdleFrameEnd()").has("__atomic_store_n(&frameEndUnmasked, false,"));
    EXPECT_EQ(code().count("noteFrameEndMask("), 2u);
}

// A blank swap blacks the head through the colour unit only while no flip is out, and the first flip latched after it
// ends the black: an older flip's latch must never show a frame the blank swap replaced.
// The start's 250 ms check only proves frame ends arrive: INT_ENABLE has no writer outside the display's own start,
// stop, resume and the routes it enables (TegraPanel's DSI steps read it), so nothing re-applies it.
TEST(FrameEndSource, TheStartCheckWritesNoInterruptEnable)
{
    EXPECT_FALSE(method("void vsyncTick()").has("dc[kDcIntEnable] ="));
    EXPECT_TRUE(method("void vsyncTick()").has("no DC A frame end in 250 ms"));
    const CodeText panel(SourceText("../../SwitchBrightness/TegraPanel.cpp"));
    EXPECT_TRUE(panel.has("gDc[DC_CMD_INT_ENABLE]"));
    EXPECT_FALSE(panel.has("gDc[DC_CMD_INT_ENABLE] ="));
}

// SC7 powers DC A down once its STOP is in force: the active DISPLAY_COMMAND reads mode 0 (TRM 24.6.16), waited for on
// the last frame's FRAME_END and bounded by two frame periods with one error line, in place of a 20 ms sleep. The DSI
// pads are calibrated once and waited for by MIPI_CAL's status (TegraMipiCal.h), in place of two back-to-back starts and a
// 10 ms sleep.
TEST(Sc7Source, StatusReadsNotFixedSleeps)
{
    const CodeText suspend = Block(display(), "extern \"C\" void tegra_display_suspend(void)");
    EXPECT_FALSE(suspend.has("IOSleep"));
    EXPECT_TRUE(suspend.before("display->quiesceAsyncForSuspend();", "d->beginQuiesceForSuspend("));
    EXPECT_TRUE(suspend.before("d->beginQuiesceForSuspend(", "display->waitScanoutHaltedOffGate(deadline)"));
    EXPECT_TRUE(suspend.before("display->waitScanoutHaltedOffGate(deadline)", "d->finishQuiesceForSuspend("));
    EXPECT_TRUE(method("bool beginQuiesceForSuspend(").before("setScanout(false);", "beginWaitScanoutHalted("));
    EXPECT_TRUE(method("void finishQuiesceForSuspend(").before("suspendIntMask();", "vblankSource->disable();"));
    const std::string halt = SourceText("../SwitchScanoutHalt.h");
    const CodeText beginHalt = Block(halt, "bool beginWaitScanoutHalted(");
    const CodeText waitHalt = Block(halt, "bool waitScanoutHaltedOffGate(");
    const CodeText endHalt = Block(halt, "void endWaitScanoutHalted(");
    EXPECT_TRUE(Block(halt, "bool scanoutHalted()").has("kReadMuxActive"));
    EXPECT_TRUE(beginHalt.has("2 * period"));
    EXPECT_TRUE(waitHalt.has("assert_wait_deadline(reinterpret_cast<event_t>(&scanoutStopFrames)"));
    EXPECT_TRUE(endHalt.has("IOLog("));
    EXPECT_FALSE(waitHalt.has("panic("));
    EXPECT_FALSE(endHalt.has("panic("));
    const std::string power = SourceText("../TegraDisplayPower.cpp");
    const CodeText up = Block(power, "extern \"C\" void tegra_display_power_up(void)");
    EXPECT_FALSE(up.has("for (unsigned pass"));
    EXPECT_EQ(CodeText(power).count("0x2A000001"), 0u);
    EXPECT_TRUE(up.before("write(gMipiCal, kMipiDsiCal);", "tegra_mipi_cal::calibrate(gMipiCal"));
    EXPECT_TRUE(up.before("tegra_mipi_cal::calibrate(gMipiCal", "write(gDc, kDcTimings);"));
}

// DC A's general syncpoint client, the display stream's, stalls a full condition FIFO's writer rather than drop the
// increment; the window clients, only debug probes', drop rather than stall DC A's host interface. All reset together.
TEST(DisplayPowerSource, TheGeneralClientStallsTheWindowClientsDropAndAllAreResetTogether)
{
    const CodeText power(SourceText("../TegraDisplayPower.cpp"));
    EXPECT_FALSE(power.has("{DC_CMD_GENERAL_INCR_SYNCPT_CNTRL, 1u << 8}"));
    EXPECT_TRUE(power.has("{DC_CMD_WIN_A_INCR_SYNCPT_CNTRL, kSyncptNoStall},"));
    EXPECT_TRUE(power.has("{DC_CMD_WIN_B_INCR_SYNCPT_CNTRL, kSyncptNoStall},"));
    EXPECT_TRUE(power.has("{DC_CMD_WIN_C_INCR_SYNCPT_CNTRL, kSyncptNoStall},"));
    EXPECT_TRUE(power.before("{DC_CMD_WIN_C_INCR_SYNCPT_CNTRL, 1},", "{DC_CMD_GENERAL_INCR_SYNCPT_CNTRL, 0},"));
    EXPECT_TRUE(power.before("{DC_CMD_GENERAL_INCR_SYNCPT_CNTRL, 1},", "{DC_CMD_WIN_A_INCR_SYNCPT_CNTRL, 1},"));
    EXPECT_TRUE(
        power.before("{DC_CMD_WIN_C_INCR_SYNCPT_CNTRL, kSyncptNoStall},", "{DC_CMD_GENERAL_INCR_SYNCPT_ERROR, ~0u},"));
    EXPECT_TRUE(power.before("{DC_CMD_WIN_C_INCR_SYNCPT_ERROR, ~0u},", "{DC_CMD_CONT_SYNCPT_VSYNC, (1u << 8) | 9},"));
    EXPECT_TRUE(method("void gpuDeadlineCheck()").has("dc[kDcSyncptErrors[3]]"));
}

TEST(BlankSource, ColourBlankEndsAtTheNextLatch)
{
    EXPECT_TRUE(code().has("rotated && rotationLatched && doubleBuffer && ring.pending == kNoBuffer &&"));
    EXPECT_TRUE(method("void flipLatched()").startsWith("if (blanked) { blanked = false; color->setBlank(false);"));
}

// iOS 17's layout of the original framebuffer is the one this driver always ran on: its table must keep these values, or
// an iOS 17 kernel would read the swap queue and the swap requests somewhere else.
TEST(LegacyFramebufferTable, Ios17ValuesStayPut)
{
    const std::string table = SourceText("../../../kits/SwitchABI/kinds/21H461/IOMobileFramebufferLegacy.json");
    const std::string constants = Between(table, "\"constants\": {", "}");
    for (const char *entry :
         {"\"swapQueueCurrent\": \"0x1560\"", "\"swapQueueHead\": \"0x1568\"", "\"swapQueueTail\": \"0x1570\"",
          "\"swapNext\": \"0xb90\"", "\"swapPrevious\": \"0xb98\"", "\"swapSourceRects\": \"0x11\"",
          "\"swapDestinationRects\": \"0x51\"", "\"swapTransforms\": \"0x244\"", "\"swapUpdated\": \"0x318\"",
          "\"swapReady\": \"0x31c\"", "\"swapBackground\": \"0x320\"", "\"swapOptions\": \"0x324\"",
          "\"swapSize\": \"0x330\"", "\"swapSurfaces\": \"0xa40\"", "\"swapEffectiveSurfaces\": \"0xa60\"",
          "\"vsyncClientList\": \"0x15d8\"", "\"swapsCompleted\": \"0x16bc\"", "\"swapsPresented\": \"0x16c0\"",
          "\"framesCompleted\": \"0xfc\""})
        EXPECT_THAT(constants, HasSubstr(entry));
    const std::string fields = Between(table, "\"fields\": {", "}");
    EXPECT_THAT(fields, HasSubstr("\"displayWidth\": \"0x16b0\""));
    EXPECT_THAT(fields, HasSubstr("\"displayHeight\": \"0x16b4\""));
    EXPECT_THAT(table, HasSubstr("\"size\": \"0x18a0\""));
    EXPECT_THAT(table, HasSubstr("\"slots\": 358"));
}

// The slots iPadOS reaches through IOMobileFramebuffer that this display answers as J120's AppleCLCD does (21H461
// kernelcache: AppleCLCD's vtable at 0xfffffff006fd1358; the family's callers named in the interface).
TEST(LegacyFramebufferTable, ContractSlotsOverridden)
{
    const std::string table = SourceText("../../../kits/SwitchABI/kinds/21H461/IOMobileFramebufferLegacy.json");
    const std::string layout = Between(table, "\"layout\": {", "}");
    for (const char *entry :
         {"\"211\": \"changeFrameInfo\"", "\"213\": \"supportedFrameInfo\"", "\"274\": \"setDisplayTemperature\"",
          "\"306\": \"platformFrameInfoNotify\"", "\"307\": \"sendFrameInfo\""})
        EXPECT_THAT(layout, HasSubstr(entry));
    for (const char *slot : {"IOReturn changeFrameInfo(uint32_t type, void *client, uint32_t mask) override",
                             "IOReturn sendFrameInfo(void *client, const void *frame) override",
                             "IOReturn setDisplayTemperature(const uint32_t *temperatures) override"})
        EXPECT_TRUE(code().has(slot));
    EXPECT_TRUE(method("IOReturn setDisplayTemperature(").has("return kIOReturnSuccess;"));
}

TEST(DirectScanoutSource, FailedExactProducerNeverFallsThroughToCpuCopy)
{
    for (const char *name : {"bool offerDirect(", "bool offerGpuCopy("}) {
        const CodeText lost = method(name).between("if (sourceUnshown(offered, request,", "if (stats)");
        EXPECT_TRUE(lost.has("noteTaken(request, kickAt);"));
        EXPECT_TRUE(lost.has("planeNextSet = false;"));
        EXPECT_TRUE(lost.has("kIOReturnAborted"));
        EXPECT_TRUE(lost.has("retireSwapUnshown(request,"));
        EXPECT_TRUE(lost.has("return true;"));
    }
}

TEST(DisplayResumeSource, RestoreRunsOnTheFamilyGateBeforeCompletionCallbacks)
{
    const CodeText source(SourceText("../NativeLegacyDisplay.cpp"));
    const CodeText resume(SourceText("../SwitchDisplayResume.h"));
    EXPECT_TRUE(source.has("display->getWorkLoop()->runAction("));
    EXPECT_TRUE(source.has("return d->finishResume();"));
    EXPECT_TRUE(resume.before("getWorkLoop()->inGate()", "reattachDirect();"));
    EXPECT_TRUE(resume.before("planesResume();", "applyUiMemoryPlan();"));
    EXPECT_TRUE(resume.before("applyUiMemoryPlan();", "setScanout(true)"));
    EXPECT_TRUE(resume.before("planesResume();", "resumeIntMask(savedIntMask);"));
    EXPECT_TRUE(resume.before("resumeIntMask(savedIntMask);", "vblankSource->enable();"));
    EXPECT_TRUE(resume.before("planesResume();", "setScanout(true)"));
    EXPECT_TRUE(resume.before("planesResume();", "presentCopied()"));
    EXPECT_TRUE(resume.before("planesResume();", "presentGpuCopy()"));
}

// Scanout storage retirement waits off-gate inside stopVsync() between prepareStopVblank() and stopVblank(), so
// thread_block() never sleeps while holding the display workloop gate.
TEST(ScanoutRetirementSource, OnlyTheDisplaysTeardownWaitsOffGate)
{
    EXPECT_FALSE(method("void stopRotation()").has("retireScanoutStorage();"));
    EXPECT_TRUE(method("bool prepareStopVblank()").has("beginRetireScanoutStorage();"));
    EXPECT_TRUE(method("void stopVblank(bool retired)").has("endRetireScanoutStorage();"));
    EXPECT_TRUE(method("void stopVblank(bool retired)").has("stopRotation();"));
    const CodeText stopVsync = method("void stopVsync()");
    EXPECT_TRUE(stopVsync.before("prepareStopVblank();", "waitRetireScanoutStorage("));
    EXPECT_TRUE(stopVsync.before("waitRetireScanoutStorage(", "stopVblank("));
    EXPECT_EQ(code().count("stopVsync();"), 2u);
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("stopVsync();"));
    EXPECT_TRUE(method("void free() override").has("stopVsync();"));
    const CodeText wait(SourceText("../SwitchScanoutRetirement.h"));
    EXPECT_TRUE(wait.before("assert_wait_deadline(", "if (retired() ||"));
    EXPECT_TRUE(code().has("thread_wakeup(reinterpret_cast<event_t>(&self->scanoutStopFrames));"));
}

// A release kernel's swap path counts no client surfaces: noteSurface and its two volatile increments are debug-only.
TEST(ReleaseSource, NoSurfaceCensusOnAReleaseSwap)
{
    const char *const debug = "#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)";
    EXPECT_TRUE(code().has(std::string(debug) + " noteSurface(surface, memory); #endif"));
    EXPECT_TRUE(
        code().has(std::string(debug) + " static void noteSurface(OSObject *surface, IOMemoryDescriptor *memory)"));
    EXPECT_EQ(code().count("noteSurface("), 2u);
}

// The DC A filter hands the action per-cause counts only it writes: no read-modify-write on the filter's side or the
// action's, and every reader of what is pending goes through frameEndPending.
TEST(FrameEndSource, TheFilterHandsOffWithoutReadModifyWrites)
{
    const CodeText filter = method("template <class Self> static bool vblankFilter(");
    for (const char *rmw : {"__atomic_fetch_", "__atomic_exchange", "__atomic_compare_exchange"})
        EXPECT_FALSE(filter.has(rmw)) << rmw;
    EXPECT_FALSE(method("uint32_t takeFrameEndStatus()").has("__atomic_exchange"));
    EXPECT_FALSE(code().has("dcPending"));
    EXPECT_TRUE(method("int waitTapeFrame()").has("frameEndPending(kVblankInt | kFrameEndInt)"));
    EXPECT_TRUE(method("void checkFlipDeadline()").has("frameEndPending(kFrameEndInt)"));
}

TEST(FrameEndSource, ConsoleTapeRearmsBeforePublishingItsWaitCallback)
{
    const CodeText start = method("void startConsoleTape()");
    EXPECT_TRUE(start.has("__atomic_store_n(&tapeAttached, true, __ATOMIC_RELEASE); unmaskFrameEnd();"));
    EXPECT_TRUE(start.before("unmaskFrameEnd();", "vc_tape_attach("));
    EXPECT_TRUE(method("switch_frame_end::Holder frameEndHolder()").has("tapeAttached"));
    EXPECT_TRUE(method("int waitTapeFrame()").has("panic(\"SwitchDisplay: the console waited"));
}

// One gate pass a period: a completion that wrote window A's flip leaves its pass to the frame end's takeCompletionFlip
// unless the gate wants it now; one deadline while anything is out, never armed or cancelled per flip or per offer.
TEST(FrameEndSource, OnePassAndOneDeadlineAPeriod)
{
    const CodeText complete = method("void gpuComplete(int status)");
    EXPECT_TRUE(complete.before("writeCompletionFlip(status);", "if (source && (!completionFlipCarries() ||"));
    EXPECT_FALSE(complete.has("runAction("));
    EXPECT_FALSE(complete.has("IOLog("));
    EXPECT_TRUE(method("void kickSwapQueue() override").has("kickCompletionPass("));
    EXPECT_TRUE(
        method("bool setScanout(bool on)").before("setIntMaskScanoutStopped(!on);", "publishCompletionPass();"));
    EXPECT_FALSE(method("void flipLatched()").has("cancelTimeout"));
    EXPECT_FALSE(method("void cancelGpuDeadline()").has("cancelTimeout"));
    EXPECT_TRUE(method("void armDeadlineTimer()").startsWith("if (flipDeadlineArmed || !flipTimer) return;"));
    EXPECT_TRUE(method("void checkFlipDeadline()")
                    .has("if (frameEnds != flipDeadlineFrames || frameEndPending(kFrameEndInt))"));
    EXPECT_TRUE(method("switch_frame_end::Holder frameEndHolder()").has("(offerAged && gpuScanout)"));
    EXPECT_FALSE(code().has("__atomic_store_n(&gpuScanout"));
    EXPECT_FALSE(code().has("__atomic_exchange_n(&gpuDonePending"));
    EXPECT_FALSE(code().has("__atomic_exchange_n(&self->gpuDonePending"));
}

// validateSwap runs off the family's gate (21H461 and 24B119 swap_submit call it between their gated actions): it
// touches no table, its verdict goes through the ring, and the gate drains the ring before it reads the table.
TEST(FrameEndSource, VerdictsReachTheTableThroughTheGate)
{
    const CodeText validate = method("bool validateSwap(const OriginalLegacySwapRequest *request) override");
    EXPECT_TRUE(validate.has("publishVerdict(verdict);"));
    for (const char *table : {"noteSubmitted(", "removeValidated(", "addValidated(", "validated["})
        EXPECT_FALSE(validate.has(table)) << table;
    EXPECT_FALSE(method("void publishVerdict(").has("validated["));
    EXPECT_TRUE(method("void kickSwapQueue() override").before("drainVerdicts();", "kickOnce();"));
    EXPECT_TRUE(method("void vblankTick()").startsWith("drainVerdicts();"));
    EXPECT_FALSE(code().has("__atomic_fetch_add(&validatedEvicted"));
    EXPECT_FALSE(code().has("__atomic_exchange_n(&validatedEvicted"));
}

// Debug kernels log the frame path's locks per 100 frame ends by lock, and the work-loop passes, with the 5 s stats; a
// release kernel counts nothing (stats is SWITCH_FRAME_TIMELINE: DEVELOPMENT || DEBUG).
TEST(DisplayStatsSource, LocksPerFrameEndLine)
{
    const CodeText stats = method("void noteStatsWindow()");
    for (const char *count : {"color->lockTakes()", "intMaskTakes", "switch_vic_surface_cache_locks()", "flipClaims()"})
        EXPECT_TRUE(stats.has(count)) << count;
    const CodeText window = method("static void logLocksWindow(const StatsSnapshot &s)");
    EXPECT_TRUE(window.has("os_log(OS_LOG_DEFAULT, \"SwitchDisplay locks: %s\", line);"));
    EXPECT_TRUE(method("void logStatsWindow(const StatsSnapshot &s) const").has("logLocksWindow(s);"));
    EXPECT_TRUE(method("void notePass()").startsWith("if (stats) ++stPasses;"));
    EXPECT_TRUE(window.has("routedLine(s.routed, line + used, sizeof(line) - used, s.us, s.swaps, s.irqs);"));
}

// validateSwap runs on the client's thread: it decides and observes, and everything the gate owns (the overlay's
// bandwidth admission, the rejection stats, the swap timeline's first stage) happens where the gate drains its verdict.
TEST(FrameEndSource, ValidateSwapTouchesNoGateState)
{
    const CodeText validate = method("bool validateSwap(const OriginalLegacySwapRequest *request) override");
    for (const char *gate : {"admitPlaneBandwidth(", "stRejected", "stRejectReason", "native_legacy_swap_stage("})
        EXPECT_FALSE(validate.has(gate)) << gate;
    EXPECT_TRUE(validate.has("verdict.admit = true;"));
    const CodeText drain = method("void drainVerdicts()");
    EXPECT_TRUE(drain.before("admitPlaneBandwidth(verdict.present, verdict.layers, verdict.width, verdict.height);",
                             "noteSubmitted(verdict.request, verdict.at, verdict.tl);"));
    EXPECT_TRUE(drain.has("native_legacy_swap_stage(0);"));
    EXPECT_TRUE(drain.has("++stRejected;"));
    const CodeText observed =
        Block(SourceText("../../../kits/qemu/LegacyDisplayProbe.cpp"), "void native_legacy_swap_validation_observed(");
    EXPECT_FALSE(observed.has("native_legacy_swap_stage("));
}

// Core Animation never arms the vsync (its frame clock is its own), so the frame end stands in for the frame timeline as it
// does for the GPU deadline: each swap's timeline then carries the vsync before it, the slow-frame line its phase, and
// render.c a frame begin for SwitchFrameRender (boot 21 had none, and every SwitchFrame line read "origin swap"). The
// timeline's comes from the DC A filter (switch_display_period_test TheFilterPublishesTheTimelineVsync).
TEST(FrameTimelineSource, TheFrameEndStandsInForAnUnarmedVsync)
{
    const CodeText tick = method("void vblankTick()");
    EXPECT_TRUE(tick.has("tegra_gm20b_compositor_vsync(frameEnd, 0, refreshTicks());"));
    EXPECT_TRUE(method("void deliverVsync(").has("noteTimelineVsync(stamp, interval);"));
    const CodeText note = method("void noteTimelineVsync(");
    EXPECT_TRUE(note.has("if (!SWITCH_FRAME_TIMELINE) return;"));
    EXPECT_TRUE(note.has("switch_sched_render_vsync(stamp, interval);"));
    EXPECT_TRUE(method("FrameTimeline swapTimeline(uint64_t at)").has("tl.vsyncUs = timelineVsyncUs(at);"));
}

// tools/perf's pacing.FRAME_RENDER reads the render thread's window off every slow present's line: its SwitchFrameRender
// line is capped at 30/s and written only for a swap half a period late, and the display's first submit is the
// compositor's first since the previous swap, which can come long before this frame's vsync. The window is read before
// switch_sched_render_swapped closes it.
TEST(FrameTimelineSource, EverySlowPresentCarriesTheRenderThreadsWindow)
{
    const CodeText swap = method("FrameTimeline swapTimeline(uint64_t at)");
    EXPECT_TRUE(swap.has("switch_sched_render_window(&renderVsync, &renderWoke, &renderFirst)"));
    const std::string display = SourceText("../NativeLegacyDisplay.cpp");
    EXPECT_LT(display.find("switch_sched_render_window(&renderVsync"), display.find("switch_sched_render_swapped();"));
    EXPECT_TRUE(method("static void noteSlowFrame(").has(R"("; render vsync %llu woke %d first %d")"));
}

TEST(SwapZeroLayerSource, SwapSubmitFilterMatchesBothIpswTables)
{
    const std::string t24 = SourceText("../../../kits/SwitchABI/kinds/24B119/IOMobileFramebufferLegacy.json");
    const std::string t21 = SourceText("../../../kits/SwitchABI/kinds/21H461/IOMobileFramebufferLegacy.json");
    EXPECT_THAT(t24, HasSubstr("\"slots\": 379"));
    EXPECT_THAT(t24, HasSubstr("\"opaque180\": \"0xfffffff009978668\""));
    EXPECT_THAT(t21, HasSubstr("\"slots\": 358"));
    EXPECT_THAT(t21, HasSubstr("\"opaque178\": \"0xfffffff00678f224\""));
    EXPECT_TRUE(code().has("static constexpr unsigned kLegacyVtableSlots = 379, kSwapSubmitSlot = 180;"));
    EXPECT_TRUE(code().has("static constexpr unsigned kLegacyVtableSlots = 358, kSwapSubmitSlot = 178;"));
    EXPECT_TRUE(code().has("static inline switch_display::SwapZeroLayerState swapZeroLayer;"));
    EXPECT_FALSE(code().has("swapZeroLock"));
    EXPECT_TRUE(method("bool start(IOService *provider) override").has("installSwapSubmitFilter();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("resetSwapZeroLayer();"));
    EXPECT_TRUE(method("void free() override").has("removeSwapSubmitFilter();"));
    EXPECT_TRUE(method("IOReturn newUserClient(").has("resetSwapZeroLayer();"));
}

TEST(AuditRemediationSource, PanicRestoreGatesOnClockedAndUnhooksOnTeardown)
{
    const CodeText restore = method("void restorePitchOnPanic(const char *message)");
    EXPECT_TRUE(restore.before("__atomic_load_n(&gPanicRestore.hwClocked, __ATOMIC_ACQUIRE)", "dc["));
    EXPECT_TRUE(restore.before("__atomic_load_n(&gPanicRestore.hwSuspended, __ATOMIC_ACQUIRE)", "dc["));
    EXPECT_TRUE(restore.has("dc[kWinbufMemfetchControl] = kWinbufMemfetchReset;"));
    EXPECT_TRUE(restore.has("kDcModeContinuous"));
    EXPECT_TRUE(method("void unchainPanicHook()").has("switch_display_panic_hook = nullptr;"));
    EXPECT_TRUE(method("void stopVblank(bool retired)").has("unchainPanicHook();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("unchainPanicHook();"));
    EXPECT_TRUE(method("void free() override").has("unchainPanicHook();"));
}

TEST(AuditRemediationSource, TeardownFreesProbeTablesRelbufLoopSharedVtablesAndSysctls)
{
    EXPECT_FALSE(method("static void answerPowerRequests(").has("IOMalloc("));
    EXPECT_TRUE(code().has("sharedPatchedClientVtable("));
    EXPECT_TRUE(method("void stopRotation()").has("switch_dma_free(&probeTables);"));
    EXPECT_TRUE(method("void free() override").has("switch_dma_free(&probeTables);"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("stopPresentWorker();"));
    EXPECT_TRUE(method("void free() override").has("stopPresentWorker();"));
    EXPECT_TRUE(method("void stopCopyLoop()").before("copySource->disable();", "copyLoop->removeEventSource("));
    EXPECT_TRUE(method("void stopGpuCopy()").before("done->disable();", "loop->removeEventSource(done);"));
    EXPECT_TRUE(
        method("void stopGpuCopy()").before("deadline->cancelTimeout();", "loop->removeEventSource(deadline);"));
    EXPECT_TRUE(
        method("void stopRotation()").before("flipTimer->cancelTimeout();", "loop->removeEventSource(flipTimer);"));
    EXPECT_TRUE(
        method("void stopVsync()").before("vsyncTimer->cancelTimeout();", "loop->removeEventSource(vsyncTimer);"));
    EXPECT_TRUE(method("IOMemoryMap *sourceMapping(").before("memory->prepare(kIODirectionOut)", "memory->map("));
    EXPECT_TRUE(method("void flushSourceMappingCache()").has("complete(kIODirectionOut)"));
    EXPECT_TRUE(method("void finishQuiesceForSuspend(").has("flushSourceMappingCache();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("dcClassCleanup();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("columnScanCleanup();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("windowProbeCleanup();"));
    EXPECT_TRUE(method("void stop(IOService *provider) override").has("host1xFlipCleanup();"));
}

TEST(AuditRemediationSource, PlaneSlotsFlushSmmuBeforeUnpinningPages)
{
    const CodeText drop = Block(SourceText("../SwitchPlaneSlots.h"), "void planeDropSlot(unsigned k)");
    EXPECT_TRUE(drop.before("probeDomain.unmap(", "cleanDomainGranules();"));
    EXPECT_TRUE(drop.before("cleanDomainGranules();", "tegra_gm20b_surface_unhold(slot.layout);"));
    EXPECT_TRUE(drop.before("cleanDomainGranules();", "slot.memory->complete(kIODirectionOut);"));
    EXPECT_TRUE(drop.before("cleanDomainGranules();", "OSSafeReleaseNULL(slot.surface);"));
}

TEST(AuditRemediationSource, DisplayPowerUsesSafeMapCarPmcAndLpTriggerCheck)
{
    const std::string powerSrc = SourceText("../TegraDisplayPower.cpp");
    const CodeText power(powerSrc);
    EXPECT_FALSE(power.has("gCar"));
    EXPECT_FALSE(power.has("gPmc"));
    EXPECT_TRUE(Block(powerSrc, "void map()").has("IOLockLock(lock);"));
    EXPECT_TRUE(power.has("switch_car_clock_enable("));
    EXPECT_TRUE(power.has("switch_car_reset_assert("));
    EXPECT_TRUE(power.has("switch_pmc_io_pad_on("));
    EXPECT_TRUE(Block(powerSrc, "bool waitLpTrigger()").has("switch_mmio_wait32(gDsiBase, DSI_TRIGGER * 4"));
    EXPECT_TRUE(Block(powerSrc, "void sendLp(uint32_t word, unsigned ms = 0)").has("waitLpTrigger();"));
}

TEST(AuditRemediationSource, DisplayColorAvoidsSleepingLockAndGatesRoutineLogs)
{
    const std::string colorSrc = SourceText("../TegraDisplayColor.cpp");
    const CodeText color(colorSrc);
    EXPECT_FALSE(color.has("IOLockLock"));
    EXPECT_TRUE(color.has("IOSimpleLockLock(stateLock)"));
    EXPECT_TRUE(Block(colorSrc, "void TegraDisplayColor::publishPending()")
                    .before("IOSimpleLockUnlock(stateLock);", "build(snapInputs, built);"));
    EXPECT_FALSE(Block(colorSrc, "void TegraDisplayColor::restoreAfterPowerUp()").has("IOSimpleLockLock"));
    EXPECT_TRUE(Block(colorSrc, "void TegraDisplayColor::setBlank(bool blank)")
                    .has("__atomic_load_n(&blankCached, __ATOMIC_ACQUIRE)"));
    const std::string heldSrc = SourceText("../SwitchHeldHeadDisplay.h");
    const CodeText held(heldSrc);
    EXPECT_TRUE(held.has("if (count <= 4 || (count & 0xffu) == 0u)"));
    EXPECT_FALSE(CodeText(switch_ios::test::Configured(
                              heldSrc, "(defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)", false))
                     .has("IOLog("));
}

TEST(AuditRemediationSource, GopPresenterRetainsHandoffGuardsInactiveClientAndFixesWaitSwapError)
{
    const std::string gopSrc = SourceText("../NativeGOPPresenter.cpp");
    const CodeText gop(gopSrc);
    EXPECT_TRUE(gop.has("IOSimpleLock *gHandoffLock"));
    EXPECT_TRUE(gop.has("retainHandoff()"));
    EXPECT_TRUE(Block(gopSrc, "IOReturn NativeGOPClient::externalMethod(").has("isInactive()"));
    EXPECT_TRUE(Block(gopSrc, "IOReturn NativeGOPClient::clientMemoryForType(").has("isInactive()"));
    EXPECT_TRUE(Block(gopSrc, "IOReturn NativeGOPPresenter::waitSwap(")
                    .has("dispatchCompletion(failed.display, offline ? kIOReturnAborted : kIOReturnNoMemory)"));
    EXPECT_TRUE(Block(gopSrc, "IOReturn NativeGOPPresenter::waitSwap(").has("THREAD_INTERRUPTED"));
    EXPECT_TRUE(Block(gopSrc, "bool NativeGOPPresenter::start(IOService *provider)").has("IOService::stop(provider);"));
    EXPECT_TRUE(Block(gopSrc, "bool NativeGOPClient::start(IOService *provider)").has("IOUserClient::stop(provider);"));
    EXPECT_TRUE(Block(gopSrc, "IOReturn NativeGOPPresenter::transfer(")
                    .before("IOLockUnlock(gate);", "IOLockLock(transferLock);"));
}

TEST(AuditRemediationSource, DcClassLineIsLockedAndCleanedUp)
{
    const std::string probeSrc = SourceText("../SwitchDcHost1xClassProbe.h");
    const CodeText probe(probeSrc);
    EXPECT_TRUE(probe.has("IOSimpleLockLock(lock)"));
    EXPECT_TRUE(probe.has("dcClassSetLine("));
    EXPECT_TRUE(probe.has("dcClassCopyLine("));
    EXPECT_TRUE(probe.has("sysctl_unregister_oid(&dcClassOid);"));
}

TEST(DisplayIdentitySource, GopDisplayNubPublishesDotPitchForGetDotPitch)
{
    const CodeText probe =
        Block(SourceText("../../../kits/qemu/LegacyDisplayProbe.cpp"), "void native_legacy_display_late_probe(");
    EXPECT_TRUE(probe.has(R"(switch_dt_value(displayTreeParent, "dot-pitch", &dtDotPitch))"));
    EXPECT_TRUE(probe.before(R"(nub->setProperty("dot-pitch", pitchData);)", "display->start(nub);"));
    const CodeText dotPitch = method("IOReturn getDotPitch(uint32_t *pitch) override");
    EXPECT_TRUE(dotPitch.has(R"(provider->getProperty("dot-pitch"))"));
    EXPECT_TRUE(dotPitch.has("switch_osdata_value(property, pitch)"));
}

TEST(DisplayPowerSource, ShutdownQuiescesUnconditionallyAndPowerDownFlushesMcAndGatesClocks)
{
    const std::string header = SourceText("../TegraDisplayPower.h");
    EXPECT_THAT(header, HasSubstr("void tegra_display_shutdown(void);"));

    const CodeText shutdown = Block(display(), "extern \"C\" void tegra_display_shutdown(void)");
    EXPECT_TRUE(shutdown.before("display->quiesceAsyncForSuspend();", "d->beginQuiesceForShutdown("));
    EXPECT_TRUE(shutdown.before("d->beginQuiesceForShutdown(", "display->waitScanoutHaltedOffGate(deadline)"));
    EXPECT_TRUE(shutdown.before("display->waitScanoutHaltedOffGate(deadline)", "d->finishQuiesceForShutdown("));

    const CodeText streams = method("void quiesceStreamsForShutdown()");
    EXPECT_TRUE(streams.has("suspendCompletionFlip();"));
    EXPECT_TRUE(streams.has("switch_host1x_display_cancel(&mediaHostStream)"));
    EXPECT_TRUE(streams.has("drainPresentWorker();"));

    const CodeText beginShutdown = method("bool beginQuiesceForShutdown(");
    EXPECT_TRUE(beginShutdown.has("quiesceStreamsForShutdown();"));
    EXPECT_TRUE(beginShutdown.before("setScanout(false);", "beginWaitScanoutHalted("));
    EXPECT_TRUE(method("bool beginQuiesceForSuspend(").has("switch_host1x_display_cancel(&mediaHostStream)"));

    const CodeText planesResume = Block(SourceText("../SwitchPlanesResume.h"), "void planesResume()");
    EXPECT_TRUE(planesResume.has("planeReserveBandwidth(now, true)"));
    EXPECT_TRUE(planesResume.has("if (planeLatch.requested()) armFlipDeadline();"));
    EXPECT_TRUE(planesResume.before("planeReserveBandwidth(held, true)", "planeFlipOnly(held);"));

    const std::string powerSrc = SourceText("../TegraDisplayPower.cpp");
    const CodeText down = Block(powerSrc, "extern \"C\" void tegra_display_power_down(void)");
    EXPECT_TRUE(down.before("const bool stillScanning = dcScanningActive();", "write(gDc, kDcDisable);"));
    EXPECT_TRUE(down.before("write(gDc, kDcDisable);", "flushDcMcHotReset();"));
    EXPECT_TRUE(down.has("switch_car_clock_disable(kClkUartFstMipiCal);"));
    EXPECT_TRUE(down.has("switch_car_clock_disable(kClkDsiaLp);"));
    EXPECT_TRUE(down.has("switch_car_rmw(PLLD_BASE, kPllEnable, 0);"));
    EXPECT_TRUE(down.has("switch_car_rmw(PLLD_MISC, kPlldClkEnable, 0);"));

    const CodeText flush = Block(powerSrc, "void flushDcMcHotReset()");
    EXPECT_TRUE(flush.has("tegra_mc_hot_reset(kMcHotResetControl, kMcHotResetDc, true);"));
    EXPECT_TRUE(flush.has("tegra_smmu_read(kMcHotResetStatus)"));

    const CodeText up = Block(powerSrc, "extern \"C\" void tegra_display_power_up(void)");
    EXPECT_TRUE(up.before("switch_pmc_partition_is_on(kPartitionDis)", "switch_pmc_partition_on(kPartitionDis)"));
    EXPECT_TRUE(up.before("switch_pmc_partition_on(kPartitionDis)", "switch_pmc_unclamp(kPartitionDis)"));
    EXPECT_TRUE(up.before("switch_car_clock_enable(kClkDisp1);", "switch_pmc_unclamp(kPartitionDis)"));
    EXPECT_TRUE(up.before("switch_pmc_unclamp(kPartitionDis)", "switch_car_reset_deassert(kClkDisp1);"));
    EXPECT_TRUE(up.before("switch_car_clock_enable(kClkMipiCal);", "switch_car_reset_deassert(kClkMipiCal);"));
    EXPECT_TRUE(up.before("switch_car_clock_enable(kClkDsi);", "switch_car_reset_deassert(kClkDsi);"));
    EXPECT_TRUE(up.before("switch_car_clock_enable(kClkDisp1);",
                          "tegra_mc_hot_reset(kMcHotResetControl, kMcHotResetDc, false);"));
    EXPECT_TRUE(up.before("switch_car_write(CLK_SOURCE_UART_FST_MIPI_CAL, kDiv6);",
                          "switch_car_clock_enable(kClkUartFstMipiCal);"));
    EXPECT_TRUE(up.before("switch_car_write(CLK_SOURCE_DSIA_LP, kDiv6);", "switch_car_clock_enable(kClkDsiaLp);"));
    EXPECT_TRUE(up.has("setPlld("));
}

TEST(DisplayPowerClientSource, PowerRequestsHookBothIpswUserClientAbis)
{
    const CodeText newClient = method("IOReturn newUserClient(");
    EXPECT_TRUE(newClient.has("displaySleepEnabled()"));
    EXPECT_TRUE(newClient.has("answerPowerRequests(*client);"));
    EXPECT_FALSE(newClient.has("#if !SWITCH_IPSW_KIND_24B119"));

    EXPECT_TRUE(code().has("#include \"SwitchPowerClient.h\""));
    EXPECT_TRUE(code().has("static constexpr unsigned kClientSlots = 188, kExternalMethodSlot = 186;"));
    EXPECT_TRUE(code().has("static constexpr unsigned kClientSlots = 187, kExternalMethodSlot = 168;"));
    EXPECT_TRUE(code().has("static_cast<ExternalMethodMember>(&IOUserClient2022::externalMethod)"));
    EXPECT_TRUE(code().has("static_cast<ExternalMethodMember>(&IOUserClient::externalMethod)"));

    const CodeText answer = method("static void answerPowerRequests(");
    EXPECT_TRUE(answer.before("expectedExternalMethodSlot()", "sharedPatchedClientVtable(table)"));
    EXPECT_TRUE(answer.has("OSDynamicCast(IOUserClient2022, client)"));
    EXPECT_TRUE(answer.has("__atomic_store_n("));
}
