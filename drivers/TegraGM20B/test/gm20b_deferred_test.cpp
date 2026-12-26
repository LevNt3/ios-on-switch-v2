// SPDX-License-Identifier: MIT
// The relayouts a surface's history makes unnecessary (TegraGM20BTiled.cpp decide, TegraGM20BCoherency.cpp drop, and
// TegraGM20BViews.cpp's first lock), over gm20b_tiled_model.h: a first decision over memory nothing wrote moves nothing,
// and any write before it (the surface's seed, a submission, the backing's record) brings the move back; a last import
// leaves a block-linear surface on its memory's record, whose first CPU lock, next import or other engine moves its
// texels back to rows, and whose memory going ends it unmoved.
#include <gtest/gtest.h>
#include <set>
#include <string>
#include "drivers/TegraGM20B/TegraGM20BLayoutAsk.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"
#include "drivers/TegraGM20B/TegraGM20BRelayout.h"
#include "drivers/TegraGM20B/TegraGM20BTiled.h"
#include "drivers/TegraGM20B/TegraGM20BTiledDecision.h"
#include "drivers/TegraGM20B/TegraGM20BViews.h"
#include "drivers/TegraDisplayFlip/TegraScanoutCopy.h"
#include "gm20b_record_model.h"
#include "gm20b_tiled_model.h"

namespace
{
constexpr uint32_t kW = 64, kH = 64, kBpp = 4, kRow = 320, kPages = 5, kLock = 2, kUnlock = 3,
		   kReadOnly = 1;

int gSurface;
int gReleases;

void releaseSurface(void *surface)
{
	EXPECT_EQ(surface, &gSurface);
	gReleases++;
}

std::vector<uint64_t> pages(uint64_t first)
{
	std::vector<uint64_t> v;
	for (uint32_t i = 0; i < kPages; i++)
		v.push_back(first + i * 0x2000);
	return v;
}

tgm_coh *import(const std::vector<uint64_t> &p, uint32_t id, tgm_record &record, int fresh)
{
	int covered = 0;
	tgm_coh *c = tgm_coherency_add(p[0], id, p.data(), kPages, 1, 1, &covered);
	EXPECT_EQ(tgm_coherency_pin(c, reinterpret_cast<switch_gpu_backing *>(1), &gSurface,
				    releaseSurface),
		  0);
	tgm_coherency_import(c, &record, fresh);
	return c;
}

int ask(tgm_coh *c)
{
	tgm_coh_hold_asker(c);
	const int layout = tgm_coherency_layout(c, kW, kH, kBpp, kRow, 1);
	tgm_coh_put_asker(c);
	return layout;
}

bool gone(uint64_t pa)
{
	tgm_coh *c = tgm_coh_find_pa(pa);
	if (c)
		tgm_coherency_put(c);
	return c == nullptr;
}

int movesOf(int op)
{
	int n = 0;
	for (const Move &m : gMoves)
		n += static_cast<int>(m.op == op);
	return n;
}

class Deferred : public ::testing::Test
{
protected:
	void SetUp() override
	{
		ASSERT_EQ(tgm_coherency_init(), 0);
		gMoves.clear();
		gMoveFails = false;
		gScratchFails = false;
		gRefusals.clear();
		gGpu = FakeGpu{};
		gBackingContent = 0;
		gSurfaceUnwritten = true;
		gReleases = 0;
	}
};

TEST_F(Deferred, AFirstDecisionOverMemoryNothingWroteMovesNothing)
{
	const auto p = pages(0xd0000000);
	tgm_record record{nullptr, 301};
	tgm_coh *c = import(p, 301, record, 1);
	EXPECT_EQ(ask(c), 1);
	EXPECT_TRUE(tegra_gm20b_surface_tiled(p[0]));
	EXPECT_TRUE(gMoves.empty());
	tgm_coherency_put(c);
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, AnyWriteBeforeTheDecisionBringsTheTilingMoveBack)
{
	struct Case {
		const char *what;
		int fresh;
		bool seedMoved, submitted;
		uint64_t backingWrites;
	};

	const Case cases[] = {
		{"an import of memory a GPU import had before", 0, false, false, 0},
		{"the surface's seed moved", 1, true, false, 0},
		{"a submission wrote it", 1, false, true, 0},
		{"its backing recorded a write", 1, false, false, 1},
	};
	uint64_t first = 0xd0100000;
	for (const Case &k : cases) {
		gMoves.clear();
		gSurfaceUnwritten = !k.seedMoved;
		gBackingContent = k.backingWrites;
		const auto p = pages(first += 0x100000);
		tgm_record record{nullptr, 302};
		tgm_coh *c = import(p, 302, record, k.fresh);
		if (k.submitted)
			tgm_coherency_wrote(c, 9, 1);
		gGpu.completed[9] = 1;
		EXPECT_EQ(ask(c), 1) << k.what;
		EXPECT_EQ(movesOf(TGM_RELAYOUT_TILE_IN_PLACE), 1) << k.what;
		tgm_coherency_put(c);
		tgm_coherency_record_gone(&record);
		EXPECT_TRUE(gone(p[0])) << k.what;
	}
}

// KERN-28: a sampler's first ask of a surface whose seed never moved still moves its contents into the tiled layout,
// since a CPU writer without IOSurfaceLock leaves rows there and no seed; only a writer's ask skips that move
TEST_F(Deferred, ASamplerOfAFreshSurfaceTilesWhatItHolds)
{
	gSurfaceUnwritten = true;
	gBackingContent = 0;
	const auto p = pages(0xd0f00000);
	tgm_record record{nullptr, 303};
	tgm_coh *c = import(p, 303, record, 1);
	tgm_coh_hold_asker(c);
	EXPECT_EQ(tgm_coherency_layout(c, kW, kH, kBpp, kRow, TGM_LAYOUT_ASK_UNWRITTEN), 1);
	tgm_coh_put_asker(c);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_TILE_IN_PLACE), 1);
	tgm_coherency_put(c);
	tgm_coherency_record_gone(&record);
}

