// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <future>
#include <map>
#include <stdexcept>
#include <utility>
#define SWITCH_KQUEUE_CUSTOM_CACHE 1
#include "switch_gpu_kqueue_fixture.h"
#include "drivers/TegraGM20B/SwitchGpuCachedZero.h"
#include "drivers/TegraGM20B/TegraGM20BRelayout.h"
#include "gm20b_ce_model.h"

namespace
{
using switch_kqueue_fixture::fenceCallback;
using switch_kqueue_fixture::fenceContext;
using switch_kqueue_fixture::gpu;
using switch_kqueue_fixture::nextCheckNs;
using switch_kqueue_fixture::progressChecks;
using switch_kqueue_fixture::pump;

std::array<uint32_t, 1024> words;
volatile uint32_t fence;
std::map<uint64_t, std::vector<uint8_t> *> buffers;
Memory memory;
std::map<uint32_t, std::pair<uint64_t, uint32_t>> pending;  // seqno -> push GPU address, dwords
unsigned maps, unmaps, cacheOps, execs, nextError;
int mapError;
bool early;
// tgm_chan_killed landing at the fence read: the error first, then the fence over the abandoned scrub.
bool killAtFenceRead;
bool pushReadOnly, pushVolatile, destinationReadOnly, destinationVolatile;
std::atomic<bool> blockUnmap{false};
std::atomic<bool> unmapBlocked{false};
switch_gpu_mapping pushWindow;

void finish(bool failed = false, bool emulate = true)
{
	if (!failed && emulate)
		for (const auto &[sequence, push] : pending) {
			CopyEngine ce(memory);
			ce.runAt(push.first, push.second);
			EXPECT_FALSE(ce.fault);
		}
	pending.clear();
	gpu.completed = gpu.submitted;
	gpu.failed = failed;
	if (fenceCallback)
		fenceCallback(fenceContext);
	pump();
}

struct Allocation {
	std::vector<uint64_t> pages;
	std::vector<uint8_t> bytes;
	switch_gpu_cached_mapping *mapping = nullptr;
	unsigned callbacks = 0;
	int result = 123;

	explicit Allocation(uint32_t count = 4) : bytes(size_t(count) * 4096, 0xa7)
	{
		static uint64_t base = 0x10000000;
		base += 1ULL << 28;
		for (uint32_t i = 0; i < count; ++i)
			pages.push_back(base + uint64_t(i) * 8192);
		buffers[base] = &bytes;
	}

	~Allocation()
	{
		switch_gpu_cached_mapping_drop(&mapping);
		buffers.erase(pages.front());
	}

	static void complete(void *ctx, int error)
	{
		auto &a = *static_cast<Allocation *>(ctx);
		++a.callbacks;
		a.result = error;
	}

	int submit()
	{
		return switch_gpu_cached_zero(pages.data(), uint32_t(pages.size()), bytes.data(),
					      &mapping, complete, this);
	}
};

class CachedZero : public testing::Test
{
	void SetUp() override
	{
		nextError = 0;
		mapError = 0;
		early = false;
		killAtFenceRead = false;
		blockUnmap.store(false);
		unmapBlocked.store(false);
		nextCheckNs = 2000000000;
		switch_kqueue_fixture::onBeforeCompleted = [](tgm_chan *chan) {
			if (killAtFenceRead) {
				killAtFenceRead = false;
				chan->failed = true;
				pending.clear();
				chan->completed = chan->submitted;
			}
		};
	}

	void TearDown() override
	{
		finish();
		EXPECT_TRUE(pending.empty());
	}
};
}

void switch_zero_cache(const char *, uintptr_t)
{
	++cacheOps;
}

extern "C" void *tgm_pool_alloc(uint64_t bytes, uint64_t, uint64_t *pa)
{
	EXPECT_EQ(bytes, 4096u);
	*pa = 0x100000;
	return words.data();
}

