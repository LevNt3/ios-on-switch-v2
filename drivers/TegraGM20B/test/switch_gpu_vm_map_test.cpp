// SPDX-License-Identifier: MIT
#include "switch_gpu_vm_map_stubs.h"

class VmMap : public testing::Test
{
protected:
	tgm_vm a{}, b{};
	tgm_mem memory{};
	std::vector<u64> pages;

	void SetUp() override
	{
		for (unsigned i = 0; i < 256; ++i)
			tgm_gpu.mmu.kind[i] = u8(i);
		a.owner = &a;
		b.owner = &b;
		a.vmm.id = 1;
		b.vmm.id = 2;
		tgm_tlb_space_init(&a.tlb);
		tgm_tlb_space_init(&b.tlb);
		pages.resize(35);
		for (unsigned i = 0; i < pages.size(); ++i)
			pages[i] = 0x80000000 + i * PAGE_SIZE;
		memory = {{12, pages.size() * PAGE_SIZE},
			  pages.size() * PAGE_SIZE,
			  12,
			  pages.data(),
			  u32(pages.size()),
			  nullptr,
			  false};
		calls.clear();
		mapHook = {};
		failGet = failMap = -1;
		getCount = mapCount = invalidations = constructors = flushes = 0;
		batchBegins = batchEnds = batchFlushes = batchDepth = 0;
		onBatchFlush = {};
		gateInside = gateWaiting = 0;
		gateShut = false;
		statsOn = 0;
		mappedSmall = mappedBig = mappedCould = 0;
		logged = 0;
		ctorRefuses = 0;
	}

	void TearDown() override
	{
		EXPECT_EQ(gateInside, 0u);
		EXPECT_FALSE(ordered.active(owner()));
		while (memory.big_views) {
			auto *view = memory.big_views;
			memory.big_views = view->next;
			free(view);
		}
		for (void *node : a.kmaps.nodes)
			free(node);
	}

	int map(tgm_vm &vm, switch_gpu_mapping **result)
	{
		return switch_gpu_vm_map(&vm, 0x40000000, memory.bytes, &memory, 0, 0, 0, result);
	}
};

TEST_F(VmMap, MixedPagesUsePreparedViewsAndRetireGpuOrdered)
{
	mem_prepare_big_views(&memory);
	ASSERT_EQ(constructors, 1);
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	ASSERT_EQ(mapping->count, 2u);
	EXPECT_EQ(mapping->entries[0].shift, 16);
	EXPECT_EQ(mapping->entries[1].shift, 12);
	EXPECT_EQ(constructors, 1);
	EXPECT_EQ(a.tlb.gen, 2u);
	EXPECT_EQ(a.tlb.unmap_gen, 0u);
	for (const auto &call : calls)
		EXPECT_TRUE(call.deferred);
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 1u);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_EQ(a.tlb.unmap_gen, 1u);
	ASSERT_EQ(calls.size(), 8u);
	for (size_t i = 4; i < calls.size(); ++i)
		EXPECT_TRUE(calls[i].deferred);
}

TEST_F(VmMap, MissingBigViewFallsBackWithoutConstructorInMap)
{
	memory.big_views_ready = true;
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	ASSERT_EQ(mapping->count, 2u);
	EXPECT_EQ(mapping->entries[0].shift, 12);
	EXPECT_EQ(constructors, 0);
	switch_gpu_vm_unmap(&a, &mapping);
}

// Debug kernels: a 128 KiB run no big view covers goes to 4 KiB PTEs, and the maps line counts it as could-have-mapped
// (25 Nov: every line read 0 there, which hid whether a 4 KiB window lacked aligned runs or only views)
TEST_F(VmMap, ADemotedRunIsCountedAsCouldHaveMapped)
{
	statsOn = 1;
	memory.big_views_ready = true;
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	EXPECT_EQ(mappedBig, 0u);
	EXPECT_EQ(mappedSmall, memory.bytes);
	EXPECT_EQ(mappedCould, 32 * PAGE_SIZE) << "the 128 KiB run its pages have";
	EXPECT_EQ(logged, 1u);
	switch_gpu_vm_unmap(&a, &mapping);
	ASSERT_EQ(map(a, &mapping), 0);
	EXPECT_EQ(logged, 1u) << "once per boot";
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, ARunWithItsViewIsNotCountedAsDemoted)
{
	statsOn = 1;
	mem_prepare_big_views(&memory);
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	EXPECT_EQ(mappedBig, 32 * PAGE_SIZE);
	EXPECT_EQ(mappedSmall, 3 * PAGE_SIZE);
	EXPECT_EQ(mappedCould, 0u) << "the 3 pages past the run have no 128 KiB run";
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, ARefusedViewConstructorIsKeptForTheDemotionLine)
{
	statsOn = 1;
	ctorRefuses = 12;
	mem_prepare_big_views(&memory);
	EXPECT_EQ(memory.big_views, nullptr);
	EXPECT_EQ(__atomic_load_n(&big_view_refused, __ATOMIC_RELAXED), -12);
}

