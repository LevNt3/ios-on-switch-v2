// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <future>
#include <map>
#include <random>
#include <string>
#include <vector>
#define SWITCH_KQUEUE_NO_COPY_CHAN 1
#define SWITCH_KQUEUE_NO_VM_MAP_WRAPPER 1
#include "switch_gpu_kqueue_fixture.h"
#include "drivers/TegraGM20B/SwitchGpuVmCompress.h"
#include "kits/SwitchGM20B/SwitchGM20BCompute.h"

namespace
{
// Exact port of XNU's arm64 WKdmDecompress_4k.s / WKdmDecompress_16k.s (including header validation,
// NEON-interleaved 2-bit tag & 4-bit qpos unpack, 10-bit lowbits unpack, MZV 17185, and zero-init dict).
bool xnuWkdmDecompress(const uint8_t *src, uint32_t srcBytes, uint8_t *dst, uint32_t pageBytes)
{
	const uint32_t pageWords = pageBytes >> 2;
	const uint32_t tagWords = pageWords >> 4;
	uint32_t firstWord = 0;
	memcpy(&firstWord, src, 4);
	if (firstWord == SWITCH_GPU_VM_COMPRESS_MZV_MAGIC) {
		if (srcBytes < 10u || ((srcBytes - 4u) % 6u) != 0u)
			return false;
		memset(dst, 0, pageBytes);
		for (uint32_t off = 4u; off < srcBytes; off += 6u) {
			uint32_t word = 0;
			uint16_t byteIdx = 0;
			memcpy(&word, src + off, 4);
			memcpy(&byteIdx, src + off + 4, 2);
			if (uint32_t(byteIdx) + 4u > pageBytes || (byteIdx & 3u) != 0u)
				return false;
			memcpy(dst + byteIdx, &word, 4);
		}
		return true;
	}

	if (srcBytes < (3u + tagWords) * 4u || (srcBytes & 3u) != 0u)
		return false;
	uint32_t hdr[3];
	memcpy(hdr, src, 12);
	const uint32_t qposStart = hdr[0];
	const uint32_t lowStart = hdr[1];
	const uint32_t lowEnd = hdr[2];
	// Mirror XNU WKdm_hv upper-16-bit and monotonicity checks.
	if ((qposStart >> 16) || (lowStart >> 16) || (lowEnd >> 16))
		return false;
	if (qposStart < 3u + tagWords || lowStart < qposStart || lowEnd < lowStart ||
	    lowEnd * 4u != srcBytes)
		return false;

	std::vector<uint8_t> tags(pageWords);
	for (uint32_t g = 0; g < tagWords; ++g) {
		uint32_t w = 0;
		memcpy(&w, src + (3u + g) * 4u, 4);
		for (uint32_t j = 0; j < 16u; ++j) {
			const uint32_t shift = ((j & 3u) << 3) + ((j >> 2) << 1);
			tags[(g << 4) + j] = uint8_t((w >> shift) & 3u);
		}
	}

	std::vector<uint8_t> qpos;
	qpos.reserve((lowStart - qposStart) * 8u);
	for (uint32_t wIdx = qposStart; wIdx < lowStart; ++wIdx) {
		uint32_t w = 0;
		memcpy(&w, src + wIdx * 4u, 4);
		for (uint32_t j = 0; j < 8u; ++j) {
			const uint32_t shift = ((j & 3u) << 3) + (j & 4u);
			qpos.push_back(uint8_t((w >> shift) & 15u));
		}
	}

	std::vector<uint16_t> lowBits;
	lowBits.reserve((lowEnd - lowStart) * 3u);
	for (uint32_t wIdx = lowStart; wIdx < lowEnd; ++wIdx) {
		uint32_t w = 0;
		memcpy(&w, src + wIdx * 4u, 4);
		lowBits.push_back(uint16_t(w & 0x3ffu));
		lowBits.push_back(uint16_t((w >> 10) & 0x3ffu));
		lowBits.push_back(uint16_t((w >> 20) & 0x3ffu));
	}

	uint32_t dict[16] = {0};
	uint32_t nextMiss = 3u + tagWords;
	size_t nextQp = 0, nextLo = 0;
	auto *out = reinterpret_cast<uint32_t *>(dst);
	for (uint32_t i = 0; i < pageWords; ++i) {
		switch (tags[i]) {
		case 0:
			out[i] = 0u;
			break;
		case 1: {
			if (nextQp >= qpos.size() || nextLo >= lowBits.size())
				return false;
			const uint8_t q = qpos[nextQp++];
			const uint32_t word = (dict[q] & 0xfffffc00u) | lowBits[nextLo++];
			dict[q] = word;
			out[i] = word;
			break;
		}
		case 2: {
			if (nextMiss >= qposStart)
				return false;
			uint32_t x = 0;
			memcpy(&x, src + nextMiss * 4u, 4);
			++nextMiss;
			const uint32_t k = (x >> 10) & 0xffu;
			const uint32_t idx =
				(kSwitchGpuVmCompressHashPacked[k >> 3] >> ((k & 7u) << 2)) & 15u;
			dict[idx] = x;
			out[i] = x;
			break;
		}
		case 3: {
			if (nextQp >= qpos.size())
				return false;
			out[i] = dict[qpos[nextQp++]];
			break;
		}
		default:
			return false;
		}
	}
	return nextMiss == qposStart;
}

struct MockPoolPage {
	std::vector<uint8_t> bytes;
	uint64_t pa;
};

using switch_kqueue_fixture::pump;
auto &mockChan = switch_kqueue_fixture::gpu;
auto &fenceCb = switch_kqueue_fixture::fenceCallback;
auto &fenceArg = switch_kqueue_fixture::fenceContext;

volatile uint32_t mockFence = 0;
std::vector<MockPoolPage> poolAllocs;
std::map<uint64_t, uint8_t *> physPageMap;
std::map<uint64_t, std::vector<uint64_t>> mappedVaPages;
std::vector<std::string> events;
std::vector<std::vector<uint32_t>> capturedPushes;
std::array<uint32_t, 64> lastQmd;
bool gpuIdle = true;
bool failNextFence = false;
std::atomic<bool> blockUnmap{false};
std::atomic<bool> unmapBlocked{false};
unsigned chanCreates = 0, execCount = 0;

void executeMockCompute(uint64_t pushVa, uint32_t dwords)
{
	const auto &pushPas = mappedVaPages.at(pushVa);
	const auto *pushWords = reinterpret_cast<const uint32_t *>(physPageMap.at(pushPas[0]));
	capturedPushes.emplace_back(pushWords, pushWords + dwords);

	// Locate SEND_PCAS_A in push stream to extract QMD VA and verify 0xB1C0 subchannel.
	uint64_t qmdVa = 0;
	for (uint32_t i = 0; i < dwords; ++i) {
		const uint32_t hdr = pushWords[i];
		const uint32_t subc = (hdr >> 13) & 7u;
		EXPECT_EQ(subc, 1u);  // SUBC_NVB1C0
		const uint32_t mthd = (hdr & 0xfffu) << 2;
		const uint32_t op = hdr >> 29;
		if (op == 1u) {
			const uint32_t cnt = (hdr >> 16) & 0x1fffu;
			if (mthd == NVB1C0_SEND_PCAS_A && cnt >= 1u)
				qmdVa = uint64_t(pushWords[i + 1]) << 8;
			i += cnt;
		}
	}
	ASSERT_NE(qmdVa, 0u);
	auto *ctrl = reinterpret_cast<switch_gpu_vm_compress_control *>(
		physPageMap.at(mappedVaPages.at(qmdVa)[0]));
	memcpy(lastQmd.data(), ctrl->qmd, sizeof(lastQmd));

	const uint32_t count = ctrl->params[0];
	const uint32_t pageWords = ctrl->params[1];
	const uint32_t limit = ctrl->params[2];
	const uint64_t srcVa = uint64_t(ctrl->set0[0]) | (uint64_t(ctrl->set0[1]) << 32);
	const uint64_t dstVa = uint64_t(ctrl->set0[4]) | (uint64_t(ctrl->set0[5]) << 32);
	const auto &srcPas = mappedVaPages.at(srcVa);
	const auto &dstPas = mappedVaPages.at(dstVa);
	const uint32_t hwPerPage = (pageWords << 2) >> 12;

	std::vector<uint32_t> tmpIn(pageWords), tmpOut(pageWords);
	for (uint32_t p = 0; p < count; ++p) {
		for (uint32_t k = 0; k < hwPerPage; ++k)
			memcpy(reinterpret_cast<uint8_t *>(tmpIn.data()) + k * 4096u,
			       physPageMap.at(srcPas[p * hwPerPage + k]), 4096u);
		const uint32_t sz = switch_gpu_vm_compress_page_reference(
			tmpIn.data(), tmpOut.data(), pageWords, limit);
		for (uint32_t k = 0; k < hwPerPage; ++k)
			memcpy(physPageMap.at(dstPas[p * hwPerPage + k]),
			       reinterpret_cast<const uint8_t *>(tmpOut.data()) + k * 4096u, 4096u);
		ctrl->out_sizes[p] = sz;
	}
}

class VmCompressTest : public testing::Test
{
protected:
	void SetUp() override
	{
		switch_kqueue_fixture::kmapVa = 0x8000000000ULL;
		events.clear();
		capturedPushes.clear();
		gpuIdle = true;
		failNextFence = false;
		blockUnmap.store(false);
		unmapBlocked.store(false);
		execCount = 0;
		mockChan.failed = false;
	}
};

}  // namespace

