// Guards on NativeSwitchBlock.cpp's use of read and write chains (sd_queue_test.cpp tests SwitchQueue.h's merging; the
// driver is not built for the host): every chain is checked before it is unlinked, write chains never carry gaps and
// check active in-flight ranges, and a read chain's gaps go to the sink and nowhere else (r12-sdio, r14-sdcq).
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

// Reads and contiguous writes merge across the queue; both are checked before unlinking, and writes never take gaps.
TEST(SdQueueSource, MergeChains)
{
    const std::string &source = driver();
    const std::string pick = body("Request *NativeSwitchBlock::pickLocked(");
    EXPECT_THAT(pick, HasSubstr("if (merge && mergeAnywhere) {"));
    EXPECT_THAT(pick, HasSubstr("if (first->write) {"));
    EXPECT_TRUE(Search(pick, R"(switchGatherWrites\(head, first, limit, kMaxChain, kMergeScan, &start, &sectors,\s*)"
                             R"(inFlight,\s*inFlightCount,\s*writes\(windowOf\(first->shared\)\)\.awaiting\(\),\s*)"
                             R"(&bounds\))"));
    EXPECT_TRUE(Search(pick, R"(switchGatherReads\(head, first, maxSectors, kMaxChain, kMergeScan, &start, )"
                             R"(&sectors,\s*maxGap,\s*gapBudget,\s*&bounds\))"));
    // r14-sdcq: gaps only on reads while gap reads are on, scaled dynamically for DDR200 vs SDR104/HS.
    EXPECT_THAT(pick, HasSubstr("const uint32_t maxGap = gapsOn ? gapSectorsLimit() : 0;"));
    EXPECT_THAT(pick, HasSubstr("const uint32_t gapBudget = gapsOn ? gapBudgetLimit() : 0;"));
    const std::string pickRead = body("Request *NativeSwitchBlock::pickReadLocked(");
    EXPECT_THAT(pickRead, HasSubstr("const uint32_t maxGap = gapsOn ? gapSectorsLimit() : 0;"));
    EXPECT_THAT(pickRead, HasSubstr("const uint32_t gapBudget = gapsOn ? gapBudgetLimit() : 0;"));
    EXPECT_TRUE(
        Search(source, R"(constexpr uint32_t kGapSectors = 32 \* 1024 / kSector, kGapBudget = 64 \* 1024 / kSector)"));
    EXPECT_TRUE(Search(
        source,
        R"(constexpr uint32_t kGapSectorsDdr200 = 64 \* 1024 / kSector, kGapBudgetDdr200 = 256 \* 1024 / kSector)"));
    EXPECT_THAT(source, HasSubstr("return ddr200 ? kGapSectorsDdr200 : kGapSectors;"));
    EXPECT_THAT(source, HasSubstr("return ddr200 ? kGapBudgetDdr200 : kGapBudget;"));
    // The scan reaches as far as a chain can hold: never fewer than the old rule's queue-adjacent requests.
    EXPECT_THAT(source, HasSubstr("constexpr unsigned kMergeScan = kMaxChain;"));
    // Both chains are checked via O(1) incremental bounds before unlinking (and full chain order verified outside
    // queueLock in prepareAndPublishSlot); one that fails stays queued and falls back to adjacent-only merging.
    EXPECT_LT(Index(pick, "switchChainBoundsFit(bounds, 0, 0)"), Index(pick, "switchUnlinkChain("));
    EXPECT_LT(Index(pick, "switchChainBoundsFit(bounds, maxGap, gapBudget)"), Index(pick, "switchUnlinkChain("));
    EXPECT_THAT(pick, HasSubstr("switchClearChain(head);"));
    EXPECT_THAT(pick, HasSubstr("mergeAnywhere = false;"));
    EXPECT_THAT(pick, Not(HasSubstr("panic(")));
    const std::string prep = body("void NativeSwitchBlock::prepareAndPublishSlot(");
    EXPECT_THAT(prep, HasSubstr("r->lba < prevEnd"));
    EXPECT_THAT(prep, HasSubstr("prevEnd != first->lba + sectors"));
    // Fallback path keeps adjacent-only merging and checks active in-flight overlap for writes.
    EXPECT_THAT(pick, HasSubstr("last->next->lba == last->lba + last->sectors"));
    EXPECT_THAT(pick, HasSubstr("!overlapsInFlight(last->next)"));
    // Worker passes any active slot's LBA range to pickLocked so writes check overlap against active work.
    const std::string worker = body("void NativeSwitchBlock::worker(");
    EXPECT_THAT(worker, HasSubstr("activeRange = {self->pipe.active->lba, self->pipe.active->sectors};"));
    EXPECT_TRUE(Search(worker, R"(self->pickLocked\(&cand->batch\.sectors, &cand->batch\.count, &cand->batch\.owes,\s*)"
                               R"(&activeRange, hwActive \? 1u : 0u\))"));
    // Every request starts unchained.
    EXPECT_TRUE(Search(source, R"(klass,\s*direction == kIODirectionOut,\s*false,\s*false,)"));
}