TEST_F(VmMap, FailedMapRollsBackEveryReservationGpuOrdered)
{
	mem_prepare_big_views(&memory);
	failMap = 1;
	switch_gpu_mapping *mapping = nullptr;
	EXPECT_EQ(map(a, &mapping), -5);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_EQ(a.tlb.gen, 1u);
	EXPECT_EQ(a.tlb.unmap_gen, 1u);
	ASSERT_EQ(calls.size(), 8u);
	for (size_t i = 4; i < calls.size(); ++i)
		EXPECT_TRUE(calls[i].deferred);
	EXPECT_EQ(calls[4].operation, 'u');
	EXPECT_EQ(calls[6].operation, 'u');
}

TEST_F(VmMap, FailedGetRetiresPrefixAndMarksUnmapTlbGeneration)
{
	mem_prepare_big_views(&memory);
	failGet = 1;
	switch_gpu_mapping *mapping = nullptr;
	EXPECT_EQ(map(a, &mapping), -12);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_EQ(invalidations, 0);
	EXPECT_EQ(a.tlb.gen, 1u);
	EXPECT_EQ(a.tlb.unmap_gen, 1u);
	ASSERT_EQ(calls.size(), 5u);
	EXPECT_EQ(calls[3].operation, 'u');
	EXPECT_TRUE(calls[3].deferred);
	EXPECT_EQ(calls[4].operation, 'p');
	EXPECT_TRUE(calls[4].deferred);
}

TEST_F(VmMap, IndependentAddressSpacesMapWhileOneIsBlocked)
{
	memory.big_views_ready = true;
	std::promise<void> entered, leave;
	auto leaveFuture = leave.get_future().share();
	std::atomic<bool> first = true;
	mapHook = [&](unsigned vm) {
		if (vm == 1 && first.exchange(false)) {
			entered.set_value();
			leaveFuture.wait();
		}
	};
	switch_gpu_mapping *firstMap = nullptr, *secondMap = nullptr;
	auto one = std::async(std::launch::async, [&] {
		return map(a, &firstMap);
	});
	entered.get_future().wait();
	auto two = std::async(std::launch::async, [&] {
		return map(b, &secondMap);
	});
	EXPECT_EQ(two.wait_for(std::chrono::seconds(1)), std::future_status::ready);
	leave.set_value();
	EXPECT_EQ(one.get(), 0);
	EXPECT_EQ(two.get(), 0);
	for (const auto &call : calls)
		EXPECT_TRUE(call.deferred);
	switch_gpu_vm_unmap(&a, &firstMap);
	switch_gpu_vm_unmap(&b, &secondMap);
}

