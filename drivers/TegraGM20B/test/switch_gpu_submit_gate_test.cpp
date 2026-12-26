// SPDX-License-Identifier: MIT
#include <atomic>
#include "bazel/testing/require.h"
#include <gtest/gtest.h>
#include <chrono>
#include <future>
#include <thread>
#include <vector>
#include "drivers/TegraGM20B/SwitchGpuSubmitGate.h"
#include "drivers/TegraGM20B/SwitchGpuGatedMethods.h"
using namespace std::chrono_literals;

TEST(SubmitGate, CloseDrainsAndRefusesLaterWork)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	ASSERT_TRUE(gate.enterFast());
	std::promise<void> asleep;
	bool notified = false;
	lock.sleeping = [&] {
		if (!notified) {
			notified = true;
			asleep.set_value();
		}
	};
	auto closing = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		gate.close(&lock);
		IOLockUnlock(&lock);
	});
	ASSERT_TRUE(asleep.get_future().wait_for(2s) == std::future_status::ready);
	EXPECT_FALSE(gate.enterFast());
	IOLockLock(&lock);
	EXPECT_TRUE(gate.closed());
	EXPECT_FALSE(gate.enterSlow(&lock));
	EXPECT_FALSE(gate.beginMutation(&lock));
	IOLockUnlock(&lock);
	EXPECT_EQ(closing.wait_for(20ms), std::future_status::timeout);
	gate.leaveFast(&lock);
	ASSERT_EQ(closing.wait_for(2s), std::future_status::ready);
	closing.get();
}

TEST(SubmitGate, MutationReservationSurvivesDroppingConnectionLock)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	IOLockLock(&lock);
	ASSERT_TRUE(gate.beginMutation(&lock));
	IOLockUnlock(&lock);
	std::atomic<unsigned> admitted{0};
	auto submit = std::async(std::launch::async, [&] {
		bool entered = gate.enterFast();
		if (!entered) {
			IOLockLock(&lock);
			entered = gate.enterSlow(&lock);
			IOLockUnlock(&lock);
		}
		REQUIRE(entered);
		++admitted;
		gate.leaveFast(&lock);
	});
	auto mutation = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		REQUIRE(gate.beginMutation(&lock));
		++admitted;
		gate.endMutation(&lock);
		IOLockUnlock(&lock);
	});
	EXPECT_EQ(submit.wait_for(10ms), std::future_status::timeout);
	EXPECT_EQ(mutation.wait_for(10ms), std::future_status::timeout);
	EXPECT_EQ(admitted.load(), 0u);
	IOLockLock(&lock);
	gate.endMutation(&lock);
	IOLockUnlock(&lock);
	submit.get();
	mutation.get();
	EXPECT_EQ(admitted.load(), 2u);
}

TEST(SubmitGate, CloseWaitsForAnUnlockedMutationToFinish)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	IOLockLock(&lock);
	ASSERT_TRUE(gate.beginMutation(&lock));
	IOLockUnlock(&lock);
	auto closing = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		gate.close(&lock);
		IOLockUnlock(&lock);
	});
	EXPECT_EQ(closing.wait_for(10ms), std::future_status::timeout);
	IOLockLock(&lock);
	gate.endMutation(&lock);
	IOLockUnlock(&lock);
	EXPECT_EQ(closing.wait_for(2s), std::future_status::ready);
	closing.get();
}