// The chain's first request comes from SwitchSdPick.h (sd_pick_test.cpp), with a synchronize's writes ranked as reads;
// doSetPriority raises queued requests under queueLock and never lowers one.
TEST(SdQueueSource, PickAndRaise)
{
    const std::string pick = body("Request *NativeSwitchBlock::pickLocked(");
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(false)).awaitedBeforeNs()"));
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(true)).awaitedBeforeNs()"));
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(false)).awaitedBeforeNs(0)"));
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(true)).awaitedBeforeNs(0)"));
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(false)).oldestWaitingNs()"));
    EXPECT_THAT(pick, HasSubstr("writes(windowOf(true)).oldestWaitingNs()"));
    EXPECT_THAT(pick,
                HasSubstr("switchSdPick(head, awaitedBeforeNs, pickNs, &pickState, urgentBeforeNs, syncBeganNs)"));
    const std::string syncFn = body("IOReturn NativeSwitchBlock::synchronize(");
    EXPECT_THAT(
        syncFn,
        HasSubstr("if (__atomic_load_n(&pipeWaiting, __ATOMIC_ACQUIRE))\n        thread_wakeup(&workerEvent);"));
    const std::string unmapFn = body("IOReturn NativeSwitchBlock::unmap(");
    EXPECT_THAT(
        unmapFn,
        HasSubstr("if (__atomic_load_n(&pipeWaiting, __ATOMIC_ACQUIRE))\n        thread_wakeup(&workerEvent);"));
    const std::string trimStep = body("void NativeSwitchBlock::trimStep()");
    EXPECT_THAT(trimStep, HasSubstr("scheduleTrimSaveLocked();"));
    EXPECT_THAT(trimStep, Not(HasSubstr("saveTrimCursor(")));
    EXPECT_THAT(driver(), HasSubstr("kTrimQuietLitNs = 15000000000ULL"));
    const std::string worker = body("void NativeSwitchBlock::worker(");
    EXPECT_THAT(worker, HasSubstr("switchSdAllowFlushReads(now, self->flushBeganNs)"));
    EXPECT_THAT(worker, HasSubstr("self->pickReadLocked(&sectors, &count)"));
    EXPECT_THAT(worker, HasSubstr("self->startFlushAsyncLocked()"));
    EXPECT_THAT(worker, HasSubstr("self->pollFlushAsyncLocked()"));
    EXPECT_THAT(worker, HasSubstr("self->pipe.canRetractForTier0(self->tier0QueuedGen)"));
    EXPECT_THAT(worker, HasSubstr("self->requeueRetractedLocked(returned)"));
    const std::string cacheTurn = body("bool NativeSwitchBlock::tryCacheFlushTurnLocked(");
    EXPECT_THAT(cacheTurn, HasSubstr("chainsSinceCacheFlush < kCacheFlushDeferChains"));
    EXPECT_THAT(cacheTurn, HasSubstr("startFlushAsyncLocked()"));
    const std::string cacheStep = body("bool NativeSwitchBlock::flushCacheStep(");
    EXPECT_THAT(cacheStep, Not(HasSubstr("flushCache()")));
    const std::string cacheRun = body("bool NativeSwitchBlock::finishCacheFlushRun(");
    EXPECT_THAT(cacheRun, Not(HasSubstr("flushCache()")));
    const std::string promote = body("void NativeSwitchBlock::promote(");
    EXPECT_LT(promote.find("IOLockLock(queueLock);"), promote.find("switchSdPromote("));
    EXPECT_LT(promote.find("switchSdPromote("), promote.find("IOLockUnlock(queueLock);"));
    const std::string set = body("IOReturn NativeSwitchBlockDevice::raise(");
    EXPECT_LT(set.find("return kIOReturnBadArgument;"), set.find("owner->promote("));
    EXPECT_THAT(body("IOReturn NativeSwitchBlockDevice::doSetPriority("),
                HasSubstr("return raise(extents, count, priority, false);"));
    EXPECT_THAT(body("extern \"C\" IOReturn switch_block_raise("),
                HasSubstr("gOwner->device->raise(extents, count, priority, true)"));
}