TEST_F(VmMap, SameAddressSpaceSerializesWholeMappingBatch)
{
	memory.big_views_ready = true;
	std::promise<void> entered, leave;
	auto leaveFuture = leave.get_future().share();
	std::atomic<bool> first = true;
	mapHook = [&](unsigned) {
		if (first.exchange(false)) {
			entered.set_value();
			leaveFuture.wait();
		}
	};
	switch_gpu_mapping *firstMap = nullptr, *secondMap = nullptr;
	auto one = std::async(std::launch::async, [&] {
		return map(a, &firstMap);
	});
	entered.get_future().wait();
	auto two = std::async(std::launch::async, [&] {
		return map(a, &secondMap);
	});
	EXPECT_EQ(two.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
	leave.set_value();
	EXPECT_EQ(one.get(), 0);
	EXPECT_EQ(two.get(), 0);
	switch_gpu_vm_unmap(&a, &firstMap);
	switch_gpu_vm_unmap(&a, &secondMap);
}

TEST_F(VmMap, ClosedSleepGateDoesNotHoldAddressSpaceMutex)
{
	gateShut = true;
	std::promise<void> launched;
	auto one = std::async(std::launch::async, [&] {
		launched.set_value();
		return tgm_vm_unmap(&a, 0x40000000, 4096);
	});
	launched.get_future().wait();
	EXPECT_EQ(one.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
	EXPECT_TRUE(mutex_available(&a.map_lock));
	{
		std::lock_guard held(gateMutex);
		gateShut = false;
		gateCv.notify_all();
	}
	EXPECT_EQ(one.get(), 0);
}

TEST_F(VmMap, OrdinaryAndKernelMappingsKeepSynchronousVisibility)
{
	u8 shift = 0;
	ASSERT_EQ(tgm_vm_map(&a, 0x40000000, 4096, &memory, 0, 0, 0), 0);
	EXPECT_FALSE(calls.back().deferred);
	ASSERT_EQ(tgm_vm_map_ordered(&a, 0x40001000, 4096, &memory, 4096, 0, 0, &shift), 0);
	EXPECT_EQ(shift, 12);
	EXPECT_TRUE(calls.back().deferred);
	u64 va = 0;
	ASSERT_EQ(tgm_vm_kmap(&a, &memory, 4096, &va), 0);
	EXPECT_EQ(va, TGM_KERNEL_VA);
	EXPECT_FALSE(calls.back().deferred);
	EXPECT_EQ(a.kmaps.nodes.size(), 1u);
}

TEST_F(VmMap, KmapRawBatchesInstobjFlushOutsideMapLockInsideGate)
{
	bool mapBatchActive = false;
	mapHook = [&](unsigned) {
		mapBatchActive = batchDepth > 0u;
	};
	bool flushUnlocked = false;
	bool flushInGate = false;
	onBatchFlush = [&] {
		flushUnlocked = mutex_available(&a.map_lock);
		flushInGate = gateDepth > 0u;
	};
	u64 va = 0;
	ASSERT_EQ(tgm_vm_kmap(&a, &memory, 4096, &va), 0);
	EXPECT_TRUE(mapBatchActive);
	EXPECT_EQ(batchBegins, 1u);
	EXPECT_EQ(batchEnds, 1u);
	EXPECT_EQ(batchFlushes, 1u);
	EXPECT_EQ(batchDepth, 0u);
	EXPECT_TRUE(flushUnlocked);
	EXPECT_TRUE(flushInGate);
}

TEST_F(VmMap, PhysicalInteriorUsesItsOwnBigViewOffset)
{
	pages.resize(48);
	for (unsigned i = 0; i < pages.size(); ++i)
		pages[i] = 0x80008000 + i * PAGE_SIZE;
	memory.pages = pages.data();
	memory.npages = u32(pages.size());
	memory.bytes = pages.size() * PAGE_SIZE;
	memory.mem.bytes = memory.bytes;
	mem_prepare_big_views(&memory);
	ASSERT_NE(memory.big_views, nullptr);
	EXPECT_EQ(memory.big_views->offset, 8 * PAGE_SIZE);
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 40 * PAGE_SIZE, &memory, 8 * PAGE_SIZE, 0, 0,
				    &mapping),
		  0);
	ASSERT_EQ(mapping->count, 2u);
	EXPECT_EQ(mapping->entries[0].shift, 16);
	ASSERT_EQ(calls.size(), 4u);
	EXPECT_EQ(calls[1].offset, 0u);
	EXPECT_EQ(calls[3].offset, 40 * PAGE_SIZE);
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, CompressedAliasesInDifferentSpacesUseOnlyCanonicalMemory)
{
	memory.page = memory.mem.shift = 16;
	memory.bytes = memory.mem.bytes = 16 * PAGE_SIZE;
	memory.npages = 16;
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	mem_prepare_big_views(&memory);
	EXPECT_EQ(memory.big_views, nullptr);
	EXPECT_EQ(constructors, 0);
	switch_gpu_mapping *one = nullptr, *two = nullptr;
	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, &one), 0);
	ASSERT_EQ(switch_gpu_vm_map(&b, 0x60000000, memory.bytes, &memory, 0, 0x42, 0, &two), 0);
	unsigned maps = 0;
	for (const auto &call : calls) {
		if (call.operation == 'm') {
			EXPECT_EQ(call.memory, &memory.mem);
			EXPECT_EQ(call.shift, 16);
			++maps;
		}
	}
	EXPECT_EQ(maps, 2u);
	switch_gpu_vm_unmap(&a, &one);
	switch_gpu_vm_unmap(&b, &two);
}

TEST_F(VmMap, PreparedUncompressedBigViewCannotBecomeIndependentCompressionAuthority)
{
	mem_prepare_big_views(&memory);
	ASSERT_NE(memory.big_views, nullptr);
	ASSERT_EQ(memory.big_views->mem.shift, 16);
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	switch_gpu_mapping *mapping = nullptr;
	EXPECT_EQ(switch_gpu_vm_map(&a, 0x40000000, 16 * PAGE_SIZE, &memory, 0, 0x42, 0, &mapping),
		  -EINVAL);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_TRUE(calls.empty());
}

// MapVolatile of a block-linear kind (uncompressed) maps, in 64 KiB PTEs where its pages allow, each PTE volatile with
// its kind; was refused for any nonzero kind.
TEST_F(VmMap, VolatileMapOfAnUncompressedKindMaps)
{
	mem_prepare_big_views(&memory);
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, memory.bytes, &memory, 0, 0xfe, 0, 1,
					     &mapping),
		  0);
	ASSERT_EQ(mapping->count, 2u);
	EXPECT_EQ(mapping->entries[0].shift, 16);
	unsigned maps = 0;
	for (const auto &call : calls)
		if (call.operation == 'm') {
			EXPECT_EQ(call.vol, 1u);
			EXPECT_EQ(call.kind, 0xfeu);
			++maps;
		}
	EXPECT_EQ(maps, 2u);
	switch_gpu_vm_unmap(&a, &mapping);
}

