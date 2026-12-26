// SPDX-License-Identifier: MIT
#include "switch_gpu_backing_fixture.h"

TEST_F(Backing, TracksEveryWriterAndFailsClosedWhenDependencyArrayIsTooSmall)
{
	auto *allocation = backing();
	ASSERT_NE(allocation, nullptr);
	for (uint32_t i = 1; i <= 40; ++i)
		ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(i)), 0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto completion = token(41);
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
	std::array<switch_gpu_backing_token, 40> dependencies;
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, dependencies.data(), 16, &needed),
		  -28);
	EXPECT_EQ(needed, 40u);
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, dependencies.data(), 40, &needed),
		  0);
	EXPECT_EQ(needed, 40u);
	switch_gpu_backing_commit(&transaction);
	switch_gpu_backing_release(allocation);
	EXPECT_TRUE(retirement_scheduled);
}

TEST_F(Backing, WritersWaitForReadersButReadersDoNotWaitForEachOther)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(1)), 0);
	for (uint32_t access : {SWITCH_GPU_BACKING_READ, SWITCH_GPU_BACKING_WRITE}) {
		switch_gpu_backing_use use = {allocation, access, 0};
		switch_gpu_backing_transaction transaction = {};
		const auto completion = token(2);
		ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
		switch_gpu_backing_token dependency;
		uint32_t needed = 0;
		EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed),
			  0);
		EXPECT_EQ(needed, access == SWITCH_GPU_BACKING_WRITE ? 1u : 0u);
		switch_gpu_backing_abort(&transaction);
	}
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PartialCpuWriteInvalidatesBeforeCleanAndKeepsNeighboringGpuData)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	ASSERT_EQ(cache.size(), 1u);
	EXPECT_EQ(cache[0].invalidate, 0);
	std::array<uint8_t, 128> memory{}, cpu{};
	for (size_t i = 0; i < memory.size(); ++i)
		memory[i] = uint8_t(i + 1);
	cpu.fill(0xee);
	cache_callback = [&](uint64_t offset, uint64_t bytes, int operation) {
		const uint64_t begin = offset & ~uint64_t(63),
			       end = (offset + bytes + 63) & ~uint64_t(63);
		ASSERT_LE(end, memory.size());
		for (uint64_t at = begin; at < end; ++at) {
			if (operation == SWITCH_GPU_CACHE_INVALIDATE)
				cpu[at] = memory[at];
			else
				memory[at] = cpu[at];
		}
	};
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 7, 2, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(cache.size(), 2u);
	EXPECT_EQ(cache[1].invalidate, 1);
	EXPECT_EQ(cache[1].offset, 0u);
	EXPECT_EQ(cache[1].bytes, 64u);
	cpu[7] = 0xa1;
	cpu[8] = 0xb2;
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 7, 2, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(cache.size(), 3u);
	EXPECT_EQ(cache[2].invalidate, 0);
	for (size_t i = 0; i < memory.size(); ++i)
		EXPECT_EQ(memory[i], i == 7 ? 0xa1 : i == 8 ? 0xb2 : uint8_t(i + 1));
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	EXPECT_EQ(cache.size(), 3u);
	cache_callback = {};
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuAvoidSyncAndActiveCpuOwnershipRefuseConflictingEngines)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096,
						 SWITCH_GPU_BACKING_READ |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), -16);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuReadLeaseHandsOwnershipToThePublishedGpuReader)
{
	auto *allocation = backing();
	const uint32_t read = SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_AVOID_SYNC;
	const uint32_t write = SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_AVOID_SYNC;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, read), 0);
	const auto reader = token(1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, reader), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, write), -16);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, read), 0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto writer = token(2);
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &writer, &transaction), 0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	EXPECT_EQ(needed, 1u);
	EXPECT_EQ(dependency.queue, reader.queue);
	EXPECT_EQ(dependency.value, reader.value);
	switch_gpu_backing_commit(&transaction);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedAvoidSyncReadLeavesNoCpuReservation)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096,
						 SWITCH_GPU_BACKING_READ |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 0u);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PreserveDirtyOnlyCleansAfterTheNonblockingProducerCheck)
{
	auto *allocation = backing();
	const auto producer = token(1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, producer), 0);
	const uint32_t access = SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_AVOID_SYNC |
				SWITCH_GPU_BACKING_CPU_PRESERVE_DIRTY;
	const size_t before = cache.size();
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, access), -16);
	EXPECT_EQ(cache.size(), before);
	timelines[key(&producer)].completed = producer.value;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, access), 0);
	ASSERT_EQ(cache.size(), before + 1);
	EXPECT_EQ(cache.back().invalidate, SWITCH_GPU_CACHE_CLEAN_INVALIDATE);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, access), 0);
	const auto next = token(2);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, next), 0);
	timelines[key(&next)].completed = next.value;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(cache.back().invalidate, SWITCH_GPU_CACHE_INVALIDATE);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PreserveDirtyRejectsOtherOwnershipModes)
{
	auto *allocation = backing();
	for (uint32_t access :
	     {uint32_t(SWITCH_GPU_BACKING_READ), uint32_t(SWITCH_GPU_BACKING_WRITE),
	      uint32_t(SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_AVOID_SYNC |
		       SWITCH_GPU_BACKING_CPU_NO_CACHE),
	      uint32_t(SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_AVOID_SYNC |
		       SWITCH_GPU_BACKING_CPU_CONCURRENT)})
		EXPECT_EQ(switch_gpu_backing_cpu_acquire(
				  allocation, 0, 4096,
				  access | SWITCH_GPU_BACKING_CPU_PRESERVE_DIRTY),
			  -22);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 0u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ConversionUsesOnlyItsOwnedNativeAndPitchLeases)
{
	auto *native = backing();
	auto *pitch = backing();
	const auto producer = token(1), initialized = token(2);
	ASSERT_EQ(publish(native, SWITCH_GPU_BACKING_WRITE, producer), 0);
	ASSERT_EQ(publish(pitch, SWITCH_GPU_BACKING_READ, initialized), 0);
	timelines[key(&producer)].completed = producer.value;
	timelines[key(&initialized)].completed = initialized.value;
	const size_t cacheBefore = cache.size();
	switch_gpu_cpu_lease *nativeLease = nullptr, *pitchLease = nullptr;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(
			  native, 0, 4096,
			  SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_NO_CACHE, &nativeLease),
		  0);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(
			  pitch, 0, 4096, SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_NO_CACHE,
			  &pitchLease),
		  0);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(native, &info);
	EXPECT_NE(info.dirty & SWITCH_GPU_BACKING_GPU_DIRTY, 0u);
	EXPECT_EQ(info.dirty & SWITCH_GPU_BACKING_CPU_DIRTY, 0u);
	switch_gpu_backing_use uses[] = {{native, SWITCH_GPU_BACKING_READ, 0},
					 {pitch, SWITCH_GPU_BACKING_WRITE, 0}};
	switch_gpu_cpu_lease *leases[] = {nativeLease, pitchLease};
	switch_gpu_backing_transaction transaction = {};
	const auto conversion = token(3, 1, SWITCH_GPU_ENGINE_VIC);
	ASSERT_EQ(
		switch_gpu_backing_begin_conversion(uses, 2, leases, 2, &conversion, &transaction),
		0);
	switch_gpu_backing_commit(&transaction);
	EXPECT_EQ(cache.size(), cacheBefore);
	EXPECT_EQ(publish(native, SWITCH_GPU_BACKING_WRITE, token(4)), -16);
	EXPECT_EQ(publish(pitch, SWITCH_GPU_BACKING_WRITE, token(4)), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&nativeLease, 0), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&pitchLease, 0), 0);
	EXPECT_EQ(nativeLease, nullptr);
	EXPECT_EQ(pitchLease, nullptr);
	for (auto *allocation : {native, pitch}) {
		switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
		const auto consumer = token(4);
		ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &consumer, &transaction), 0);
		switch_gpu_backing_token dependency = {};
		uint32_t needed = 0;
		EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed),
			  0);
		EXPECT_EQ(needed, 1u);
		EXPECT_EQ(dependency.engine, conversion.engine);
		EXPECT_EQ(dependency.queue, conversion.queue);
		switch_gpu_backing_abort(&transaction);
	}
	switch_gpu_backing_release(native);
	switch_gpu_backing_release(pitch);
}

