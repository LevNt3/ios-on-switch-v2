// SPDX-License-Identifier: MIT
#include "bazel/testing/require.h"
#include "drivers/TegraGM20B/test/switch_gpu_backing_fixture.h"

namespace
{
constexpr uint32_t kWrite = SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_NO_CACHE;
constexpr uint32_t kRead = SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_NO_CACHE;

switch_gpu_backing *make()
{
	auto *allocation = backing();
	REQUIRE(allocation);
	return allocation;
}

switch_gpu_cpu_lease *acquire(switch_gpu_backing *allocation, uint32_t access = kWrite,
			      uint64_t bytes = 4096)
{
	switch_gpu_cpu_lease *lease = nullptr;
	REQUIRE(switch_gpu_backing_cpu_acquire_owned(allocation, 0, bytes, access, &lease) == 0);
	return lease;
}

int submit(switch_gpu_backing *allocation, volatile uint64_t *word, uint64_t expected,
	   uint32_t queue)
{
	switch_gpu_backing_use use{allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_guard guard{allocation, word, expected};
	switch_gpu_backing_token completion{1, 1, SWITCH_GPU_ENGINE_GM20B, queue};
	switch_gpu_backing_transaction job{};
	const int result = switch_gpu_backing_begin_checked(&use, 1, &guard, 1, &completion, &job);
	if (!result)
		switch_gpu_backing_commit(&job);
	return result;
}

using Generation = Backing;
}  // namespace

TEST_F(Generation, StaleGuardCannotPublishOrLeakPreparedTokens)
{
	auto *logical = make(), *native = make();
	volatile uint64_t generation = 2;
	switch_gpu_backing_use uses[]{{native, SWITCH_GPU_BACKING_READ, 0},
				      {logical, SWITCH_GPU_BACKING_READ, 0}};
	switch_gpu_backing_guard guard{logical, &generation, 1};
	switch_gpu_backing_token completion{1, 1, SWITCH_GPU_ENGINE_GM20B, 1};
	switch_gpu_backing_transaction job{};
	EXPECT_EQ(switch_gpu_backing_begin_checked(uses, 2, &guard, 1, &completion, &job),
		  SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(job.locked, 0u);
	EXPECT_EQ(refs(token(1)), 0);
	guard.expected = 2;
	ASSERT_EQ(switch_gpu_backing_begin_checked(uses, 2, &guard, 1, &completion, &job), 0);
	switch_gpu_backing_commit(&job);
	EXPECT_EQ(refs(token(1)), 4);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(logical, 0, 4096,
						 kWrite | SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	switch_gpu_backing_release(native);
	switch_gpu_backing_release(logical);
}

TEST_F(Generation, FullOwnedWriterAdvancesGenerationBeforeReleasingExclusion)
{
	auto *backing = make();
	volatile uint64_t generation = 1;
	auto *lease = acquire(backing);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, lease, &generation, 1, 2), 0);
	EXPECT_EQ(submit(backing, &generation, 1, 1), SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(submit(backing, &generation, 2, 1), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	EXPECT_EQ(submit(backing, &generation, 2, 1), 0);
	EXPECT_EQ(submit(backing, &generation, 1, 2), SWITCH_GPU_BACKING_STALE);
	switch_gpu_backing_release(backing);
}

TEST_F(Generation, PublicationRejectsForeignForgedReadAndPartialLeases)
{
	auto *one = make(), *two = make();
	volatile uint64_t generation = 1;
	auto *writer = acquire(one);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(two, writer, &generation, 1, 2), -22);
	auto *forged = reinterpret_cast<switch_gpu_cpu_lease *>(uintptr_t(1));
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(one, forged, &generation, 1, 2), -22);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&writer, 0), 0);
	auto *reader = acquire(one, kRead);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(one, reader, &generation, 1, 2), -22);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&reader, 0), 0);
	auto *partial = acquire(one, kWrite, 64);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(one, partial, &generation, 1, 2), -22);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&partial, 0), 0);
	EXPECT_EQ(generation, 1u);
	switch_gpu_backing_release(two);
	switch_gpu_backing_release(one);
}

