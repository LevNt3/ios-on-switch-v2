// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <cstdlib>
#include <vector>

#include "drivers/TegraGM20B/test/gm20b_instmem_batch_stubs.h"
extern "C" {
#include "drivers/TegraGM20B/nouveau/include/nvkm/subdev/instmem.h"
}

namespace
{
enum class EventKind {
	LtcFlush,
	LtcInvalidate,
	LtcInvalidateOnly,
	DmaFree,
	Kfree,
};

struct Event {
	EventKind kind;
	dma_addr_t handle = 0;
	size_t size = 0;
	unsigned long attrs = 0;
	bool chanLockHeld = false;
};

struct FixtureState {
	u64 threadId = 1;
	int gpuOrdered = 0;
	bool chanLockHeld = false;
	std::vector<Event> events;
};

FixtureState *gState = nullptr;
}  // namespace

extern "C" u64 nvxnu_current_thread(void)
{
	return gState->threadId;
}

extern "C" int nvxnu_gpu_ordered(void)
{
	return gState->gpuOrdered;
}

extern "C" void nvkm_ltc_flush(struct nvkm_ltc *)
{
	gState->events.push_back({EventKind::LtcFlush, 0, 0, 0, gState->chanLockHeld});
}

extern "C" void nvkm_ltc_invalidate(struct nvkm_ltc *)
{
	gState->events.push_back({EventKind::LtcInvalidate, 0, 0, 0, gState->chanLockHeld});
}

extern "C" void nvkm_ltc_invalidate_only(struct nvkm_ltc *)
{
	gState->events.push_back({EventKind::LtcInvalidateOnly, 0, 0, 0, gState->chanLockHeld});
}

extern "C" void dma_free_attrs(struct device *, size_t size, void *, dma_addr_t handle,
			       unsigned long attrs)
{
	gState->events.push_back({EventKind::DmaFree, handle, size, attrs, gState->chanLockHeld});
}

extern "C" void kfree(void *ptr)
{
	if (!ptr)
		return;
	gState->events.push_back({EventKind::Kfree, 0, 0, 0, gState->chanLockHeld});
	std::free(ptr);
}

namespace
{
class GM20BInstmemBatchTest : public testing::Test
{
protected:
	static constexpr unsigned long kAttrs = 0x5aUL;
	FixtureState state{};
	nvkm_device device{};
	struct device dev{1};
	nvkm_ltc ltc{1};
	nvkm_instmem *imem = nullptr;

	void SetUp() override
	{
		gState = &state;
		imem = gm20b_test_instmem_init(&device, &dev, &ltc, kAttrs);
	}

	void TearDown() override
	{
		gm20b_test_instmem_destroy(imem);
		gState = nullptr;
	}

	nvkm_memory *makeDmaObj(u32 pages, dma_addr_t handle, bool pageTable = false,
				bool writeOnly = false)
	{
		return gm20b_test_instobj_dma_new(imem, pages,
						  reinterpret_cast<void *>(handle + 0x100000),
						  handle, pageTable, writeOnly);
	}

	unsigned count(EventKind kind) const
	{
		unsigned n = 0;
		for (const auto &e : state.events) {
			if (e.kind == kind)
				++n;
		}
		return n;
	}
};
}  // namespace

TEST_F(GM20BInstmemBatchTest, BatchedDtorDefersSingleLtcInvalidateBeforeAllDmaFreesOutsideLock)
{
	nvkm_memory *instblk = makeDmaObj(1, 0x80001000);
	nvkm_memory *grctx = makeDmaObj(64, 0x80040000);
	nvkm_memory *zcull = makeDmaObj(8, 0x80090000);

	state.chanLockHeld = true;
	nvkm_instobj_batch_begin(&device);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(instblk));
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(grctx));
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(zcull));
	const nvkm_instobj_batch batch = nvkm_instobj_batch_end(&device);
	state.chanLockHeld = false;

	EXPECT_TRUE(state.events.empty());
	EXPECT_NE(batch.deferred_frees, nullptr);

	nvkm_instobj_batch_flush(&device, batch);

	EXPECT_EQ(count(EventKind::LtcInvalidate), 1u);
	EXPECT_EQ(count(EventKind::LtcInvalidateOnly), 0u);
	EXPECT_EQ(count(EventKind::DmaFree), 3u);
	EXPECT_EQ(count(EventKind::Kfree), 3u);

	ASSERT_FALSE(state.events.empty());
	EXPECT_EQ(state.events.front().kind, EventKind::LtcInvalidate);
	EXPECT_FALSE(state.events.front().chanLockHeld);
	for (size_t i = 1; i < state.events.size(); ++i) {
		EXPECT_NE(state.events[i].kind, EventKind::LtcInvalidate);
		EXPECT_FALSE(state.events[i].chanLockHeld);
		if (state.events[i].kind == EventKind::DmaFree)
			EXPECT_EQ(state.events[i].attrs, kAttrs);
	}
}