// Boot 22: 522 snapshot surfaces (made and mapped by SpringBoard, migrationpluginwrapper or an app's UIKit, rendered
// first by backboardd, read by their maker under IOSurfaceLock) stayed pitch for that mapping, a decision the debug line
// printed as "(null)". Every decision has a name of its own, and pitch has only the four named reasons.
TEST(LayoutDecision, EveryDecisionHasANameOfItsOwn)
{
	using tgm_layout_decision::Decision;
	std::set<std::string> names;
	for (int d = 0; d < tgm_layout_decision::Decisions; d++) {
		const char *why = tgm_layout_decision::why(static_cast<Decision>(d));
		ASSERT_NE(why, nullptr) << d;
		EXPECT_STRNE(why, "?") << d;
		names.insert(why);
	}
	EXPECT_EQ(names.size(), size_t(tgm_layout_decision::Decisions));
	EXPECT_EQ(tgm_layout_decision::Decisions, 5) << "block-linear and four pitch reasons";
}

TEST_F(Deferred, ALastImportLeavesTheSurfaceBlockLinearOnItsRecord)
{
	const auto p = pages(0xd1000000);
	tgm_record record{nullptr, 303};
	tgm_coh *c = import(p, 303, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_EQ(record.deferred, c);
	EXPECT_EQ(gReleases, 1);
	EXPECT_TRUE(tegra_gm20b_surface_tiled(p[0]));
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_TRUE(gone(p[0]));
	EXPECT_EQ(gReleases, 1);
}

TEST_F(Deferred, TheFirstCpuLockMovesTheTexelsBackOnceAndTheSurfaceIsPitch)
{
	const auto p = pages(0xd1100000);
	tgm_record record{nullptr, 304};
	tgm_coh *c = import(p, 304, record, 0);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	ASSERT_EQ(movesOf(TGM_RELAYOUT_TILE_IN_PLACE), 1);
	ASSERT_EQ(record.deferred, c);
	EXPECT_EQ(tgm_views_trap(reinterpret_cast<void *>(0x10), kLock, 304, kReadOnly), 0);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_FALSE(tegra_gm20b_surface_tiled(p[0]));
	EXPECT_TRUE(gone(p[0]));
	EXPECT_EQ(tgm_views_trap(reinterpret_cast<void *>(0x10), kUnlock, 304, kReadOnly), 0);
	EXPECT_EQ(gMoves.size(), 2u);
}

// BoImport untiles a deferred surface before its import (an importer that never asks binds rows); while the display
// scans it the import takes it back block-linear, and the release after the display's defers it again
TEST_F(Deferred, ANewImportGetsRowsUnlessTheDisplayHoldsIt)
{
	const auto p = pages(0xd1200000);
	tgm_record record{nullptr, 305};
	tgm_coh *c = import(p, 305, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	int tiled = 0;
	void *hold = tegra_gm20b_surface_hold(p[0], &tiled);
	tgm_coherency_rows_at(p[0]);
	EXPECT_TRUE(gMoves.empty());
	tgm_coh *again = import(p, 305, record, 0);
	EXPECT_EQ(again, c);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_EQ(tgm_coherency_layout(again, kW, kH, kBpp, kRow, 0), 1);
	tgm_coherency_put(again);
	EXPECT_EQ(record.deferred, nullptr);
	tegra_gm20b_surface_unhold(hold);
	EXPECT_EQ(record.deferred, c);
	EXPECT_EQ(gReleases, 2);
	tgm_coherency_rows_at(p[0]);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, SameSurfaceReImportAdoptsDeferredTiledStateWithZeroUntile)
{
	const auto p = pages(0xd1280000);
	tgm_record record{nullptr, 315};
	tgm_coh *c = import(p, 315, record, 0);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_cleaned(c);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	ASSERT_EQ(movesOf(TGM_RELAYOUT_TILE_IN_PLACE), 1);
	gMoves.clear();

	int covered = 0;
	tgm_coh *again = tgm_coherency_add(p[0], 315, p.data(), kPages, 1, 0, &covered);
	EXPECT_EQ(again, c);
	EXPECT_EQ(covered, 1);
	EXPECT_EQ(tgm_coherency_pin(again, reinterpret_cast<switch_gpu_backing *>(1), &gSurface,
				    releaseSurface),
		  0);
	tgm_coherency_import(again, &record, 0);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_TRUE(tgm_coh_is_block_linear(again));
	EXPECT_EQ(tgm_coherency_layout(again, kW, kH, kBpp, kRow, 0), 1);
	EXPECT_TRUE(gMoves.empty());

	tgm_coherency_put(again);
	EXPECT_EQ(record.deferred, c);
	EXPECT_TRUE(gMoves.empty());
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, DifferentSurfaceOrNonSurfaceReImportUntilesDeferredPages)
{
	const auto p = pages(0xd12c0000);
	tgm_record record{nullptr, 316};
	tgm_coh *c = import(p, 316, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_cleaned(c);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	gMoves.clear();

	int covered = 0;
	tgm_coh *other = tgm_coherency_add(p[0], 317, p.data(), kPages, 1, 0, &covered);
	ASSERT_NE(other, nullptr);
	EXPECT_EQ(covered, 0);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_FALSE(tgm_coh_is_block_linear(other));
	tgm_coherency_put(other);
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, ALockOfASurfaceThatTookTheIdAgainLeavesTheDeferredEntryAlone)
{
	const auto p = pages(0xd1300000);
	tgm_record record{nullptr, 999};
	tgm_coh *c = import(p, 306, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	EXPECT_EQ(tgm_views_trap(reinterpret_cast<void *>(0x10), kLock, 306, kReadOnly), 0);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_EQ(record.deferred, c);
	EXPECT_TRUE(tegra_gm20b_surface_tiled(p[0]));
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gone(p[0]));
}

// The display scans its texels: the lock reads them through a view, and the surface stays block-linear on its record
TEST_F(Deferred, ALockWhileTheDisplayHoldsTheSurfaceReadsItThroughAView)
{
	const auto p = pages(0xd1400000);
	tgm_record record{nullptr, 307};
	tgm_coh *c = import(p, 307, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	int tiled = 0;
	void *hold = tegra_gm20b_surface_hold(p[0], &tiled);
	ASSERT_EQ(tiled, 1);
	void *client = reinterpret_cast<void *>(0x20);
	gViews.mappings[{client, 307}] = {client, client, 0x40000, kPages * 4096, 0, 0, nullptr};
	EXPECT_EQ(tgm_views_trap(client, kLock, 307, kReadOnly), 0);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 0);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_TO_ROWS), 1);
	EXPECT_EQ(tgm_views_trap(client, kUnlock, 307, kReadOnly), 0);
	tegra_gm20b_surface_unhold(hold);
	EXPECT_EQ(record.deferred, c);
	EXPECT_TRUE(tegra_gm20b_surface_tiled(p[0]));
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gone(p[0]));
}

