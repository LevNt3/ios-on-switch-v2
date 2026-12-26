// SPDX-License-Identifier: MIT
// TegraGM20BTiled.cpp's hash-free O(1) NoTile lookup on the host: proves empty-table and miss fast paths never call
// tgm_coh_pages(), and backing-scoped forbid/check only touch pas[0], pas[npages/2], and pas[npages-1].
#include <gtest/gtest.h>

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "bazel/testing/fresh_process.h"
#include "bazel/testing/source_text.h"
#include "drivers/TegraGM20B/SwitchGpuPathStats.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/TegraGM20BLayoutAsk.h"
#include "drivers/TegraGM20B/TegraGM20BRelayout.h"
#include "drivers/TegraGM20B/TegraGM20BTiled.h"

struct tgm_coh {
	uint32_t surfaceId;
	const uint64_t *pas;
	uint32_t npages;
	bool unshared;
	tgm_tiled *tiled;
	bool pitchMapped = false;
};

namespace
{
unsigned gPagesCalls;
unsigned gUnsharedCalls;

struct GuardedPages {
	uint64_t *pas = nullptr;
	uint32_t npages = 0;
	size_t bytes = 0;

	GuardedPages()
	{
		const size_t pageBytes = static_cast<size_t>(sysconf(_SC_PAGESIZE));
		bytes = pageBytes * 4u;
		void *mem =
			mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		EXPECT_NE(mem, MAP_FAILED);
		pas = static_cast<uint64_t *>(mem);
		npages = static_cast<uint32_t>(bytes / sizeof(uint64_t));
		pas[0] = 0xc0000000ull;
		pas[npages / 2u] = 0xc0000000ull + (uint64_t(npages / 2u) << 12);
		pas[npages - 1u] = 0xc0000000ull + (uint64_t(npages - 1u) << 12);
		// Guard the interior OS page between pas[0] and pas[npages / 2]: any linear scan faults immediately.
		EXPECT_EQ(mprotect(static_cast<char *>(mem) + pageBytes, pageBytes, PROT_NONE), 0);
	}

	~GuardedPages()
	{
		if (pas && pas != MAP_FAILED)
			munmap(pas, bytes);
	}
};
}  // namespace

extern "C" {
void tgm_coh_lock(struct tgm_coh *)
{
}

void tgm_coh_unlock(struct tgm_coh *)
{
}

struct tgm_tiled **tgm_coh_tiled(struct tgm_coh *c)
{
	return &c->tiled;
}

int tgm_coh_unshared(const struct tgm_coh *c)
{
	++gUnsharedCalls;
	return c->unshared ? 1 : 0;
}

int tgm_coh_pitch_mapped(const struct tgm_coh *c)
{
	return c && c->pitchMapped ? 1 : 0;
}

void tgm_coh_mark_pitch_mapped(struct tgm_coh *c)
{
	if (c)
		c->pitchMapped = true;
}

int tgm_coh_pinned(const struct tgm_coh *)
{
	return 1;
}

int tgm_coh_fresh(const struct tgm_coh *)
{
	return 1;
}

int tgm_coh_alone(struct tgm_coh *, uint32_t)
{
	return 1;
}

int tgm_coh_is_parked(struct tgm_coh *)
{
	return 0;
}

int tgm_coh_untile_ready(struct tgm_coh *, uint32_t)
{
	return 1;
}

int tgm_coh_compressible(const struct tgm_coh *)
{
	return 0;
}

struct switch_gpu_backing *tgm_coh_backing(const struct tgm_coh *)
{
	return nullptr;
}

int switch_gpu_backing_scanned(const struct switch_gpu_backing *)
{
	return 0;
}

int switch_gpu_smmu_ready(void)
{
	return 0;
}

void tgm_coh_set_pending_kind(struct tgm_coh *, uint32_t)
{
}

void tgm_coh_clear_gpu_dirty(struct tgm_coh *)
{
}

void tgm_coh_tiled_index_add(struct tgm_coh *)
{
}

void tgm_coh_tiled_index_remove(struct tgm_coh *)
{
}

uint32_t tgm_coh_surface_id(const struct tgm_coh *c)
{
	return c->surfaceId;
}

uint32_t tgm_coh_writers(struct tgm_coh *, struct tgm_relayout_writer *, uint32_t)
{
	return 0;
}

struct tgm_relayout_pages tgm_coh_pages(const struct tgm_coh *c)
{
	++gPagesCalls;
	return {c->pas, c->npages};
}

struct tgm_scratch *tgm_scratch_get(uint64_t, int, struct tgm_relayout_pages *)
{
	return nullptr;
}

void tgm_scratch_put(struct tgm_scratch *)
{
}

void tgm_scratch_stats(uint64_t *a, uint64_t *b)
{
	*a = *b = 0;
}

void tgm_cpu_inval_pages(const uint64_t *, uint32_t)
{
}

int tgm_relayout(const struct tgm_relayout_pages *, const struct tgm_relayout_pages *,
		 const struct tgm_layout *, uint32_t, int, const struct tgm_relayout_writer *,
		 uint32_t)
{
	return -1;
}

void tgm_tiled_mark_pages(const uint64_t *, uint32_t)
{
}

void tgm_tiled_unmark_pages(const uint64_t *, uint32_t)
{
}

void tgm_cpu_disconnect_pages(const uint64_t *, uint32_t)
{
}

int tgm_views_untile_prepare(struct tgm_coh *, struct tgm_tiled *)
{
	return 0;
}

void tgm_views_untile_finish(struct tgm_coh *, struct tgm_tiled *)
{
}

void switch_refusal(const char *, const char *, const char *, ...)
{
}
}

