// SPDX-License-Identifier: BSD-2-Clause-Patent
// Guards on SwitchCryptex.cpp (cryptex_map_test.cpp tests the extent map it uses; the driver is not built for the
// host). The cryptex images are read straight from the SD card into requesting pages (direct read map) with a steady
// cache for small reads; boot prefetch lives in kernel/switch/vm/prefetch.c.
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
const std::string &cryptex()
{
    static const std::string source = SourceText("../SwitchCryptex.cpp");
    return source;
}

std::string body(const char *signature)
{
    return Body(cryptex(), signature);
}
}  // namespace

TEST(CryptexSource, ReadsGoToTheCardWithoutACopy)
{
    EXPECT_THAT(cryptex(), Not(HasSubstr("IOSubMemoryDescriptor")));
    const std::string read = body("IOReturn SwitchCryptexDevice::doAsyncReadWrite(");
    EXPECT_THAT(
        read, HasSubstr("if (cacheHitInline(buffer, block, count, completion, &p))\n        return kIOReturnSuccess;"));
    EXPECT_LT(read.find("cacheHitInline("), read.find("takePending()"));
    EXPECT_THAT(read,
                HasSubstr("if (cacheRead(p, buffer, block, count, cachePriority))\n        return kIOReturnSuccess;"));
    EXPECT_THAT(read, HasSubstr("switchNextPiece(extents, extentCount, &at, start + done, length - done, maxPiece)"));
    EXPECT_THAT(read,
                HasSubstr("switch_block_read_range(buffer, done, piece.disk / kSdSector, piece.length / kSdSector,"));
    for (const char *copy : {"readBytes", "memcpy", "bcopy", "copypv", "VNOP_READ", "vn_rdwr"})
        EXPECT_THAT(read, Not(HasSubstr(copy)));
    EXPECT_EQ(Count(read, "writeBytes("), 1u);
    EXPECT_THAT(read, HasSubstr("buffer->writeBytes(done + k, gZeros, kImageBlock)"));
    EXPECT_THAT(read, HasSubstr("return kIOReturnNotWritable;"));
    const std::string hit = body("bool SwitchCryptexDevice::cacheHitInline(");
    EXPECT_THAT(hit, HasSubstr("gCache.cache.tryHit("));
    EXPECT_THAT(hit, Not(HasSubstr("takePending")));
    EXPECT_THAT(hit, Not(HasSubstr("thread_call_enter")));
    EXPECT_THAT(hit, Not(HasSubstr("switchClientCopy")));
    EXPECT_LT(hit.find("IOLockUnlock(gCache.lock);"), hit.find("copyOutRange("));
    EXPECT_LT(hit.find("copyOutRange("), hit.find("gCache.cache.release(&stackReq, copied);"));
    EXPECT_LT(hit.find("IOLockUnlock(gCache.lock);"), hit.find("completion->action("));
    const std::string eligible = body("bool canCompleteInline(const Pending *p)");
    EXPECT_THAT(eligible, HasSubstr("if (!switch_vfs_verify_skipped())"));
    EXPECT_THAT(eligible, HasSubstr("p->length > kInlineCopyLimit || p->cache.windows > 1"));
    const std::string done = body("void pieceDone(void *, void *parameter, IOReturn status, UInt64 actualByteCount)");
    EXPECT_THAT(done, HasSubstr("if (canCompleteInline(p))"));
    EXPECT_THAT(done, HasSubstr("completePending(p);"));
    EXPECT_THAT(done, HasSubstr("thread_call_enter(p->call);"));
    EXPECT_THAT(done, Not(HasSubstr("client.action")));
    const std::string complete = body("void completePending(Pending *p)");
    EXPECT_THAT(complete, HasSubstr("client.action(client.target, client.parameter, status, bytes);"));
    const std::string finish = body("void finishRequest(thread_call_param_t parameter, thread_call_param_t)");
    EXPECT_THAT(finish, HasSubstr("completePending(static_cast<Pending *>(parameter));"));
}