extern "C" int tgm_gpu_awake_idle_for_bg(void)
{
	return gpuIdle ? 1 : 0;
}

extern "C" uint64_t switch_gpu_vm_compress_test_kvtophys(const void *va)
{
	const auto addr = reinterpret_cast<uintptr_t>(va);
	if ((addr & 0xfffu) != 0)
		return 0;
	const uint64_t pa = 0x80000000ULL + (addr & 0x0fffffffULL);
	physPageMap[pa] = const_cast<uint8_t *>(static_cast<const uint8_t *>(va));
	return pa;
}

extern "C" void *tgm_pool_alloc(uint64_t bytes, uint64_t, uint64_t *pa)
{
	static uint64_t nextPa = 0x10000000ULL;
	const uint64_t base = nextPa;
	nextPa += (bytes + 0xfffULL) & ~0xfffULL;
	poolAllocs.push_back({std::vector<uint8_t>(bytes, 0), base});
	auto &entry = poolAllocs.back();
	for (uint64_t off = 0; off < bytes; off += 4096)
		physPageMap[base + off] = entry.bytes.data() + off;
	*pa = base;
	return entry.bytes.data();
}

extern "C" int tgm_fence_kernel(unsigned int which, volatile uint32_t **va, uint64_t *page,
				uint32_t *offset)
{
	EXPECT_EQ(which, TGM_FENCE_KERNEL_VM_COMPRESS);
	*va = &mockFence;
	*page = 0x0f000000ULL;
	*offset = 0;
	return 0;
}