// VIC, NVJPG and NVENC take a surface's pages as rows (TegraVIC's surface acquisition): a deferred one is untiled first,
// unless the display scans it, and a surface no import ever deferred is left alone
TEST_F(Deferred, AnEngineTakingTheSurfaceGetsRowsUnlessTheDisplayScansIt)
{
	const auto p = pages(0xd1500000);
	tgm_record record{nullptr, 308};
	tgm_coh *c = import(p, 308, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	int tiled = 0;
	void *hold = tegra_gm20b_surface_hold(p[0], &tiled);
	tgm_coherency_engine_rows(&record);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_EQ(record.deferred, c);
	tegra_gm20b_surface_unhold(hold);
	tgm_coherency_engine_rows(&record);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_TRUE(gone(p[0]));
	tgm_coherency_engine_rows(&record);
	EXPECT_EQ(gMoves.size(), 1u);
}

// A kIOSurfaceLockAvoidSync lock while the GPU still writes the surface is refused, as for an imported one
TEST_F(Deferred, AnAvoidSyncLockBehindRunningWritersIsRefusedAndMovesNothing)
{
	const auto p = pages(0xd1600000);
	tgm_record record{nullptr, 309};
	tgm_coh *c = import(p, 309, record, 1);
	EXPECT_EQ(ask(c), 1);
	tgm_coherency_wrote(c, 11, 5);
	gGpu.completed[11] = 4;
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	void *client = reinterpret_cast<void *>(0x30);
	gViews.mappings[{client, 309}] = {client, client, 0x50000, kPages * 4096, 0, 0, nullptr};
	EXPECT_NE(tgm_views_trap(client, kLock, 309, kReadOnly | 2), 0);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_EQ(record.deferred, c);
	gGpu.completed[11] = 5;
	tgm_coherency_record_gone(&record);
	EXPECT_TRUE(gone(p[0]));
}

// Reproduces the Maps widget systemLarge/systemMedium deferred path: MapKit.SnapshotService drops its
// GPU import (leaving the block-linear entry deferred on its record), then GeneralMapsWidget reads
// [surface baseAddress] without IOSurfaceLock. The fault untiles in place, cleans CPU caches, and undefers.
TEST_F(Deferred, UnlockedFaultOnDeferred382x176SurfaceUntilesInPlaceAndCleansCache)
{
	constexpr uint32_t kMapW = 382, kMapH = 176, kMapBpp = 4, kMapRow = 1536, kMapPages = 68;
	std::vector<uint64_t> p;
	for (uint32_t i = 0; i < kMapPages; i++)
		p.push_back(0xd2000000ULL + i * 0x1000ULL);
	const tgm_relayout_pages rp = {p.data(), kMapPages};
	std::vector<uint8_t> want(kMapPages * 4096, 0);
	for (uint32_t y = 0; y < kMapH; y++)
		for (uint32_t x = 0; x < kMapW; x++)
			want[size_t(y) * kMapRow + size_t(x) * kMapBpp] =
				uint8_t((x + y * 13) & 0xff);
	scatter(rp, want);

	tgm_record record{nullptr, 310};
	int covered = 0;
	tgm_coh *c = tgm_coherency_add(p[0], 310, p.data(), kMapPages, 1, 1, &covered);
	ASSERT_EQ(tgm_coherency_pin(c, reinterpret_cast<switch_gpu_backing *>(1), &gSurface,
				    releaseSurface),
		  0);
	tgm_coherency_import(c, &record, 0);
	tgm_coh_hold_asker(c);
	ASSERT_EQ(tgm_coherency_layout_fitted(c, kMapW, kMapH, kMapBpp, kMapRow,
					      TGM_LAYOUT_ASK_WRITES),
		  1);
	tgm_coh_put_asker(c);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);

	for (uint64_t pa : p)
		gCpuLines.insert(pa);
	void *reader = reinterpret_cast<void *>(0x4000);
	gMoves.clear();
	ASSERT_EQ(tegra_gm20b_tiled_cpu_fault(reader, 0x800000 + 3 * 4096, p[3], 1), 1);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_FALSE(tegra_gm20b_surface_tiled(p[0]));
	EXPECT_TRUE(gone(p[0]));
	for (uint64_t pa : p)
		EXPECT_EQ(gCpuLines.count(pa), 0u);
	const std::vector<uint8_t> got = gather(rp);
	for (uint32_t y = 0; y < kMapH; y++)
		ASSERT_EQ(memcmp(&got[size_t(y) * kMapRow], &want[size_t(y) * kMapRow],
				 kMapW * kMapBpp),
			  0)
			<< "row " << y;
}

