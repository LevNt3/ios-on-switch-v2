// SPDX-License-Identifier: MIT
#include <cstdint>
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/SwitchGpuWordWait.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/TegraGM20BSchedPolicy.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_backing.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_fixture.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_sched_harness.h"

#ifndef SWITCH_EXEC_SCHED_DEBUG_PROBES
#define SWITCH_EXEC_SCHED_DEBUG_PROBES 0
#endif

namespace
{
constexpr uint64_t kMs = 1000ULL * 1000ULL;
constexpr uint64_t kPeriod = 16666667ULL;
constexpr uint64_t kPushVa = 0x100000000ULL;

class SwitchGpuExecSchedTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		switch_exec_backing::register_engines();
		resetFresh();
	}

	void TearDown() override
	{
		switch_exec_backing::retire_all();
		switch_sched_reset();
		switch_sched_clear_works();
	}

	static void resetFresh()
	{
		switch_exec_backing::retire_all();
		uint64_t now = switch_sched_now_ns() + 1000ULL * kMs;
		switch_sched_set_now_ns(now);
		switch_sched_reset();
		switch_sched_clear_works();
		switch_exec_set_ptimer(now);
		switch_sched_clock(now, now);
		now += 200ULL * kMs;
		switch_sched_set_now_ns(now);
		switch_exec_set_ptimer(now);
		switch_sched_clock(now, now);
	}

	static uint32_t submitClean(switch_exec_chan *chan, uint32_t visibility,
				    switch_exec_wfi_counts *wfis = nullptr,
				    uint32_t *fromDword = nullptr, uint32_t *toDword = nullptr)
	{
		switch_exec_chan_pointers before = {};
		switch_exec_chan_pointers after = {};
		const tgm_push push = {kPushVa, 4, 0, 0, 0, 0};
		uint32_t seqno = 0;

		switch_exec_chan_read(chan, &before);
		EXPECT_EQ(switch_gpu_chan_exec_events(switch_exec_chan_tgm(chan), &push, 1, nullptr,
						      0, nullptr, 0, nullptr, 0, &seqno, nullptr,
						      visibility, nullptr, 0, nullptr),
			  0);
		switch_exec_chan_read(chan, &after);
		if (wfis)
			switch_exec_chan_count_wfis(chan, before.push_cur, after.push_cur, wfis);
		if (fromDword)
			*fromDword = before.push_cur;
		if (toDword)
			*toDword = after.push_cur;
		return seqno;
	}
};

TEST_F(SwitchGpuExecSchedTest, BuildFlagsKeepStatsAndJobStampsOff)
{
	switch_sched_build_flags flags = {};
	switch_sched_get_build_flags(&flags);
	EXPECT_EQ(flags.stats, 0);
	EXPECT_EQ(flags.job_stamps, 0);
	EXPECT_EQ(flags.debug_probes, SWITCH_EXEC_SCHED_DEBUG_PROBES);
}