// A compressible kind compresses through the L2, which a volatile map bypasses: refused now and when installed later.
TEST_F(VmMap, VolatileCompressedKindIsRefusedNowAndAtInstall)
{
	memory.page = memory.mem.shift = 16;
	memory.bytes = memory.mem.bytes = 16 * PAGE_SIZE;
	memory.npages = 16;
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	switch_gpu_mapping *mapping = nullptr;
	EXPECT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, 1,
					     &mapping),
		  -EINVAL);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_FALSE(switch_gpu_vm_volatile_kind_ok(0x42, 1));
	EXPECT_TRUE(switch_gpu_vm_volatile_kind_ok(0x42, 0));
	EXPECT_TRUE(switch_gpu_vm_volatile_kind_ok(0xfe, 1));
	ASSERT_EQ(switch_gpu_vm_prepare(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, &mapping),
		  0);
	EXPECT_EQ(switch_gpu_vm_install(&a, mapping, &memory, 0x42, 0, 1), -EINVAL);
	EXPECT_TRUE(switch_gpu_mapping_pending(mapping));
	EXPECT_TRUE(calls.empty());
	free(mapping);
}

TEST_F(VmMap, RawMapRefusesVolatileCompressedKindAndMapsNonVolatileAtBigShift)
{
	memory.page = memory.mem.shift = 16;
	memory.bytes = memory.mem.bytes = 16 * PAGE_SIZE;
	memory.npages = 16;
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	u8 shift = 0;
	EXPECT_EQ(tgm_vm_map_raw(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, 1, 0, &shift),
		  -EINVAL);
	EXPECT_TRUE(calls.empty());
	EXPECT_EQ(tgm_vm_map_raw(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, 0, 0, &shift),
		  0);
	EXPECT_EQ(shift, 16u);
	ASSERT_EQ(calls.size(), 2u);
	EXPECT_EQ(calls[1].operation, 'm');
	EXPECT_EQ(calls[1].vol, 0u);
	EXPECT_EQ(calls[1].kind, 0x42u);
	EXPECT_EQ(calls[1].shift, 16u);
}

// A refilled spare's pages (SwitchGpuSpares.h switch_gpu_spare_layout): 128 KiB units anywhere in memory, each aligned,
// then a tail of single pages. Each unit maps as two 64 KiB PTEs, the tail in 4 KiB ones.
TEST_F(VmMap, ASparesUnitsMapAsBigPages)
{
	pages.clear();
	const u64 units[] = {0x1a0000000, 0x81000000, 0x123c0000};
	for (const u64 unit : units)
		for (unsigned i = 0; i < 32; ++i)
			pages.push_back(unit + i * PAGE_SIZE);
	for (unsigned i = 0; i < 16; ++i)
		pages.push_back(0x70000000 + i * 3 * PAGE_SIZE);
	memory = {{12, pages.size() * PAGE_SIZE},
		  pages.size() * PAGE_SIZE,
		  12,
		  pages.data(),
		  u32(pages.size()),
		  nullptr,
		  false};
	mem_prepare_big_views(&memory);
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	u64 big = 0, small = 0;
	for (u32 i = 0; i < mapping->count; ++i)
		(mapping->entries[i].shift == 16 ? big : small) += mapping->entries[i].bytes;
	EXPECT_EQ(big, 3 * (128ULL << 10));
	EXPECT_EQ(small, 16 * PAGE_SIZE);
	switch_gpu_vm_unmap(&a, &mapping);
}

// A sub-range Unmap or Map of one binding takes only that range: PTEs outside it keep their values.
TEST_F(VmMap, SplitOfA4KRunKeepsEveryPteOutsideTheRange)
{
	switch_gpu_mapping *mapping = nullptr, *below = nullptr, *taken = nullptr, *above = nullptr;
	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 8 * PAGE_SIZE, &memory, 0, 0, 0, &mapping), 0);
	ASSERT_EQ(mapping->count, 1u);
	calls.clear();
	ASSERT_EQ(switch_gpu_vm_split(&a, &mapping, &memory, 0, 0, 0, 0x40002000, 0x2000, &below,
				      &taken, &above),
		  0);
	EXPECT_EQ(mapping, nullptr);
	EXPECT_TRUE(calls.empty());
	u64 va = 0, bytes = 0;
	ASSERT_EQ(switch_gpu_mapping_span(below, &va, &bytes), 0);
	EXPECT_EQ(va, 0x40000000u);
	EXPECT_EQ(bytes, 0x2000u);
	ASSERT_EQ(switch_gpu_mapping_span(above, &va, &bytes), 0);
	EXPECT_EQ(va, 0x40004000u);
	EXPECT_EQ(bytes, 0x4000u);
	EXPECT_EQ(above->entries[0].offset, 0x4000u);
	switch_gpu_vm_unmap(&a, &taken);
	ASSERT_EQ(calls.size(), 2u);
	EXPECT_EQ(calls[0].operation, 'u');
	EXPECT_EQ(calls[0].va, 0x40002000u);
	EXPECT_EQ(calls[0].bytes, 0x2000u);
	EXPECT_EQ(calls[1].operation, 'p');
	EXPECT_EQ(calls[1].bytes, 0x2000u);
	switch_gpu_vm_unmap(&a, &below);
	switch_gpu_vm_unmap(&a, &above);
}

