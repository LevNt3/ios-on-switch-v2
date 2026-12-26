// SPDX-License-Identifier: MIT
#include "switch_gpu_smmu_padded_stubs.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bazel/testing/fresh_process.h"
#include "drivers/TegraGM20B/SwitchGpuSmmu.h"
#include "drivers/TegraSMMU/TegraSMMU.h"
#include "drivers/TegraSMMU/TegraSMMUDomain.h"
#include "drivers/TegraSMMU/TegraSMMUEngine.h"
#include "drivers/TegraSMMU/TegraSMMURamView.h"
#include "kits/SwitchDMA/SwitchDMABuffer.h"
#include "kits/SwitchDMA/SwitchHwPage.h"

namespace
{
unsigned gDmaAllocCount = 0;
unsigned gDmaLiveCount = 0;
unsigned gFailDmaOnCall = 0;
bool gFailRamAttach = false;
unsigned gFlushRangeCalls = 0;
unsigned gFullFlushCalls = 0;
uint64_t gNextDmaPa = 0x90000000ULL;

switch_dma_buffer gCapturedTables = {};
switch_dma_buffer gCapturedSink = {};

void resetMocks()
{
	gDmaAllocCount = 0;
	gDmaLiveCount = 0;
	gFailDmaOnCall = 0;
	gFailRamAttach = false;
	gFlushRangeCalls = 0;
	gFullFlushCalls = 0;
	gNextDmaPa = 0x90000000ULL;
	gCapturedTables = {};
	gCapturedSink = {};
}

TegraSMMUDomain domainView()
{
	TegraSMMUDomain d{};
	d.va = reinterpret_cast<uint32_t *>(gCapturedTables.va);
	d.pa = gCapturedTables.pa;
	d.pages = static_cast<uint32_t>(gCapturedTables.size / SWITCH_HW_PAGE_SIZE);
	return d;
}

std::vector<uint64_t> scatteredPages(uint32_t npages, uint64_t base = 0x80001000ULL)
{
	std::vector<uint64_t> pas(npages);
	for (uint32_t i = 0; i < npages; ++i)
		pas[i] = base + uint64_t(i) * 0x2000ULL;
	return pas;
}
}  // namespace

bool switch_dma_alloc(switch_dma_buffer *out, size_t size, uint64_t, IOOptionBits)
{
	++gDmaAllocCount;
	if (gFailDmaOnCall && gDmaAllocCount == gFailDmaOnCall)
		return false;
	// Reject 1 GiB / 512 MiB window probes so the host test keeps a small 256 MiB table (65 pages).
	if (size > (65u * 4096u))
		return false;
	void *mem = nullptr;
	if (posix_memalign(&mem, 4096, size) != 0)
		return false;
	memset(mem, 0, size);
	out->memory = reinterpret_cast<IOBufferMemoryDescriptor *>(1);
	out->va = static_cast<uint8_t *>(mem);
	out->pa = gNextDmaPa;
	out->size = size;
	gNextDmaPa = (gNextDmaPa + size + 0xfffULL) & ~0xfffULL;
	++gDmaLiveCount;
	if (size == SWITCH_HW_PAGE_SIZE)
		gCapturedSink = *out;
	else
		gCapturedTables = *out;
	return true;
}

void switch_dma_free(switch_dma_buffer *buffer)
{
	if (!buffer || !buffer->va)
		return;
	if (buffer->va == gCapturedSink.va)
		gCapturedSink = {};
	if (buffer->va == gCapturedTables.va)
		gCapturedTables = {};
	free(buffer->va);
	*buffer = {};
	--gDmaLiveCount;
}

bool TegraSMMURamView::init(uint32_t, uint32_t, bool)
{
	ready_ = true;
	return true;
}

int TegraSMMURamView::attach(uint32_t, uint32_t, uint32_t, bool, uint32_t, uint32_t, char *line,
			     size_t size)
{
	if (gFailRamAttach) {
		snprintf(line, size, "injected attach error");
		return -1;
	}
	return 0;
}

bool TegraSMMURamView::holdPages(const uint64_t *, uint32_t)
{
	return true;
}