TEST_F(Backing, ConversionDoesNotIgnoreAnotherCpuReader)
{
	auto *allocation = backing();
	switch_gpu_cpu_lease *lease = nullptr;
	const uint32_t read = SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_NO_CACHE;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(allocation, 0, 4096, read, &lease), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, read), 0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto completion = token(1);
	EXPECT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &completion, &transaction),
		-16);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, read), 0);
	ASSERT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &completion, &transaction),
		0);
	switch_gpu_backing_abort(&transaction);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ConversionRejectsForeignDuplicateAndPartialLeases)
{
	auto *allocation = backing();
	auto *other = backing();
	switch_gpu_cpu_lease *lease = nullptr;
	const uint32_t access = SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_NO_CACHE;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(allocation, 0, 4096, access, &lease), 0);
	switch_gpu_backing_use use = {other, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto completion = token(1);
	EXPECT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &completion, &transaction),
		-22);
	use.backing = allocation;
	switch_gpu_cpu_lease *duplicates[] = {lease, lease};
	EXPECT_EQ(switch_gpu_backing_begin_conversion(&use, 1, duplicates, 2, &completion,
						      &transaction),
		  -22);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(allocation, 64, 64, access, &lease), 0);
	EXPECT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &completion, &transaction),
		-22);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire_owned(allocation, 0, 4096, SWITCH_GPU_BACKING_READ,
						       &lease),
		  -22);
	EXPECT_EQ(lease, nullptr);
	switch_gpu_backing_release(allocation);
	switch_gpu_backing_release(other);
}

TEST_F(Backing, AbortedConversionKeepsItsCpuExclusion)
{
	auto *allocation = backing();
	switch_gpu_cpu_lease *lease = nullptr;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(
			  allocation, 0, 4096,
			  SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_NO_CACHE, &lease),
		  0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto completion = token(1);
	ASSERT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &completion, &transaction),
		0);
	switch_gpu_backing_abort(&transaction);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedOwnedAvoidSyncAcquisitionReturnsNoLease)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	switch_gpu_cpu_lease *lease = nullptr;
	EXPECT_EQ(switch_gpu_backing_cpu_acquire_owned(allocation, 0, 4096,
						       SWITCH_GPU_BACKING_READ |
							       SWITCH_GPU_BACKING_CPU_NO_CACHE |
							       SWITCH_GPU_BACKING_CPU_AVOID_SYNC,
						       &lease),
		  -16);
	EXPECT_EQ(lease, nullptr);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 0u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailureAndResetGenerationCannotBeReportedAsCompletion)
{
	auto *allocation = backing();
	const auto first = token(1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, first), 0);
	timelines[key(&first)].error = -5;
	const auto reset = token(1, 99, SWITCH_GPU_ENGINE_GM20B, 2);
	timelines[key(&reset)].completed = 99;
	const int logged = ioLogLines();
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(ioLogLines(), logged + 1);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedReaderDoesNotInvalidateUnchangedContents)
{
	auto *allocation = backing();
	const auto reader = token(1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, reader), 0);
	timelines[key(&reader)].error = -5;
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(3)), 0);
	EXPECT_EQ(timelines[key(&reader)].refs, 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedReaderFenceSurvivesPendingAcquiresWithoutPoisoningNewWork)
{
	auto *allocation = backing();
	const auto reader = token(1), pending = token(2), later = token(3);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, reader), 0);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, pending), 0);
	timelines[key(&reader)].error = -5;
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &later, &transaction), 0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	EXPECT_EQ(needed, 1u);
	EXPECT_EQ(dependency.queue, pending.queue);
	EXPECT_EQ(timelines[key(&reader)].refs, 1);
	switch_gpu_backing_abort(&transaction);
	timelines[key(&pending)].completed = pending.value;
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, later), 0);
	EXPECT_EQ(timelines[key(&reader)].refs, 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedWriterRejectsNoUseAndRetiresOnceReplaced)
{
	auto *allocation = backing();
	const auto reader = token(1), writer = token(2);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, reader), 0);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&reader)].error = -5;
	timelines[key(&writer)].error = -5;
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(3)), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(3, 2)), 0);
	EXPECT_EQ(timelines[key(&reader)].refs, 0);
	EXPECT_EQ(timelines[key(&writer)].refs, 1);
	complete(token(3, 2));
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(timelines[key(&writer)].refs, 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CompletionRecordsAndPinnedOwnerOutliveLastClientLease)
{
	const uint64_t page = next_page += 4096;
	int releases = 0;
	auto *allocation = switch_gpu_backing_register(&page, 1, 0, &releases, [](void *owner) {
		++*static_cast<int *>(owner);
	});
	const auto completion = token(1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, completion), 0);
	switch_gpu_backing_release(allocation);
	EXPECT_EQ(releases, 0);
	EXPECT_EQ(timelines[key(&completion)].refs, 2);
	switch_gpu_backing_retire();
	EXPECT_EQ(releases, 0);
	timelines[key(&completion)].completed = completion.value;
	switch_gpu_backing_completed();
	switch_gpu_backing_retire();
	EXPECT_EQ(releases, 1);
	EXPECT_EQ(timelines[key(&completion)].refs, 0);
	EXPECT_EQ(switch_gpu_backing_find_pa(page), nullptr);
}

