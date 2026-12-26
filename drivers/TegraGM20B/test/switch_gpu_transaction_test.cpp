// SPDX-License-Identifier: MIT
// An ownership transaction's lifetime (SwitchGpuBacking.h, begin): it keeps the caller's use array until commit or
// abort; a begin that fails leaves it empty; and commit and abort of an empty one do nothing.
#include "switch_gpu_backing_fixture.h"
#include <cstring>

namespace
{
constexpr uint32_t kRead = SWITCH_GPU_BACKING_READ, kWrite = SWITCH_GPU_BACKING_WRITE;

// What a GM20B job on queue 9 would wait for before writing `allocation`.
uint32_t writer_waits(switch_gpu_backing *allocation)
{
	switch_gpu_backing_use use = {allocation, kWrite, 0};
	const auto completion = token(9, 1);
	switch_gpu_backing_transaction transaction = {};
	EXPECT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
	switch_gpu_backing_token waits[4] = {};
	uint32_t count = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, waits, 4, &count), 0);
	switch_gpu_backing_abort(&transaction);
	return count;
}
}  // namespace

TEST_F(Backing, ARefusedBeginLeavesTheTransactionEmptyAndItsAbortDoesNothing)
{
	auto *allocation = backing();
	switch_gpu_backing_use use = {allocation, kRead, 0};
	switch_gpu_backing_transaction transaction;
	std::memset(&transaction, 0xa5, sizeof(transaction));
	EXPECT_EQ(switch_gpu_backing_begin(&use, 1, nullptr, &transaction), -22);
	EXPECT_EQ(transaction.uses, nullptr);
	EXPECT_EQ(transaction.count, 0u);
	switch_gpu_backing_abort(&transaction);
	switch_gpu_backing_commit(&transaction);
	EXPECT_EQ(publish(allocation, kWrite, token(1)), 0) << "nothing left the backing locked";
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CommitAndAbortOfACommittedOrAbortedTransactionDoNothing)
{
	auto *allocation = backing();
	switch_gpu_backing_use use = {allocation, kRead, 0};
	const auto completion = token(2);
	switch_gpu_backing_transaction transaction = {};
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
	switch_gpu_backing_abort(&transaction);
	switch_gpu_backing_abort(&transaction);
	switch_gpu_backing_commit(&transaction);
	EXPECT_EQ(writer_waits(allocation), 0u) << "the aborted read is not recorded";
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
	switch_gpu_backing_commit(&transaction);
	switch_gpu_backing_commit(&transaction);
	switch_gpu_backing_abort(&transaction);
	EXPECT_EQ(writer_waits(allocation), 1u) << "the read recorded once";
	switch_gpu_backing_release(allocation);
}