TEST_F(Generation, PublicationRequiresSoleOwnershipAndMonotonicExpectedValue)
{
	auto *backing = make();
	volatile uint64_t generation = 1;
	auto *one = acquire(backing, kWrite | SWITCH_GPU_BACKING_CPU_CONCURRENT);
	auto *two = acquire(backing, kWrite | SWITCH_GPU_BACKING_CPU_CONCURRENT);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, one, &generation, 1, 2), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&two, 0), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, one, &generation, 2, 3),
		  SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, one, &generation, 1, 1), -22);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, one, &generation, 1, 0), -22);
	EXPECT_EQ(switch_gpu_backing_cpu_publish_generation(backing, one, &generation, 1, 2), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&one, 0), 0);
	switch_gpu_backing_release(backing);
}

TEST_F(Generation, DescriptorGenerationSurvivesLogicalBackingRetirement)
{
	const uint64_t page = next_page += 4096;
	volatile uint64_t generation = 1;
	auto *old = switch_gpu_backing_register(&page, 1, 0, nullptr, nullptr);
	auto *writer = acquire(old);
	ASSERT_EQ(switch_gpu_backing_cpu_publish_generation(old, writer, &generation, 1, 2), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&writer, 0), 0);
	switch_gpu_backing_release(old);
	switch_gpu_backing_retire();
	auto *current = switch_gpu_backing_register(&page, 1, 0, nullptr, nullptr);
	ASSERT_NE(current, nullptr);
	EXPECT_EQ(submit(current, &generation, 1, 1), SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(submit(current, &generation, 2, 1), 0);
	switch_gpu_backing_release(current);
}

TEST_F(Generation, ConversionChecksGenerationAndActualLeaseMembership)
{
	auto *backing = make();
	volatile uint64_t generation = 3;
	auto *lease = acquire(backing);
	switch_gpu_backing_use use{backing, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_guard guard{backing, &generation, 2};
	switch_gpu_backing_token completion{1, 1, SWITCH_GPU_ENGINE_GM20B, 1};
	switch_gpu_backing_transaction job{};
	EXPECT_EQ(switch_gpu_backing_begin_conversion_checked(&use, 1, &lease, 1, &guard, 1,
							      &completion, &job),
		  SWITCH_GPU_BACKING_STALE);
	guard.expected = 3;
	ASSERT_EQ(switch_gpu_backing_begin_conversion_checked(&use, 1, &lease, 1, &guard, 1,
							      &completion, &job),
		  0);
	switch_gpu_backing_commit(&job);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	auto *forged = reinterpret_cast<switch_gpu_cpu_lease *>(uintptr_t(1));
	completion.queue = 2;
	EXPECT_EQ(switch_gpu_backing_begin_conversion_checked(&use, 1, &forged, 1, &guard, 1,
							      &completion, &job),
		  -22);
	EXPECT_EQ(refs(token(2)), 0);
	switch_gpu_backing_release(backing);
}

TEST_F(Generation, GuardMustNameALockedBackingAndAlignedNonzeroStamp)
{
	auto *one = make(), *two = make();
	volatile uint64_t generation = 1;
	switch_gpu_backing_use use{one, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_guard guard{two, &generation, 1};
	switch_gpu_backing_token completion{1, 1, SWITCH_GPU_ENGINE_GM20B, 1};
	switch_gpu_backing_transaction job{};
	EXPECT_EQ(switch_gpu_backing_begin_checked(&use, 1, &guard, 1, &completion, &job), -22);
	guard.backing = one;
	guard.expected = 0;
	EXPECT_EQ(switch_gpu_backing_begin_checked(&use, 1, &guard, 1, &completion, &job), -22);
	guard.expected = 1;
	guard.generation = reinterpret_cast<const volatile uint64_t *>(uintptr_t(1));
	EXPECT_EQ(switch_gpu_backing_begin_checked(&use, 1, &guard, 1, &completion, &job), -22);
	switch_gpu_backing_release(two);
	switch_gpu_backing_release(one);
}