// 22-23 Nov: BoImport refused one IOSurface hundreds of times (0xe00002bd, step "backing") and its line could not say
// which check refused it or what it met. The refusal is named with the backing it met.
TEST_F(Backing, ARefusedRegistrationNamesItsCollisionAndTheBackingItMet)
{
	const uint64_t pages[] = {next_page += 4096, next_page += 4096, next_page += 4096};
	int owner = 0;
	auto *held = switch_gpu_backing_register(pages, 2, 900, &owner, [](void *) {});
	ASSERT_NE(held, nullptr);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(held, &info);
	switch_gpu_backing_found found = {};
	EXPECT_EQ(switch_gpu_backing_collision_at(pages, 2, 900, &owner, &found),
		  SWITCH_GPU_BACKING_SHARES);
	EXPECT_EQ(found.id, 0u);
	EXPECT_EQ(switch_gpu_backing_collision_at(pages, 2, 901, &owner, &found),
		  SWITCH_GPU_BACKING_OTHER_SURFACE);
	EXPECT_EQ(found.id, info.allocation_id);
	EXPECT_EQ(found.surface_id, 900u);
	EXPECT_EQ(found.pages, 2u);
	EXPECT_EQ(found.owned, 1);
	EXPECT_EQ(switch_gpu_backing_collision_at(pages, 3, 900, nullptr, &found),
		  SWITCH_GPU_BACKING_GROWS_UNOWNED);
	const uint64_t other[] = {pages[0], next_page += 4096};
	EXPECT_EQ(switch_gpu_backing_collision_at(other, 2, 900, &owner, &found),
		  SWITCH_GPU_BACKING_OTHER_PAGES);
	EXPECT_EQ(switch_gpu_backing_register(other, 2, 900, &owner, [](void *) {}), nullptr);
	switch_gpu_backing_release(held);
}

TEST_F(Backing, RegistrationRetainsIdentityAndExtendingPagesChangesGeneration)
{
	const uint64_t pages[] = {next_page += 4096, next_page += 4096};
	auto *first = switch_gpu_backing_register(pages, 1, 500, nullptr, nullptr);
	switch_gpu_backing_info before = {}, after = {};
	switch_gpu_backing_describe(first, &before);
	auto *second = switch_gpu_backing_register(pages, 2, 500, nullptr, nullptr);
	ASSERT_EQ(first, second);
	switch_gpu_backing_describe(second, &after);
	EXPECT_EQ(before.allocation_id, after.allocation_id);
	EXPECT_NE(before.allocation_generation, after.allocation_generation);
	EXPECT_EQ(before.pages[0], pages[0]);
	EXPECT_EQ(after.page_count, 2u);
	auto *by_surface = switch_gpu_backing_find_surface(500);
	EXPECT_EQ(by_surface, first);
	switch_gpu_backing_release(by_surface);
	switch_gpu_backing_release(first);
	switch_gpu_backing_release(second);
}

TEST_F(Backing, DuplicateUsesMergeAndAbortBalancesPreparedReferences)
{
	auto *one = backing(), *two = backing();
	switch_gpu_backing_use uses[] = {{two, SWITCH_GPU_BACKING_READ, 0},
					 {one, SWITCH_GPU_BACKING_READ, 0},
					 {two, SWITCH_GPU_BACKING_WRITE, 0}};
	switch_gpu_backing_transaction transaction = {};
	const auto completion = token(1);
	ASSERT_EQ(switch_gpu_backing_begin(uses, 3, &completion, &transaction), 0);
	EXPECT_EQ(transaction.count, 2u);
	EXPECT_EQ(timelines[key(&completion)].refs, 2);
	switch_gpu_backing_abort(&transaction);
	EXPECT_EQ(timelines[key(&completion)].refs, 0);
	switch_gpu_backing_release(one);
	switch_gpu_backing_release(two);
}

TEST_F(Backing, Host1xWrapAdvancesOnTheSameTimeline)
{
	auto *allocation = backing();
	const auto before_wrap = token(1, 0xfffffff0u, SWITCH_GPU_ENGINE_VIC);
	timelines[key(&before_wrap)].completed = 0xffffff00u;
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, before_wrap), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1, 5, SWITCH_GPU_ENGINE_VIC)),
		  0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1, 4, SWITCH_GPU_ENGINE_VIC)),
		  -22);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, DiscardRequiresFullCacheLinesAndLayoutRequiresPaddedBlockExtent)
{
	auto *allocation = backing();
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 1, 64,
						 SWITCH_GPU_BACKING_WRITE |
							 SWITCH_GPU_BACKING_CPU_DISCARD),
		  -22);
	switch_gpu_backing_layout layout = {};
	layout.plane_count = 1;
	layout.planes[0] = {0, 4096, 64, 9, 256, 4, SWITCH_GPU_BACKING_BLOCK_LINEAR, 2};
	EXPECT_EQ(switch_gpu_backing_set_layout(allocation, &layout), -22);
	layout.planes[0].block_height_log2 = 1;
	EXPECT_EQ(switch_gpu_backing_set_layout(allocation, &layout), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, SurfaceUnlockCleansBeforeSeedAndKeepsOwnershipUntilAppleSucceeds)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *allocation = switch_gpu_backing_register(&page, 1, 700, nullptr, nullptr);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 700, 0), 0);
	switch_gpu_surface_lock_did(&client, 700, 0);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 700, 1), 0);
	switch_gpu_surface_lock_did(&client, 700, 1);
	const size_t before = cache.size();
	switch_gpu_surface_unlock_will(&client, 700, 0);
	EXPECT_EQ(cache.size(), before + 1);
	EXPECT_EQ(cache.back().invalidate, 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), -16);
	switch_gpu_surface_unlock_did(&client, 700, 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), -16);
	switch_gpu_surface_unlock_will(&client, 700, 1);
	switch_gpu_surface_unlock_did(&client, 700, 1);
	EXPECT_EQ(cache.size(), before + 1);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(2)), 0);
	EXPECT_EQ(client.refs, 1u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedAppleLockUnwindsOnlyItsPendingReservation)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *allocation = switch_gpu_backing_register(&page, 1, 701, nullptr, nullptr);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 701, 0), 0);
	switch_gpu_surface_lock_did(&client, 701, 0);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 701, 1), 0);
	switch_gpu_surface_lock_failed(&client, 701, 1);
	switch_gpu_surface_lock_failed(&client, 701, 1);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(1)), -16);
	switch_gpu_surface_unlock_will(&client, 701, 0);
	switch_gpu_surface_unlock_did(&client, 701, 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	EXPECT_EQ(client.refs, 1u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, DeadSurfaceClientReleasesCpuReservationsBeforeNextEngineSubmission)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *allocation = switch_gpu_backing_register(&page, 1, 702, nullptr, nullptr);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 702, 0), 0);
	switch_gpu_surface_lock_did(&client, 702, 0);
	client.terminate();
	EXPECT_EQ(client.refs, 1u);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	switch_gpu_backing_release(allocation);
}