// The boot replay's reads are known by the kernel's replay thread and queue one class below tier-0 demand reads.
TEST(SdQueueSource, ReplayReadsAreKnownByTheKernelsReplayThread)
{
    const std::string io = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_THAT(io, HasSubstr("switch_vm_prefetch_is_replay_thread(current_thread())"));
    EXPECT_LT(Index(io, "direction == kIODirectionIn && &switch_vm_prefetch_is_replay_thread"),
              Index(io, "switchSdClassOf("));
    EXPECT_THAT(io, HasSubstr("switchSdClassOf(static_cast<uint8_t>(priority >> 6), replay)"));
    EXPECT_LT(Index(io, "switchSdClassOf("), Index(io, "owner->submit(spec)"));
    EXPECT_TRUE(Search(
        io,
        R"(shared,\s*replay,\s*fua,\s*false,\s*false,\s*0,\s*static_cast<uint16_t>\(replay \? 1u : 0u\),\s*\*completion,)"));
    const std::string pick = body("Request *NativeSwitchBlock::pickLocked(");
    EXPECT_LT(Index(pick, "switchSdAgeReplay(head, pickNs, queuedReads, queuedReplay);"), Index(pick, "switchSdPick("));
    EXPECT_THAT(driver(), Not(HasSubstr("gPrefetchThread")));

    EXPECT_THAT(body("void NativeSwitchBlock::enqueueLocked("),
                HasSubstr("if (switchSdAgeable(request))\n        ++queuedReplay;"));
    EXPECT_THAT(body("void NativeSwitchBlock::takenLocked("),
                HasSubstr("if (switchSdAgeable(r))\n            --queuedReplay;"));
    EXPECT_THAT(body("Request *NativeSwitchBlock::drainQueueLocked("), HasSubstr("queuedReplay = 0;"));
}

// r14-sdcq: a read chain's gaps go to the sink and nowhere else; a write chain never has one.
TEST(SdQueueSource, GapChains)
{
    const std::string &source = driver();
    const std::string prep = body("void NativeSwitchBlock::prepareAndPublishSlot(");
    EXPECT_THAT(prep, HasSubstr("if (first->write && payload != sectors)"));
    EXPECT_LT(Index(prep, "outside its partition"), Index(prep, "if (first->write && payload != sectors)"));
    const std::string table = body("SwitchAdmaRefusal NativeSwitchBlock::buildTable(");
    EXPECT_EQ(Count(table, "staging.addSink(sinkPA, gap(r))"), 1u);
    EXPECT_EQ(Count(table, "table.addSealed(sinkPA, gap(r))"), 1u);
    EXPECT_THAT(table, HasSubstr("const uint64_t maxGapBytes = static_cast<uint64_t>(gapSectorsLimit()) * kSector;"));
    EXPECT_EQ(Count(table, "write || gap(r) > maxGapBytes || !sinkPA"), 2u);
    // Sink covers the full 64 KiB DDR200 gap; setup allocates kSinkBytes and syncLines skips it.
    EXPECT_THAT(source,
                HasSubstr("constexpr uint64_t kSinkBytes = static_cast<uint64_t>(kGapSectorsDdr200) * kSector;"));
    EXPECT_THAT(body("bool NativeSwitchBlock::setup()"),
                HasSubstr("switch_dma_alloc(&sinkMemory, static_cast<size_t>(kSinkBytes),"));
    EXPECT_THAT(body("void NativeSwitchBlock::prepareDirect("), HasSubstr("sinkPA ? kSinkBytes : 0"));
    EXPECT_THAT(body("void NativeSwitchBlock::finishDirect("), HasSubstr("sinkPA ? kSinkBytes : 0"));
    // Toward the requests gaps are skipped; from them (writes) every byte must be covered.
    EXPECT_THAT(body("bool NativeSwitchBlock::stageChain("), HasSubstr("toClient);"));
    // The cache maintenance leaves the sink alone.
    EXPECT_THAT(source, HasSubstr("if (pa - skip < skipBytes)\n            continue;"));
}