// SubmitJob's entry takes no lock: a mutation still waits for every submission inside, and wakes when the last leaves.
TEST(SubmitGate, AMutationWaitsForLockFreeSubmissionsAndIsWokenByTheLast)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	ASSERT_TRUE(gate.enterFast());
	ASSERT_TRUE(gate.enterFast());
	std::promise<void> asleep;
	bool notified = false;
	lock.sleeping = [&] {
		if (!notified) {
			notified = true;
			asleep.set_value();
		}
	};
	auto mutation = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		const bool began = gate.beginMutation(&lock);
		IOLockUnlock(&lock);
		return began;
	});
	ASSERT_EQ(asleep.get_future().wait_for(2s), std::future_status::ready);
	EXPECT_FALSE(gate.enterFast());
	gate.leaveFast(&lock);
	EXPECT_EQ(mutation.wait_for(20ms), std::future_status::timeout);
	gate.leaveFast(&lock);
	ASSERT_EQ(mutation.wait_for(2s), std::future_status::ready);
	ASSERT_TRUE(mutation.get());
	auto slow = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		const bool entered = gate.enterSlow(&lock);
		IOLockUnlock(&lock);
		return entered;
	});
	EXPECT_EQ(slow.wait_for(20ms), std::future_status::timeout);
	IOLockLock(&lock);
	gate.endMutation(&lock);
	IOLockUnlock(&lock);
	ASSERT_TRUE(slow.get());
	EXPECT_TRUE(gate.enterFast());
	gate.leaveFast(&lock);
	gate.leaveFast(&lock);
}

// The four submitters and two mutators below hung under load (T-v3g's laptop gates): a mutation that counted a refused
// enterFast went to sleep, the refusal undid its count without a wake, and every submitter then slept in enterSlow
// behind that mutation. A refused submission's enterSlow wakes the mutation; the mutation looks again.
TEST(SubmitGate, ARefusedFastEntryWakesTheMutationItHeldAsleep)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	ASSERT_TRUE(gate.enterFast());
	std::promise<void> asleep;
	int sleeps = 0;
	lock.sleeping = [&] {
		if (++sleeps == 1)
			asleep.set_value();
	};
	auto mutation = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		EXPECT_TRUE(gate.beginMutation(&lock));
		gate.endMutation(&lock);
		IOLockUnlock(&lock);
	});
	ASSERT_EQ(asleep.get_future().wait_for(2s), std::future_status::ready);
	EXPECT_FALSE(gate.enterFast());
	auto refused = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		EXPECT_TRUE(gate.enterSlow(&lock));
		IOLockUnlock(&lock);
		gate.leaveFast(&lock);
	});
	for (int i = 0; i < 200; i++) {
		IOLockLock(&lock);
		const int seen = sleeps;
		IOLockUnlock(&lock);
		if (seen >= 3)
			break;
		std::this_thread::sleep_for(5ms);
	}
	IOLockLock(&lock);
	EXPECT_GE(sleeps, 3)
		<< "the mutation looked again (and the refused submitter slept behind it)";
	IOLockUnlock(&lock);
	gate.leaveFast(&lock);
	ASSERT_EQ(mutation.wait_for(2s), std::future_status::ready);
	ASSERT_EQ(refused.wait_for(2s), std::future_status::ready);
}

TEST(SubmitGate, LockFreeSubmissionsNeverOverlapAMutation)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	std::atomic<int> inside{0}, violations{0};
	std::vector<std::thread> threads;
	for (int j = 0; j < 4; j++)
		threads.emplace_back([&] {
			for (int i = 0; i < 2000; i++) {
				if (!gate.enterFast()) {
					IOLockLock(&lock);
					const bool entered = gate.enterSlow(&lock);
					IOLockUnlock(&lock);
					ASSERT_TRUE(entered);
				}
				inside++;
				std::this_thread::yield();
				inside--;
				gate.leaveFast(&lock);
			}
		});
	for (int j = 0; j < 2; j++)
		threads.emplace_back([&] {
			for (int i = 0; i < 200; i++) {
				IOLockLock(&lock);
				ASSERT_TRUE(gate.beginMutation(&lock));
				IOLockUnlock(&lock);
				if (inside)
					violations++;
				std::this_thread::yield();
				if (inside)
					violations++;
				IOLockLock(&lock);
				gate.endMutation(&lock);
				IOLockUnlock(&lock);
			}
		});
	for (auto &thread : threads)
		thread.join();
	EXPECT_EQ(violations.load(), 0);
}