extern uint32_t switch_gpu_cpu_sleepers;
extern int switch_gpu_test_ready_waiting;
void switch_gpu_backing_sort_uses(switch_gpu_backing_use *uses, uint32_t count);

// Lock order: a job's uses by backing id, in place, whether they came sorted or not.
TEST_F(Backing, UsesAreOrderedByBackingWhetherOrNotTheyCameSorted)
{
	switch_gpu_backing *made[6];
	for (auto *&allocation : made)
		allocation = backing();
	switch_gpu_backing_use uses[6];
	for (uint32_t i = 0; i < 6; ++i)
		uses[i] = {made[i], SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_sort_uses(uses, 6);
	for (uint32_t i = 0; i < 6; ++i)
		EXPECT_EQ(uses[i].backing, made[i]);
	const uint32_t order[6] = {4, 0, 5, 2, 2, 1};
	for (uint32_t i = 0; i < 6; ++i)
		uses[i] = {made[order[i]], SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_sort_uses(uses, 6);
	const auto id = [](switch_gpu_backing *allocation) {
		switch_gpu_backing_info info = {};
		switch_gpu_backing_describe(allocation, &info);
		return info.allocation_id;
	};
	for (uint32_t i = 1; i < 6; ++i)
		EXPECT_LE(id(uses[i - 1].backing), id(uses[i].backing));
	for (auto *allocation : made)
		switch_gpu_backing_release(allocation);
}

// Dead client leases are released on client termination, never swept from SubmitJob / begin.
TEST_F(Backing, ADeadClientsLeaseIsReleasedOnTerminationNeverBySubmitJob)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *held = switch_gpu_backing_register(&page, 1, 704, nullptr, nullptr);
	auto *other = backing();
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 704, 0), 0);
	switch_gpu_surface_lock_did(&client, 704, 0);
	// A held job (SubmitJob) running while a client holds a lease takes zero global lease lock.
	const auto submitHeld = [](switch_gpu_backing *b, uint32_t access,
				   const switch_gpu_backing_token &t) {
		switch_gpu_backing_use use = {b, access, 0};
		switch_gpu_backing_transaction tx = {};
		const int err =
			switch_gpu_backing_begin_held(&use, 1, nullptr, 0, nullptr, 0, &t, &tx);
		if (!err)
			switch_gpu_backing_commit(&tx);
		return err;
	};
	const uint64_t before = ioLockTakes().load();
	EXPECT_EQ(submitHeld(other, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	EXPECT_EQ(ioLockTakes().load() - before, 1u) << "only other->lock, no surface sweep lock";
	EXPECT_EQ(client.refs, 2u);
	// Terminating the client releases its lease immediately without waiting for any job.
	client.terminate();
	EXPECT_EQ(client.refs, 1u);
	EXPECT_EQ(publish(held, SWITCH_GPU_BACKING_WRITE, token(1, 2)), 0);
	switch_gpu_backing_release(other);
	switch_gpu_backing_release(held);
}

TEST_F(Backing, AReadinessWatchDoesNotMakeSubmitJobSweepSurfaceLeases)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *held = switch_gpu_backing_register(&page, 1, 705, nullptr, nullptr);
	auto *other = backing();
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 705, 0), 0);
	switch_gpu_surface_lock_did(&client, 705, 0);
	switch_gpu_test_ready_waiting = 1;
	const uint64_t before = ioLockTakes().load();
	switch_gpu_backing_use use = {other, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction tx = {};
	const auto completion = token(1);
	EXPECT_EQ(switch_gpu_backing_begin_held(&use, 1, nullptr, 0, nullptr, 0, &completion, &tx),
		  0);
	switch_gpu_backing_commit(&tx);
	EXPECT_EQ(ioLockTakes().load() - before, 1u)
		<< "ready waiter must not cause SubmitJob to take the global lease lock";
	switch_gpu_test_ready_waiting = 0;
	client.terminate();
	EXPECT_EQ(client.refs, 1u);
	switch_gpu_backing_release(other);
	switch_gpu_backing_release(held);
}

TEST_F(Backing, ACpuWaiterBehindADeadClientsLeaseIsWokenOnTerminationWithoutAJob)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *held = switch_gpu_backing_register(&page, 1, 706, nullptr, nullptr);
	auto *other = backing();
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 706, 0), 0);
	switch_gpu_surface_lock_did(&client, 706, 0);
	const uint64_t bytes = 4096;
	std::thread waiter([&] {
		EXPECT_EQ(switch_gpu_backing_cpu_acquire(held, 0, bytes, SWITCH_GPU_BACKING_WRITE),
			  0);
		EXPECT_EQ(switch_gpu_backing_cpu_release(held, 0, bytes, SWITCH_GPU_BACKING_WRITE),
			  0);
	});
	while (!__atomic_load_n(&switch_gpu_cpu_sleepers, __ATOMIC_ACQUIRE))
		std::this_thread::yield();
	const uint64_t before = ioLockTakes().load();
	switch_gpu_backing_use use = {other, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction tx = {};
	const auto completion = token(1);
	EXPECT_EQ(switch_gpu_backing_begin_held(&use, 1, nullptr, 0, nullptr, 0, &completion, &tx),
		  0);
	switch_gpu_backing_commit(&tx);
	EXPECT_EQ(ioLockTakes().load() - before, 1u)
		<< "a CPU sleeper elsewhere must not make SubmitJob sweep";
	client.terminate();
	waiter.join();
	EXPECT_EQ(client.refs, 1u);
	EXPECT_EQ(switch_gpu_cpu_sleepers, 0u);
	switch_gpu_backing_release(other);
	switch_gpu_backing_release(held);
}

