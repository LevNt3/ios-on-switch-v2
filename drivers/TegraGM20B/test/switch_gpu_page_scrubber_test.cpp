// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <future>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include "bazel/testing/source_text.h"
#include "switch_gpu_kqueue_fixture.h"
#include "drivers/TegraGM20B/SwitchGpuCachedZero.h"
#include "drivers/TegraGM20B/SwitchGpuPageScrubber.h"
#include "drivers/TegraGM20B/TegraGM20BRelayout.h"
#include "gm20b_ce_model.h"

namespace
{
using switch_kqueue_fixture::fenceCallback;
using switch_kqueue_fixture::fenceContext;
using switch_kqueue_fixture::gpu;
using switch_kqueue_fixture::pump;

std::array<uint32_t, 1024> words;
volatile uint32_t fence;
std::map<uint64_t, std::vector<uint8_t> *> pageBacking;
Memory memory;
std::vector<std::string> events;
std::vector<uint32_t> execPageCounts;
bool gpuIdleForBg = true;
int dropIdleAfterExecs = -1;
bool autoComplete = true;
bool failNextExec = false;
bool failNextFence = false;
int mapError = 0;
int lastReadOnly = -1;
int lastVolatile = -1;
unsigned maps = 0, unmaps = 0, execs = 0, invalCalls = 0;
switch_gpu_mapping pushWindow;
std::map<uint32_t, std::pair<uint64_t, uint32_t>> pendingPushes;
std::atomic<bool> blockOnExec{false};
std::atomic<bool> insideExecWait{false};
std::mutex execGateMu;
std::condition_variable execGateCv;

void finishPending(bool failed = false)
{
	if (!failed) {
		for (const auto &[seq, push] : pendingPushes) {
			CopyEngine ce(memory);
			ce.runAt(push.first, push.second);
			EXPECT_FALSE(ce.fault);
		}
	}
	pendingPushes.clear();
	gpu.completed = gpu.submitted;
	gpu.failed = failed;
	if (fenceCallback)
		fenceCallback(fenceContext);
	pump();
}

struct PagePool {
	std::vector<uint64_t> pas;
	std::vector<uint8_t> storage;

	explicit PagePool(uint32_t count, uint8_t poison = 0xa5)
	    : storage(size_t(count) * 4096, poison)
	{
		static uint64_t nextBase = 0x20000000ULL;
		const uint64_t base = nextBase;
		nextBase += (uint64_t(count) + 16ULL) * 8192ULL;
		for (uint32_t i = 0; i < count; ++i) {
			const uint64_t pa = base + uint64_t(i) * 8192ULL;
			pas.push_back(pa);
			pageBacking[pa] = &storage;
		}
		firstPa = base;
	}

	~PagePool()
	{
		for (uint64_t pa : pas)
			pageBacking.erase(pa);
	}

	uint64_t firstPa = 0;
};

class PageScrubberTest : public testing::Test
{
protected:
	void SetUp() override
	{
		events.clear();
		execPageCounts.clear();
		gpuIdleForBg = true;
		dropIdleAfterExecs = -1;
		autoComplete = true;
		failNextExec = false;
		failNextFence = false;
		mapError = 0;
		lastReadOnly = -1;
		lastVolatile = -1;
		maps = unmaps = execs = invalCalls = 0;
		pendingPushes.clear();
		blockOnExec = false;
		insideExecWait = false;
		gpu.failed = false;
	}
};

}  // namespace

extern "C" int tgm_gpu_awake_idle_for_bg(void)
{
	return gpuIdleForBg ? 1 : 0;
}

extern "C" void *tgm_pool_alloc(uint64_t bytes, uint64_t, uint64_t *pa)
{
	EXPECT_EQ(bytes, sizeof(words));
	*pa = 0x100000;
	return words.data();
}

extern "C" int tgm_fence_kernel(unsigned int which, volatile uint32_t **va, uint64_t *page,
				uint32_t *offset)
{
	EXPECT_EQ(which, TGM_FENCE_KERNEL_CACHED_ZERO);
	*va = &fence;
	*page = 0x200000;
	*offset = 0;
	return 0;
}

extern "C" int switch_gpu_vm_map_volatile(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
					  uint64_t, uint8_t kind, int readOnly, int vol,
					  switch_gpu_mapping **out)
{
	if (mem->pages[0] == 0x100000u) {
		memory.map(va, reinterpret_cast<uint8_t *>(words.data()), bytes, readOnly != 0,
			   !vol);
		pushWindow = {va, bytes};
		*out = &pushWindow;
		return 0;
	}
	if (mapError)
		return mapError;
	EXPECT_EQ(kind, 0u);
	lastReadOnly = readOnly;
	lastVolatile = vol;
	++maps;
	events.push_back("MAP");
	std::vector<uint8_t> *backing = pageBacking.at(mem->pages[0]);
	const uint64_t offsetPages = (mem->pages[0] - (mem->pages[0] & 0xfffULL));
	(void)offsetPages;
	// Find byte offset of mem->pages[0] in backing via contiguous stride 8192 within PagePool.
	size_t firstIdx = 0;
	for (const auto &[pa, ptr] : pageBacking) {
		if (ptr == backing && pa < mem->pages[0])
			++firstIdx;
	}
	memory.map(va, backing->data() + firstIdx * 4096, bytes, readOnly != 0);
	*out = new switch_gpu_mapping{va, bytes};
	return 0;
}