void TegraSMMURamViewEnv::sync()
{
}

void TegraSMMURamViewEnv::clean(const void *, size_t)
{
}

void TegraSMMURamViewEnv::flush(uint32_t, const switch_smmu_table_flush *, uint32_t)
{
}

void TegraSMMURamViewEnv::flushAsid(uint32_t)
{
}

TegraSMMUIdentityTable *TegraSMMURamViewEnv::makeTable()
{
	return nullptr;
}

extern "C" void switch_smmu_stats_window(char *line, size_t size)
{
	if (line && size)
		line[0] = '\0';
}

extern "C" uint32_t tegra_smmu_read(uint32_t)
{
	return 0;
}

extern "C" int tegra_smmu_attach(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char *, size_t)
{
	return 0;
}

extern "C" void tegra_smmu_detach(uint32_t, uint32_t)
{
}

extern "C" void tegra_smmu_flush(uint32_t)
{
	++gFullFlushCalls;
}

extern "C" void switch_smmu_flush_range(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
	++gFlushRangeCalls;
}

namespace
{
TEST(SwitchGpuSmmuPadded, MapsRealPagesAndWritableZeroedSinkTailAndUnmapsCleanly)
{
	switch_ios::test::ExpectPassesInFreshProcess([] {
		resetMocks();
		ASSERT_EQ(switch_gpu_smmu_init(), 0);
		ASSERT_EQ(switch_gpu_smmu_ready(), 1);
		ASSERT_NE(gCapturedSink.pa, 0u);
		ASSERT_NE(gCapturedSink.va, nullptr);
		ASSERT_NE(gCapturedTables.va, nullptr);
		EXPECT_EQ(gCapturedSink.size, size_t(SWITCH_HW_PAGE_SIZE));
		for (size_t b = 0; b < SWITCH_HW_PAGE_SIZE; ++b)
			ASSERT_EQ(gCapturedSink.va[b], 0u)
				<< "sink page must be zeroed at byte " << b;

		uint64_t totalBefore = 0, freeBefore = 0;
		switch_gpu_smmu_usage(&totalBefore, &freeBefore);
		ASSERT_GT(totalBefore, 0u);
		EXPECT_EQ(totalBefore, freeBefore);
		const unsigned dmaLiveAfterInit = gDmaLiveCount;

		const auto pages17 = scatteredPages(17, 0x80001000ULL);
		const auto pages900 = scatteredPages(900, 0x81001000ULL);
		const uint64_t iova17 = switch_gpu_smmu_map_padded(pages17.data(), 17, 32);
		const uint64_t iova900 = switch_gpu_smmu_map_padded(pages900.data(), 900, 912);
		ASSERT_NE(iova17, 0u);
		ASSERT_NE(iova900, 0u);
		EXPECT_EQ(iova17 & (SWITCH_GPU_SMMU_GRANULE - 1u), 0u);
		EXPECT_EQ(iova900 & (SWITCH_GPU_SMMU_GRANULE - 1u), 0u);
		EXPECT_EQ(gDmaLiveCount, dmaLiveAfterInit) << "mapping reuses the single sink page";

		auto verifyMapped = [](uint64_t base, const std::vector<uint64_t> &pas,
				       uint32_t padded) {
			TegraSMMUDomain d = domainView();
			for (uint32_t i = 0; i < padded; ++i) {
				const uint64_t addr = base + uint64_t(i) * SWITCH_HW_PAGE_SIZE;
				const uint64_t expected =
					i < pas.size() ? pas[i] : gCapturedSink.pa;
				EXPECT_EQ(d.translate(addr), expected) << i;
				const uint32_t *pte = d.pte(addr, false);
				ASSERT_NE(pte, nullptr) << i;
				EXPECT_EQ(*pte, TegraSMMUDomain::entry(expected, true)) << i;
			}
		};
		verifyMapped(iova17, pages17, 32);
		verifyMapped(iova900, pages900, 912);

		uint64_t totalMid = 0, freeMid = 0;
		switch_gpu_smmu_usage(&totalMid, &freeMid);
		EXPECT_EQ(freeBefore - freeMid, uint64_t(32 + 912) * SWITCH_HW_PAGE_SIZE);

		// Unmapping the first padded surface clears every real and sink PTE without touching the second or freeing gSink.
		switch_gpu_smmu_unmap(iova17, 32);
		{
			TegraSMMUDomain d = domainView();
			for (uint32_t i = 0; i < 32; ++i)
				EXPECT_EQ(d.translate(iova17 + uint64_t(i) * SWITCH_HW_PAGE_SIZE),
					  UINT64_MAX)
					<< i;
		}
		verifyMapped(iova900, pages900, 912);
		EXPECT_NE(gCapturedSink.pa, 0u);
		EXPECT_EQ(gDmaLiveCount, dmaLiveAfterInit);
		EXPECT_GT(gFlushRangeCalls, 0u);

		switch_gpu_smmu_unmap(iova900, 912);
		{
			TegraSMMUDomain d = domainView();
			for (uint32_t i = 0; i < 912; ++i)
				EXPECT_EQ(d.translate(iova900 + uint64_t(i) * SWITCH_HW_PAGE_SIZE),
					  UINT64_MAX)
					<< i;
		}
		uint64_t totalAfter = 0, freeAfter = 0;
		switch_gpu_smmu_usage(&totalAfter, &freeAfter);
		EXPECT_EQ(freeAfter, freeBefore);
		EXPECT_EQ(gDmaLiveCount, dmaLiveAfterInit);

		// Invalid inputs and aliasing the shared sink PA are refused without leaking IOVA space.
		EXPECT_EQ(switch_gpu_smmu_map_padded(nullptr, 17, 32), 0u);
		EXPECT_EQ(switch_gpu_smmu_map_padded(pages17.data(), 0, 16), 0u);
		EXPECT_EQ(switch_gpu_smmu_map_padded(pages17.data(), 17, 16), 0u);
		EXPECT_EQ(switch_gpu_smmu_map_padded(pages17.data(), 17, 20), 0u);
		EXPECT_EQ(switch_gpu_smmu_map_padded(pages17.data(), 17, 48), 0u);

		auto badUnaligned = pages17;
		badUnaligned[4] |= 0x100ULL;
		EXPECT_EQ(switch_gpu_smmu_map_padded(badUnaligned.data(), 17, 32), 0u);

		auto badHigh = pages17;
		badHigh[4] = TegraSMMUEngine::kPageLimit;
		EXPECT_EQ(switch_gpu_smmu_map_padded(badHigh.data(), 17, 32), 0u);

		auto aliasSink = pages17;
		aliasSink[4] = gCapturedSink.pa;
		EXPECT_EQ(switch_gpu_smmu_map_padded(aliasSink.data(), 17, 32), 0u);

		switch_gpu_smmu_usage(&totalAfter, &freeAfter);
		EXPECT_EQ(freeAfter, freeBefore);
	});
}

TEST(SwitchGpuSmmuPadded, FailedInitReleasesSinkPageAndLeavesNotReady)
{
	switch_ios::test::ExpectPassesInFreshProcess([] {
		resetMocks();
		gFailRamAttach = true;
		EXPECT_EQ(switch_gpu_smmu_init(), -5);
		EXPECT_EQ(switch_gpu_smmu_ready(), 0);
		EXPECT_EQ(gCapturedSink.pa, 0u);
		EXPECT_EQ(gCapturedSink.va, nullptr);
		EXPECT_EQ(gDmaLiveCount, 0u);
	});

	switch_ios::test::ExpectPassesInFreshProcess([] {
		resetMocks();
		// Calls 1 & 2 fail the 1 GiB / 512 MiB window probes; call 3 allocates the 256 MiB table;
		// call 4 allocates the sink page. Failing call 4 must tear down cleanly.
		gFailDmaOnCall = 4;
		EXPECT_EQ(switch_gpu_smmu_init(), -12);
		EXPECT_EQ(switch_gpu_smmu_ready(), 0);
		EXPECT_EQ(gCapturedSink.pa, 0u);
		EXPECT_EQ(gDmaLiveCount, 0u);
	});
}
}  // namespace