TEST_F(Backing, ExtendingGpuDirtyBackingCleansOnlyTheNewPages)
{
	const uint64_t pages[] = {next_page += 4096, next_page += 4096};
	auto *allocation = switch_gpu_backing_register(pages, 1, 0, nullptr, nullptr);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(1)), 0);
	auto *extended = switch_gpu_backing_register(pages, 2, 0, nullptr, nullptr);
	ASSERT_EQ(allocation, extended);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(2)), 0);
	ASSERT_EQ(cache.size(), 2u);
	EXPECT_EQ(cache[1].offset, 4096u);
	EXPECT_EQ(cache[1].bytes, 4096u);
	switch_gpu_backing_release(extended);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, RefusedTrapCannotCancelAnotherThreadsPendingLock)
{
	IOUserClient client;
	const uint64_t page = next_page += 4096;
	auto *allocation = switch_gpu_backing_register(&page, 1, 703, nullptr, nullptr);
	ASSERT_EQ(switch_gpu_surface_lock_will(&client, 703, 0), 0);
	std::thread refused([&] {
		switch_gpu_surface_lock_failed(&client, 703, 0);
	});
	refused.join();
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(1)), -16);
	switch_gpu_surface_lock_did(&client, 703, 0);
	switch_gpu_surface_unlock_will(&client, 703, 0);
	switch_gpu_surface_unlock_did(&client, 703, 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(1)), 0);
	EXPECT_EQ(client.refs, 1u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ImmutableExportPreservesPendingProducerWithoutCpuWait)
{
	auto *allocation = backing();
	const auto writer = token(71, 9);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_export_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.value, writer.value);
	EXPECT_EQ(producer.queue, writer.queue);
	EXPECT_EQ(timelines[key(&writer)].completed, 0u);
	EXPECT_EQ(timelines[key(&writer)].refs, 3);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(72)), -16);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096,
						 SWITCH_GPU_BACKING_WRITE |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto reader = token(73);
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &reader, &transaction), 0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	EXPECT_EQ(needed, 1u);
	EXPECT_EQ(dependency.queue, writer.queue);
	switch_gpu_backing_commit(&transaction);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	EXPECT_EQ(timelines[key(&writer)].refs, 2);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(74)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CompletedProducerRemainsIdentifiableAfterReaderPruning)
{
	auto *allocation = backing();
	const auto writer = token(75, 3);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].completed = writer.value;
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(76)), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_export_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.queue, writer.queue);
	EXPECT_EQ(producer.value, writer.value);
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuWriteInvalidatesTheOldExportProducer)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(77)), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	EXPECT_EQ(switch_gpu_backing_export_read(allocation, &producer, &lease),
		  SWITCH_GPU_BACKING_STALE);
	EXPECT_FALSE(lease);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(78)), 0);
	switch_gpu_backing_release(allocation);
}