// A cut 128 KiB page keeps its PTE, whole, with the range's part; what stays outside the range comes back pending as
// 4 KiB entries, mapped (same pages, same kind) only by switch_gpu_vm_install once that PTE is gone.
TEST_F(VmMap, CutBigPageKeepsItsPteUntilRetirementAndItsRestWaitsForInstall)
{
	mem_prepare_big_views(&memory);
	switch_gpu_mapping *mapping = nullptr, *below = nullptr, *taken = nullptr, *above = nullptr;
	ASSERT_EQ(map(a, &mapping), 0);
	ASSERT_EQ(mapping->entries[0].shift, 16);
	calls.clear();
	ASSERT_EQ(switch_gpu_vm_split(&a, &mapping, &memory, 0, 0, 0, 0x40008000, 0x1000, &below,
				      &taken, &above),
		  0);
	EXPECT_TRUE(calls.empty());
	ASSERT_NE(taken, nullptr);
	ASSERT_EQ(taken->count, 1u);
	EXPECT_EQ(taken->entries[0].shift, 16);
	EXPECT_EQ(taken->entries[0].bytes, 0x20000u);
	ASSERT_EQ(below->count, 1u);
	EXPECT_TRUE(below->entries[0].pending);
	EXPECT_EQ(below->entries[0].shift, 12);
	ASSERT_EQ(above->count, 2u);
	EXPECT_TRUE(above->entries[0].pending);
	EXPECT_FALSE(above->entries[1].pending);
	switch_gpu_vm_unmap(&a, &taken);
	ASSERT_EQ(calls.size(), 2u);
	EXPECT_EQ(calls[0].operation, 'u');
	EXPECT_EQ(calls[0].shift, 16);
	calls.clear();
	ASSERT_EQ(switch_gpu_vm_install(&a, below, &memory, 0, 0, 0), 0);
	ASSERT_EQ(switch_gpu_vm_install(&a, above, &memory, 0, 0, 0), 0);
	const std::vector<std::pair<u64, u64>> remapped = {{0x40000000, 0x8000},
							   {0x40009000, 0x17000}};
	ASSERT_EQ(calls.size(), 4u);
	for (size_t i = 0; i < remapped.size(); ++i) {
		EXPECT_EQ(calls[2 * i].operation, 'g');
		EXPECT_EQ(calls[1 + 2 * i].operation, 'm');
		EXPECT_EQ(calls[1 + 2 * i].va, remapped[i].first);
		EXPECT_EQ(calls[1 + 2 * i].bytes, remapped[i].second);
		EXPECT_EQ(calls[1 + 2 * i].shift, 12);
		EXPECT_EQ(calls[1 + 2 * i].offset, remapped[i].first - 0x40000000);
		EXPECT_EQ(calls[1 + 2 * i].memory, &memory.mem);
		EXPECT_TRUE(calls[1 + 2 * i].deferred);
	}
	EXPECT_FALSE(switch_gpu_mapping_pending(below));
	char text[128];
	switch_gpu_mapping_describe(below, text, sizeof(text));
	EXPECT_STREQ(text, "0x40000000+0x8000/12");
	switch_gpu_vm_unmap(&a, &below);
	switch_gpu_vm_unmap(&a, &above);
}

TEST_F(VmMap, CompressedMappingCutInsideABigPageIsRefusedUntouched)
{
	memory.page = memory.mem.shift = 16;
	memory.bytes = memory.mem.bytes = 16 * PAGE_SIZE;
	memory.npages = 16;
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	switch_gpu_mapping *mapping = nullptr, *below = nullptr, *taken = nullptr, *above = nullptr;
	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, &mapping),
		  0);
	calls.clear();
	EXPECT_EQ(switch_gpu_vm_split(&a, &mapping, &memory, 0x42, 0, 0, 0x40001000, 0x1000, &below,
				      &taken, &above),
		  -EINVAL);
	EXPECT_NE(mapping, nullptr);
	EXPECT_TRUE(calls.empty());
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, PendingEntryThatCannotBeInstalledLeavesItsMappingGpuOrdered)
{
	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(switch_gpu_vm_prepare(&a, 0x40000000, 8 * PAGE_SIZE, &memory, 0, 0, &mapping), 0);
	EXPECT_TRUE(calls.empty());
	EXPECT_TRUE(switch_gpu_mapping_pending(mapping));
	EXPECT_FALSE(switch_gpu_mapping_installed(mapping));
	failMap = mapCount;
	EXPECT_EQ(switch_gpu_vm_install(&a, mapping, &memory, 0, 0, 0), -ENOMEM);
	EXPECT_EQ(mapping->count, 0u);
	EXPECT_EQ(a.tlb.unmap_gen, 1u);
	EXPECT_EQ(calls.back().operation, 'p');
	EXPECT_TRUE(calls.back().deferred);
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, UnmapSkipsLtcFlushWhenProvablyCleanAndKeepsFlushWhenWritableOrCompressed)
{
	switch_gpu_mapping *mapping = nullptr;

	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 4 * PAGE_SIZE, &memory, 0, 0, 1, &mapping), 0);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 0u) << "read-only mapping cannot dirty L2";

	ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, 4 * PAGE_SIZE, &memory, 0, 0, 0, 1,
					     &mapping),
		  0);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 0u) << "volatile mapping bypasses L2";

	ASSERT_EQ(switch_gpu_vm_prepare(&a, 0x40000000, 4 * PAGE_SIZE, &memory, 0, 0, &mapping), 0);
	calls.clear();
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 0u) << "all-pending mapping never installed PTEs";
	EXPECT_TRUE(calls.empty());

	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 4 * PAGE_SIZE, &memory, 0, 0, 0, &mapping), 0);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 1u) << "dirty writable non-volatile mapping must flush L2";

	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 4 * PAGE_SIZE, &memory, 0, 0, 0, &mapping), 0);
	switch_gpu_mapping_mark_l2_clean(mapping);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 0u) << "externally flushed uncompressed mapping skips L2 flush";

	memory.page = memory.mem.shift = 17;
	memory.bytes = memory.mem.bytes = 32 * PAGE_SIZE;
	memory.npages = 32;
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, &mapping),
		  0);
	switch_gpu_mapping_mark_l2_clean(mapping);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 1u) << "compressed mapping still flushes CBC on clean mark";

	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0, &mapping),
		  0);
	switch_gpu_mapping_mark_l2_flushed(mapping);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &mapping);
	EXPECT_EQ(flushes, 0u) << "batch-flushed compressed mapping skips redundant flush";
}