TEST(SdQueueSource, PowerCycleChecksBootCardWhenSharedVolumeIsAbsentOrOffline)
{
    const auto startup = body("bool NativeSwitchBlock::setup()");
    EXPECT_LT(Index(startup, "switch_sd_boot_card_cid(cid)"), Index(startup, "findFiles("));
    EXPECT_LT(Index(startup, "memcpy(cid, filesSlice.cid, sizeof(cid))"),
              Index(startup, "__atomic_store_n(&filesOnline, true"));
    const auto init = body("bool NativeSwitchBlock::reinitialize(");
    EXPECT_THAT(init, HasSubstr("readR2(cid);"));
    EXPECT_THAT(init, HasSubstr("else if (haveCid) {"));
    EXPECT_LT(Index(init, "readR2(currentCid)"), Index(init, "memcmp(currentCid, cid, 15)"));
    EXPECT_LT(Index(init, "memcmp(currentCid, cid, 15)"), Index(init, "fail(\"boot card changed\", 0)"));
    EXPECT_THAT(init, Not(HasSubstr("filesPresent()")));
    const auto recovery = body("void NativeSwitchBlock::resume()");
    EXPECT_LT(Index(recovery, "reinitialize("), Index(recovery, "dmaResume();"));
}

TEST(SdQueueSource, SharedPartitionOwnership)
{
    const auto publish = body("extern \"C\" int switch_block_publish(");
    EXPECT_LT(Index(publish, "owner->device = device;"), Index(publish, "device->registerService();"));
    EXPECT_LT(Index(publish, "device->registerService();"), Index(publish, "owner->publishFiles();"));
    EXPECT_THAT(body("void NativeSwitchBlock::publishFiles()"),
                HasSubstr("IOService::serviceMatching(\"IOMediaBSDClient\")"));
    EXPECT_THAT(body("bool ownsDevice("), HasSubstr("gOwner->device"));
    EXPECT_THAT(body("int findVolume("), HasSubstr("entry == gOwner->device"));
    const auto config = body("bool NativeSwitchBlockDevice::configure(");
    EXPECT_THAT(config, HasSubstr("putString(protocol, kIOPropertyPhysicalInterconnectTypeKey, \"SD\")"));
    EXPECT_THAT(config,
                HasSubstr("putString(protocol, kIOPropertyPhysicalInterconnectLocationKey, kIOPropertyInternalKey)"));
    EXPECT_THAT(config, Not(HasSubstr("kIOPropertyExternalKey")));
    EXPECT_THAT(config, HasSubstr("!shared && provider->canUnmap()"));
    EXPECT_THAT(body("IOReturn NativeSwitchBlockDevice::doUnmap("), HasSubstr("shared ? kIOReturnUnsupported"));
    EXPECT_THAT(body("int NativeSwitchBlock::erase("), HasSubstr("!rootWindow.contains(first, last - first + 1)"));
    const auto sleep = body("void NativeSwitchBlock::suspend()");
    EXPECT_LT(Index(sleep, "syncLocked(&rootWindow, false)"), Index(sleep, "powerOffCard();"));
    EXPECT_LT(Index(sleep, "syncLocked(&filesWindow, false)"), Index(sleep, "powerOffCard();"));
    const auto halt = body("void NativeSwitchBlock::shutdown()");
    EXPECT_LT(Index(halt, "syncLocked(&rootWindow, false)"), Index(halt, "powerOffNotify();"));
    EXPECT_LT(Index(halt, "syncLocked(&filesWindow, false)"), Index(halt, "powerOffNotify();"));
    EXPECT_LT(Index(body("void NativeSwitchBlock::resume()"), "verifyFilesCard();"),
              Index(body("void NativeSwitchBlock::resume()"), "suspended = false;"));
}