// An engine reader (VIC, NVJPG, a native surface's export) of what a failed producer wrote is refused with why, an
// engine that cannot tell being the kernel's own failure, and holds nothing.
TEST_F(Backing, AnExportOfWhatAFailedProducerWroteIsRefused)
{
	auto *allocation = backing();
	const auto writer = token(79);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].error = -5;
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = token(5);
	EXPECT_EQ(switch_gpu_backing_export_read(allocation, &producer, &lease),
		  SWITCH_GPU_BACKING_WRITER_FAILED);
	EXPECT_FALSE(lease);
	EXPECT_EQ(producer.engine, 0u);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 0u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ImmutableExportCannotBeDiscountedToAuthorizeAConversionWrite)
{
	auto *allocation = backing();
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(80)), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_export_read(allocation, &producer, &lease), 0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	const auto conversion = token(81);
	EXPECT_EQ(switch_gpu_backing_begin_conversion(&use, 1, &lease.lease, 1, &conversion,
						      &transaction),
		  -22);
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, EngineConversionReservationPreservesPendingGpuDependenciesWithoutCpuWait)
{
	auto *allocation = backing();
	const auto writer = token(82), reader = token(83), conversion = token(84);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, reader), 0);
	const auto cleans = cache.size();
	switch_gpu_cpu_lease *lease = nullptr;
	ASSERT_EQ(switch_gpu_backing_conversion_reserve(allocation, SWITCH_GPU_BACKING_WRITE, 0,
							&lease),
		  0);
	EXPECT_EQ(timelines[key(&writer)].completed, 0u);
	EXPECT_EQ(timelines[key(&reader)].completed, 0u);
	EXPECT_EQ(cache.size(), cleans);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(85)), -16);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	ASSERT_EQ(
		switch_gpu_backing_begin_conversion(&use, 1, &lease, 1, &conversion, &transaction),
		0);
	switch_gpu_backing_token dependencies[2] = {};
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, dependencies, 2, &needed), 0);
	EXPECT_EQ(needed, 2u);
	switch_gpu_backing_commit(&transaction);
	EXPECT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, token(86)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, EngineConversionReservationCannotBypassCpuOwnership)
{
	auto *allocation = backing();
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_cpu_lease *lease = nullptr;
	EXPECT_EQ(switch_gpu_backing_conversion_reserve(allocation, SWITCH_GPU_BACKING_WRITE, 1,
							&lease),
		  -16);
	EXPECT_EQ(lease, nullptr);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 1u);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	ASSERT_EQ(switch_gpu_backing_conversion_reserve(allocation, SWITCH_GPU_BACKING_WRITE, 1,
							&lease),
		  0);
	EXPECT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, EngineConversionReservationGoesOnOverFailedContents)
{
	auto *allocation = backing();
	const auto writer = token(87);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].error = -5;
	switch_gpu_cpu_lease *lease = nullptr;
	EXPECT_EQ(switch_gpu_backing_conversion_reserve(allocation, SWITCH_GPU_BACKING_WRITE, 0,
							&lease),
		  0);
	EXPECT_NE(lease, nullptr);
	EXPECT_EQ(switch_gpu_backing_cpu_release_owned(&lease, 0), 0);
	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	EXPECT_EQ(info.cpu_locks, 0u);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, EngineOnlyReservationStillWaitsAndInvalidatesBeforeCpuExposure)
{
	auto *allocation = backing();
	const auto writer = token(88);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	switch_gpu_cpu_lease *lease = nullptr;
	ASSERT_EQ(switch_gpu_backing_conversion_reserve(allocation, SWITCH_GPU_BACKING_READ, 0,
							&lease),
		  0);
	EXPECT_EQ(timelines[key(&writer)].completed, 0u);
	ASSERT_EQ(
		switch_gpu_backing_cpu_transfer_owned(allocation, &lease, SWITCH_GPU_BACKING_READ),
		0);
	EXPECT_EQ(lease, nullptr);
	EXPECT_EQ(timelines[key(&writer)].completed, writer.value);
	ASSERT_FALSE(cache.empty());
	EXPECT_EQ(cache.back().invalidate, SWITCH_GPU_CACHE_INVALIDATE);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PhysicalSnapshotCleansCpuContentAndExcludesWriters)
{
	auto *allocation = backing(2);
	cache.clear();
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = token(99);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.engine, 0u);
	ASSERT_EQ(cache.size(), 1u);
	EXPECT_EQ(cache[0].invalidate, SWITCH_GPU_CACHE_CLEAN);
	EXPECT_EQ(cache[0].bytes, 8192u);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(99)), -16);
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	cache.clear();
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	EXPECT_TRUE(cache.empty());
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PhysicalSnapshotRetainsPendingWriterWithoutCpuWait)
{
	auto *allocation = backing();
	const auto writer = token(101, 22);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	cache.clear();
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.value, writer.value);
	EXPECT_EQ(producer.queue, writer.queue);
	EXPECT_EQ(timelines[key(&writer)].completed, 0u);
	EXPECT_TRUE(cache.empty());
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PhysicalSnapshotRefusesCpuWritersAndFailedGpuWriters)
{
	auto *allocation = backing();
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	EXPECT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), -16);
	EXPECT_FALSE(lease);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.engine, 0u);
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	const auto writer = token(102);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].error = -5;
	producer = writer;
	EXPECT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease),
		  SWITCH_GPU_BACKING_WRITER_FAILED);
	EXPECT_EQ(producer.engine, 0u);
	EXPECT_FALSE(lease);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, PhysicalSnapshotWaitSleepsOnlyForCpuOwner)
{
	auto *allocation = backing();
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	auto acquire = std::async(std::launch::async, [&] {
		return switch_gpu_backing_snapshot_read_wait(allocation, &producer, &lease);
	});
	EXPECT_EQ(acquire.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(acquire.get(), 0);
	EXPECT_EQ(producer.engine, 0u);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(103)), -16);
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, NativeViewReadPublishesBothAuthorityAndPhysicalLifetime)
{
	auto *logical = backing(), *native = backing();
	const auto producer = token(104, 7, SWITCH_GPU_ENGINE_NVDEC);
	ASSERT_EQ(publish(native, SWITCH_GPU_BACKING_WRITE, producer), 0);
	volatile uint64_t payload = 1, representation = 3;
	switch_gpu_native_surface_view view = {};
	view.logical = logical;
	view.native = native;
	view.payload = {logical, &payload, 1};
	view.representation = {logical, &representation, 3};
	switch_gpu_backing_use uses[2] = {};
	switch_gpu_backing_guard guards[2] = {};
	uint32_t useCount = 0, guardCount = 0;
	ASSERT_EQ(switch_gpu_native_surface_add_read(view, SWITCH_GPU_BACKING_READ, uses, guards, 2,
						     useCount, guardCount),
		  0);
	switch_gpu_backing_transaction transaction = {};
	const auto consumer = token(105);
	ASSERT_EQ(switch_gpu_backing_begin_checked(uses, useCount, guards, guardCount, &consumer,
						   &transaction),
		  0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	ASSERT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	EXPECT_EQ(needed, 1u);
	EXPECT_EQ(dependency.queue, producer.queue);
	switch_gpu_backing_commit(&transaction);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(logical, 0, 4096,
						 SWITCH_GPU_BACKING_WRITE |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(native, 0, 4096,
						 SWITCH_GPU_BACKING_WRITE |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	representation = 4;
	const auto stale = token(106);
	EXPECT_EQ(switch_gpu_backing_begin_checked(uses, useCount, guards, guardCount, &stale,
						   &transaction),
		  SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(timelines[key(&stale)].refs, 0);
	switch_gpu_backing_release(logical);
	switch_gpu_backing_release(native);
}

TEST_F(Backing, PitchProxyRequiresItsGenerationAndNeverAuthorizesWrites)
{
	auto *logical = backing();
	volatile uint64_t representation = 4;
	switch_gpu_native_surface_view view = {};
	view.logical = view.native = logical;
	view.representation = {logical, &representation, 4};
	switch_gpu_backing_use uses[2] = {};
	switch_gpu_backing_guard guards[2] = {};
	uint32_t useCount = 0, guardCount = 0;
	EXPECT_EQ(switch_gpu_native_surface_add_read(view, SWITCH_GPU_BACKING_WRITE, uses, guards,
						     2, useCount, guardCount),
		  -22);
	EXPECT_EQ(useCount, 0u);
	EXPECT_EQ(guardCount, 0u);
	EXPECT_EQ(switch_gpu_native_surface_add_read(view, SWITCH_GPU_BACKING_READ, uses, guards, 1,
						     useCount, guardCount),
		  -28);
	EXPECT_EQ(useCount, 0u);
	EXPECT_EQ(guardCount, 0u);
	ASSERT_EQ(switch_gpu_native_surface_add_read(view, SWITCH_GPU_BACKING_READ, uses, guards, 2,
						     useCount, guardCount),
		  0);
	EXPECT_EQ(guardCount, 1u);
	representation = 5;
	switch_gpu_backing_transaction transaction = {};
	const auto consumer = token(107);
	EXPECT_EQ(switch_gpu_backing_begin_checked(uses, useCount, guards, guardCount, &consumer,
						   &transaction),
		  SWITCH_GPU_BACKING_STALE);
	switch_gpu_backing_release(logical);
}

TEST_F(Backing, WritableNativeViewAuthorizesWritesOnNativeAndGuardsLogical)
{
	auto *logical = backing(), *native = backing();
	volatile uint64_t payload = 1, representation = 5;
	switch_gpu_native_surface_view view = {};
	view.logical = logical;
	view.native = native;
	view.payload = {logical, &payload, 1};
	view.representation = {logical, &representation, 5};
	switch_gpu_backing_use uses[2] = {};
	switch_gpu_backing_guard guards[2] = {};
	uint32_t useCount = 0, guardCount = 0;
	EXPECT_EQ(switch_gpu_native_surface_add_use(view, true, SWITCH_GPU_BACKING_WRITE, uses,
						    guards, 2, useCount, guardCount),
		  -22);
	ASSERT_EQ(switch_gpu_native_surface_add_use(view, false, SWITCH_GPU_BACKING_WRITE, uses,
						    guards, 2, useCount, guardCount),
		  0);
	EXPECT_EQ(useCount, 2u);
	EXPECT_EQ(guardCount, 2u);
	EXPECT_EQ(uses[0].backing, native);
	EXPECT_EQ(uses[0].access, uint32_t(SWITCH_GPU_BACKING_WRITE));
	EXPECT_EQ(uses[1].backing, logical);
	EXPECT_EQ(uses[1].access, uint32_t(SWITCH_GPU_BACKING_READ));
	switch_gpu_backing_transaction transaction = {};
	const auto writer = token(108);
	ASSERT_EQ(switch_gpu_backing_begin_checked(uses, useCount, guards, guardCount, &writer,
						   &transaction),
		  0);
	switch_gpu_backing_commit(&transaction);
	const auto reader = token(109, 1, SWITCH_GPU_ENGINE_VIC);
	switch_gpu_backing_use readUse = {native, SWITCH_GPU_BACKING_READ, 0};
	ASSERT_EQ(switch_gpu_backing_begin(&readUse, 1, &reader, &transaction), 0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	ASSERT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	EXPECT_EQ(needed, 1u);
	EXPECT_EQ(dependency.value, writer.value);
	switch_gpu_backing_abort(&transaction);
	complete(writer);
	switch_gpu_backing_release(logical);
	switch_gpu_backing_release(native);
}

namespace
{
bool hostAcquire(switch_gpu_backing *allocation, switch_gpu_backing_token completion)
{
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction{};
	EXPECT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
	const bool needed = transaction.host_written;
	switch_gpu_backing_commit(&transaction);
	return needed;
}

void installVisibility()
{
	const switch_gpu_backing_visibility ops = {external_status, external_wait};
	const int result = switch_gpu_backing_register_visibility(SWITCH_GPU_ENGINE_GM20B, &ops);
	ASSERT_TRUE(result == 0 || result == -16);
}
}

TEST_F(Backing, InitialHostEpochWaitsForTheFirstSuccessfulAcquireEvenWithNewerWorkQueued)
{
	auto *allocation = backing();
	const auto first = token(301, 1), second = token(301, 2), third = token(301, 3);
	EXPECT_TRUE(hostAcquire(allocation, first));
	EXPECT_TRUE(hostAcquire(allocation, second));
	timelines[key(&first)].completed = 1;
	EXPECT_FALSE(hostAcquire(allocation, third));
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuCleanPublicationStillRequiresANewGpuAcquire)
{
	auto *allocation = backing();
	const auto first = token(302, 1);
	EXPECT_TRUE(hostAcquire(allocation, first));
	timelines[key(&first)].completed = 1;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	EXPECT_TRUE(hostAcquire(allocation, token(302, 2)));
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ExternalEngineWriterRequiresGpuCacheAcquire)
{
	auto *allocation = backing();
	const auto first = token(303, 1), vic = token(304, 1, SWITCH_GPU_ENGINE_VIC);
	EXPECT_TRUE(hostAcquire(allocation, first));
	timelines[key(&first)].completed = 1;
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, vic), 0);
	timelines[key(&vic)].completed = 1;
	EXPECT_TRUE(hostAcquire(allocation, token(303, 2)));
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, FailedHostAcquireDoesNotAcknowledgeTheMemoryEpoch)
{
	auto *allocation = backing();
	const auto first = token(305, 1);
	EXPECT_TRUE(hostAcquire(allocation, first));
	timelines[key(&first)].error = -5;
	EXPECT_TRUE(hostAcquire(allocation, token(306, 1)));
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuAvoidSyncRejectsExecutedButNotExternallyVisibleWritesWithoutLeaking)
{
	installVisibility();
	auto *allocation = backing();
	const auto writer = token(307, 1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].completed = 1;
	external_completed[key(&writer)] = 0;
	EXPECT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096,
						 SWITCH_GPU_BACKING_READ |
							 SWITCH_GPU_BACKING_CPU_AVOID_SYNC),
		  -16);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(308)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, CpuReadPromotesVisibilityBeforeInvalidating)
{
	installVisibility();
	auto *allocation = backing();
	const auto writer = token(309, 1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].completed = 1;
	external_completed[key(&writer)] = 0;
	const auto before = external_waits;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(external_waits, before + 1);
	ASSERT_FALSE(cache.empty());
	EXPECT_EQ(cache.back().invalidate, SWITCH_GPU_CACHE_INVALIDATE);
	EXPECT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, AKernelCpuMoveWaitsForExecutedInternalWritesWithoutTakingOwnership)
{
	installVisibility();
	auto *allocation = backing();
	const auto writer = token(312, 1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].completed = 1;
	external_completed[key(&writer)] = 0;
	const auto before = external_waits;
	EXPECT_EQ(switch_gpu_backing_wait_visible(allocation), 0);
	EXPECT_EQ(external_waits, before + 1);
	EXPECT_EQ(switch_gpu_backing_wait_visible(allocation), 0);
	EXPECT_EQ(external_waits, before + 1);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(313)), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, VicDependsOnExecutedInternalGpuWritesUntilExternalVisibility)
{
	installVisibility();
	auto *allocation = backing();
	const auto writer = token(310, 1), vic = token(311, 1, SWITCH_GPU_ENGINE_VIC);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, writer), 0);
	timelines[key(&writer)].completed = 1;
	external_completed[key(&writer)] = 0;
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_READ, 0};
	switch_gpu_backing_transaction transaction{};
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &vic, &transaction), 0);
	switch_gpu_backing_token dependency{};
	uint32_t count = 0;
	ASSERT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &count), 0);
	ASSERT_EQ(count, 1u);
	EXPECT_EQ(dependency.queue, writer.queue);
	switch_gpu_backing_abort(&transaction);
	switch_gpu_backing_release(allocation);
}