extern "C" int switch_gpu_vm_map_volatile(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
					  uint64_t, uint8_t, int, int, switch_gpu_mapping **out)
{
	mappedVaPages[va].assign(mem->pages, mem->pages + mem->count);
	*out = new switch_gpu_mapping{va, bytes};
	return 0;
}

extern "C" void switch_gpu_vm_unmap(tgm_vm *, switch_gpu_mapping **mapping)
{
	if (*mapping) {
		if (blockUnmap.load()) {
			unmapBlocked.store(true);
			unmapBlocked.notify_all();
			while (blockUnmap.load())
				blockUnmap.wait(true);
		}
		mappedVaPages.erase((*mapping)->address);
		delete *mapping;
		*mapping = nullptr;
	}
}

extern "C" int tgm_chan_new(tgm_vm *, const void *, volatile uint32_t *, uint64_t, const char *,
			    int critical, tgm_chan **out)
{
	EXPECT_EQ(critical, 0);
	++chanCreates;
	mockChan = {};
	*out = &mockChan;
	return 0;
}

extern "C" int tgm_chan_exec(tgm_chan *chan, const tgm_push *push, uint32_t count, uint32_t *seqno,
			     const tgm_prof *)
{
	EXPECT_EQ(count, 1u);
	++execCount;
	events.push_back("EXEC");
	*seqno = ++chan->submitted;
	const uint64_t pushVa = push->va;
	const uint32_t dwords = push->dwords;
	const bool fail = failNextFence;
	failNextFence = false;
	std::thread([pushVa, dwords, fail]() {
		if (!fail)
			executeMockCompute(pushVa, dwords);
		while (switch_zero_sleepers.load() == 0)
			std::this_thread::yield();
		mockChan.completed = mockChan.submitted;
		mockChan.failed = fail;
		if (fenceCb)
			fenceCb(fenceArg);
		pump();
	}).detach();
	return 0;
}

extern "C" void tgm_cpu_clean_pages(const uint64_t *, uint32_t)
{
	events.push_back("CLEAN_SRC");
}

extern "C" void tgm_cpu_inval_pages(const uint64_t *, uint32_t)
{
	events.push_back("INVAL_DST");
}