extern "C" void switch_gpu_vm_unmap(tgm_vm *, switch_gpu_mapping **mapping)
{
	if (*mapping == &pushWindow) {
		memory.unmap(pushWindow.address, pushWindow.bytes);
		*mapping = nullptr;
		return;
	}
	if (*mapping) {
		++unmaps;
		events.push_back("UNMAP");
		memory.unmap((*mapping)->address, (*mapping)->bytes);
		delete *mapping;
		*mapping = nullptr;
	}
}

extern "C" int tgm_chan_exec(tgm_chan *chan, const tgm_push *push, uint32_t count, uint32_t *seqno,
			     const tgm_prof *)
{
	EXPECT_EQ(count, 1u);
	if (failNextExec) {
		failNextExec = false;
		return -EIO;
	}
	++execs;
	events.push_back("EXEC");
	*seqno = ++chan->submitted;
	pendingPushes[*seqno] = {push->va, push->dwords};
	if (dropIdleAfterExecs >= 0 && int(execs) >= dropIdleAfterExecs)
		gpuIdleForBg = false;
	if (autoComplete) {
		const bool fail = failNextFence;
		failNextFence = false;
		std::thread([fail]() {
			if (blockOnExec.load()) {
				insideExecWait.store(true);
				std::unique_lock lk(execGateMu);
				execGateCv.wait(lk, [] {
					return !blockOnExec.load();
				});
			}
			while (switch_zero_sleepers.load() == 0)
				std::this_thread::yield();
			finishPending(fail);
		}).detach();
	}
	return 0;
}

extern "C" void tgm_cpu_inval_pages(const uint64_t *, uint32_t count)
{
	++invalCalls;
	execPageCounts.push_back(count);
	events.push_back("INVAL");
}

TEST_F(PageScrubberTest, SmallBatchesBypassInstantlyWithZeroGpuWork)
{
	PagePool pool(32);
	for (uint32_t n : {0u, 1u, 15u, 31u}) {
		EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), n), -EBUSY);
	}
	EXPECT_EQ(maps, 0u);
	EXPECT_EQ(execs, 0u);
	EXPECT_EQ(invalCalls, 0u);
}

TEST_F(PageScrubberTest, InvalidPointersAndMisalignedPagesRejected)
{
	EXPECT_EQ(switch_gpu_zero_pages_batch(nullptr, 64), -EINVAL);
	PagePool pool(32);
	pool.pas[17] = 0;
	EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 32), -EINVAL);
	pool.pas[17] = pool.pas[16] + 0x40;
	EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 32), -EINVAL);
	EXPECT_EQ(execs, 0u);
}

TEST_F(PageScrubberTest, BusyOrAsleepGpuReturnsEbusyImmediately)
{
	PagePool pool(64);
	gpuIdleForBg = false;
	EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 64), -EBUSY);
	EXPECT_EQ(maps, 0u);
	EXPECT_EQ(execs, 0u);
	EXPECT_EQ(invalCalls, 0u);
	// Caller fallback path owns the bytes; GPU did not touch them.
	EXPECT_EQ(pool.storage[0], 0xa5);
}

TEST_F(PageScrubberTest, ZeroesBatchViaCopyEngineWithStrictCacheOrdering)
{
	PagePool pool(64, 0x5c);
	ASSERT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 64), 0);
	EXPECT_EQ(maps, 1u);
	EXPECT_EQ(unmaps, 1u);
	EXPECT_EQ(execs, 1u);
	EXPECT_EQ(lastReadOnly, 0);
	EXPECT_EQ(lastVolatile, 1);
	for (uint8_t b : pool.storage)
		ASSERT_EQ(b, 0u);
	const std::vector<std::string> expected = {"MAP", "INVAL", "EXEC", "UNMAP", "INVAL"};
	EXPECT_EQ(events, expected);
	ASSERT_EQ(execPageCounts.size(), 2u);
	EXPECT_EQ(execPageCounts[0], 64u);
	EXPECT_EQ(execPageCounts[1], 64u);
}