TEST_F(VmMap, UnmapVolatileSkipsLtcFlushAndOrdersClaimedSpacesOnGpu)
{
	calls.clear();
	flushes = 0;
	EXPECT_EQ(tgm_vm_unmap_volatile(&a, 0x40000000, 4 * PAGE_SIZE), 0);
	EXPECT_EQ(flushes, 0u);
	EXPECT_EQ(a.tlb.unmap_gen, 1u);
	ASSERT_EQ(calls.size(), 2u);
	EXPECT_EQ(calls[0].operation, 'u');
	EXPECT_TRUE(calls[0].deferred);
	EXPECT_EQ(calls[1].operation, 'p');
	EXPECT_TRUE(calls[1].deferred);

	calls.clear();
	tgm_vm unclaimed{};
	tgm_tlb_space_init(&unclaimed.tlb);
	EXPECT_EQ(tgm_vm_unmap_volatile(&unclaimed, 0x40000000, 4 * PAGE_SIZE), 0);
	ASSERT_EQ(calls.size(), 2u);
	EXPECT_FALSE(calls[0].deferred);
	EXPECT_FALSE(calls[1].deferred);
}

TEST_F(VmMap, SplitPreservesReadOnlyAndPendingLtcFlushState)
{
	switch_gpu_mapping *mapping = nullptr, *below = nullptr, *taken = nullptr, *above = nullptr;

	ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, 8 * PAGE_SIZE, &memory, 0, 0, 1, &mapping), 0);
	ASSERT_EQ(switch_gpu_vm_split(&a, &mapping, &memory, 0, 1, 0, 0x40002000, 2 * PAGE_SIZE,
				      &below, &taken, &above),
		  0);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &below);
	switch_gpu_vm_unmap(&a, &taken);
	switch_gpu_vm_unmap(&a, &above);
	EXPECT_EQ(flushes, 0u);

	mem_prepare_big_views(&memory);
	ASSERT_EQ(map(a, &mapping), 0);
	ASSERT_EQ(switch_gpu_vm_split(&a, &mapping, &memory, 0, 0, 0, 0x40008000, PAGE_SIZE, &below,
				      &taken, &above),
		  0);
	flushes = 0;
	switch_gpu_vm_unmap(&a, &below);
	EXPECT_EQ(flushes, 0u) << "below has only pending entries from the cut big page";
	switch_gpu_vm_unmap(&a, &taken);
	EXPECT_EQ(flushes, 1u) << "taken holds the installed writable big page";
	switch_gpu_vm_unmap(&a, &above);
	EXPECT_EQ(flushes, 2u) << "above has an installed tail entry";
}