TEST(SubmitGate, CloseDrainsLockFreeSubmissions)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	ASSERT_TRUE(gate.enterFast());
	auto closing = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		gate.close(&lock);
		IOLockUnlock(&lock);
	});
	EXPECT_EQ(closing.wait_for(20ms), std::future_status::timeout);
	gate.leaveFast(&lock);
	ASSERT_EQ(closing.wait_for(2s), std::future_status::ready);
	EXPECT_FALSE(gate.enterFast());
	IOLockLock(&lock);
	EXPECT_FALSE(gate.enterSlow(&lock));
	IOLockUnlock(&lock);
}

// Boot 21: a BoImport's wiring (3.5-9 ms of the VM's zero-fill on Core Animation's render thread) ran as a gate mutation,
// and the next SubmitJob slept in enterSlow for all of it. BoAlloc, BoImport, BoFree and VmBind are not gate methods now
// (BOs and bindings are published); what a job in flight reads in place still is.
TEST(SubmitGate, ASubmitJobRunsWhileAnImportWires)
{
	const uint32_t ungated[] = {TegraGM20BMethodBoAlloc,
				    TegraGM20BMethodBoImport,
				    TegraGM20BMethodBoFree,
				    TegraGM20BMethodVmBind,
				    TegraGM20BMethodSurfaceWrites,
				    TegraGM20BMethodGetInfo,
				    TegraGM20BMethodGetStatus,
				    TegraGM20BMethodCpuAcquire,
				    TegraGM20BMethodCpuRelease,
				    TegraGM20BMethodResourceSetCreate,
				    TegraGM20BMethodResourceSetRelease};
	for (const uint32_t method : ungated)
		EXPECT_FALSE(switch_gpu_method_closes_gate(method)) << method;
	for (const uint32_t method : {TegraGM20BMethodChannelCreate, TegraGM20BMethodChannelDestroy,
				      TegraGM20BMethodPriority, TegraGM20BMethodNativeSurfaceView})
		EXPECT_TRUE(switch_gpu_method_closes_gate(method)) << method;
	IOLock lock;
	SwitchGpuSubmitGate gate;
	std::promise<void> wiring, wired;
	auto import = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		const bool mutation = switch_gpu_method_closes_gate(TegraGM20BMethodBoImport);
		ASSERT_TRUE(!mutation || gate.beginMutation(&lock));
		IOLockUnlock(&lock);
		wiring.set_value();
		wired.get_future().wait();
		IOLockLock(&lock);
		if (mutation)
			gate.endMutation(&lock);
		IOLockUnlock(&lock);
	});
	wiring.get_future().wait();
	auto job = std::async(std::launch::async, [&] {
		bool admitted = gate.enterFast();
		if (!admitted) {
			IOLockLock(&lock);
			admitted = gate.enterSlow(&lock);
			IOLockUnlock(&lock);
		}
		gate.leaveFast(&lock);
		return admitted;
	});
	EXPECT_EQ(job.wait_for(2s), std::future_status::ready)
		<< "the SubmitJob waited for the import's wiring";
	wired.set_value();
	import.get();
	EXPECT_TRUE(job.get());
}

TEST(SubmitGate, PerSlotFastPathDrainsAndPublishesMutations)
{
	IOLock lock;
	SwitchGpuSubmitGate gate;
	uint64_t published = 0;

	ASSERT_TRUE(gate.enterFast(0));
	auto mutator = std::async(std::launch::async, [&] {
		IOLockLock(&lock);
		ASSERT_TRUE(gate.beginMutation(&lock));
		published = 0xfeedfacecafebeefull;
		gate.endMutation(&lock);
		IOLockUnlock(&lock);
	});
	EXPECT_EQ(mutator.wait_for(20ms), std::future_status::timeout);
	EXPECT_FALSE(gate.enterFast(1));
	gate.leaveFast(0, &lock);
	ASSERT_EQ(mutator.wait_for(2s), std::future_status::ready);
	mutator.get();

	ASSERT_TRUE(gate.enterFast(1));
	EXPECT_EQ(published, 0xfeedfacecafebeefull);
	gate.leaveFast(1, &lock);
}