TEST_F(Deferred, UntileForPitchConvertsSoleHolderAndForbidsRetile)
{
	const auto p = pages(0xd2800000);
	tgm_record record{nullptr, 318};
	tgm_coh *c = import(p, 318, record, 0);
	ASSERT_EQ(ask(c), 1);
	tgm_coherency_put(c);
	ASSERT_EQ(record.deferred, c);
	gMoves.clear();

	int covered = 0;
	tgm_coh *again = tgm_coherency_add(p[0], 318, p.data(), kPages, 1, 1, &covered);
	ASSERT_EQ(again, c);
	EXPECT_EQ(tgm_coherency_pin(again, reinterpret_cast<switch_gpu_backing *>(1), &gSurface,
				    releaseSurface),
		  0);
	tgm_coherency_import(again, &record, 0);
	ASSERT_TRUE(tgm_coh_is_block_linear(again));

	tgm_coh_hold_asker(again);
	EXPECT_EQ(tgm_tiled_untile_for_pitch(again, 2), 0);
	tgm_coh_undefer(again);
	tgm_coh_unpark(again);
	tgm_coh_put_asker(again);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_FALSE(tgm_coh_is_block_linear(again));
	EXPECT_FALSE(tegra_gm20b_surface_tiled(p[0]));

	tgm_coherency_put(again);
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, UntileForPitchDefersWhileDisplayHoldsThenUntilesOnRelease)
{
	const auto p = pages(0xd2900000);
	tgm_record record{nullptr, 319};
	tgm_coh *c = import(p, 319, record, 1);
	ASSERT_EQ(ask(c), 1);
	int tiled = 0;
	void *hold = tegra_gm20b_surface_hold(p[0], &tiled);
	ASSERT_NE(hold, nullptr);
	ASSERT_EQ(tiled, 1);
	gMoves.clear();

	tgm_coh_hold_asker(c);
	EXPECT_EQ(tgm_tiled_untile_for_pitch(c, 2), -16);
	tgm_coh_put_asker(c);
	EXPECT_TRUE(gMoves.empty());
	EXPECT_TRUE(tgm_coh_is_block_linear(c));

	tgm_coherency_put(c);
	EXPECT_TRUE(gMoves.empty());
	tegra_gm20b_surface_unhold(hold);
	EXPECT_EQ(movesOf(TGM_RELAYOUT_UNTILE_IN_PLACE), 1);
	EXPECT_EQ(record.deferred, nullptr);
	EXPECT_TRUE(gone(p[0]));
}

TEST_F(Deferred, PitchBindPinsUndecidedSurfacePitchAgainstLaterTiling)
{
	const auto p = pages(0xd2a00000);
	tgm_record record{nullptr, 320};
	tgm_coh *c = import(p, 320, record, 1);
	EXPECT_FALSE(tgm_coh_pitch_mapped(c));

	tgm_coh_hold_asker(c);
	EXPECT_EQ(tgm_tiled_untile_for_pitch(c, 2), 0);
	tgm_coh_put_asker(c);
	EXPECT_TRUE(tgm_coh_pitch_mapped(c));
	EXPECT_FALSE(tgm_coh_is_block_linear(c));

	EXPECT_EQ(ask(c), 0);
	EXPECT_FALSE(tgm_coh_is_block_linear(c));
	EXPECT_TRUE(gMoves.empty());

	tgm_coherency_put(c);
	EXPECT_TRUE(gone(p[0]));
}
}  // namespace
