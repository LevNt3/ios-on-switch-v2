// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "switch_gpu_compiler_fixture.h"

namespace
{
using namespace switch_compiler_fixture;

host_thread gClientThread = {"client"}, gClientThread2 = {"client2"}, gTakerThread = {"taker"},
	    gTakerThread2 = {"taker2"}, gWorker1 = {"worker1"}, gWorker2 = {"worker2"};

class CompilerTurnstile : public CompilerBrokerTest
{
protected:
	void SetUp() override
	{
		CompilerBrokerTest::SetUp();
		request_ = std::string(128, 's');
	}

	void registerWorker(uint32_t slot, thread_t thread, const void *compiler = kCompiler)
	{
		gCurrentThread = thread;
		ASSERT_EQ(serve(compiler, &gCompilerTask, 0, slot), kIOReturnSuccess);
	}

	void serveOn(thread_t thread, uint64_t id, uint32_t slot, const void *compiler = kCompiler)
	{
		gCurrentThread = thread;
		ASSERT_EQ(serve(compiler, &gCompilerTask, id, slot), kIOReturnSuccess);
	}

	std::thread startSyncCompile(TegraGM20BAbiCompileReply &reply, IOReturn &rc)
	{
		return std::thread([&] {
			gCurrentThread = &gClientThread;
			const auto in = makeCompile(0);
			rc = syncCall(kClientA, &gClientTask, TegraGM20BMethodCompile, &in,
				      sizeof in, &reply, sizeof reply);
		});
	}

	std::thread startCompileWait(const void *owner, thread_t thread, uint64_t cookie,
				     IOReturn &rc)
	{
		return std::thread([&, owner, thread, cookie] {
			gCurrentThread = thread;
			rc = compileWait(owner, cookie);
		});
	}

	TegraGM20BAbiCompilerTakeReply takeOne(thread_t taker, const void *compiler = kCompiler)
	{
		gCurrentThread = taker;
		std::string buf(request_.size(), 0);
		const TegraGM20BAbiCompilerTake in = {uint64_t(uintptr_t(buf.data())), buf.size()};
		TegraGM20BAbiCompilerTakeReply reply = {};
		EXPECT_EQ(syncCall(compiler, &gCompilerTask, TegraGM20BMethodCompilerTake, &in,
				   sizeof in, &reply, sizeof reply),
			  kIOReturnSuccess);
		return reply;
	}

	void completeOne(uint64_t id, const void *compiler = kCompiler)
	{
		const TegraGM20BAbiCompilerComplete done = {
			id, TegraGM20BCompileMade, TegraGM20BCompileCompiled, {10, 20, 30, 47, 0}};
		ASSERT_EQ(syncCall(compiler, &gCompilerTask, TegraGM20BMethodCompilerComplete,
				   &done, sizeof done, nullptr, 0),
			  kIOReturnSuccess);
	}

	void waitUntilSleeping(uint32_t count)
	{
		std::unique_lock<std::mutex> l(gTurnstiles.lock);
		ASSERT_TRUE(gTurnstiles.cv.wait_for(l, std::chrono::seconds(2), [&] {
			uint32_t total = 0;
			for (const auto &[ut, slot] : gTurnstiles.slots)
				total += slot.waiters;
			return total >= count;
		}));
	}

