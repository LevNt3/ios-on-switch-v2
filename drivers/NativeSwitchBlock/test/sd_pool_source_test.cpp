// Guards on NativeSwitchBlock.cpp's use of SwitchSdPool.h (sd_pool_test.cpp tests the pool and lock protocol; the
// driver is not built for the host): single-lock pop+enqueue, zero IOMalloc under queueLock, unlocked completion
// teardown, and clean slab release on stop/free/setup failure.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"
#include "source_checks.h"

using switch_ios::test::Body;
using switch_ios::test::Index;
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

TEST(SdPoolSource, SlabPoolAndLockDiscipline)
{
    const std::string &source = driver();
    EXPECT_THAT(source, HasSubstr("#include \"SwitchSdPool.h\""));
    EXPECT_THAT(source, HasSubstr("constexpr uint32_t kRequestPool = 1024;"));
    EXPECT_THAT(source, HasSubstr("constexpr size_t kCompleteChunk = 16;"));
    EXPECT_THAT(source, HasSubstr("static_assert(sizeof(Request) <= 64,"));

    // doAsyncReadWrite never calls IOMalloc; it retains buffer, delegates to submit(), and releases on error.
    const std::string rw = body("IOReturn NativeSwitchBlockDevice::doAsyncReadWrite(");
    EXPECT_THAT(rw, Not(HasSubstr("IOMalloc")));
    EXPECT_THAT(rw, Not(HasSubstr("IOFree")));
    EXPECT_LT(Index(rw, "buffer->retain();"), Index(rw, "owner->submit(spec)"));
    EXPECT_THAT(rw, HasSubstr("buffer->release();"));

    // submit() delegates to switchSdPoolSubmit() so pool pop + enqueue share one queueLock hold and heap overflow
    // allocates outside queueLock with shutdownDone re-checked on re-acquire.
    const std::string submit = body("IOReturn NativeSwitchBlock::submit(");
    EXPECT_THAT(submit, HasSubstr("switchSdPoolSubmit(requestPool, spec,"));
    EXPECT_THAT(submit, HasSubstr("switch_refusal_k(kPoolRefusal,"));
    EXPECT_THAT(submit, HasSubstr("IOMalloc(sizeof(Request))"));
    EXPECT_THAT(submit, HasSubstr("IOFree(request, sizeof(*request))"));

    // completeBatch() clears b.first and delegates to completeRequestList() -> switchSdPoolComplete() so pooled nodes
    // return under queueLock while IOFree, buffer->release(), and completion.action run outside queueLock.
    const std::string complete = body("void NativeSwitchBlock::completeBatch(");
    EXPECT_LT(Index(complete, "b.first = nullptr;"), Index(complete, "completeRequestList(first, b.result);"));
    const std::string completeList = body("void NativeSwitchBlock::completeRequestList(");
    EXPECT_THAT(completeList, HasSubstr("switchSdPoolComplete<kCompleteChunk,"));
    EXPECT_THAT(completeList, HasSubstr("IOFree(r, sizeof(*r));"));
    EXPECT_THAT(completeList, HasSubstr("d.buffer->release();"));
    EXPECT_THAT(completeList, HasSubstr("d.completion.action("));
}

TEST(SdPoolSource, LifecycleAndTeardown)
{
    const std::string setup = body("bool NativeSwitchBlock::setup()");
    EXPECT_LT(Index(setup, "IOMallocZero(kRequestPool * sizeof(Request))"),
              Index(setup, "requestPool.init(requestSlab, kRequestPool)"));
    EXPECT_LT(Index(setup, "requestPool.init(requestSlab, kRequestPool)"), Index(setup, "kernel_thread_start("));
    EXPECT_LT(Index(setup, "kernel_thread_start("), Index(setup, "releaseRequestPool();"));

    const std::string release = body("void NativeSwitchBlock::releaseRequestPool()");
    EXPECT_LT(Index(release, "requestPool.detachIfIdle()"), Index(release, "IOLockUnlock(queueLock);"));
    EXPECT_LT(Index(release, "IOLockUnlock(queueLock);"),
              Index(release, "IOFree(slab, kRequestPool * sizeof(Request))"));

    const std::string stop = body("void NativeSwitchBlock::stop(");
    EXPECT_THAT(stop, HasSubstr("suspended = true;"));
    EXPECT_THAT(stop, HasSubstr("shutdownDone = true;"));
    EXPECT_THAT(stop, HasSubstr("drainQueueLocked()"));
    EXPECT_LT(Index(stop, "completeBatch(b);"), Index(stop, "releaseRequestPool();"));
    EXPECT_LT(Index(stop, "releaseRequestPool();"), Index(stop, "IOService::stop(provider);"));

    const std::string freeFn = body("void NativeSwitchBlock::free()");
    EXPECT_LT(Index(freeFn, "releaseRequestPool();"), Index(freeFn, "IOService::free();"));
}