TEST_F(VmCompressTest, BatchGatingAndInputValidation)
{
	alignas(4096) uint8_t dst[32 * 4096];
	uint64_t pas[32];
	uint32_t sizes[32];
	for (uint32_t i = 0; i < 32; ++i)
		pas[i] = 0x40000000ULL + uint64_t(i) * 4096ULL;

	for (uint32_t n : {0u, 1u, 16u, 31u})
		EXPECT_EQ(switch_gpu_vm_compress_batch(pas, dst, sizes, n, 4092), -EBUSY);
	EXPECT_EQ(switch_gpu_vm_compress_batch(nullptr, dst, sizes, 32, 4092), -EINVAL);
	EXPECT_EQ(switch_gpu_vm_compress_batch(pas, dst + 64, sizes, 32, 4092), -EINVAL);
	EXPECT_EQ(switch_gpu_vm_compress_batch(pas, dst, sizes, 32, 4096), -EINVAL);

	gpuIdle = false;
	EXPECT_EQ(switch_gpu_vm_compress_batch(pas, dst, sizes, 32, 4092), -EBUSY);
	EXPECT_EQ(execCount, 0u);
}

TEST_F(VmCompressTest, QmdAndComputePushbufferAreValidMaxwellB1C0)
{
	uint32_t qmd[64] = {};
	const switch_gpu_vm_compress_qmd_args args = {65, 0, 0x00200800ULL, 0x00200100ULL,
						      0x00200200ULL};
	ASSERT_EQ(switch_gpu_vm_compress_fill_qmd(&args, qmd), 0);

	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, QMD_MAJOR_VERSION), 1u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, QMD_VERSION), 7u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, SASS_VERSION), 0x30u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, REGISTER_COUNT), 40u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, BARRIER_COUNT), 0u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, SHARED_MEMORY_SIZE), 2048u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, SHADER_LOCAL_MEMORY_LOW_SIZE), 0u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, SHADER_LOCAL_MEMORY_CRS_SIZE), 0u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CTA_THREAD_DIMENSION0), 32u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CTA_RASTER_WIDTH), 3u);  // ceil(65/32)
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_VALID, 0), 1u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_VALID, 1), 1u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_VALID, 2), 1u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_VALID, 3), 0u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_SIZE, 0), 2048u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_SIZE, 1), 256u);
	EXPECT_EQ(NVVAL_MW_GET(qmd, NVB1C0, QMDV01_07, CONSTANT_BUFFER_SIZE, 2), 256u);

	uint32_t pushInit[SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS] = {};
	const uint32_t nInit = switch_gpu_vm_compress_emit_push(
		pushInit, SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS, 0x10000000ULL, 0x00200000ULL, 1);
	EXPECT_GT(nInit, 8u);
	EXPECT_LE(nInit, SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS);

	uint32_t pushRun[SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS] = {};
	const uint32_t nRun = switch_gpu_vm_compress_emit_push(
		pushRun, SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS, 0x10000000ULL, 0x00200000ULL, 0);
	EXPECT_GT(nRun, 4u);
	EXPECT_LT(nRun, nInit);
}

