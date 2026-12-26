// SPDX-License-Identifier: MIT
#include <cstdint>
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/SwitchGpuWordWait.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_backing.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_fixture.h"

namespace
{
const tgm_push kPush = {0x40000000, 16, 0, 0, 0, 0};

struct ExecWfi : public testing::Test {
	switch_exec_chan *chan = nullptr;

	void SetUp() override
	{
		switch_exec_backing::register_engines();
		const switch_exec_hooks hooks = {};
		switch_exec_reset(&hooks);
		chan = switch_exec_chan_new(0x100, 0);
		switch_exec_chan_enable_visible(chan);
	}

	void TearDown() override
	{
		switch_exec_backing::retire_all();
	}

	switch_exec_wfi_counts submitEvents(switch_exec_chan *target, uint32_t visibility,
					    const switch_gpu_backing_token *dependencies,
					    uint32_t dependency_count,
					    const switch_gpu_sibling_wait *siblings,
					    uint32_t sibling_count,
					    const switch_gpu_word_wait *words, uint32_t word_count,
					    const switch_gpu_release *releases,
					    uint32_t release_count, uint32_t *seqno_out = nullptr)
	{
		switch_exec_chan_pointers before = {};
		switch_exec_chan_pointers after = {};
		switch_exec_wfi_counts counts = {};
		uint32_t seqno = 0;

		switch_exec_chan_read(target, &before);
		EXPECT_EQ(switch_gpu_chan_exec_events(switch_exec_chan_tgm(target), &kPush, 1,
						      dependencies, dependency_count, siblings,
						      sibling_count, words, word_count, &seqno,
						      nullptr, visibility, releases, release_count,
						      nullptr),
			  0);
		switch_exec_chan_read(target, &after);
		switch_exec_chan_count_wfis(target, before.push_cur, after.push_cur, &counts);
		if (seqno_out)
			*seqno_out = seqno;
		return counts;
	}

	switch_exec_wfi_counts submitOn(switch_exec_chan *target, uint32_t visibility,
					const switch_gpu_release *releases, uint32_t release_count,
					uint32_t *seqno_out = nullptr)
	{
		return submitEvents(target, visibility, nullptr, 0, nullptr, 0, nullptr, 0,
				    releases, release_count, seqno_out);
	}

	switch_exec_wfi_counts submit(uint32_t visibility, const switch_gpu_release *releases,
				      uint32_t release_count, uint32_t *seqno_out = nullptr)
	{
		return submitOn(chan, visibility, releases, release_count, seqno_out);
	}

	static void expectDrainedStamps(const switch_exec_wfi_counts &counts)
	{
#if SWITCH_EXEC_WFI_RELEASE
		EXPECT_EQ(counts.start_stamps_en, 0u);
		EXPECT_EQ(counts.start_stamps_dis, 0u);
		EXPECT_EQ(counts.end_stamps_en, 0u);
		EXPECT_EQ(counts.end_stamps_dis, 0u);
		EXPECT_EQ(counts.release_wfi_en, 0u);
#else
		EXPECT_EQ(counts.start_stamps_en, 1u);
		EXPECT_EQ(counts.end_stamps_en, 0u);
		EXPECT_EQ(counts.end_stamps_dis, 1u);
		EXPECT_EQ(counts.release_wfi_en, 1u);
#endif
	}

	static void expectDrainCounts(const switch_exec_wfi_counts &counts, uint32_t inv,
				      uint32_t l2, uint32_t wfi, uint32_t fb)
	{
		EXPECT_EQ(counts.l2_invalidates, inv);
		EXPECT_EQ(counts.l2_flushes, l2);
		EXPECT_EQ(counts.method_wfis, wfi);
		EXPECT_EQ(counts.fb_flushes, fb);
	}