TEST(SdQueueSource, TrimSetupThroughputSnapshotAndSuspendSync)
{
    const std::string setup = body("bool NativeSwitchBlock::setup()");
    EXPECT_LT(Index(setup, "prepareTrim();"), Index(setup, "kernel_thread_start("));

    const std::string log = body("void NativeSwitchBlock::logThroughput()");
    EXPECT_LT(Index(log, "IOLockLock(queueLock);"), Index(log, "trimPending = trim.pending;"));
    EXPECT_LT(Index(log, "trimPending = trim.pending;"), Index(log, "IOLockUnlock(queueLock);"));

    const std::string sync = body("IOReturn NativeSwitchBlock::syncLocked(");
    EXPECT_THAT(sync, HasSubstr("if (shutdownDone)"));
    EXPECT_THAT(sync, HasSubstr("result = kIOReturnNotReady;"));
    EXPECT_THAT(sync, HasSubstr("if (current_thread() == workerThread)"));
    EXPECT_THAT(sync, Not(HasSubstr("suspended")));

    const std::string shutdown = body("void NativeSwitchBlock::shutdown()");
    EXPECT_THAT(shutdown, HasSubstr("switch_can_sleep_context()"));
    EXPECT_LT(Index(shutdown, "__atomic_store_n(&inShutdown, true"), Index(shutdown, "syncLocked(&rootWindow, false)"));
    EXPECT_THAT(shutdown, Not(HasSubstr("saveTrimCursor(")));
    EXPECT_THAT(body("void NativeSwitchBlock::suspend()"), Not(HasSubstr("saveTrimCursor(")));
    EXPECT_THAT(body("void NativeSwitchBlock::pagingOff()"), HasSubstr("savePendingTrimCursor();"));
    EXPECT_THAT(body("void NativeSwitchBlock::trimSaveFired("), HasSubstr("self->trimStopped"));
    EXPECT_THAT(body("void NativeSwitchBlock::worker("), HasSubstr("requeueStashedLocked("));
    EXPECT_THAT(body("void NativeSwitchBlock::powerOnController()"), HasSubstr("& ~PINMUX_SCHMITT"));
    EXPECT_THAT(body("void NativeSwitchBlock::resume()"), HasSubstr("calibratePads()"));
    EXPECT_THAT(body("IOReturn NativeSwitchBlock::callPlatformFunction("), HasSubstr("switch_platform_halt_type(p2)"));
}

TEST(SdQueueSource, InteractiveIsolationDemotesNonFocalDirectBlockIo)
{
    const std::string io = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_THAT(io, HasSubstr("switch_sd_should_demote_io(current_thread())"));
    EXPECT_THAT(io, HasSubstr("switchSdInteractiveDemote("));
    EXPECT_LT(Index(io, "switchSdInteractiveDemote("), Index(io, "owner->submit(spec)"));
}