TEST(CryptexSource, SmallReadsGoThroughTheCache)
{
    const std::string plan = body("bool SwitchCryptexDevice::cacheRead(");
    EXPECT_THAT(plan, HasSubstr("count * kImageBlock > kAroundBytes ? SwitchCache::kCoveredOnly : "
                                "SwitchCache::kReadAround"));
    EXPECT_LT(plan.find("p->cached = true;"), plan.find("gCache.cache.plan("));
    EXPECT_LT(plan.find("gCache.cache.plan("), plan.find("p->remaining = p->cache.waiting ? 2 : 1;"));
    EXPECT_LT(plan.find("p->remaining = p->cache.waiting ? 2 : 1;"), plan.find("IOLockUnlock(gCache.lock);"));
    EXPECT_THAT(plan, HasSubstr("buffer->retain();"));
    const std::string issue = body("uint32_t SwitchCryptexDevice::issueRead(");
    EXPECT_THAT(issue,
                HasSubstr("switch_block_read_range(memory, static_cast<uint64_t>(read.first) * kImageBlock + done,"));
    EXPECT_THAT(issue, HasSubstr("IOStorageCompletion pieceCompletion = {this, jobPieceDone, j};"));
    EXPECT_THAT(issue, HasSubstr("attrs.priority = priority;"));
    EXPECT_THAT(issue, HasSubstr("piece.length / kSdSector, &attrs,"));
    EXPECT_THAT(issue, Not(HasSubstr("attrs.priority = kIOStoragePriorityHigh")));  // issued at its requester's
    EXPECT_THAT(issue, HasSubstr("bzero(bytes + done, piece.length);"));
    for (const char *copy : {"copypv", "memcpy", "bcopy", "writeBytes", "readBytes"})
        EXPECT_THAT(issue, Not(HasSubstr(copy)));
    const std::string complete = body("void completePending(Pending *p)");
    EXPECT_LT(complete.find("copyOut(p)"), complete.find("gCache.cache.release(&p->cache, copied);"));
    EXPECT_LT(complete.find("gCache.cache.release(&p->cache, copied);"), complete.find("pushPendingLocked(p);"));
    EXPECT_LT(complete.find("pushPendingLocked(p);"), complete.find("IOLockUnlock(gCache.lock);"));
    EXPECT_LT(complete.find("IOLockUnlock(gCache.lock);"), complete.find("buffer->release();"));
    EXPECT_LT(complete.find("buffer->release();"), complete.find("client.action("));
    const std::string copy = body("bool copyOutRange(");
    EXPECT_THAT(copy, HasSubstr("switchClientCopy(buffer, bytes,"));
    EXPECT_THAT(copy, HasSubstr("copypv,"));
    const std::string job = body("void jobFinish(Job *j)");
    EXPECT_THAT(job, HasSubstr("gCache.cache.finished(j->window, j->first, j->count, j->status == kIOReturnSuccess)"));
    EXPECT_LT(job.find("pushJobLocked(j);"), job.find("IOLockUnlock(gCache.lock);"));
    EXPECT_LT(job.find("IOLockUnlock(gCache.lock);"), job.find("pieceDone(nullptr, ready->owner,"));
    EXPECT_THAT(job, Not(HasSubstr("client.action")));
    EXPECT_THAT(cryptex(), Not(HasSubstr("gPoolLock")));
}