// NVDEC's surface recycling (SwitchNVDECOutput.cpp) reuses a buffer in place when only engines its job dependencies
// order still use it, and replaces it while a CPU owner (an export's lease) holds it: this names both without waiting.
TEST_F(Backing, PendingNamesTheEnginesAUseWouldFollowAndTheCpuOwners)
{
	auto *allocation = backing();
	uint32_t engines = ~0u, owners = ~0u;
	ASSERT_EQ(
		switch_gpu_backing_pending(allocation, SWITCH_GPU_BACKING_WRITE, &engines, &owners),
		0);
	EXPECT_EQ(engines, 0u);
	EXPECT_EQ(owners, 0u);
	const auto decode = token(4, 1, SWITCH_GPU_ENGINE_NVDEC);
	const auto present = token(5, 1, SWITCH_GPU_ENGINE_VIC);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, decode), 0);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_READ, present), 0);
	ASSERT_EQ(
		switch_gpu_backing_pending(allocation, SWITCH_GPU_BACKING_WRITE, &engines, &owners),
		0);
	EXPECT_EQ(engines, (1u << SWITCH_GPU_ENGINE_NVDEC) | (1u << SWITCH_GPU_ENGINE_VIC));
	ASSERT_EQ(
		switch_gpu_backing_pending(allocation, SWITCH_GPU_BACKING_READ, &engines, &owners),
		0);
	EXPECT_EQ(engines, 1u << SWITCH_GPU_ENGINE_NVDEC) << "a reader follows writers only";
	complete(decode);
	complete(present);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	ASSERT_EQ(
		switch_gpu_backing_pending(allocation, SWITCH_GPU_BACKING_WRITE, &engines, &owners),
		0);
	EXPECT_EQ(engines, 0u);
	EXPECT_EQ(owners, 1u);
	EXPECT_EQ(switch_gpu_backing_pending(allocation, SWITCH_GPU_BACKING_CPU_AVOID_SYNC,
					     &engines, &owners),
		  -22);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	switch_gpu_backing_release(allocation);
}

// A frame written by two channels: the display's snapshot names the later writer alone (the token its present or
// watch waits for), and that writer's own job acquires the earlier one on the GPU, so its completion stands for both;
// the flip can never come between them.
TEST_F(Backing, TheDisplaysProducerIsTheLastWriterAndFollowsEveryEarlierOne)
{
	auto *allocation = backing();
	const auto first = token(85, 4), last = token(86, 6);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, first), 0);
	switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &last, &transaction), 0);
	switch_gpu_backing_token dependency = {};
	uint32_t needed = 0;
	EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, &dependency, 1, &needed), 0);
	ASSERT_EQ(needed, 1u);
	EXPECT_EQ(dependency.queue, first.queue);
	EXPECT_EQ(dependency.value, first.value);
	switch_gpu_backing_commit(&transaction);
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	EXPECT_EQ(producer.queue, last.queue);
	EXPECT_EQ(producer.value, last.value);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	switch_gpu_backing_release(allocation);
}