	void expectHighUserStamps(const switch_exec_wfi_counts &counts, uint32_t seqno,
				  bool external)
	{
		EXPECT_EQ(counts.start_stamps_en, 1u);
		EXPECT_EQ(counts.start_stamps_dis, 0u);
		if (external) {
			EXPECT_EQ(counts.method_wfis, 1u);
			EXPECT_EQ(counts.end_stamps_en, 0u);
			EXPECT_EQ(counts.end_stamps_dis, 1u);
			EXPECT_EQ(counts.release_wfi_en, 1u);
		} else {
			EXPECT_EQ(counts.method_wfis, 0u);
			EXPECT_EQ(counts.end_stamps_en, 1u);
			EXPECT_EQ(counts.end_stamps_dis, 0u);
			EXPECT_EQ(counts.fence_wfi_en, 0u);
			EXPECT_EQ(counts.fence_wfi_dis, 1u);
			EXPECT_EQ(counts.release_wfi_en, 2u);
		}
		EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);
	}

	void expectHighKernelStamps(const switch_exec_wfi_counts &counts, uint32_t seqno)
	{
#if SWITCH_EXEC_WFI_RELEASE
		EXPECT_EQ(counts.start_stamps_en, 0u);
		EXPECT_EQ(counts.start_stamps_dis, 0u);
		EXPECT_EQ(counts.end_stamps_en, 0u);
		EXPECT_EQ(counts.end_stamps_dis, 0u);
		EXPECT_EQ(counts.method_wfis, 1u);
		EXPECT_EQ(counts.release_wfi_en, 0u);
		EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);
#else
		EXPECT_EQ(counts.start_stamps_en, 1u);
		EXPECT_EQ(counts.end_stamps_dis, 1u);
		EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);
#endif
	}
};

const switch_gpu_release kTwoReleases[2] = {
	{0x3000000800ull, 7},
	{0x3000000804ull, 8},
};

TEST_F(ExecWfi, ExternalFenceEmitsExactlyOneHostWfiAcrossAllReleases)
{
	const auto counts = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					   SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				   kTwoReleases, 2);
	EXPECT_EQ(counts.method_wfis, 1u);
	EXPECT_EQ(counts.fb_flushes, 2u);
	EXPECT_EQ(counts.l2_flushes, 1u);
	EXPECT_EQ(counts.visible_wfi_en, 0u);
	EXPECT_EQ(counts.visible_wfi_dis, 1u);
	EXPECT_EQ(counts.fence_wfi_en, 0u);
	EXPECT_EQ(counts.fence_wfi_dis, 1u);
	EXPECT_EQ(counts.extra_wfi_en, 0u);
	EXPECT_EQ(counts.extra_wfi_dis, 2u);
	expectDrainedStamps(counts);
}

TEST_F(ExecWfi, InternalFenceDrainsOnceThenDisablesWfiOnTrailingReleases)
{
	const auto counts = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, kTwoReleases, 2);
	EXPECT_EQ(counts.method_wfis, 0u);
	EXPECT_EQ(counts.fb_flushes, 0u);
	EXPECT_EQ(counts.l2_flushes, 0u);
	EXPECT_EQ(counts.visible_wfi_en, 0u);
	EXPECT_EQ(counts.visible_wfi_dis, 0u);
	EXPECT_EQ(counts.extra_wfi_en, 0u);
	EXPECT_EQ(counts.extra_wfi_dis, 2u);
#if SWITCH_EXEC_WFI_RELEASE
	EXPECT_EQ(counts.start_stamps_en, 0u);
	EXPECT_EQ(counts.start_stamps_dis, 0u);
	EXPECT_EQ(counts.end_stamps_en, 0u);
	EXPECT_EQ(counts.end_stamps_dis, 0u);
	EXPECT_EQ(counts.fence_wfi_en, 1u);
	EXPECT_EQ(counts.fence_wfi_dis, 0u);
	EXPECT_EQ(counts.release_wfi_en, 1u);
#else
	EXPECT_EQ(counts.start_stamps_en, 1u);
	EXPECT_EQ(counts.end_stamps_en, 1u);
	EXPECT_EQ(counts.end_stamps_dis, 0u);
	EXPECT_EQ(counts.fence_wfi_en, 0u);
	EXPECT_EQ(counts.fence_wfi_dis, 1u);
	EXPECT_EQ(counts.release_wfi_en, 2u);