// The pick's shares are settled in card time (SwitchSdPick.h), so every chain that reached the card reports its time:
// stamped by the interrupt in every build, by the worker when it had to finish the command itself.
TEST(SdQueueSource, EveryChainReportsItsCardTimeToThePick)
{
    const std::string done = body("void NativeSwitchBlock::completeSlot(");
    EXPECT_THAT(done, HasSubstr("slot.irqAt > slot.issuedAt && !slot.irqDone ? slot.irqAt : switch_now_ns()"));
    EXPECT_THAT(done, HasSubstr("switchSdNoteServed(&pickState, b.write, b.owes, wireNs)"));
    EXPECT_LT(Index(done, "switchSdNoteServed("), Index(done, "finishDirect("));
    // The bounce path too: its chains hold the card as long, and with ADMA2 off there are no others.
    EXPECT_TRUE(
        Search(done, R"(const uint64_t began = switch_now_ns\(\);\s*if \(!bounceChain\(b\.first, b\.sectors\)\))"));
    EXPECT_TRUE(Search(done, R"(if \(!timed\) \{\s*const uint64_t heldNs = switch_now_ns\(\) - began;\s*)"
                             R"(switchSdNoteServed\(&pickState, b\.write, b\.owes, heldNs\);)"));
    const std::string irq = body("void NativeSwitchBlock::interruptHandler(");
    EXPECT_TRUE(Search(irq, R"(#else\s*sample\.nowNs = switch_now_ns\(\);\s*#endif)"));
    const std::string prep = body("void NativeSwitchBlock::prepareAndPublishSlot(");
    EXPECT_THAT(prep, HasSubstr("slot.issuedAt = 0;"));
    EXPECT_THAT(body("Request *NativeSwitchBlock::pickLocked("), HasSubstr("*owes = picked.owes;"));
}

TEST(SdQueueSource, TheFilesPartitionQueuesBelowTierZero)
{
    const std::string io = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_THAT(io, HasSubstr("switchSdFilesClass("));
    EXPECT_LT(Index(io, "switchSdFilesClass("), Index(io, "owner->submit(spec)"));
}

// SwitchSdReadAhead.h's rules are tested as behaviour (sd_read_ahead_test.cpp). The driver is not built for the host,
// so what is pinned here is only where it tells the buffer what happened: each event once, under the queue's lock.
TEST(SdQueueSource, TheDriverTellsTheReadAheadEveryEventThatEndsIt)
{
    const std::string io = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_TRUE(Search(io, R"(if \(shared && direction == kIODirectionIn &&\s*owner->readFilesAhead\()"));
    EXPECT_LT(Index(io, "owner->readFilesAhead("), Index(io, "buffer->retain();"));

    // A request enters the queue in one place, and a write to the files partition ends the buffer there.
    EXPECT_EQ(Count(driver(), "tail->next = request;"), 1u);
    EXPECT_EQ(Count(driver(), ".submitted;"), 1u);
    const std::string enqueue = body("void NativeSwitchBlock::enqueueLocked(");
    EXPECT_THAT(enqueue, HasSubstr("tail->next = request;"));
    EXPECT_TRUE(Search(
        enqueue,
        R"(\+\+writes\(windowOf\(request->shared\)\)\.submitted;\s*if \(request->shared\) \{\s*ahead\.end\(\);)"));

    const std::string suspend = body("void NativeSwitchBlock::suspend(");
    EXPECT_TRUE(Search(suspend, R"(suspended = true;\s*ahead\.sleep\(\);)"));
    EXPECT_LT(Index(suspend, "IOLockLock(queueLock);"), Index(suspend, "ahead.sleep();"));
    EXPECT_LT(Index(suspend, "ahead.sleep();"), Index(suspend, "IOLockUnlock(queueLock);"));
    EXPECT_TRUE(Search(body("void NativeSwitchBlock::resume("), R"(suspended = false;\s*ahead\.wake\(\);)"));
    EXPECT_THAT(body("Request *NativeSwitchBlock::drainQueueLocked("), HasSubstr("ahead.end();"));
    EXPECT_TRUE(Search(body("void NativeSwitchBlock::verifyFilesCard("),
                       R"(__atomic_store_n\(&filesOnline, false, __ATOMIC_RELEASE\);\s*ahead\.end\(\);)"));
    EXPECT_TRUE(Search(body("void NativeSwitchBlock::releaseResources("),
                       R"(if \(ahead\.released\(\)\) \{\s*switch_dma_free\(&aheadMemory\);\s*\} else \{\s*IOLog\()"));
    EXPECT_EQ(Count(driver(), "switch_dma_free(&aheadMemory)"), 2u);
    EXPECT_EQ(Count(driver(), "ahead.state"), 0u);
    EXPECT_EQ(Count(driver(), "ahead.awake"), 0u);
}