TEST_F(Backing, ParkableChecksExclusivityAndBusyState)
{
	EXPECT_EQ(switch_gpu_backing_parkable(nullptr), -95);

	auto *allocation = backing();
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), 0);

	switch_gpu_backing_retain(allocation);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -16);
	switch_gpu_backing_release(allocation);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), 0);

	switch_gpu_backing_scanout(allocation, 1);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -16);
	switch_gpu_backing_scanout(allocation, 0);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), 0);

	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -16);
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_READ), 0);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), 0);

	const auto job = token(91, 1);
	ASSERT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, job), 0);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -16);
	complete(job);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), 0);

	switch_gpu_backing_info info = {};
	switch_gpu_backing_describe(allocation, &info);
	auto *found = switch_gpu_backing_find_pa(info.pages[0]);
	ASSERT_EQ(found, allocation);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -95);
	switch_gpu_backing_release(found);
	EXPECT_EQ(switch_gpu_backing_parkable(allocation), -95);
	switch_gpu_backing_release(allocation);

	const uint64_t surfPage = next_page += 4096;
	auto *surf = switch_gpu_backing_register(&surfPage, 1, 77u, nullptr, nullptr);
	ASSERT_NE(surf, nullptr);
	EXPECT_EQ(switch_gpu_backing_parkable(surf), -95);
	switch_gpu_backing_release(surf);
}

// A display scanning one surface frame after frame snapshots its backing every frame: the snapshot takes the lease the
// last one gave back, a refused snapshot keeps it, and the lease goes with the backing.
TEST_F(Backing, ARepeatSnapshotTakesNoNewLeaseAndTheLeaseGoesWithItsBacking)
{
	struct Allocations {
		~Allocations()
		{
			failAllocation() = false;
		}
	} allocations;

	const long leasesBefore = ioLive<switch_gpu_cpu_lease>();
	auto *allocation = backing();
	switch_gpu_snapshot_lease lease = {};
	switch_gpu_backing_token producer = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	ASSERT_EQ(switch_gpu_backing_cpu_acquire(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	failAllocation() = true;
	EXPECT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), -16);
	failAllocation() = false;
	ASSERT_EQ(switch_gpu_backing_cpu_release(allocation, 0, 4096, SWITCH_GPU_BACKING_WRITE), 0);
	failAllocation() = true;
	for (int frame = 0; frame < 3; ++frame) {
		ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), 0)
			<< "frame " << frame << " allocated its lease";
		ASSERT_EQ(switch_gpu_backing_snapshot_release(&lease), 0);
	}
	failAllocation() = false;
	switch_gpu_backing_release(allocation);
	do {
		retirement_scheduled = false;
		switch_gpu_backing_retire();
	} while (retirement_scheduled);
	EXPECT_EQ(ioLive<switch_gpu_cpu_lease>(), leasesBefore) << "a lease outlived its backing";
}

// The display's own order: a warm slot snapshots its surface while it still holds the previous frame's lease, then
// releases that one. Two leases are made once; after that they take turns.
TEST_F(Backing, ASnapshotTakenWhileThePreviousFrameIsHeldMakesTwoLeasesOnly)
{
	struct Allocations {
		~Allocations()
		{
			failAllocation() = false;
		}
	} allocations;

	auto *allocation = backing();
	switch_gpu_backing_token producer = {};
	switch_gpu_snapshot_lease shown = {}, next = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &shown), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &next), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&shown), 0);
	shown = next;
	failAllocation() = true;
	for (int frame = 0; frame < 3; ++frame) {
		ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &next), 0)
			<< "frame " << frame << " allocated its lease";
		ASSERT_EQ(switch_gpu_backing_snapshot_release(&shown), 0);
		shown = next;
	}
	failAllocation() = false;
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&shown), 0);
	switch_gpu_backing_release(allocation);
}

// A stale copy of a snapshot lease: its storage went back to the backing, and the next snapshot took it. Releasing the
// copy finds another generation and releases nothing, and the real holder's release still works.
TEST_F(Backing, AStaleSnapshotLeaseReleasesNothingWhenItsStorageServesAnotherHolder)
{
	auto *allocation = backing();
	switch_gpu_backing_token producer = {};
	switch_gpu_snapshot_lease first = {}, second = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &first), 0);
	const switch_gpu_snapshot_lease stale = first;
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&first), 0);
	EXPECT_FALSE(first);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &second), 0);
	ASSERT_EQ(second.lease, stale.lease) << "the second snapshot did not reuse the storage";
	switch_gpu_snapshot_lease copy = stale;
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&copy), -22);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(120)), -16)
		<< "the stale release let a writer past the real holder's read";
	switch_gpu_cpu_lease *raw = second.lease;
	EXPECT_EQ(switch_gpu_backing_cpu_release_owned(&raw, 0), -22)
		<< "a snapshot lease released without its generation";
	EXPECT_EQ(switch_gpu_backing_snapshot_release(&second), 0);
	EXPECT_EQ(publish(allocation, SWITCH_GPU_BACKING_WRITE, token(121)), 0);
	switch_gpu_backing_release(allocation);
}

// Only snapshot storage is reused: a CPU lease's storage is freed at its release, as before, so a stale copy of one
// can never name a live snapshot.
TEST_F(Backing, ACpuLeasesStorageIsNeverGivenToTheNextSnapshot)
{
	struct Allocations {
		~Allocations()
		{
			failAllocation() = false;
		}
	} allocations;

	auto *allocation = backing();
	switch_gpu_cpu_lease *owned = nullptr;
	ASSERT_EQ(switch_gpu_backing_cpu_acquire_owned(
			  allocation, 0, 4096,
			  SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_CPU_NO_CACHE, &owned),
		  0);
	ASSERT_EQ(switch_gpu_backing_cpu_release_owned(&owned, 0), 0);
	failAllocation() = true;
	switch_gpu_backing_token producer = {};
	switch_gpu_snapshot_lease lease = {};
	EXPECT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &lease), -12);
	failAllocation() = false;
	switch_gpu_backing_release(allocation);
}

// A backing never issues one generation twice: not to two snapshots held at once, and not to storage freed and
// allocated again at the same address (here a spare displaced by a second release and freed), which a stale copy of
// the first holder's handle could otherwise match.
TEST_F(Backing, NoTwoSnapshotLeasesOfABackingShareAGeneration)
{
	auto *allocation = backing();
	switch_gpu_backing_token producer = {};
	switch_gpu_snapshot_lease first = {}, second = {}, third = {};
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &first), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &second), 0);
	EXPECT_NE(first.generation, second.generation) << "two snapshots held at once";
	const uint64_t firstGeneration = first.generation, secondGeneration = second.generation;
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&first), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&second), 0);
	ASSERT_EQ(switch_gpu_backing_snapshot_read(allocation, &producer, &third), 0);
	EXPECT_NE(third.generation, firstGeneration);
	EXPECT_NE(third.generation, secondGeneration);
	ASSERT_EQ(switch_gpu_backing_snapshot_release(&third), 0);
	switch_gpu_backing_release(allocation);
}