TEST_F(SwitchGpuExecSchedTest, CleanHighSubmitSamplesLatencyOpensHoldWindowAndLearnsGpuFrameTime)
{
	auto *app = switch_exec_chan_new(1, 0);
	auto *comp = switch_exec_chan_new(2, 1);
	switch_sched_chan_app(app);
	switch_exec_chan_high(comp, 1);
	switch_exec_chan_live(app, 1);
	switch_exec_chan_live(comp, 1);

	const uint32_t appChid = 0;
	switch_exec_wfi_counts appWfis = {};
	submitClean(app, 0, &appWfis);
	EXPECT_EQ(appWfis.start_stamps_en + appWfis.start_stamps_dis, 0u);
	EXPECT_EQ(appWfis.end_stamps_en + appWfis.end_stamps_dis, 0u);

	switch_sched_set_resident(static_cast<int>(appChid));
	const uint64_t expectedBefore = switch_sched_expected_ns();

	const uint64_t kickNs = switch_sched_now_ns();
	const uint64_t kickPt = kickNs;
	switch_exec_set_ptimer(kickPt);
	switch_exec_wfi_counts compWfis = {};
	uint32_t fromDword = 0;
	uint32_t toDword = 0;
	const uint32_t seq = submitClean(comp, 0, &compWfis, &fromDword, &toDword);
	EXPECT_EQ(compWfis.start_stamps_en + compWfis.start_stamps_dis, 1u);
	EXPECT_EQ(compWfis.end_stamps_en + compWfis.end_stamps_dis, 1u);
	EXPECT_EQ(switch_exec_chan_job_waits(comp, seq), 0);

	constexpr uint64_t kPreemptNs = 5ULL * kMs;
	constexpr uint64_t kGpuSpanNs = 3ULL * kMs;
	const uint64_t startPt = kickPt + kPreemptNs;
	const uint64_t endPt = startPt + kGpuSpanNs;
	uint64_t now = kickNs + 12ULL * kMs;
	switch_sched_set_now_ns(now);
	switch_exec_set_ptimer(now);

	switch_sched_stamp_writes writes = {};
	switch_sched_complete_high(comp, fromDword, toDword, 0, seq, startPt, endPt, &writes);
	EXPECT_EQ(writes.start_written, 1u);
	EXPECT_EQ(writes.end_written, 1u);
	EXPECT_EQ(switch_sched_hold_latency(appChid), kPreemptNs);
	EXPECT_EQ(switch_sched_hold_wanted(0), 1);
	EXPECT_EQ(switch_sched_hold_wanted(1), 1);

	switch_sched_presented(kickNs, 1);
	EXPECT_EQ(switch_sched_expected_ns(), tgm_expect(expectedBefore, kGpuSpanNs));

	now += kMs;
	switch_sched_set_now_ns(now);
	switch_exec_set_ptimer(now);
	switch_sched_clear_preempt_reg();
	switch_sched_vsync(now, 0, kPeriod);
	const uint64_t vblank = now + kPeriod;
	const uint64_t holdAt = switch_sched_next_timer_ns();
	ASSERT_GT(holdAt, now);
	ASSERT_LT(holdAt, vblank);
	EXPECT_EQ(switch_sched_chan_stops(appChid), 0u);

	now = holdAt;
	switch_sched_set_now_ns(now);
	switch_exec_set_ptimer(now);
	switch_sched_run_due();
	EXPECT_EQ(switch_sched_chan_stops(appChid), 1u);
	EXPECT_EQ(switch_sched_preempt_reg() & 0xfffu, appChid);

	now += kMs;
	switch_sched_set_now_ns(now);
	switch_exec_set_ptimer(now);
	switch_sched_presented(now, 1);
	EXPECT_EQ(switch_sched_chan_starts(appChid), 1u);
}