#endif
}

TEST_F(ExecWfi, VolatileFenceEmitsWfiAndFbFlushWithoutL2FlushOrVisibleAdvance)
{
	const auto counts = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					   SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY,
				   kTwoReleases, 2);
	EXPECT_EQ(counts.method_wfis, 1u);
	EXPECT_EQ(counts.fb_flushes, 1u);
	EXPECT_EQ(counts.l2_flushes, 0u);
	EXPECT_EQ(counts.visible_wfi_en, 0u);
	EXPECT_EQ(counts.visible_wfi_dis, 0u);
	EXPECT_EQ(counts.fence_wfi_en, 0u);
	EXPECT_EQ(counts.fence_wfi_dis, 1u);
	EXPECT_EQ(counts.extra_wfi_en, 0u);
	EXPECT_EQ(counts.extra_wfi_dis, 2u);
	expectDrainedStamps(counts);
}

TEST_F(ExecWfi, VolatileL2FlushWithoutVisibleWordEmitsOnlyOneL2Flush)
{
	switch_exec_chan *copyChan = switch_exec_chan_new(0x101, 1);
	const auto counts = submitOn(copyChan,
				     SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					     SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY |
					     SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE,
				     nullptr, 0);
	EXPECT_EQ(counts.l2_flushes, 1u);
	EXPECT_EQ(counts.visible_wfi_en, 0u);
	EXPECT_EQ(counts.visible_wfi_dis, 0u);
}

TEST_F(ExecWfi, HighUserChannelAlwaysStampsWhileKernelHighSkipsInRelease)
{
	switch_exec_chan_high(chan, 1);
	uint32_t seqno = 0;

	const auto idle = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					 SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				 nullptr, 0, &seqno);
	expectHighUserStamps(idle, seqno, true);

	const auto internal = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, nullptr, 0, &seqno);
	expectHighUserStamps(internal, seqno, false);

	switch_exec_set_low_busy(7, 1);
	const auto busy = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					 SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				 nullptr, 0, &seqno);
	expectHighUserStamps(busy, seqno, true);

	switch_exec_chan_kernel(chan, 1);
	const auto kernel = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					   SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				   nullptr, 0, &seqno);
	expectHighKernelStamps(kernel, seqno);
}

