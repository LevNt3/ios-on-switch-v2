// SPDX-License-Identifier: MIT
#include <cstdint>
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/TegraGM20BCopyResetABI.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_ring_reserve_harness.h"

namespace
{
constexpr int kAgain = -11;
constexpr uint32_t kPostSize = 5;

class GpuRingReserveTest : public testing::Test
{
protected:
	void SetUp() override
	{
		switch_ring_reset();
	}
};

TEST_F(GpuRingReserveTest, NonWrapGetLeCurPreservesPendingWords)
{
	const uint32_t sentinel[10] = {0x1111u, 0x2222u, 0x3333u, 0x4444u, 0x5555u,
				       0x6666u, 0x7777u, 0x8888u, 0x9999u, 0xaaaau};
	switch_ring_place(100, 110, 115, 3, 10, 0);
	switch_ring_write_words(100, sentinel, 10);
	switch_ring_set_get(100, 14);

	EXPECT_EQ(switch_ring_room(1, 20), 1);
	ASSERT_EQ(switch_ring_reserve(1, 20), 0);

	switch_ring_state st = {};
	switch_ring_read_state(&st);
	EXPECT_EQ(st.push_bgn, 100u);
	EXPECT_EQ(st.push_cur, 110u);
	EXPECT_EQ(st.push_end, st.push_max - kPostSize);
	EXPECT_EQ(st.gpfifo_cur, 3u);
	EXPECT_EQ(st.gpfifo_free, 10);
	EXPECT_EQ(st.gp_put, 3u);
	for (uint32_t i = 0; i < 10; ++i)
		EXPECT_EQ(switch_ring_read_word(100 + i), sentinel[i]);
}

TEST_F(GpuRingReserveTest, NonWrapGetGtCurPreservesPendingWords)
{
	const uint32_t sentinel[10] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u};
	switch_ring_place(40, 50, 55, 7, 10, 0);
	switch_ring_write_words(40, sentinel, 10);
	switch_ring_set_get(200, 18);

	EXPECT_EQ(switch_ring_room(1, 20), 1);
	ASSERT_EQ(switch_ring_reserve(1, 20), 0);

	switch_ring_state st = {};
	switch_ring_read_state(&st);
	EXPECT_EQ(st.push_bgn, 40u);
	EXPECT_EQ(st.push_cur, 50u);
	EXPECT_EQ(st.push_end, 200u - 1u - kPostSize);
	EXPECT_EQ(st.gpfifo_cur, 7u);
	EXPECT_EQ(st.gpfifo_free, 10);
	EXPECT_EQ(st.gp_put, 7u);
	for (uint32_t i = 0; i < 10; ++i)
		EXPECT_EQ(switch_ring_read_word(40 + i), sentinel[i]);
}

TEST_F(GpuRingReserveTest, WrapWithPendingWordsKicksAndRespectsDeferKick)
{
	switch_ring_state init = {};
	switch_ring_read_state(&init);
	const uint32_t max = init.push_max;

	for (const int defer : {0, 1}) {
		switch_ring_reset();
		switch_ring_place(max - 30, max - 20, max - 15, 3, 10, defer);
		switch_ring_set_get(128, 14);

		ASSERT_EQ(switch_ring_reserve(1, 20), 0);

		switch_ring_state st = {};
		switch_ring_read_state(&st);
		EXPECT_EQ(st.push_bgn, 0u);
		EXPECT_EQ(st.push_cur, 0u);
		EXPECT_EQ(st.push_end, 128u - 1u - kPostSize);
		EXPECT_EQ(st.gpfifo_cur, 4u);
		EXPECT_EQ(st.gpfifo_free, 9);
		EXPECT_EQ(st.gp_put, defer ? 3u : 4u);

		switch_ring_gp_entry entry = {};
		switch_ring_read_gp_entry(3, &entry);
		EXPECT_EQ(entry.addr, switch_ring_push_va() + uint64_t(max - 30) * 4u);
		EXPECT_EQ(entry.dwords, 10u + kPostSize);
		EXPECT_EQ(entry.main, 1);
		EXPECT_EQ(entry.no_prefetch, 0);
	}
}

TEST_F(GpuRingReserveTest, WrapWithEmptyPushConsumesNoGpfifoEntry)
{
	switch_ring_state init = {};
	switch_ring_read_state(&init);
	const uint32_t max = init.push_max;

	switch_ring_place(max - 10, max - 10, max - 10, 3, 2, 0);
	switch_ring_set_get(128, 6);

	EXPECT_EQ(switch_ring_room(1, 20), 1);
	ASSERT_EQ(switch_ring_reserve(1, 20), 0);

	switch_ring_state st = {};
	switch_ring_read_state(&st);
	EXPECT_EQ(st.push_bgn, 0u);
	EXPECT_EQ(st.push_cur, 0u);
	EXPECT_EQ(st.push_end, 128u - 1u - kPostSize);
	EXPECT_EQ(st.gpfifo_cur, 3u);
	EXPECT_EQ(st.gpfifo_free, 2);
	EXPECT_EQ(st.gp_put, 3u);
}