TEST_F(SwitchGpuExecSchedTest, PreStartAcquiresSuppressHoldSamplingAndKeepSlowZero)
{
	enum class AcquireKind {
		Gm20bDep,
		PromiseDep,
		VicSyncptDep,
		Sibling,
		WordWait,
		PendingBind,
		SettledDepAndBind,
	};

	const AcquireKind cases[] = {
		AcquireKind::Gm20bDep,	   AcquireKind::PromiseDep, AcquireKind::VicSyncptDep,
		AcquireKind::Sibling,	   AcquireKind::WordWait,   AcquireKind::PendingBind,
		AcquireKind::SettledDepAndBind,
	};

	for (const AcquireKind kind : cases) {
		resetFresh();
		auto *slowApp = switch_exec_chan_new(1, 0);
		auto *other = switch_exec_chan_new(2, 1);
		auto *comp = switch_exec_chan_new(3, 2);
		switch_sched_chan_app(slowApp);
		switch_exec_chan_high(comp, 1);
		switch_exec_chan_live(slowApp, 1);
		switch_exec_chan_live(other, 1);
		switch_exec_chan_live(comp, 1);

		const uint32_t slowChid = 0;
		submitClean(slowApp, 0);
		switch_sched_set_resident(static_cast<int>(slowChid));

		const tgm_push push = {kPushVa, 4, 0, 0, 0, 0};
		const uint32_t fenceSlot = switch_sched_fence_slot_bytes();
		switch_gpu_backing_token dep = {};
		uint32_t depCount = 0;
		switch_gpu_sibling_wait sibling = {};
		uint32_t siblingCount = 0;
		switch_gpu_word_wait wordWait = {};
		uint32_t wordWaitCount = 0;
		volatile uint32_t bindWord = 0;

		if (kind == AcquireKind::Gm20bDep) {
			dep = switch_exec_backing::token(2, 1);
			depCount = 1;
		} else if (kind == AcquireKind::PromiseDep) {
			dep = {1, 0, SWITCH_GPU_ENGINE_PROMISE, fenceSlot};
			depCount = 1;
		} else if (kind == AcquireKind::VicSyncptDep) {
			dep = {7, 0, SWITCH_GPU_ENGINE_VIC, 9};
			depCount = 1;
		} else if (kind == AcquireKind::Sibling) {
			sibling = {switch_exec_chan_tgm(other), 0, 1};
			siblingCount = 1;
		} else if (kind == AcquireKind::WordWait) {
			wordWait = {fenceSlot, 1, 2};
			wordWaitCount = 1;
		} else if (kind == AcquireKind::PendingBind) {
			switch_exec_chan_bind_wait(comp, 0x3000001000ULL, &bindWord, 5);
		} else if (kind == AcquireKind::SettledDepAndBind) {
			dep = switch_exec_backing::token(2, 1);
			switch_exec_backing::complete(dep);
			depCount = 1;
			bindWord = 5;
			switch_exec_chan_bind_wait(comp, 0x3000001000ULL, &bindWord, 5);
		}

		const uint64_t kickPt = switch_sched_now_ns();
		switch_exec_set_ptimer(kickPt);
		switch_exec_chan_pointers before = {};
		switch_exec_chan_pointers after = {};
		switch_exec_chan_read(comp, &before);
		uint32_t seq = 0;
		ASSERT_EQ(switch_gpu_chan_exec_events(
				  switch_exec_chan_tgm(comp), &push, 1,
				  depCount ? &dep : nullptr, depCount,
				  siblingCount ? &sibling : nullptr, siblingCount,
				  wordWaitCount ? &wordWait : nullptr, wordWaitCount, &seq,
				  nullptr, 0, nullptr, 0, nullptr),
			  0);
		switch_exec_chan_read(comp, &after);

		const bool expectWait = kind != AcquireKind::SettledDepAndBind;
		EXPECT_EQ(switch_exec_chan_job_waits(comp, seq), expectWait ? 1 : 0);

		constexpr uint64_t kDelayNs = 6ULL * kMs;
		const uint64_t startPt = kickPt + kDelayNs;
		const uint64_t endPt = startPt + 2ULL * kMs;
		const uint64_t now = switch_sched_now_ns() + 10ULL * kMs;
		switch_sched_set_now_ns(now);
		switch_exec_set_ptimer(now);
		switch_sched_stamp_writes writes = {};
		switch_sched_complete_high(comp, before.push_cur, after.push_cur, 0, seq, startPt,
					   endPt, &writes);
		EXPECT_EQ(writes.start_written, 1u);
		EXPECT_EQ(writes.end_written, 1u);

		if (expectWait) {
			EXPECT_EQ(switch_sched_hold_latency(slowChid), TGM_PREEMPT_MIN_NS);
			EXPECT_EQ(switch_sched_hold_wanted(0), 0);
			switch_sched_vsync(now, 0, kPeriod);
			EXPECT_EQ(switch_sched_next_timer_ns(), 0u);
			EXPECT_EQ(switch_sched_chan_stops(slowChid), 0u);
		} else {
			EXPECT_EQ(switch_sched_hold_latency(slowChid), kDelayNs);
			EXPECT_EQ(switch_sched_hold_wanted(0), 1);
		}
	}
}
}  // namespace