TEST_F(VmMap, HybridSmmuPrefixAndDirectPaTailMapsBigLptPlusSmallSptAndUnmapsCleanly)
{
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	for (const uint32_t npages : {900u, 90u, 135u}) {
		const uint32_t prefix = npages & ~15u;
		const uint32_t tail = npages - prefix;
		while (memory.big_views) {
			auto *view = memory.big_views;
			memory.big_views = view->next;
			free(view);
		}
		pages.resize(npages);
		for (uint32_t i = 0; i < prefix; ++i)
			pages[i] = (1ULL << 34) | (0x10000000ULL + uint64_t(i) * PAGE_SIZE);
		for (uint32_t i = prefix; i < npages; ++i)
			pages[i] = 0x80001000ULL + uint64_t(i - prefix) * 0x2000ULL;
		memory = {{12, uint64_t(npages) * PAGE_SIZE},
			  uint64_t(npages) * PAGE_SIZE,
			  12,
			  pages.data(),
			  npages,
			  nullptr,
			  false};
		calls.clear();
		constructors = 0;
		mem_prepare_big_views(&memory);
		ASSERT_EQ(constructors, 1) << npages;
		ASSERT_NE(memory.big_views, nullptr) << npages;
		EXPECT_EQ(memory.big_views->offset, 0u);
		EXPECT_EQ(memory.big_views->bytes, uint64_t(prefix) * PAGE_SIZE);

		switch_gpu_mapping *compressed = nullptr;
		EXPECT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0,
					    &compressed),
			  -EINVAL)
			<< "hybrid uncompressed SMMU memory must never bind compressed";
		EXPECT_EQ(compressed, nullptr);

		switch_gpu_mapping *mapping = nullptr;
		ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, memory.bytes, &memory, 0, 0xfe,
						     0, 1, &mapping),
			  0)
			<< npages;
		ASSERT_EQ(mapping->count, 2u) << npages;
		EXPECT_EQ(mapping->entries[0].shift, 16u);
		EXPECT_EQ(mapping->entries[0].bytes, uint64_t(prefix) * PAGE_SIZE);
		EXPECT_EQ(mapping->entries[1].shift, 12u);
		EXPECT_EQ(mapping->entries[1].bytes, uint64_t(tail) * PAGE_SIZE);
		ASSERT_EQ(calls.size(), 4u);
		EXPECT_EQ(calls[1].memory, &memory.big_views->mem);
		EXPECT_EQ(calls[3].memory, &memory.mem);
		EXPECT_EQ(calls[3].offset, uint64_t(prefix) * PAGE_SIZE);

		switch_gpu_vm_unmap(&a, &mapping);
		EXPECT_EQ(mapping, nullptr);
		ASSERT_EQ(calls.size(), 8u);
		EXPECT_EQ(calls[4].operation, 'u');
		EXPECT_EQ(calls[4].shift, 16u);
		EXPECT_EQ(calls[4].bytes, uint64_t(prefix) * PAGE_SIZE);
		EXPECT_EQ(calls[6].operation, 'u');
		EXPECT_EQ(calls[6].shift, 12u);
		EXPECT_EQ(calls[6].bytes, uint64_t(tail) * PAGE_SIZE);
	}
}

TEST_F(VmMap, WholeBigFastPathRequiresViewAlignment)
{
	pages.resize(33);
	pages[0] = 0x80001000;
	for (unsigned i = 1; i < pages.size(); ++i)
		pages[i] = 0x80010000 + (i - 1) * PAGE_SIZE;
	memory = {{12, pages.size() * PAGE_SIZE},
		  pages.size() * PAGE_SIZE,
		  12,
		  pages.data(),
		  u32(pages.size()),
		  nullptr,
		  false};
	mem_prepare_big_views(&memory);
	ASSERT_NE(memory.big_views, nullptr);
	ASSERT_EQ(memory.big_views->offset, PAGE_SIZE);
	ASSERT_EQ(memory.big_views->bytes, 2u * SWITCH_GPU_BIG_BYTES);

	switch_gpu_mapping *mapping = nullptr;
	ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, SWITCH_GPU_BIG_BYTES, &memory,
					     SWITCH_GPU_BIG_BYTES, 0, 0, 1, &mapping),
		  0);
	ASSERT_EQ(mapping->count, 1u);
	EXPECT_EQ(mapping->entries[0].shift, 12u);
	switch_gpu_vm_unmap(&a, &mapping);

	pages.resize(32);
	for (unsigned i = 0; i < pages.size(); ++i)
		pages[i] = 0x80010000 + i * PAGE_SIZE;
	while (memory.big_views) {
		auto *view = memory.big_views;
		memory.big_views = view->next;
		free(view);
	}
	memory = {{12, pages.size() * PAGE_SIZE},
		  pages.size() * PAGE_SIZE,
		  12,
		  pages.data(),
		  u32(pages.size()),
		  nullptr,
		  false};
	mem_prepare_big_views(&memory);
	ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, 2u * SWITCH_GPU_BIG_BYTES, &memory, 0,
					     0, 0, 1, &mapping),
		  0);
	ASSERT_EQ(mapping->count, 1u);
	EXPECT_EQ(mapping->entries[0].shift, 16u);
	EXPECT_EQ(mapping->entries[0].bytes, 2u * SWITCH_GPU_BIG_BYTES);
	switch_gpu_vm_unmap(&a, &mapping);
}