TEST_F(GpuRingReserveTest, EagainLeavesChannelAndGpfifoFreeUnmutated)
{
	switch_ring_state init = {};
	switch_ring_read_state(&init);
	const uint32_t max = init.push_max;

	// Push full on wrap (get == 0)
	switch_ring_place(max - 30, max - 20, max - 15, 3, 10, 0);
	switch_ring_set_get(0, 14);
	EXPECT_EQ(switch_ring_room(1, 20), 0);
	EXPECT_EQ(switch_ring_reserve(1, 20), kAgain);
	switch_ring_state st = {};
	switch_ring_read_state(&st);
	EXPECT_EQ(st.push_bgn, max - 30);
	EXPECT_EQ(st.push_cur, max - 20);
	EXPECT_EQ(st.push_end, max - 15);
	EXPECT_EQ(st.gpfifo_cur, 3u);
	EXPECT_EQ(st.gpfifo_free, 10);
	EXPECT_EQ(st.gp_put, 3u);

	// GPFIFO full on wrap with pending words (needs 3 slots, hardware only frees 2, cached is 1)
	switch_ring_place(max - 30, max - 20, max - 15, 3, 1, 0);
	switch_ring_set_get(128, 6); /* gpfifo_get=6, cur=3 -> hw free = 2 < 3 */
	EXPECT_EQ(switch_ring_room(1, 20), 0);
	EXPECT_EQ(switch_ring_reserve(1, 20), kAgain);
	switch_ring_read_state(&st);
	EXPECT_EQ(st.push_bgn, max - 30);
	EXPECT_EQ(st.push_cur, max - 20);
	EXPECT_EQ(st.push_end, max - 15);
	EXPECT_EQ(st.gpfifo_cur, 3u);
	EXPECT_EQ(st.gpfifo_free, 1);
	EXPECT_EQ(st.gp_put, 3u);

	// Negative cached gpfifo.free must never wrap to unsigned ~4e9
	switch_ring_place(100, 100, 200, 3, -1, 0);
	switch_ring_set_get(100, 4); /* hw free = 0 */
	EXPECT_EQ(switch_ring_room(1, 20), 0);
	EXPECT_EQ(switch_ring_reserve(1, 20), kAgain);
	switch_ring_read_state(&st);
	EXPECT_EQ(st.gpfifo_free, -1);
}

TEST_F(GpuRingReserveTest, RingRoomMatchesReserveAtExactNonWrapGpfifoBoundary)
{
	switch_ring_place(100, 110, 115, 3, 2, 0);
	switch_ring_set_get(100, 6); /* hw free = 2 == gpfifo_nr(1, 20) */
	EXPECT_EQ(switch_ring_room(1, 20), 1);
	EXPECT_EQ(switch_ring_reserve(1, 20), 0);
}

TEST_F(GpuRingReserveTest, ChanPushWaitChecksPostSizeAndGpfifoFree)
{
	// push->cur + 20 (120) <= push->end (122), but + POST_SIZE (125) > 122 AND gpfifo.free (1) < 2.
	switch_ring_place(100, 100, 122, 3, 1, 0);
	switch_ring_set_get(100, 5); /* hw free = 1 < 2 */
	switch_ring_set_wait_ready(0, 100, 12);

	ASSERT_EQ(switch_ring_chan_push_wait(20), 0);
	EXPECT_EQ(switch_ring_wait_ready_calls(), 1u);

	switch_ring_state st = {};
	switch_ring_read_state(&st);
	EXPECT_GE(st.gpfifo_free, 2);
	EXPECT_GE(st.push_end - st.push_cur, 20u + kPostSize);
}

TEST(GpuCopyResetTest, CompletionRacingResetLookupResolvesToDone)
{
	switch_ring_reset();
	switch_copy_reset_fixture_reset(1, 0x80052005u);
	switch_copy_reset_reply reply = {};

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetArm, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetArmed);
	EXPECT_EQ(switch_copy_reset_take(), 1);
	switch_copy_reset_nonstall();
	EXPECT_EQ(switch_copy_reset_work_pending(), 1u);

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetQuery, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetInFlight);

	switch_copy_reset_run_work_with_mid_present(0);

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetQuery, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetDone);
	EXPECT_EQ(reply.status, 0);
	EXPECT_EQ(reply.engine_status, 0x80052005u);
}

TEST(GpuCopyResetTest, CompletionRacingMissedLookupResolvesToMissed)
{
	switch_ring_reset();
	switch_copy_reset_fixture_reset(0, 0x80052005u);
	switch_copy_reset_reply reply = {};

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetArm, &reply), 0);
	EXPECT_EQ(switch_copy_reset_take(), 1);
	switch_copy_reset_nonstall();
	EXPECT_EQ(switch_copy_reset_work_pending(), 1u);

	switch_copy_reset_run_work_with_mid_present(0);

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetQuery, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetMissed);
	EXPECT_EQ(reply.status, 0);
	EXPECT_EQ(reply.engine_status, 0x80052005u);
}

TEST(GpuCopyResetTest, NormalResetAndPresentResolvesToDone)
{
	switch_ring_reset();
	switch_copy_reset_fixture_reset(1, 0x80042004u);
	switch_copy_reset_reply reply = {};

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetArm, &reply), 0);
	EXPECT_EQ(switch_copy_reset_take(), 1);
	switch_copy_reset_nonstall();
	switch_copy_reset_run_work();

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetQuery, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetReset);

	switch_copy_reset_redone();
	switch_copy_reset_presented(0);

	ASSERT_EQ(switch_copy_reset_call_op(TegraGM20BCopyResetQuery, &reply), 0);
	EXPECT_EQ(reply.state, TegraGM20BCopyResetDone);
	EXPECT_EQ(reply.redone, 1u);
	EXPECT_EQ(reply.engine_status, 0x80042004u);
}
}