TEST_F(VmCompressTest, EndToEndBatchDispatchCoherencyAndRecovery)
{
	constexpr uint32_t kCount = 48;
	std::vector<uint8_t> srcMem(kCount * 4096u, 0);
	std::vector<uint64_t> srcPas(kCount);
	void *dstRaw = nullptr;
	ASSERT_EQ(posix_memalign(&dstRaw, 4096, kCount * 4096u), 0);
	auto *dstBufs = static_cast<uint8_t *>(dstRaw);
	std::vector<uint32_t> outSizes(kCount, 0);

	std::mt19937 rng(0x13572468u);
	for (uint32_t p = 0; p < kCount; ++p) {
		const uint64_t pa = 0x50000000ULL + uint64_t(p) * 4096ULL;
		srcPas[p] = pa;
		physPageMap[pa] = srcMem.data() + p * 4096u;
		auto *w = reinterpret_cast<uint32_t *>(srcMem.data() + p * 4096u);
		if (p == 0) {
			memset(w, 0, 4096);
		} else if (p == 1) {
			for (uint32_t i = 0; i < 1024; ++i)
				w[i] = 0x12345678u;
		} else if (p < 10) {
			w[p * 7] = rng() | 1u;
			w[500 + p] = rng() | 1u;
		} else if (p < 40) {
			for (uint32_t i = 0; i < 1024; ++i)
				w[i] = (i % 5 == 0) ? 0u
						    : (0x20000000u + ((i & 7u) << 12) +
						       (rng() & 0x3ffu));
		} else {
			for (uint32_t i = 0; i < 1024; ++i)
				w[i] = rng() | 1u;
		}
	}

	ASSERT_EQ(
		switch_gpu_vm_compress_batch(srcPas.data(), dstBufs, outSizes.data(), kCount, 4092),
		0);
	const std::vector<std::string> expectedOrder = {"CLEAN_SRC", "INVAL_DST", "EXEC",
							"INVAL_DST"};
	EXPECT_EQ(events, expectedOrder);
	EXPECT_EQ(outSizes[0], 0u);
	EXPECT_EQ(outSizes[1], 0u);

	uint8_t decomp[4096];
	for (uint32_t p = 2; p < kCount; ++p) {
		if (outSizes[p] <= 4092u) {
			ASSERT_TRUE(
				xnuWkdmDecompress(dstBufs + p * 4096u, outSizes[p], decomp, 4096u))
				<< "page " << p << " size " << outSizes[p];
			ASSERT_EQ(memcmp(decomp, srcMem.data() + p * 4096u, 4096u), 0)
				<< "page " << p;
		} else {
			EXPECT_EQ(outSizes[p], 4096u);
		}
	}

	// Second dispatch skips 0xB1C0 one-time init methods.
	const size_t firstDwords = capturedPushes.back().size();
	ASSERT_EQ(
		switch_gpu_vm_compress_batch(srcPas.data(), dstBufs, outSizes.data(), kCount, 4092),
		0);
	EXPECT_LT(capturedPushes.back().size(), firstDwords);

	// Channel error triggers clean recreate + re-init on next batch.
	failNextFence = true;
	EXPECT_EQ(
		switch_gpu_vm_compress_batch(srcPas.data(), dstBufs, outSizes.data(), kCount, 4092),
		-EIO);
	const unsigned prevChans = chanCreates;
	ASSERT_EQ(
		switch_gpu_vm_compress_batch(srcPas.data(), dstBufs, outSizes.data(), kCount, 4092),
		0);
	EXPECT_EQ(chanCreates, prevChans + 1u);
	EXPECT_EQ(capturedPushes.back().size(), firstDwords);

	free(dstRaw);
}