	thread_t activeInheritor()
	{
		std::lock_guard<std::mutex> l(gTurnstiles.lock);
		for (const auto &[ut, slot] : gTurnstiles.slots)
			if (slot.active)
				return slot.inheritor;
		return THREAD_NULL;
	}
};

TEST_F(CompilerTurnstile, SyncCompileTransitionsFromNullToTakerToWorkerAndClears)
{
	registerCompiler();
	registerWorker(1, &gWorker1);

	TegraGM20BAbiCompileReply reply = {};
	IOReturn rc = kIOReturnError;
	std::thread client = startSyncCompile(reply, rc);

	waitUntilSleeping(1);
	EXPECT_EQ(activeInheritor(), THREAD_NULL);

	const auto taken = takeOne(&gTakerThread);
	ASSERT_NE(taken.id, 0u);
	EXPECT_EQ(activeInheritor(), &gTakerThread);

	serveOn(&gWorker1, taken.id, 1);
	EXPECT_EQ(activeInheritor(), &gWorker1);

	completeOne(taken.id);
	client.join();
	EXPECT_EQ(rc, kIOReturnSuccess);
	EXPECT_EQ(reply.result, TegraGM20BCompileMade);
	EXPECT_EQ(reply.times.answer_priority, 47u);
	EXPECT_EQ(activeInheritor(), THREAD_NULL);
}

TEST_F(CompilerTurnstile, AsyncCompileWaitInheritsJoinedWorkerFromTakerServe)
{
	registerCompiler();
	registerWorker(2, &gWorker2);

	ASSERT_EQ(compile(kClientA, kPortA, 101, 0, kOSAsyncRef64Count, 0), kIOReturnSuccess);
	const auto taken1 = takeOne(&gTakerThread);
	ASSERT_NE(taken1.id, 0u);
	serveOn(&gWorker2, taken1.id, 2);

	ASSERT_EQ(compile(kClientB, kPortB, 202), kIOReturnSuccess);
	const auto taken2 = takeOne(&gTakerThread);
	ASSERT_NE(taken2.id, 0u);

	IOReturn waitRc1 = kIOReturnError, waitRc2 = kIOReturnError;
	std::thread waiter1 = startCompileWait(kClientB, &gClientThread, 202, waitRc1);
	std::thread waiter2 = startCompileWait(kClientB, &gClientThread2, 202, waitRc2);
	waitUntilSleeping(2);
	EXPECT_EQ(activeInheritor(), &gTakerThread);

	// Taker thread binds the joined request directly to worker slot 2 without interrupting worker 2.
	serveOn(&gTakerThread, taken2.id, 2);
	EXPECT_EQ(activeInheritor(), &gWorker2);

	completeOne(taken1.id);
	completeOne(taken2.id);
	waiter1.join();
	waiter2.join();
	EXPECT_EQ(waitRc1, kIOReturnSuccess);
	EXPECT_EQ(waitRc2, kIOReturnSuccess);
	EXPECT_EQ(gRights.replies.size(), 2u);
	EXPECT_EQ(gRights.held(), 0);
}

TEST_F(CompilerTurnstile, CompilerCloseDropsDeadInheritorsAndRequeuesForNextCompiler)
{
	registerCompilerAs(kCompiler, true);
	registerWorker(1, &gWorker1, kCompiler);

	TegraGM20BAbiCompileReply reply = {};
	IOReturn rc = kIOReturnError;
	std::thread client = startSyncCompile(reply, rc);
	waitUntilSleeping(1);

	const auto taken1 = takeOne(&gTakerThread, kCompiler);
	serveOn(&gWorker1, taken1.id, 1, kCompiler);
	EXPECT_EQ(activeInheritor(), &gWorker1);

	switch_gpu_compiler_close(kCompiler);
	EXPECT_EQ(activeInheritor(), THREAD_NULL);
	EXPECT_EQ(gTurnstiles.refCount(&gTakerThread), 0);
	EXPECT_EQ(gTurnstiles.refCount(&gWorker1), 0);

	registerCompilerAs(kCompiler2, true);
	registerWorker(1, &gWorker2, kCompiler2);
	const auto taken2 = takeOne(&gTakerThread2, kCompiler2);
	EXPECT_EQ(taken2.id, taken1.id);
	EXPECT_EQ(activeInheritor(), &gTakerThread2);

	serveOn(&gWorker2, taken2.id, 1, kCompiler2);
	EXPECT_EQ(activeInheritor(), &gWorker2);

	completeOne(taken2.id, kCompiler2);
	client.join();
	EXPECT_EQ(rc, kIOReturnSuccess);
	EXPECT_EQ(reply.result, TegraGM20BCompileMade);
}

TEST_F(CompilerTurnstile, ClientCloseWhileCompileWaitSleepsWakesCleanlyWithoutUaf)
{
	registerCompiler();
	ASSERT_EQ(compile(kClientA, kPortA, 77), kIOReturnSuccess);

	IOReturn waitRc = kIOReturnError;
	std::thread waiter = startCompileWait(kClientA, &gClientThread, 77, waitRc);
	waitUntilSleeping(1);

	switch_gpu_compiler_close(kClientA);
	waiter.join();
	EXPECT_EQ(waitRc, kIOReturnSuccess);
	EXPECT_EQ(gRights.held(), 0);
	EXPECT_TRUE(gRights.replies.empty());
}

TEST_F(CompilerTurnstile, ServeAndCompileWaitValidateArgumentsAndOwnership)
{
	registerCompiler();
	EXPECT_EQ(serve(kCompiler, &gCompilerTask, 0, 0), kIOReturnBadArgument);
	EXPECT_EQ(serve(kCompiler, &gCompilerTask, 0, TegraGM20BCompilerMaxWorkers + 1),
		  kIOReturnBadArgument);
	EXPECT_EQ(serve(kCompiler, &gCompilerTask, 0, 1, 1), kIOReturnBadArgument);
	EXPECT_EQ(serve(kClientA, &gClientTask, 1, 1), kIOReturnNotPermitted);
	EXPECT_EQ(serve(kCompiler, &gCompilerTask, 1, 1), kIOReturnNotReady);

	EXPECT_EQ(compileWait(kClientA, 0), kIOReturnBadArgument);
	EXPECT_EQ(compileWait(kClientA, 1, 1), kIOReturnBadArgument);
	EXPECT_EQ(compileWait(kClientA, 999), kIOReturnNotFound);

	ASSERT_EQ(compile(kClientA, kPortA, 42, 0, kOSAsyncRef64Count, 0), kIOReturnSuccess);
	EXPECT_EQ(compileWait(kClientB, 42), kIOReturnNotFound);
	const TegraGM20BAbiCompileWait wrongOwner = {42, 0, 0};
	EXPECT_EQ(asyncCall(kClientA, kPortA, TegraGM20BMethodCompileWait, &wrongOwner,
			    sizeof wrongOwner),
		  kIOReturnBadArgument);
}

}  // namespace