TEST_F(ExecWfi, HighChannelWaitsTracksEveryPreStartAcquireAndIgnoresSettledDeps)
{
	constexpr uint32_t kVis =
		SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT | SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY;
	switch_exec_chan_high(chan, 1);
	switch_exec_chan *producer = switch_exec_chan_new(0x101, 1);
	switch_exec_chan_live(producer, 1);

	uint32_t seqno = 0;
	submitEvents(chan, kVis, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);

	const switch_gpu_backing_token settledDep = switch_exec_backing::token(0x101, 1);
	switch_exec_backing::complete(settledDep);
	submitEvents(chan, kVis, &settledDep, 1, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);

	const switch_gpu_backing_token pendingDep = switch_exec_backing::token(0x101, 2);
	submitEvents(chan, kVis, &pendingDep, 1, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	const switch_gpu_backing_token promiseDep = {1, 1, SWITCH_GPU_ENGINE_PROMISE, 0x100};
	submitEvents(chan, kVis, &promiseDep, 1, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	const switch_gpu_backing_token vicDep = {1, 1, SWITCH_GPU_ENGINE_VIC, 10};
	submitEvents(chan, kVis, &vicDep, 1, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	const switch_gpu_sibling_wait sibling = {switch_exec_chan_tgm(producer), 1, 0};
	submitEvents(chan, kVis, nullptr, 0, &sibling, 1, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	const switch_gpu_word_wait word = {0x200, 1, 0};
	submitEvents(chan, kVis, nullptr, 0, nullptr, 0, &word, 1, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	volatile uint32_t bindWord = 1;
	switch_exec_chan_bind_wait(chan, 0x3000000400ull, &bindWord, 3);
	submitEvents(chan, kVis, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 1);

	switch_gpu_chan_bind_cap(switch_exec_chan_tgm(chan), 1);
	submitEvents(chan, kVis, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);

	switch_gpu_chan_bind_cap(switch_exec_chan_tgm(chan), 3);
	bindWord = 3;
	submitEvents(chan, kVis, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, &seqno);
	EXPECT_EQ(switch_exec_chan_job_waits(chan, seqno), 0);
}

// A channel a host1x consumer gave a syncpoint (SwitchGpuTimelineSyncpt.cpp) ends each job it drains with two
// increments, after the drain (host1x's engines read DRAM) and ahead of the fence release: a fence that landed means the
// host issued them, so a channel torn down after it never drops them.
TEST_F(ExecWfi, ADrainedJobIncrementsItsChannelsSyncpointAfterItsDrainAndAheadOfItsFence)
{
	switch_exec_set_syncpt(170);
	uint32_t seqno = 0;
	const auto counts = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					   SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				   nullptr, 0, &seqno);
	EXPECT_EQ(counts.l2_flushes, 1u);
	EXPECT_EQ(counts.syncpt_incrs, 2u);
	EXPECT_EQ(counts.syncpt_incrs_after_drain, 2u);
	EXPECT_EQ(counts.syncpt_incrs_after_fence, 0u);
	EXPECT_EQ(counts.syncpt_id, 170u);
	EXPECT_EQ(switch_exec_syncpt_marked(), seqno);
}

// A job that leaves its writes in the L2 (internal) or flushes only the FB (volatile) would let host1x read stale data,
// and a channel no consumer asked about has no syncpoint: none of these increments.
TEST_F(ExecWfi, OnlyAJobThatFlushesTheL2IncrementsAndOnlyOnAChannelWithASyncpoint)
{
	switch_exec_set_syncpt(170);
	const auto internal = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, nullptr, 0);
	EXPECT_EQ(internal.syncpt_incrs, 0u);
	const auto volatileWrites = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
						   SWITCH_GPU_SUBMIT_VOLATILE_VISIBILITY,
					   nullptr, 0);
	EXPECT_EQ(volatileWrites.syncpt_incrs, 0u);
	EXPECT_EQ(switch_exec_syncpt_marked(), 0u);

	switch_exec_set_syncpt(0);
	const auto unasked = submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					    SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY,
				    nullptr, 0);
	EXPECT_EQ(unasked.l2_flushes, 1u);
	EXPECT_EQ(unasked.syncpt_incrs, 0u);
}

// Host-written input drops the L2's clean lines without evicting unrelated dirty lines. Explicit retirement flushes
// (SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE) flush dirty lines before invalidating with no drain; a TLB change drains first.
TEST_F(ExecWfi, AHostWrittenAcquireInvalidatesTheL2WithoutDrainingTheGpu)
{
	expectDrainCounts(
		submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT | SWITCH_GPU_SUBMIT_HOST_WRITTEN,
		       nullptr, 0),
		1u, 0u, 0u, 0u);

	expectDrainCounts(submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					 SWITCH_GPU_SUBMIT_HOST_WRITTEN |
					 SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE,
				 nullptr, 0),
			  1u, 1u, 0u, 0u);

	switch_exec_chan_dirty_tlb(chan);
	expectDrainCounts(submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, nullptr, 0), 1u, 0u, 0u,
			  0u);

	switch_exec_chan_unmap_tlb(chan);
	expectDrainCounts(submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT, nullptr, 0), 1u, 1u, 1u,
			  2u);

	expectDrainCounts(submit(SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT |
					 SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE |
					 SWITCH_GPU_SUBMIT_TLB_INVAL_ALL,
				 nullptr, 0),
			  1u, 1u, 1u, 2u);
}
}  // namespace