TEST_F(VmCompressTest, BitExactRoundtripOver1024Pages4KAnd256Pages16K)
{
	std::mt19937 rng(0x574b646du);
	auto verifyWorkload = [&](uint32_t pageBytes, uint32_t totalPages) {
		const uint32_t pageWords = pageBytes >> 2;
		std::vector<uint32_t> orig(pageWords), comp(pageWords), decomp(pageWords);
		uint32_t svCount = 0, mzvCount = 0, wkCount = 0, incompCount = 0;

		for (uint32_t p = 0; p < totalPages; ++p) {
			std::fill(orig.begin(), orig.end(), 0u);
			const uint32_t kind = p % 10u;
			uint32_t limit = pageBytes - 4u;
			if (kind == 0) {
				// All-zero or constant single value
				const uint32_t v = (p == 0) ? 0u : rng();
				std::fill(orig.begin(), orig.end(), v);
			} else if (kind == 1) {
				// MZV sparse (1..40 non-zero words, testing odd/even counts & boundary offsets)
				const uint32_t nz = 1u + (p % 40u);
				for (uint32_t k = 0; k < nz; ++k) {
					uint32_t pos = (k == 0)         ? 0u
						       : (k == nz - 1u) ? (pageWords - 1u)
									: (rng() % pageWords);
					orig[pos] = rng() | 1u;
				}
			} else if (kind == 2) {
				// All small 1..1023 values (exercises initial-zero dictionary partial match + 1024 lowbits tail)
				for (uint32_t i = 0; i < pageWords; ++i)
					orig[i] = 1u + ((i + p) & 0x3feu);
			} else if (kind == 3 || kind == 4) {
				// Dictionary-heavy exact + partial + zero mix
				uint32_t bases[16];
				for (uint32_t b = 0; b < 16; ++b)
					bases[b] = (rng() & 0xfffffc00u) | 0x400u;
				for (uint32_t i = 0; i < pageWords; ++i) {
					const uint32_t r = rng() % 10u;
					if (r < 3u)
						orig[i] = 0u;
					else if (r < 6u)
						orig[i] = bases[rng() % 16u];
					else if (r < 9u)
						orig[i] = bases[rng() % 16u] | (rng() & 0x3ffu);
					else
						orig[i] = rng() | 1u;
				}
			} else if (kind == 5) {
				// Tight byte budget (testing MZV-over-WKdm and budget cutoff)
				limit = 128u + (p % 1024u);
				const uint32_t nz = 1u + (p % 64u);
				for (uint32_t k = 0; k < nz; ++k)
					orig[rng() % pageWords] = rng() | 1u;
			} else if (kind == 6) {
				// Structured pointer/struct memory (typical iOS app heap)
				const uint32_t ptrHi = 0x10400000u + (p << 12);
				for (uint32_t i = 0; i < pageWords; ++i) {
					const uint32_t lane = i & 7u;
					if (lane == 0 || lane == 2)
						orig[i] = ptrHi | ((i * 8u) & 0x3ffu);
					else if (lane == 1 || lane == 3)
						orig[i] = 0x00000001u;
					else if (lane == 4)
						orig[i] = rng() & 0xffu;
					else
						orig[i] = 0u;
				}
			} else if (kind == 7) {
				// Pure exact dictionary repeats (qpos mod 8 coverage)
				const uint32_t n = 1u + (p % 31u);
				for (uint32_t i = 0; i < n; ++i)
					orig[i] = 0xabcd0000u;
			} else if (kind == 8) {
				// High entropy / incompressible
				for (uint32_t i = 0; i < pageWords; ++i)
					orig[i] = rng() | 1u;
			} else {
				// Mixed half-zero, half-random
				for (uint32_t i = 0; i < pageWords; ++i)
					orig[i] = (i & 1u) ? (rng() | 1u) : 0u;
			}

			std::fill(comp.begin(), comp.end(), 0xcdcdcdcdu);
			const uint32_t sz = switch_gpu_vm_compress_page_reference(
				orig.data(), comp.data(), pageWords, limit);
			if (sz == 0u) {
				++svCount;
				for (uint32_t i = 1; i < pageWords; ++i)
					ASSERT_EQ(orig[i], orig[0]);
			} else if (sz > limit) {
				++incompCount;
				EXPECT_EQ(sz, pageBytes);
			} else {
				if (comp[0] == SWITCH_GPU_VM_COMPRESS_MZV_MAGIC)
					++mzvCount;
				else
					++wkCount;
				std::fill(decomp.begin(), decomp.end(), 0xefefefefu);
				ASSERT_TRUE(xnuWkdmDecompress(
					reinterpret_cast<const uint8_t *>(comp.data()), sz,
					reinterpret_cast<uint8_t *>(decomp.data()), pageBytes))
					<< "pageBytes=" << pageBytes << " p=" << p << " sz=" << sz;
				ASSERT_EQ(decomp, orig)
					<< "pageBytes=" << pageBytes << " p=" << p << " sz=" << sz;
			}
		}
		EXPECT_GT(svCount, 0u);
		EXPECT_GT(mzvCount, 0u);
		EXPECT_GT(wkCount, 0u);
		EXPECT_GT(incompCount, 0u);
	};

	verifyWorkload(4096u, 1024u);
	verifyWorkload(16384u, 256u);
}

TEST_F(VmCompressTest, SuspendDoesNotDeadlockWhileUnmapBlocksOnClosedGate)
{
	constexpr uint32_t kCount = 32;
	std::vector<uint8_t> srcMem(kCount * 4096u, 0);
	std::vector<uint64_t> srcPas(kCount);
	void *dstRaw = nullptr;
	ASSERT_EQ(posix_memalign(&dstRaw, 4096, kCount * 4096u), 0);
	auto *dstBufs = static_cast<uint8_t *>(dstRaw);
	std::vector<uint32_t> outSizes(kCount, 0);
	for (uint32_t p = 0; p < kCount; ++p) {
		const uint64_t pa = 0x60000000ULL + uint64_t(p) * 4096ULL;
		srcPas[p] = pa;
		physPageMap[pa] = srcMem.data() + p * 4096u;
	}
	blockUnmap.store(true);
	auto worker = std::async(std::launch::async, [&] {
		return switch_gpu_vm_compress_batch(srcPas.data(), dstBufs, outSizes.data(), kCount,
						    4092);
	});
	while (!unmapBlocked.load())
		unmapBlocked.wait(false);
	switch_gpu_vm_compress_suspend();
	blockUnmap.store(false);
	blockUnmap.notify_all();
	ASSERT_EQ(worker.get(), 0);
	free(dstRaw);
}
