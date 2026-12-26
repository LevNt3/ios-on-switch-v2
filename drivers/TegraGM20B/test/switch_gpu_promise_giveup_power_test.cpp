// SPDX-License-Identifier: MIT
// The give-up across the GPU's power-down (system sleep, rail-gating: tgm_recover_suspend) and its power-up (tgm_wake,
// tgm_rail_up_locked). The call stays armed and does memory work only while the GPU is down: a reader of a held promise
// parked across the power-down is still let go at its holder's bound, which runs on through it, and no register is read
// (the stubs fail any read while down). A kept promise is not looked at while down (the power-down drained its job
// first) and the hang rule looks again from the power-up. Suspend and resume each wait out a call in flight.
#include <atomic>
#include <chrono>
#include <thread>
#include "switch_gpu_promise_giveup_fixture.h"

namespace
{
using namespace promise_giveup;

class Power : public Fixture
{
protected:
	void powerDown()
	{
		tgm_promise_suspend();
		fake::poweredDown = true;
	}

	void powerUp()
	{
		fake::poweredDown = false;
		tgm_promise_resume();
	}

	// A CPU reader parked on the promise at `offset`, whose holder then arms a 1 s bound
	int cpuPark(uint32_t offset, const char *waiter, const char *who)
	{
		fake::pool[offset / 4] = kValue - 1;
		tgm_fence_pages.made[0][offset / 4 - TGM_FENCE_PROMISE_WORD] = kValue;
		const int parked = tgm_promise_park(offset, kValue, waiter, who, nullptr, 0);
		holderArms(1000, 1, offset);
		return parked;
	}
};

// A CPU lock parked on a held promise whose holder stopped; the display goes off and the GPU rail-gates. Nothing brings
// the rail up, and the call still lets the lock go at the holder's bound.
TEST_F(Power, ACpuReaderParkedAcrossARailGateIsLetGoAtItsBound)
{
	ASSERT_EQ(cpuPark(kOffset, "SpringBoard", "a CPU lock"), 1);
	const uint64_t parked = fake::now;
	until(parked + 200 * kMs);
	powerDown();
	until(parked + 999 * kMs);
	EXPECT_TRUE(lines.empty());
	until(parked + 1000 * kMs);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_NE(lines[0].find("SpringBoard waited 1000 ms for it in a CPU lock"),
		  std::string::npos)
		<< lines[0];
	EXPECT_EQ(fake::pool[kOffset / 4], kValue);
	EXPECT_EQ(status(), -5);
	tgm_promise_leave(kOffset, kValue, 0);
	powerUp();
	until(parked + 10000 * kMs);
	EXPECT_EQ(lines.size(), 1u);
}

// A GPU reader parked on a held promise when the GPU goes down: given up at the holder's bound with no ACQUIRE probe,
// which reads the reader's PBDMA.
TEST_F(Power, AGpuReaderParkedAcrossAPowerDownIsGivenUpUnprobed)
{
	readerSubmits();
	holderArms(1000);
	powerDown();
	until(fake::now + 1000 * kMs);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(fake::pool[kOffset / 4], kValue);
}

// Down, with a GPU reader still parked on a kept promise whose job is queued behind another: the hang rule's look reads
// registers, so nothing is looked at and nothing is given up until the power-up, which looks again a hang interval on.
TEST_F(Power, AKeptPromiseIsNotLookedAtWhileTheGpuIsDown)
{
	readerSubmits();
	makerKeeps(1);
	powerDown();
	until(fake::now + 10000 * kMs);
	EXPECT_TRUE(lines.empty());
	EXPECT_EQ(fake::pool[kOffset / 4], kValue - 1);
	EXPECT_EQ(fake::hangLooks, 0u);
	EXPECT_FALSE(fake::call.pending) << "no call while down";
	powerUp();
	EXPECT_TRUE(fake::call.pending);
	until(fake::now + 2000 * kMs);
	EXPECT_EQ(fake::hangLooks, 1u);
	EXPECT_TRUE(lines.empty());
}

// The power-down's drain killed the reader's and the maker's channels; a CPU copy still waits: memory work only, nothing
// given up, and the copy is let go by the maker's kill's retirement.
TEST_F(Power, AGpuReaderRecordedOnADrainedChannelReadsNoRegister)
{
	readerSubmits();
	makerKeeps(1);
	ASSERT_EQ(tgm_promise_park(kOffset, kValue, "backboardd", "a CPU copy", nullptr, 0), 1);
	reader.error = 1;
	reader.fence = reader.submitted;
	maker.error = 1;
	maker.fence = maker.submitted;
	powerDown();
	until(fake::now + 2000 * kMs);
	EXPECT_TRUE(lines.empty());
	EXPECT_EQ(fake::pool[kOffset / 4], kValue - 1);
	EXPECT_EQ(fake::hangLooks, 0u);
	makerRetires();
	EXPECT_EQ(fake::pool[kOffset / 4], kValue);
	EXPECT_EQ(fake::abandoned.size(), 1u);
}

// Two promises held 300 ms apart, the GPU down from 500 ms to 700 ms: each holder's bound runs on through the
// power-down, as Metal's does whatever the GPU's power.
TEST_F(Power, AHoldersBoundRunsOnThroughAPowerDown)
{
	const uint64_t t0 = fake::now;
	ASSERT_EQ(cpuPark(kOffset, "SpringBoard", "a CPU lock"), 1);
	until(t0 + 300 * kMs);
	ASSERT_EQ(cpuPark(kOffset + 4, "backboardd", "a CPU copy"), 1);
	until(t0 + 500 * kMs);
	powerDown();
	until(t0 + 700 * kMs);
	powerUp();
	EXPECT_TRUE(fake::call.pending);
	EXPECT_EQ(fake::call.due, t0 + 1000 * kMs);
	until(t0 + 999 * kMs);
	EXPECT_TRUE(lines.empty());
	until(t0 + 1000 * kMs);
	EXPECT_EQ(lines.size(), 1u);
	until(t0 + 1300 * kMs);
	EXPECT_EQ(lines.size(), 2u);
}

// A promise nobody armed, a GPU reader parked on it and the GPU powered down meanwhile: the default bound runs on
// through the power-down with no register read, as a holder's does
TEST_F(Power, AnUnarmedPromisesBoundRunsOnThroughAPowerDown)
{
	readerSubmits();
	const uint64_t parked = fake::now;
	until(parked + 500 * kMs);
	powerDown();
	until(parked + 4999 * kMs);
	EXPECT_TRUE(lines.empty());
	until(parked + 5000 * kMs);
	ASSERT_EQ(lines.size(), 1u)
		<< "a reader of a promise nobody armed waits across the power-down";
	EXPECT_EQ(fake::pool[kOffset / 4], kValue);
	powerUp();
}

// After the power-up the call reaches the GPU again: a promised job queued behind another is the hang rule's, looked
// at and waited for, never given up.
TEST_F(Power, AfterThePowerUpAJobAheadIsTheHangRulesAgain)
{
	powerDown();
	until(fake::now + 300 * kMs);
	powerUp();
	readerSubmits();
	makerKeeps(1);
	until(fake::now + 2000 * kMs);
	EXPECT_TRUE(lines.empty());
	EXPECT_EQ(fake::hangLooks, 1u);
	EXPECT_EQ(maker.asked.back(), maker.submitted - 1)
		<< "the job ahead's interrupt is asked for";
}

// The call is reading registers (the hang rule's look at the job ahead) when the power-down comes: the suspend waits for
// it, so no register is read once the GPU goes down.
TEST_F(Power, TheSuspendWaitsOutACallInFlight)
{
	readerSubmits();
	makerKeeps(1);
	std::atomic<bool> entered{false}, inLook{false};
	fake::atRegisters = [&] {
		inLook = true;
		entered = true;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		inLook = false;
	};
	fake::now += 2000 * kMs;
	fake::call.pending = false;
	std::thread call([] {
		giveup_run(nullptr);
	});
	while (!entered)
		std::this_thread::yield();
	tgm_promise_suspend();
	const bool overlapped = inLook;
	fake::poweredDown = true;
	call.join();
	fake::atRegisters = nullptr;
	EXPECT_FALSE(overlapped) << "the suspend went ahead while the call read registers";
	EXPECT_EQ(fake::hangLooks, 1u);
	EXPECT_TRUE(lines.empty()) << "the job ahead is the hang rule's";
}

// The call gives a promise up while the GPU is down when the power-up comes: the resume waits for it, so the promise
// is given up once and nothing is armed again for it.
TEST_F(Power, TheResumeWaitsOutACallInFlight)
{
	ASSERT_EQ(cpuPark(kOffset, "SpringBoard", "a CPU lock"), 1);
	powerDown();
	std::atomic<bool> entered{false}, giving{false};
	fake::atAbandon = [&] {
		giving = true;
		entered = true;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		giving = false;
	};
	fake::now += 1000 * kMs;
	fake::call.pending = false;
	std::thread call([] {
		giveup_run(nullptr);
	});
	while (!entered)
		std::this_thread::yield();
	powerUp();
	const bool overlapped = giving;
	call.join();
	fake::atAbandon = nullptr;
	EXPECT_FALSE(overlapped) << "the resume went ahead while the call gave the promise up";
	EXPECT_EQ(lines.size(), 1u);
	EXPECT_FALSE(fake::call.pending) << "nothing is waited on after the give-up";
	tgm_promise_leave(kOffset, kValue, 0);
}

// System sleep and shutdown quiesce the give-up call completely so no timer stays armed across SC7;
// unquiescing after an SC7 cycle while still rail-gated restores CPU-only bounds without reading registers.
TEST_F(Power, QuiesceDisarmsCallAcrossSc7AndUnquiesceRestoresWhileStillDown)
{
	tgm_promise_hold(kOffset, kValue, 200 * kMs, 0);
	ASSERT_EQ(cpuPark(kOffset, "SpringBoard", "a CPU lock"), 1);
	ASSERT_TRUE(fake::call.pending);

	fake::poweredDown = true;
	tgm_promise_quiesce();
	EXPECT_FALSE(fake::call.pending);

	tgm_promise_hold(kOffset, kValue, 100 * kMs, 0);
	EXPECT_FALSE(fake::call.pending) << "quiesced state suppresses re-arming";

	tgm_promise_unquiesce();
	EXPECT_TRUE(fake::call.pending);
	until(fake::now + 100 * kMs);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(fake::pool[kOffset / 4], kValue);
	tgm_promise_leave(kOffset, kValue, 0);
	powerUp();
}

// Once sleep_gate() shuts tgm_sc7_gate, no writer can submit until sleep_fences() finishes. Sleep drain immediately
// gives up unkept promises with parked GPU readers (even when armed with a long bound) while leaving CPU-only waiters
// and kept promises untouched, and does not falsely time out a holder whose Metal bound has not yet elapsed.
TEST_F(Power, SleepDrainGivesUpUnkeptGpuReadersWithoutTouchingCpuWaitersOrKeptPromises)
{
	const uint32_t cpuOffset = kOffset + 4;
	const uint32_t keptOffset = kOffset + 8;

	readerSubmits();
	holderArms(60000, 1, kOffset);
	ASSERT_EQ(cpuPark(cpuOffset, "SpringBoard", "a CPU lock"), 1);

	fake::pool[keptOffset / 4] = kValue - 1;
	tgm_fence_pages.made[0][keptOffset / 4 - TGM_FENCE_PROMISE_WORD] = kValue;
	const struct switch_gpu_giveup_job keptReader = {uint32_t(reader.id), reader.submitted};
	ASSERT_EQ(tgm_promise_park(keptOffset, kValue, "present", "a GPU copy", &keptReader, 0), 1);
	keeps(keptOffset, kValue);

	tgm_promise_sleep_drain();

	EXPECT_EQ(fake::pool[kOffset / 4], kValue)
		<< "parked GPU reader on unkept promise is freed";
	EXPECT_EQ(status(), -5) << "drained promise is marked abandoned so stale present drops";
	EXPECT_EQ(lines.size(), 1u);

	EXPECT_EQ(fake::pool[cpuOffset / 4], kValue - 1) << "CPU-only waiter keeps its bound";
	EXPECT_EQ(fake::pool[keptOffset / 4], kValue - 1) << "kept promise waits on its GPU job";

	EXPECT_EQ(tgm_promise_unhold(kOffset, kValue), 0)
		<< "early sleep drain does not fail a holder whose Metal bound has not elapsed";
	tgm_promise_rehold(kOffset, kValue);

	until(fake::now + 1000 * kMs);
	EXPECT_EQ(fake::pool[cpuOffset / 4], kValue)
		<< "CPU-only waiter still expires at its bound";
	tgm_promise_leave(cpuOffset, kValue, 0);

	fake::now += 60000 * kMs;
	EXPECT_EQ(tgm_promise_unhold(kOffset, kValue), 1)
		<< "holder still times out once its real Metal bound passes";
}
}  // namespace