TEST_F(VmMap, TailPaddedCompressedSmmuMemoryMapsAndUnmapsWholeBigGranule)
{
	tgm_gpu.mmu.kind[0x42] = 0xfe;
	for (uint32_t npages : {17u, 900u}) {
		const uint32_t padded = (npages + 15u) & ~15u;
		const uint32_t prefix = npages & ~15u;
		const uint32_t tail = npages - prefix;
		pages.resize(padded);
		for (uint32_t i = 0; i < padded; ++i)
			pages[i] = (1ULL << 34) | (2ULL << 32) | (0x10000000ULL + i * PAGE_SIZE);
		memory = {{16, uint64_t(padded) * PAGE_SIZE},
			  uint64_t(npages) * PAGE_SIZE,
			  16,
			  pages.data(),
			  npages,
			  nullptr,
			  true,
			  0x10000000ULL,
			  padded};

		EXPECT_EQ(switch_gpu_vm_mapped_range(&memory, 0x40000000, 0, memory.bytes, 0x42),
			  uint64_t(padded) * PAGE_SIZE);
		EXPECT_EQ(switch_gpu_vm_mapped_range(&memory, 0x40000000, 0, memory.bytes, 0xfe),
			  memory.bytes);

		// Immediate compressed map covers whole padded 64 KiB granules and unmaps them cleanly.
		calls.clear();
		switch_gpu_mapping *mapping = nullptr;
		ASSERT_EQ(switch_gpu_vm_map(&a, 0x40000000, memory.bytes, &memory, 0, 0x42, 0,
					    &mapping),
			  0)
			<< npages;
		ASSERT_EQ(mapping->count, 1u);
		EXPECT_EQ(mapping->compressed, 1u);
		EXPECT_EQ(mapping->entries[0].shift, 16u);
		EXPECT_EQ(mapping->entries[0].bytes, uint64_t(padded) * PAGE_SIZE);
		u64 spanVa = 0, spanBytes = 0;
		ASSERT_EQ(switch_gpu_mapping_span(mapping, &spanVa, &spanBytes), 0);
		EXPECT_EQ(spanVa, 0x40000000u);
		EXPECT_EQ(spanBytes, uint64_t(padded) * PAGE_SIZE);
		ASSERT_EQ(calls.size(), 2u);
		EXPECT_EQ(calls[1].operation, 'm');
		EXPECT_EQ(calls[1].shift, 16u);
		EXPECT_EQ(calls[1].bytes, uint64_t(padded) * PAGE_SIZE);

		// Cutting into the padded tail of a compressed binding is refused without mutating it.
		switch_gpu_mapping *below = nullptr, *taken = nullptr, *above = nullptr;
		EXPECT_EQ(switch_gpu_vm_split(
				  &a, &mapping, &memory, 0x42, 0, 0, 0x40000000 + memory.bytes,
				  uint64_t(padded - npages) * PAGE_SIZE, &below, &taken, &above),
			  -EINVAL);
		EXPECT_NE(mapping, nullptr);

		switch_gpu_vm_unmap(&a, &mapping);
		EXPECT_EQ(mapping, nullptr);
		ASSERT_EQ(calls.size(), 4u);
		EXPECT_EQ(calls[2].operation, 'u');
		EXPECT_EQ(calls[2].shift, 16u);
		EXPECT_EQ(calls[2].bytes, uint64_t(padded) * PAGE_SIZE);

		// Prepared + installed compressed map uses the exact same padded big-page span.
		calls.clear();
		ASSERT_EQ(switch_gpu_vm_prepare(&a, 0x40000000, memory.bytes, &memory, 0, 0x42,
						&mapping),
			  0);
		ASSERT_EQ(mapping->count, 1u);
		EXPECT_EQ(mapping->entries[0].bytes, uint64_t(padded) * PAGE_SIZE);
		EXPECT_EQ(mapping->entries[0].shift, 16u);
		ASSERT_EQ(switch_gpu_vm_install(&a, mapping, &memory, 0x42, 0, 0), 0);
		ASSERT_EQ(calls.size(), 2u);
		EXPECT_EQ(calls[1].bytes, uint64_t(padded) * PAGE_SIZE);
		switch_gpu_vm_unmap(&a, &mapping);

		// Uncompressed map of the same padded memory maps only the real surface pages.
		calls.clear();
		ASSERT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, memory.bytes, &memory, 0, 0xfe,
						     0, 1, &mapping),
			  0);
		ASSERT_EQ(mapping->count, 2u);
		EXPECT_EQ(mapping->entries[0].shift, 16u);
		EXPECT_EQ(mapping->entries[0].bytes, uint64_t(prefix) * PAGE_SIZE);
		EXPECT_EQ(mapping->entries[1].shift, 12u);
		EXPECT_EQ(mapping->entries[1].bytes, uint64_t(tail) * PAGE_SIZE);
		switch_gpu_vm_unmap(&a, &mapping);

		// Volatile compressed, mid-surface unaligned, and kernel-VA-crossing binds fail.
		EXPECT_EQ(switch_gpu_vm_map_volatile(&a, 0x40000000, memory.bytes, &memory, 0, 0x42,
						     0, 1, &mapping),
			  -EINVAL);
		if (npages > 17u)
			EXPECT_EQ(switch_gpu_vm_map(&a, 0x40000000, 17u * PAGE_SIZE, &memory, 0,
						    0x42, 0, &mapping),
				  -EINVAL);
		const u64 nearKernel = TGM_KERNEL_VA - uint64_t(padded - 16u) * PAGE_SIZE;
		EXPECT_EQ(switch_gpu_vm_mapped_range(&memory, nearKernel, 0, memory.bytes, 0x42),
			  0u);
		EXPECT_EQ(switch_gpu_vm_map(&a, nearKernel, memory.bytes, &memory, 0, 0x42, 0,
					    &mapping),
			  -EINVAL);
	}
}