TEST_F(PageScrubberTest, BalancedSlicingAbove256Pages)
{
	EXPECT_EQ(switch_gpu_page_scrubber_next_chunk(31), 0u);
	EXPECT_EQ(switch_gpu_page_scrubber_next_chunk(32), 32u);
	EXPECT_EQ(switch_gpu_page_scrubber_next_chunk(256), 256u);
	EXPECT_EQ(switch_gpu_page_scrubber_next_chunk(270), 135u);
	EXPECT_EQ(switch_gpu_page_scrubber_next_chunk(288), 256u);

	PagePool pool(270, 0xdd);
	ASSERT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 270), 0);
	EXPECT_EQ(execs, 2u);
	ASSERT_EQ(execPageCounts.size(), 4u);
	EXPECT_EQ(execPageCounts[0], 135u);
	EXPECT_EQ(execPageCounts[2], 135u);
	for (uint8_t b : pool.storage)
		ASSERT_EQ(b, 0u);
}

TEST_F(PageScrubberTest, MidBatchGpuContentionStopsBeforeSecondChunk)
{
	PagePool pool(300, 0x77);
	dropIdleAfterExecs = 1;
	EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 300), -EBUSY);
	EXPECT_EQ(execs, 1u);
	EXPECT_EQ(maps, 1u);
	EXPECT_EQ(unmaps, 1u);
}

TEST_F(PageScrubberTest, ActiveCachedZeroJobCausesInstantEbusyFallback)
{
	autoComplete = false;
	PagePool spare(4, 0xee);
	switch_gpu_cached_mapping *spareMap = nullptr;
	int spareErr = 123;
	ASSERT_EQ(switch_gpu_cached_zero(
			  spare.pas.data(), 4, spare.storage.data(), &spareMap,
			  [](void *ctx, int err) {
				  *static_cast<int *>(ctx) = err;
			  },
			  &spareErr),
		  0);

	PagePool vmBatch(32, 0x33);
	EXPECT_EQ(switch_gpu_zero_pages_batch(vmBatch.pas.data(), 32), -EBUSY);
	EXPECT_EQ(vmBatch.storage[0], 0x33);

	finishPending(false);
	EXPECT_EQ(spareErr, 0);
	switch_gpu_cached_mapping_drop(&spareMap);
}

TEST_F(PageScrubberTest, ConcurrentScrubberCallerBypassesWithoutBlocking)
{
	PagePool batch1(32, 0x44);
	PagePool batch2(32, 0x88);
	blockOnExec.store(true);
	auto f1 = std::async(std::launch::async, [&] {
		return switch_gpu_zero_pages_batch(batch1.pas.data(), 32);
	});
	while (!insideExecWait.load())
		std::this_thread::yield();

	EXPECT_EQ(switch_gpu_zero_pages_batch(batch2.pas.data(), 32), -EBUSY);
	EXPECT_EQ(batch2.storage[0], 0x88);

	{
		std::lock_guard lk(execGateMu);
		blockOnExec.store(false);
	}
	execGateCv.notify_all();
	EXPECT_EQ(f1.get(), 0);
	for (uint8_t b : batch1.storage)
		ASSERT_EQ(b, 0u);
}

TEST_F(PageScrubberTest, FailedFenceSkipsPostInvalAndRecoversCleanly)
{
	PagePool pool(32, 0x99);
	failNextFence = true;
	EXPECT_EQ(switch_gpu_zero_pages_batch(pool.pas.data(), 32), -5);
	EXPECT_EQ(maps, 1u);
	EXPECT_EQ(unmaps, 1u);
	EXPECT_EQ(invalCalls, 1u);

	// Subsequent batch reopens the dead channel cleanly.
	ASSERT_EQ(switch_vm_zero_pages_batch(pool.pas.data(), 32), 0);
	for (uint8_t b : pool.storage)
		ASSERT_EQ(b, 0u);
}

TEST_F(PageScrubberTest, PowerGuardChecksAllSafetyInvariantsInSource)
{
	const std::string power = switch_ios::test::SourceText("../gpu_power.c");
	const std::string body =
		switch_ios::test::Body(power, "int tgm_gpu_awake_idle_for_bg(void)");
	EXPECT_NE(body.find("tgm_gpu.stage"), std::string::npos);
	EXPECT_NE(body.find("tgm_gpu.railed"), std::string::npos);
	EXPECT_NE(body.find("tgm_gate_is_shut(&tgm_sc7_gate)"), std::string::npos);
	EXPECT_NE(body.find("tgm_gate_inside(&tgm_sc7_gate)"), std::string::npos);
	EXPECT_NE(body.find("tegra_gm20b_bringup_busy()"), std::string::npos);
	EXPECT_NE(body.find("tgm_display_is_on()"), std::string::npos);
	EXPECT_NE(body.find("tgm_recover_busy()"), std::string::npos);
	EXPECT_NE(body.find("tgm_present.pending"), std::string::npos);
	EXPECT_NE(body.find("switch_gpu_busy_among(&tgm_busy, tgm_busy.live)"), std::string::npos);
}