TEST(SdPoolSource, WorkerExitDrainAndResourceCleanup)
{
    const std::string worker = body("void NativeSwitchBlock::worker(");
    EXPECT_THAT(worker, HasSubstr("if (self->stopping)"));
    EXPECT_LT(Index(worker, "self->workerExited = true;"), Index(worker, "thread_terminate(current_thread());"));

    const std::string stop = body("void NativeSwitchBlock::stop(");
    EXPECT_THAT(stop, HasSubstr("stopping = true;"));
    EXPECT_THAT(stop, HasSubstr("while (workerStarted && !workerExited)"));
    EXPECT_THAT(stop, HasSubstr("notifier->remove();"));
    EXPECT_THAT(stop, HasSubstr("thread_call_cancel_wait(trimCall)"));
    EXPECT_THAT(stop, HasSubstr("thread_call_cancel_wait(trimSaveCall)"));
    EXPECT_THAT(stop, Not(HasSubstr("thread_call_cancel(")));

    for (const char *fn : {"void NativeSwitchBlock::suspend()", "void NativeSwitchBlock::shutdown()"}) {
        const std::string text = body(fn);
        EXPECT_THAT(text, HasSubstr("thread_call_cancel_wait(trimCall)")) << fn;
        EXPECT_THAT(text, HasSubstr("thread_call_cancel_wait(trimSaveCall)")) << fn;
        EXPECT_THAT(text, Not(HasSubstr("thread_call_cancel("))) << fn;
    }

    const std::string drain = body("Request *NativeSwitchBlock::drainQueueLocked()");
    EXPECT_THAT(drain, HasSubstr("fuaPending"));
    EXPECT_THAT(drain, HasSubstr("flushFuaWaiters"));
    EXPECT_THAT(drain, HasSubstr("flushWaiters"));
    EXPECT_THAT(drain, Not(HasSubstr("IOLockUnlock")));
    EXPECT_THAT(drain, Not(HasSubstr("finishFlushWaitersLocked")));

    const std::string release = body("void NativeSwitchBlock::releaseResources()");
    for (const char *needle : {"switch_dma_free(&bounceMemory);", "switch_dma_free(&cmdMemory);",
                               "switch_dma_free(&sinkMemory);", "freeAdma();", "IOFree(trimBits, trimBytes);",
                               "thread_call_free(trimCall);", "thread_call_free(trimSaveCall);",
                               "thread_call_free(filesRemoval);", "IOSimpleLockFree(hwLock);", "IOLockFree(queueLock);",
                               "IOLockFree(completeLock);", "stopCompletions();", "irqNub->unregisterInterrupt(0);"}) {
        EXPECT_THAT(release, HasSubstr(needle));
    }
    EXPECT_LT(Index(release, "stopCompletions();"), Index(release, "releaseRequestPool();"));
    EXPECT_LT(Index(stop, "stopCompletions();"), Index(stop, "releaseRequestPool();"));
    EXPECT_THAT(body("void NativeSwitchBlock::suspend()"), HasSubstr("drainCompletions();"));
    EXPECT_THAT(body("void NativeSwitchBlock::shutdown()"), HasSubstr("drainCompletions();"));
    const std::string slotDone = body("void NativeSwitchBlock::completeSlot(");
    EXPECT_LT(Index(slotDone, "slot.inUse = false;"), Index(slotDone, "dispatchCompletion("));
    EXPECT_THAT(body("void NativeSwitchBlock::free()"), HasSubstr("releaseResources();"));
    EXPECT_THAT(body("bool NativeSwitchBlock::setup()"), HasSubstr("self->releaseResources();"));
    EXPECT_THAT(body("const char *NativeSwitchBlock::setupAdma()"), HasSubstr("freeAdma();"));
}