extern "C" int tgm_fence_kernel(unsigned kind, volatile uint32_t **cpu, uint64_t *page,
				uint32_t *offset)
{
	EXPECT_EQ(kind, unsigned(TGM_FENCE_KERNEL_CACHED_ZERO));
	*cpu = &fence;
	*page = 0x200000;
	*offset = 128;
	return 0;
}

extern "C" int tgm_vm_map_ordered(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
				  uint64_t offset, uint8_t, int readOnly, uint8_t *)
{
	EXPECT_EQ(mem->pages[0], 0x100000u);
	EXPECT_EQ(offset, 0u);
	EXPECT_EQ(bytes, sizeof(words));
	pushReadOnly = readOnly;
	memory.map(va, reinterpret_cast<uint8_t *>(words.data()), bytes, readOnly != 0);
	return 0;
}

extern "C" int switch_gpu_vm_map_volatile(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
					  uint64_t offset, uint8_t kind, int readOnly, int vol,
					  switch_gpu_mapping **out)
{
	if (mem->pages[0] == 0x100000u) {
		EXPECT_EQ(offset, 0u);
		EXPECT_EQ(bytes, sizeof(words));
		pushReadOnly = readOnly;
		pushVolatile = vol;
		memory.map(va, reinterpret_cast<uint8_t *>(words.data()), bytes, readOnly != 0,
			   !vol);
		pushWindow = {va, bytes};
		*out = &pushWindow;
		return 0;
	}
	if (mapError)
		return mapError;
	EXPECT_EQ(kind, 0);
	destinationReadOnly = readOnly;
	destinationVolatile = vol;
	++maps;
	memory.map(va, *buffers.at(mem->pages[0]), readOnly != 0);
	*out = new switch_gpu_mapping{va, mem->count * 4096ull};
	return 0;
}

extern "C" void tgm_cpu_inval_pages(const uint64_t *, uint32_t)
{
	++cacheOps;
}

extern "C" void switch_gpu_vm_unmap(tgm_vm *, switch_gpu_mapping **mapping)
{
	if (*mapping == &pushWindow) {
		memory.unmap(pushWindow.address, pushWindow.bytes);
		*mapping = nullptr;
	}
	if (*mapping) {
		if (blockUnmap.load()) {
			unmapBlocked.store(true);
			unmapBlocked.notify_all();
			while (blockUnmap.load())
				blockUnmap.wait(true);
		}
		++unmaps;
		memory.unmap((*mapping)->address, (*mapping)->bytes);
		delete *mapping;
		*mapping = nullptr;
	}
}

extern "C" int tgm_chan_exec(tgm_chan *, const tgm_push *push, uint32_t count, uint32_t *seq,
			     const tgm_prof *)
{
	EXPECT_EQ(count, 1u);
	EXPECT_LT(push->dwords, 32u);
	++execs;
	if (nextError) {
		const int result = -int(nextError);
		nextError = 0;
		return result;
	}
	pending[++gpu.submitted] = {push->va, push->dwords};
	*seq = gpu.submitted;
	if (early) {
		gpu.completed = gpu.submitted;
		fenceCallback(fenceContext);
	}
	return 0;
}