// A window fill reads at High for a tier-0 requester and Default for any other, the boot replay included; a tier-0
// requester that joins it raises it through the SD device's doSetPriority, outside gCache.lock (the SD queueLock is
// never taken under it). XNU's own busy-page reprioritisation reaches the same code through switch_cryptex_reprioritize.
TEST(CryptexSource, JoinedFillsAreRaised)
{
    const std::string read = body("IOReturn SwitchCryptexDevice::doAsyncReadWrite(");
    EXPECT_THAT(read, HasSubstr("switch_vm_prefetch_is_replay_thread(current_thread())"));
    EXPECT_THAT(read, HasSubstr("switch_sd_should_demote_io(current_thread())"));
    EXPECT_THAT(
        read,
        HasSubstr(
            "!demote && attributes && switchSdClassOf(static_cast<uint8_t>(attributes->priority >> 6), replay) == 0"));
    EXPECT_LT(read.find("switchSdClassOf("), read.find("cacheRead(p, buffer, block, count, cachePriority)"));
    const std::string plan = body("bool SwitchCryptexDevice::cacheRead(");
    EXPECT_LT(plan.find("joined = p->cache.joined;"), plan.find("IOLockUnlock(gCache.lock);"));
    EXPECT_LT(plan.find("IOLockUnlock(gCache.lock);"), plan.find("raiseQueuedReads(tag,"));
    EXPECT_THAT(plan, HasSubstr("if (joined && priority == kIOStoragePriorityHigh) {"));
    EXPECT_LT(plan.find("raiseQueuedReads(tag,"), plan.find("pieceDone(this, p,"));
    EXPECT_THAT(plan, HasSubstr("for (uint32_t i = 0; i < p->cache.windows; ++i)"));  // review N7: whole windows
    const std::string raise = body("void SwitchCryptexDevice::raiseQueuedReads(");
    EXPECT_THAT(raise, HasSubstr("switch_block_raise(pieces, n, priority);"));
    EXPECT_THAT(raise, Not(HasSubstr("gCache.lock")));
    const std::string set = body("IOReturn SwitchCryptexDevice::doSetPriority(");
    EXPECT_LT(set.find("return kIOReturnBadArgument;"), set.find("raiseQueuedReads("));
    EXPECT_THAT(set, HasSubstr("(priority >> 6) == 0"));
    EXPECT_THAT(plan, HasSubstr("&n, priority == kIOStoragePriorityHigh);"));

    const std::string reprio = body("extern \"C\" int switch_cryptex_reprioritize(");
    EXPECT_LT(Index(reprio, "target->retain();"), Index(reprio, "IOLockUnlock(gCache.lock);"));
    EXPECT_LT(Index(reprio, "IOLockUnlock(gCache.lock);"),
              Index(reprio, "target->doSetPriority(&extent, 1, priority);"));
    EXPECT_LT(Index(reprio, "target->doSetPriority(&extent, 1, priority);"), reprio.rfind("target->release();"));
    EXPECT_THAT(body("extern \"C\" bool switch_cryptex_is_direct_dev("),
                HasSubstr("directBindings[i].volumeDev == dev"));
}

// Review S3: a raise that comes between a fill's plan and its queuing finds nothing in the SD queue. The raiser marks
// the window (a tier-0 joiner in plan, XNU's doSetPriority here) before it promotes; the issuer reads the mark after
// its pieces are queued and before its issuing reference goes, and raises its own blocks.
TEST(CryptexSource, AFillPlannedButNotYetQueuedIsRaisedByItsIssuer)
{
    const std::string set = body("IOReturn SwitchCryptexDevice::doSetPriority(");
    EXPECT_LT(set.find("gCache.cache.markUrgent("), set.find("raiseQueuedReads("));
    EXPECT_LT(set.find("IOLockLock(gCache.lock);"), set.find("gCache.cache.markUrgent("));
    EXPECT_LT(set.find("gCache.cache.markUrgent("), set.find("IOLockUnlock(gCache.lock);"));
    const std::string issue = body("uint32_t SwitchCryptexDevice::issueRead(");
    const size_t queued = issue.rfind("switch_block_read_range(");
    const size_t checked = issue.find("__atomic_load_n(&read.window->urgent, __ATOMIC_ACQUIRE)");
    const size_t released = issue.rfind("jobPieceDone(this, j, kIOReturnSuccess, 0);");
    ASSERT_NE(queued, std::string::npos);
    ASSERT_NE(checked, std::string::npos);
    EXPECT_LT(queued, checked);
    EXPECT_LT(checked, released);
    EXPECT_THAT(issue,
                HasSubstr("raiseQueuedReads(read.window->tag + read.first, read.count, kIOStoragePriorityHigh);"));
    EXPECT_EQ(Count(cryptex(), "issueRead(p->reads[i], p->jobs[i], priority)"), 1u) << "cacheRead is its only caller";
    EXPECT_EQ(Count(cryptex(), "issueRead("), 3u) << "the declaration, the definition and cacheRead";
}