TEST_F(GM20BInstmemBatchTest, SyncFlushesWriteOnlyPendingWithoutReleasingDeferredDmaFrees)
{
	nvkm_memory *woPt = makeDmaObj(1, 0x81001000, true, true);
	nvkm_memory *grctx = makeDmaObj(16, 0x81020000);

	nvkm_instobj_batch_begin(&device);
	gm20b_test_instobj_release_dma(woPt);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(grctx));
	EXPECT_TRUE(state.events.empty());

	nvkm_instobj_batch_sync(&device);
	EXPECT_EQ(count(EventKind::LtcInvalidateOnly), 1u);
	EXPECT_EQ(count(EventKind::LtcInvalidate), 0u);
	EXPECT_EQ(count(EventKind::DmaFree), 0u);

	const nvkm_instobj_batch batch = nvkm_instobj_batch_end(&device);
	nvkm_instobj_batch_flush(&device, batch);

	EXPECT_EQ(count(EventKind::LtcInvalidate), 1u);
	EXPECT_EQ(count(EventKind::DmaFree), 1u);
	EXPECT_EQ(count(EventKind::Kfree), 1u);

	EXPECT_FALSE(gm20b_test_instobj_dtor_dma_deferred(woPt));
	EXPECT_EQ(count(EventKind::LtcInvalidate), 1u);
	EXPECT_EQ(count(EventKind::DmaFree), 2u);
}

TEST_F(GM20BInstmemBatchTest, PauseFlushesAndReleasesDeferredDmaFrees)
{
	nvkm_memory *ctx = makeDmaObj(4, 0x82000000);

	nvkm_instobj_batch_begin(&device);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(ctx));
	EXPECT_TRUE(state.events.empty());

	const unsigned depth = nvkm_instobj_batch_pause(&device);
	EXPECT_EQ(depth, 1u);
	ASSERT_EQ(state.events.size(), 3u);
	EXPECT_EQ(state.events[0].kind, EventKind::LtcInvalidate);
	EXPECT_EQ(state.events[1].kind, EventKind::DmaFree);
	EXPECT_EQ(state.events[2].kind, EventKind::Kfree);

	nvkm_instobj_batch_resume(&device, depth);
	const nvkm_instobj_batch batch = nvkm_instobj_batch_end(&device);
	EXPECT_EQ(batch.pending, 0u);
	EXPECT_EQ(batch.deferred_frees, nullptr);
}

TEST_F(GM20BInstmemBatchTest, UnbatchedAndFullSlotsFallBackToImmediateInvalidateBeforeFree)
{
	nvkm_memory *unbatched = makeDmaObj(2, 0x83000000);
	EXPECT_FALSE(gm20b_test_instobj_dtor_dma_deferred(unbatched));
	ASSERT_EQ(state.events.size(), 3u);
	EXPECT_EQ(state.events[0].kind, EventKind::LtcInvalidate);
	EXPECT_EQ(state.events[1].kind, EventKind::DmaFree);
	EXPECT_EQ(state.events[2].kind, EventKind::Kfree);

	state.events.clear();
	for (u64 tid = 10; tid < 18; ++tid) {
		state.threadId = tid;
		nvkm_instobj_batch_begin(&device);
	}
	state.threadId = 99;
	nvkm_instobj_batch_begin(&device);
	nvkm_memory *overflow = makeDmaObj(3, 0x83100000);
	EXPECT_FALSE(gm20b_test_instobj_dtor_dma_deferred(overflow));
	ASSERT_EQ(state.events.size(), 3u);
	EXPECT_EQ(state.events[0].kind, EventKind::LtcInvalidate);
	EXPECT_EQ(state.events[1].kind, EventKind::DmaFree);
	EXPECT_EQ(state.events[2].kind, EventKind::Kfree);
	nvkm_instobj_batch_end(&device);

	for (u64 tid = 10; tid < 18; ++tid) {
		state.threadId = tid;
		nvkm_instobj_batch_end(&device);
	}
}

TEST_F(GM20BInstmemBatchTest, ConcurrentThreadsIsolateDeferredFreesAndNestedBatches)
{
	nvkm_memory *objA1 = makeDmaObj(1, 0x84001000);
	nvkm_memory *objA2 = makeDmaObj(2, 0x84002000);
	nvkm_memory *objB = makeDmaObj(3, 0x84004000);

	state.threadId = 1;
	nvkm_instobj_batch_begin(&device);
	nvkm_instobj_batch_begin(&device);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(objA1));
	const nvkm_instobj_batch inner = nvkm_instobj_batch_end(&device);
	EXPECT_EQ(inner.pending, 0u);
	EXPECT_EQ(inner.deferred_frees, nullptr);

	state.threadId = 2;
	nvkm_instobj_batch_begin(&device);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(objB));
	const nvkm_instobj_batch batchB = nvkm_instobj_batch_end(&device);

	state.threadId = 1;
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(objA2));
	const nvkm_instobj_batch batchA = nvkm_instobj_batch_end(&device);

	nvkm_instobj_batch_flush(&device, batchB);
	EXPECT_EQ(count(EventKind::LtcInvalidate), 1u);
	EXPECT_EQ(count(EventKind::DmaFree), 1u);
	EXPECT_EQ(state.events[1].handle, 0x84004000u);

	state.events.clear();
	nvkm_instobj_batch_flush(&device, batchA);
	EXPECT_EQ(count(EventKind::LtcInvalidate), 1u);
	EXPECT_EQ(count(EventKind::DmaFree), 2u);
	EXPECT_EQ(state.events[0].kind, EventKind::LtcInvalidate);
}

TEST_F(GM20BInstmemBatchTest, ReleaseFreesDeferredNodesWithoutExtraLtcInvalidate)
{
	nvkm_memory *obj = makeDmaObj(4, 0x85000000);

	nvkm_instobj_batch_begin(&device);
	EXPECT_TRUE(gm20b_test_instobj_dtor_dma_deferred(obj));
	const nvkm_instobj_batch batch = nvkm_instobj_batch_end(&device);

	nvkm_instobj_batch_release(batch);
	EXPECT_EQ(count(EventKind::LtcInvalidate), 0u);
	EXPECT_EQ(count(EventKind::DmaFree), 1u);
	EXPECT_EQ(count(EventKind::Kfree), 1u);
}