namespace
{
TEST_F(CachedZero, ExactClearBecomesReadyOnlyAfterExternalFenceAndDeferredCallback)
{
	Allocation a;
	const auto before = a.bytes;
	const unsigned clean = cacheOps;
	ASSERT_EQ(a.submit(), 0);
	EXPECT_TRUE(pushReadOnly);
	EXPECT_TRUE(pushVolatile);
	EXPECT_FALSE(destinationReadOnly);
	EXPECT_TRUE(destinationVolatile);
	EXPECT_EQ(a.callbacks, 0u);
	EXPECT_EQ(a.bytes, before);
	EXPECT_GT(cacheOps, clean);
	finish();
	EXPECT_EQ(a.callbacks, 1u);
	EXPECT_EQ(a.result, 0);
	EXPECT_TRUE(std::all_of(a.bytes.begin(), a.bytes.end(), [](auto b) {
		return b == 0;
	}));
}

// A write-combined spare has no cacheable alias: its zero takes no CPU cache operation before the fill or at its
// retirement (review-memory3: two DC IVAC passes over every byte, about 786k for 24 MiB, one at kernel priority)
TEST_F(CachedZero, AZeroWithNoCacheableAliasTakesNoCacheOperation)
{
	Allocation a;
	const unsigned before = cacheOps;
	ASSERT_EQ(switch_gpu_cached_zero(a.pages.data(), uint32_t(a.pages.size()), nullptr,
					 &a.mapping, Allocation::complete, &a),
		  0);
	finish();
	EXPECT_EQ(a.callbacks, 1u);
	EXPECT_EQ(a.result, 0);
	EXPECT_EQ(cacheOps, before);
	EXPECT_TRUE(std::all_of(a.bytes.begin(), a.bytes.end(), [](auto b) {
		return b == 0;
	}));
}

TEST_F(CachedZero, WarmReuseKeepsPhysicalMappingAndIndependentPushSlot)
{
	Allocation a, b;
	ASSERT_EQ(a.submit(), 0);
	ASSERT_EQ(b.submit(), 0);
	finish();
	const unsigned mapped = maps;
	std::fill(a.bytes.begin(), a.bytes.end(), 9);
	ASSERT_EQ(a.submit(), 0);
	EXPECT_EQ(maps, mapped);
	finish();
	EXPECT_EQ(a.callbacks, 2u);
	EXPECT_TRUE(std::all_of(a.bytes.begin(), a.bytes.end(), [](auto b) {
		return b == 0;
	}));
}

TEST_F(CachedZero, EarlyInterruptCannotLosePublishedJobOrInvokeCallbackInline)
{
	Allocation a;
	early = true;
	ASSERT_EQ(a.submit(), 0);
	EXPECT_EQ(a.callbacks, 0u);
	finish();
	EXPECT_EQ(a.callbacks, 1u);
}

TEST_F(CachedZero, FailedAdmissionNeverCallsCompletionAndMappingCanBeRetried)
{
	Allocation a;
	nextError = 5;
	EXPECT_EQ(a.submit(), -5);
	EXPECT_EQ(a.callbacks, 0u);
	const unsigned mapped = maps;
	ASSERT_EQ(a.submit(), 0);
	EXPECT_EQ(maps, mapped);
	finish();
	EXPECT_EQ(a.result, 0);
}

TEST_F(CachedZero, FailedQuiescedChannelRefusesZeroSuccessAndLaterReopens)
{
	Allocation a;
	ASSERT_EQ(a.submit(), 0);
	finish(true);
	EXPECT_EQ(a.result, -5);
	ASSERT_EQ(a.submit(), 0);
	finish();
	EXPECT_EQ(a.result, 0);
	EXPECT_EQ(a.callbacks, 2u);
}

TEST_F(CachedZero, ScrubKilledBetweenRetirementsReadsIsNeverReportedClean)
{
	Allocation a;
	ASSERT_EQ(a.submit(), 0);
	killAtFenceRead = true;
	fenceCallback(fenceContext);
	pump();
	EXPECT_EQ(a.callbacks, 1u);
	EXPECT_EQ(a.result, -5);
	EXPECT_TRUE(std::all_of(a.bytes.begin(), a.bytes.end(), [](auto b) {
		return b == 0xa7;
	}));
	gpu.failed = false;
}

TEST_F(CachedZero, MappingFailureLeavesNoPublishedAllocation)
{
	Allocation a;
	mapError = -12;
	EXPECT_EQ(a.submit(), -12);
	EXPECT_EQ(a.mapping, nullptr);
	EXPECT_EQ(a.callbacks, 0u);
}

TEST_F(CachedZero, DuplicateInFlightClearIsRefusedWithoutReusingItsPush)
{
	Allocation a;
	ASSERT_EQ(a.submit(), 0);
	EXPECT_EQ(a.submit(), -16);
	finish();
	EXPECT_EQ(a.callbacks, 1u);
}

// The spare worker is one thread call: a full queue answers Busy at once, and a retiring scrub's completion runs it again.
TEST_F(CachedZero, FullQueueAnswersBusyWithoutSleepingAndRetirementLetsTheNextIn)
{
	std::vector<std::unique_ptr<Allocation>> a;
	for (unsigned i = 0; i < 9; ++i)
		a.push_back(std::make_unique<Allocation>());
	for (unsigned i = 0; i < 8; ++i)
		ASSERT_EQ(a[i]->submit(), 0);
	EXPECT_EQ(a[8]->submit(), -16);
	EXPECT_EQ(switch_zero_sleepers.load(), 0u);
	finish();
	EXPECT_EQ(a[8]->submit(), 0);
	finish();
	for (const auto &item : a)
		EXPECT_EQ(item->callbacks, 1u);
}

// Spares keep their window between scrubs; when every window is taken, an idle one goes, least recently used first.
TEST_F(CachedZero, IdleWindowsGoLeastRecentlyUsedFirstWhenEveryWindowIsTaken)
{
	std::vector<std::unique_ptr<Allocation>> a;
	for (unsigned i = 0; i < 65; ++i)
		a.push_back(std::make_unique<Allocation>(1));
	for (unsigned i = 0; i < 64; ++i) {
		ASSERT_EQ(a[i]->submit(), 0);
		finish();
	}
	ASSERT_EQ(a[0]->submit(), 0);
	finish();
	const unsigned unmapped = unmaps, mapped = maps;
	ASSERT_EQ(a[64]->submit(), 0);
	finish();
	EXPECT_EQ(unmaps, unmapped + 1);
	EXPECT_EQ(maps, mapped + 1);
	ASSERT_EQ(a[0]->submit(), 0);
	finish();
	EXPECT_EQ(maps, mapped + 1);
	ASSERT_EQ(a[1]->submit(), 0);
	finish();
	EXPECT_EQ(maps, mapped + 2);
	EXPECT_EQ(a[1]->result, 0);
}

// The first check comes a second after the scrub is queued; the next one only when tgm_chan_check_progress says its
// rule can take the next step, not a second later.
TEST_F(CachedZero, DeadlineChecksProgressWithoutPublishingAnUnfinishedScrub)
{
	Allocation a;
	const uint64_t queued = switch_zero_now;
	ASSERT_EQ(a.submit(), 0);
	const unsigned before = progressChecks;
	auto watchdog = switch_zero_calls[1];
	EXPECT_EQ(watchdog->deadline, queued + 1000000000u);
	switch_zero_now = watchdog->deadline;
	watchdog->fn(watchdog->arg, nullptr);
	pump();
	EXPECT_EQ(progressChecks, before + 1);
	EXPECT_EQ(a.callbacks, 0u);
	EXPECT_EQ(watchdog->deadline, switch_zero_now + nextCheckNs);
	nextCheckNs = 700000000;
	switch_zero_now = watchdog->deadline;
	watchdog->fn(watchdog->arg, nullptr);
	EXPECT_EQ(progressChecks, before + 2);
	EXPECT_EQ(watchdog->deadline, switch_zero_now + nextCheckNs);
	nextCheckNs = 2000000000;
	finish();
	EXPECT_EQ(a.callbacks, 1u);
	EXPECT_EQ(watchdog->deadline, 0u);
}

// A check that finds the channel with nothing pending leaves the timer down: the scrub's retirement is already queued.
TEST_F(CachedZero, ACheckWithNothingPendingArmsNothingAgain)
{
	Allocation a;
	ASSERT_EQ(a.submit(), 0);
	auto watchdog = switch_zero_calls[1];
	nextCheckNs = 0;
	switch_zero_now = std::exchange(watchdog->deadline, 0);
	watchdog->fn(watchdog->arg, nullptr);
	nextCheckNs = 2000000000;
	EXPECT_EQ(watchdog->deadline, 0u);
	finish();
	EXPECT_EQ(a.callbacks, 1u);
}

TEST_F(CachedZero, ChangedAllocationCannotReuseAnOldPageMapping)
{
	Allocation a;
	ASSERT_EQ(a.submit(), 0);
	finish();
	++a.pages[1];
	EXPECT_EQ(a.submit(), -22);
}

TEST_F(CachedZero, MappedByteBudgetIsBoundedAndReleasedMappingsRestoreCapacity)
{
	Allocation a(32768), b(32768), c(1);
	ASSERT_EQ(a.submit(), 0);
	ASSERT_EQ(b.submit(), 0);
	EXPECT_EQ(c.submit(), -28);
	finish(false, false);
	ASSERT_EQ(c.submit(), 0);
	finish();
	switch_gpu_cached_mapping_drop(&a.mapping);
}

TEST_F(CachedZero, SynchronousCopyMovesPagesThroughCopyEngine)
{
	Allocation src(4), dst(4);
	for (size_t i = 0; i < src.bytes.size(); ++i)
		src.bytes[i] = uint8_t((i * 37u + 11u) & 0xffu);
	std::fill(dst.bytes.begin(), dst.bytes.end(), 0u);
	const unsigned unmapsBefore = unmaps;
	auto worker = std::async(std::launch::async, [&] {
		return switch_gpu_cached_copy(src.pages.data(), dst.pages.data(),
					      uint32_t(src.pages.size()));
	});
	while (switch_zero_sleepers.load() == 0)
		switch_zero_sleepers.wait(0);
	finish();
	ASSERT_EQ(worker.get(), 0);
	EXPECT_EQ(dst.bytes, src.bytes);
	EXPECT_EQ(destinationReadOnly, 0);
	EXPECT_EQ(destinationVolatile, 0);
	EXPECT_EQ(unmaps, unmapsBefore + 2u);
}

TEST_F(CachedZero, ZeroWaitsBehindCopyOnlyFaultedChannelInsteadOfReturningBusy)
{
	Allocation src(4), dst(4), spare(4);
	auto copy = std::async(std::launch::async, [&] {
		return switch_gpu_cached_copy(src.pages.data(), dst.pages.data(),
					      uint32_t(src.pages.size()));
	});
	while (switch_zero_sleepers.load() < 1)
		switch_zero_sleepers.wait(0);
	gpu.failed = true;
	auto zero = std::async(std::launch::async, [&] {
		return spare.submit();
	});
	while (switch_zero_sleepers.load() < 2)
		switch_zero_sleepers.wait(1);
	finish(true, false);
	EXPECT_EQ(copy.get(), -5);
	ASSERT_EQ(zero.get(), 0);
	finish();
	EXPECT_EQ(spare.callbacks, 1u);
	EXPECT_EQ(spare.result, 0);
}

TEST_F(CachedZero, SuspendDoesNotDeadlockWhileUnmapBlocksOnClosedGate)
{
	Allocation src(4), dst(4);
	auto copy = std::async(std::launch::async, [&] {
		return switch_gpu_cached_copy(src.pages.data(), dst.pages.data(),
					      uint32_t(src.pages.size()));
	});
	while (switch_zero_sleepers.load() == 0)
		switch_zero_sleepers.wait(0);
	blockUnmap.store(true);
	finish();
	while (!unmapBlocked.load())
		unmapBlocked.wait(false);
	switch_gpu_cached_zero_suspend();
	blockUnmap.store(false);
	blockUnmap.notify_all();
	ASSERT_EQ(copy.get(), 0);
}
}  // namespace