TEST(CryptexSource, MapIsCheckedAndFallsBackToDiskImages)
{
    const std::string resolve = body("Extent *resolveExtents(");
    EXPECT_THAT(resolve, HasSubstr("vnode_specrdev(devvp) != preboot"));
    EXPECT_THAT(resolve, HasSubstr("VNOP_BLOCKMAP(image,"));
    EXPECT_THAT(resolve, HasSubstr("DKIOCGETPHYSICALEXTENT"));
    EXPECT_THAT(resolve, HasSubstr("request.dev != whole"));
    EXPECT_THAT(resolve, HasSubstr("switchExtentsCover(map, n, bytes)"));
    const std::string attach = body("IOService *attachDirect(unsigned index, dev_t preboot, const char **why)");
    EXPECT_THAT(attach, HasSubstr("UF_COMPRESSED"));
    EXPECT_LT(attach.find("setupCache()"), attach.find("device->registerService();"));
    const std::string setup = body("bool setupCache()");
    EXPECT_THAT(setup, HasSubstr("kSteadyWindows"));
    EXPECT_THAT(setup, Not(HasSubstr("kBootWindows")));
    const std::string entry = body("extern \"C\" int switch_cryptex_attach(");
    EXPECT_THAT(entry, HasSubstr("direct read map refused"));
    EXPECT_THAT(entry, HasSubstr("attachDiskImages(index)"));
    const std::string mount = SourceText("../../../diagnostics/switch/SwitchRawMount.h");
    EXPECT_THAT(mount, HasSubstr("switch_cryptex_fallback(i, &image_volume, path, sizeof(path))"));
    EXPECT_THAT(mount, HasSubstr("switch_cryptex_mounted(i, cryptex_mount);"));
}

TEST(CryptexSource, PrefetchLivesOutsideTheCryptexDriver)
{
    for (const char *removed : {"advisory_read", "switch_block_prefetch_thread", "readAhead", "readBlock",
                                "vnode_pagein", "switch_cryptex_mounted", "switch_boot_io_complete", "kBootWindows"}) {
        EXPECT_THAT(cryptex(), Not(HasSubstr(removed)));
    }
}

TEST(CryptexSource, ACompletionRunsInTheKernelBand)
{
    EXPECT_THAT(cryptex(), Not(HasSubstr("THREAD_CALL_PRIORITY_KERNEL_HIGH")));
    EXPECT_THAT(body("Pending *takePending()"),
                HasSubstr("thread_call_allocate_with_options(finishRequest, p, THREAD_CALL_PRIORITY_KERNEL, "
                          "THREAD_CALL_OPTIONS_ONCE);"));
}

TEST(CryptexSource, VolumeWaitsUseMatchingNotifications)
{
    const std::string wait = body("int waitVolume(");
    EXPECT_THAT(wait, HasSubstr("IOService::addMatchingNotification(gIOFirstPublishNotification,"));
    EXPECT_THAT(wait, HasSubstr("IOLockSleepDeadline("));
    EXPECT_THAT(wait, HasSubstr("bindDirectVolume(index, *device, containerBase);"));
    EXPECT_THAT(wait, Not(HasSubstr("IOSleep(")));

    const std::string fallback = body("extern \"C\" int switch_cryptex_fallback(");
    EXPECT_THAT(fallback, HasSubstr("directBindings[index] = {nullptr, NODEV, 0};"));
    EXPECT_THAT(fallback, HasSubstr("IOService::addMatchingNotification(gIOTerminatedNotification,"));
    EXPECT_THAT(fallback, HasSubstr("IOLockSleepDeadline("));
    EXPECT_THAT(fallback, HasSubstr("direct->release();"));
    EXPECT_THAT(fallback, Not(HasSubstr("IOSleep(")));
}