TEST(Gm20bTiledNoTile, MissSkipsPageReadAndHitReadsOnlyThreeBoundaryPages)
{
	switch_ios::test::ExpectPassesInFreshProcess([] {
		GuardedPages guarded;

		// Empty table: decide() checks surfaceForbidden() then exits at !tgm_coh_unshared() with 0 tgm_coh_pages().
		tgm_coh shared{4001, guarded.pas, guarded.npages, false, nullptr};
		gPagesCalls = 0;
		gUnsharedCalls = 0;
		EXPECT_EQ(tgm_coherency_layout(&shared, 128, 128, 4, 512, TGM_LAYOUT_ASK_WRITES),
			  0);
		EXPECT_EQ(gPagesCalls, 0u);
		EXPECT_EQ(gUnsharedCalls, 1u);
		tgm_tiled_free(shared.tiled);
		shared.tiled = nullptr;

		// Populated set (same set 4001 & 31 == 4033 & 31): miss still never calls tgm_coh_pages().
		tgm_tiled_forbid_surface(4033);
		gPagesCalls = 0;
		gUnsharedCalls = 0;
		EXPECT_EQ(tgm_coherency_layout(&shared, 128, 128, 4, 512, TGM_LAYOUT_ASK_WRITES),
			  0);
		EXPECT_EQ(gPagesCalls, 0u);
		EXPECT_EQ(gUnsharedCalls, 1u);
		tgm_tiled_free(shared.tiled);
		shared.tiled = nullptr;

		// Forbid and hit on the PROT_NONE-guarded backing: only pas[0], pas[npages/2], pas[npages-1] are touched.
		tgm_tiled_forbid_entry(&shared);
		gPagesCalls = 0;
		gUnsharedCalls = 0;
		EXPECT_EQ(tgm_coherency_layout(&shared, 128, 128, 4, 512, TGM_LAYOUT_ASK_WRITES),
			  0);
		EXPECT_EQ(gPagesCalls, 1u);
		EXPECT_EQ(gUnsharedCalls,
			  0u);  // returned PitchSampledFirst before tgm_coh_unshared()
		tgm_tiled_free(shared.tiled);
		shared.tiled = nullptr;

		// Mutate last page -> mismatch evicts the entry and proceeds to tgm_coh_unshared().
		guarded.pas[guarded.npages - 1u] += 0x1000ull;
		gPagesCalls = 0;
		gUnsharedCalls = 0;
		EXPECT_EQ(tgm_coherency_layout(&shared, 128, 128, 4, 512, TGM_LAYOUT_ASK_WRITES),
			  0);
		EXPECT_EQ(gPagesCalls, 1u);
		EXPECT_EQ(gUnsharedCalls, 1u);
		tgm_tiled_free(shared.tiled);
		shared.tiled = nullptr;

		// Next ask for the same evicted ID is now a miss with 0 tgm_coh_pages() calls.
		gPagesCalls = 0;
		gUnsharedCalls = 0;
		EXPECT_EQ(tgm_coherency_layout(&shared, 128, 128, 4, 512, TGM_LAYOUT_ASK_WRITES),
			  0);
		EXPECT_EQ(gPagesCalls, 0u);
		EXPECT_EQ(gUnsharedCalls, 1u);
		tgm_tiled_free(shared.tiled);
	});
}

TEST(Gm20bTiledNoTile, PagesHashOfIsRemovedFromSource)
{
	const std::string tiled = switch_ios::test::SourceText("../TegraGM20BTiled.cpp");
	EXPECT_EQ(tiled.find("pagesHashOf"), std::string::npos);
	EXPECT_NE(tiled.find("gNoTileCount"), std::string::npos);
}