TEST(CryptexSource, LifecycleAndExactExtentAllocation)
{
    const std::string resolve = body("Extent *resolveExtents(");
    EXPECT_THAT(resolve, HasSubstr("IOMallocData(n * sizeof(Extent))"));
    EXPECT_THAT(resolve, HasSubstr("IOFreeData(map, kMaxExtents * sizeof(Extent));"));

    const std::string stop = body("void SwitchCryptexDevice::stop(");
    EXPECT_LT(Index(stop, "directBindings[index] = {nullptr, NODEV, 0};"),
              Index(stop, "__atomic_fetch_or(&activeOps, kStopBit"));
    EXPECT_LT(Index(stop, "__atomic_fetch_or(&activeOps, kStopBit"), Index(stop, "gCache.cache.evictImage("));
    EXPECT_LT(Index(stop, "gCache.cache.evictImage("), Index(stop, "closeImage();"));
    EXPECT_LT(Index(stop, "closeImage();"), Index(stop, "IOService::stop(provider);"));

    const std::string close = body("void SwitchCryptexDevice::closeImage()");
    EXPECT_LT(Index(close, "vnode_getwithref(vp)"), Index(close, "vnode_close(vp, FREAD"));

    const std::string freeFn = body("void SwitchCryptexDevice::free()");
    EXPECT_THAT(freeFn, HasSubstr("IOFreeData(extents, extentCount * sizeof(Extent));"));
    EXPECT_THAT(freeFn, HasSubstr("OSSafeReleaseNULL(sd);"));
    EXPECT_THAT(freeFn, HasSubstr("IOService::free();"));

    const std::string setup = body("bool setupCache()");
    EXPECT_GE(Count(setup, "IOFree(gCache.windows, kSteadyWindows * sizeof(SwitchWindow));"), 2u);
    EXPECT_GE(Count(setup, "IOFree(gCache.buckets, kBuckets * sizeof(SwitchWindow *));"), 2u);
}

TEST(CryptexSource, InlineHitUsesCompactPinAndReleaseStatsAreGated)
{
    const std::string hit = body("bool SwitchCryptexDevice::cacheHitInline(");
    EXPECT_THAT(hit, HasSubstr("SwitchCachePin stackReq;"));
    EXPECT_THAT(hit, Not(HasSubstr("SwitchCacheRequest")));
    const size_t pinDecl = Index(hit, "SwitchCachePin stackReq;");
    const size_t pinRelease = Index(hit, "gCache.cache.release(&stackReq, copied);");
    const size_t complete = Index(hit, "completion->action(");
    EXPECT_LT(pinDecl, pinRelease);
    EXPECT_LT(pinRelease, complete);
    EXPECT_NE(hit.substr(pinRelease, complete - pinRelease).find('}'), std::string::npos);

    const std::string cacheHeader = SourceText("../SwitchCryptexCache.h");
    EXPECT_THAT(cacheHeader, Not(HasSubstr("wins[kSwitchSpanWindows]")));
    EXPECT_THAT(cacheHeader, Not(HasSubstr("needs[kSwitchSpanWindows]")));
    EXPECT_THAT(cacheHeader, HasSubstr("#define SWITCH_CRYPTEX_CACHE_STATS 1"));
    EXPECT_THAT(cacheHeader, HasSubstr("#if SWITCH_CRYPTEX_CACHE_STATS"));
}
