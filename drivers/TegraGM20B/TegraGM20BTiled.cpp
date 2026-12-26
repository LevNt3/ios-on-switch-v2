// SPDX-License-Identifier: MIT
// Block-linear IOSurfaces. A surface's layout is decided once, for every process, at its first GPU import that asks
// (SurfaceLayout, TegraGM20BABI.h method 16), by the shared rule (TegraGM20BLayout.h): block-linear when that importer will
// write it, its texels' shape tiles and fits the surface, and no other import of it exists (one that never asked binds it
// pitch); pitch otherwise, for good. A surface that becomes block-linear has what it holds (rows the CPU or a pitch writer
// left there) tiled in place by the copy engine, behind the GPU writers it had, before anyone is told it is tiled. From then
// on the GPU and the display read its own pages tiled (tegra_gm20b_surface_tiled); a CPU lock sees its texels as rows.
// The decision is made under the entry's lock, so concurrent askers wait for it and get the same answer. A move's
// scratch is cleaned and invalidated before the copy engine fills it: a new one was zero-filled through the CPU's cache,
// and a dirty line written back between the move's two copies would land over the rows the second one reads.
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <string.h>
#include "TegraGM20BLayoutAsk.h"
#include "TegraGM20BLayoutFit.h"
#include "TegraGM20BRelayout.h"
#include "TegraGM20BTiled.h"
#include "TegraGM20BTiledDecision.h"
#include "SwitchGpuBacking.h"
#include "SwitchGpuPathStats.h"
#include "SwitchGpuSmmu.h"
#include "SwitchGpuSurfaceComp.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"

extern "C" __attribute__((weak)) int switch_gpu_cde_on(void)
{
	return 0;
}
#if TGM_STATS
#include <os/log.h>
extern "C" void proc_selfname(char *buf, int size);
extern "C" int proc_selfpid(void);
#endif

using namespace tgm_layout_decision;

namespace
{
uint32_t gTiledLive;  // atomic: surfaces block-linear now
constexpr uint32_t kNoTileSets = 32;
constexpr uint32_t kNoTileWays = 8;

// Keyed by surface ID plus O(1) backing-page identity (npages + first/mid/last PA; all zeros =
// ID-only wildcard) so recycled IOSurface IDs with new backing pages evict the stale entry.
struct NoTileEntry {
	uint32_t id;
	uint32_t npages;
	uint64_t firstPa;
	uint64_t midPa;
	uint64_t lastPa;
	uint64_t stamp;
};

NoTileEntry gNoTile[kNoTileSets][kNoTileWays];
uint32_t gNoTileCount;  // atomic: occupied slots across gNoTile
uint64_t gNoTileClock;
uint32_t gNoTileLock;

void noTileLock()
{
	while (__atomic_exchange_n(&gNoTileLock, 1u, __ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
		__asm__ volatile("yield" ::: "memory");
#endif
	}
}

void noTileUnlock()
{
	__atomic_store_n(&gNoTileLock, 0u, __ATOMIC_RELEASE);
}

bool noTileWildcard(const NoTileEntry &entry)
{
	return entry.npages == 0u && entry.firstPa == 0u && entry.midPa == 0u && entry.lastPa == 0u;
}

void forbidEntry(uint32_t surfaceId, uint32_t npages, uint64_t firstPa, uint64_t midPa,
		 uint64_t lastPa)
{
	if (!surfaceId)
		return;
	noTileLock();
	const uint64_t stamp = ++gNoTileClock;
	NoTileEntry *set = gNoTile[surfaceId & (kNoTileSets - 1u)];
	int emptyWay = -1;
	uint32_t victim = 0;
	uint64_t oldest = UINT64_MAX;
	for (uint32_t w = 0; w < kNoTileWays; ++w) {
		if (set[w].id == surfaceId) {
			set[w] = {surfaceId, npages, firstPa, midPa, lastPa, stamp};
			noTileUnlock();
			return;
		}
		if (!set[w].id) {
			if (emptyWay < 0)
				emptyWay = static_cast<int>(w);
		} else if (emptyWay < 0 && set[w].stamp < oldest) {
			oldest = set[w].stamp;
			victim = w;
		}
	}
	if (emptyWay >= 0) {
		set[emptyWay] = {surfaceId, npages, firstPa, midPa, lastPa, stamp};
		__atomic_fetch_add(&gNoTileCount, 1u, __ATOMIC_RELEASE);
	} else {
		set[victim] = {surfaceId, npages, firstPa, midPa, lastPa, stamp};
	}
	noTileUnlock();
}

void forbidSurface(tgm_coh *c)
{
	const uint32_t surfaceId = tgm_coh_surface_id(c);
	if (!surfaceId)
		return;
	const tgm_relayout_pages pages = tgm_coh_pages(c);
	if (pages.npages && pages.pas) {
		forbidEntry(surfaceId, pages.npages, pages.pas[0], pages.pas[pages.npages / 2u],
			    pages.pas[pages.npages - 1u]);
	} else {
		forbidEntry(surfaceId, 0u, 0u, 0u, 0u);
	}
}

bool surfaceForbidden(tgm_coh *c)
{
	const uint32_t surfaceId = tgm_coh_surface_id(c);
	if (!surfaceId || __atomic_load_n(&gNoTileCount, __ATOMIC_ACQUIRE) == 0u)
		return false;
	noTileLock();
	NoTileEntry *set = gNoTile[surfaceId & (kNoTileSets - 1u)];
	for (uint32_t w = 0; w < kNoTileWays; ++w) {
		if (set[w].id != surfaceId)
			continue;
		if (noTileWildcard(set[w])) {
			set[w].stamp = ++gNoTileClock;
			noTileUnlock();
			return true;
		}
		const tgm_relayout_pages pages = tgm_coh_pages(c);
		const bool sameBacking = pages.npages == set[w].npages && pages.pas != nullptr &&
					 pages.pas[0] == set[w].firstPa &&
					 pages.pas[pages.npages / 2u] == set[w].midPa &&
					 pages.pas[pages.npages - 1u] == set[w].lastPa;
		if (sameBacking) {
			set[w].stamp = ++gNoTileClock;
			noTileUnlock();
			return true;
		}
		set[w] = {};
		__atomic_fetch_sub(&gNoTileCount, 1u, __ATOMIC_RELEASE);
		noTileUnlock();
		return false;
	}
	noTileUnlock();
	return false;
}

#if TGM_STATS
uint64_t gDecisions[Decisions], gLive, gLiveBytes;  // atomic

void note(Decision d, uint32_t surfaceId, uint32_t width, uint32_t height, uint32_t bpp,
	  uint32_t blockRows)
{
	__atomic_fetch_add(&gDecisions[d], 1, __ATOMIC_RELAXED);
	char name[32];
	proc_selfname(name, sizeof(name));
	if (d == DecidedTiled)
		os_log(OS_LOG_DEFAULT,
		       "tegra-gm20b: IOSurface %u %ux%u x%u bytes block-linear, %u-row blocks "
		       "(decided by %s[%d])",
		       surfaceId, width, height, bpp, blockRows, name, proc_selfpid());
	else
		os_log(OS_LOG_DEFAULT,
		       "tegra-gm20b: IOSurface %u %ux%u x%u bytes %s (decided by %s[%d])",
		       surfaceId, width, height, bpp, why(d), name, proc_selfpid());
}
#else
void note(Decision, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)
{
}
#endif

// `samples`: the asker only samples a surface nothing wrote as far as its seed tells (TGM_LAYOUT_ASK_UNWRITTEN). A CPU
// writer without IOSurfaceLock leaves the seed at 0, so that surface may hold rows: its tiling move is never skipped.
Decision decide(tgm_coh *c, tgm_tiled &t, uint32_t width, uint32_t height, uint32_t bpp,
		uint32_t bytesPerRow, bool writes, bool samples, bool fit, bool compress)
{
	if (!writes && !samples)
		return PitchSampledFirst;
	if (surfaceForbidden(c))
		return PitchSampledFirst;
	if (!tgm_coh_unshared(c) || !tgm_coh_pinned(c) || tgm_coh_pitch_mapped(c))
		return PitchShared;
	const struct switch_gpu_backing *backing = tgm_coh_backing(c);
	// Paired with SwitchDirectSlots' SEQ_CST fence between scanout hold and layout hold so a surface already
	// mapped for pitch scanout is never tiled in place.
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (backing && switch_gpu_backing_scanned(backing))
		return PitchShared;
	const tgm_relayout_pages pages = tgm_coh_pages(c);
	const uint64_t bytes = static_cast<uint64_t>(pages.npages) << 12;
	const bool laid =
		fit ? tgm_layout_tiled_within(width, height, bpp, bytes, &t.layout) != 0
		    : tgm_layout_tiled(width, height, bpp, &t.layout) && t.layout.bytes <= bytes;
	if (!laid || bytesPerRow < width * bpp ||
	    static_cast<uint64_t>(bytesPerRow) * height > bytes)
		return PitchShape;
	t.bytes_per_row = bytesPerRow;
	const int scanned = 0;
	const int smmuReady = switch_gpu_smmu_ready();
	const int cdeReady = switch_gpu_cde_on ? switch_gpu_cde_on() : 0;
	uint32_t compKind =
		compress && writes
			? switch_gpu_surface_comp_kind_cde(width, height, bpp, bytes,
							   t.layout.bytes, scanned,
							   tgm_coh_compressible(c), smmuReady,
							   cdeReady)
			: 0u;
	if (compKind) {
		// Publish pendingKind before re-checking scanout_holds (paired with display slots'
		// post-hold surfaceCompressed check) so direct scanout and compression cannot both win.
		tgm_coh_set_pending_kind(c, compKind);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (backing && switch_gpu_backing_scanned(backing)) {
			tgm_coh_set_pending_kind(c, 0);
			compKind = 0;
		}
	}
	t.kind = compKind ? compKind : TGM_LAYOUT_KIND;
	if (writes && tgm_coh_fresh(c)) {
		tgm_tiled_count(TGM_RELAYOUT_FRESH);
		return DecidedTiled;
	}
	tgm_relayout_pages rows;
	tgm_scratch *scratch =
		tgm_scratch_get(static_cast<uint64_t>(bytesPerRow) * height, 0, &rows);
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	const uint32_t n = tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS);
	if (scratch)
		tgm_cpu_inval_pages(rows.pas, rows.npages);
	const int ret = scratch ? tgm_relayout(&pages, &rows, &t.layout, bytesPerRow,
					       TGM_RELAYOUT_TILE_IN_PLACE, writers, n)
				: -12;
	const bool scratched = scratch != nullptr;
	tgm_scratch_put(scratch);
	if (!scratched) {
		switch_refusal(
			"iosurface-layout", "tile-no-scratch",
			"IOSurface %u %ux%u x%u bytes: no scratch for its tiling move: pitch "
			"until an import that holds it alone asks again",
			tgm_coh_surface_id(c), width, height, bpp);
	} else if (ret) {
		switch_refusal(
			"iosurface-layout", "tile-move-failed",
			"IOSurface %u %ux%u x%u bytes: its tiling move failed (%d): pitch until "
			"an import that holds it alone asks again",
			tgm_coh_surface_id(c), width, height, bpp, ret);
	} else {
		tgm_tiled_count(TGM_RELAYOUT_MOVED);
	}
	if (ret)
		t.kind = 0;
	return ret ? PitchMoveFailed : DecidedTiled;
}
}  // namespace

namespace
{
int askLayout(struct tgm_coh *c, uint32_t width, uint32_t height, uint32_t bpp,
	      uint32_t bytes_per_row, int writes, bool fit)
{
	if (!c)
		return 0;
	tgm_coh_lock(c);
	// NOLINTNEXTLINE(misc-const-correctness): the release store below publishes through it
	tgm_tiled **slot = tgm_coh_tiled(c);
	tgm_tiled *t = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	const bool fresh = t == nullptr;
	const bool again = t && t->retry && !t->tiled && !t->noRetile &&
			   (writes & TGM_LAYOUT_ASK_FIRST) && tgm_coh_unshared(c);
	if (fresh)
		t = IONew(tgm_tiled, 1);
	if ((fresh || again) && t) {
		bzero(t, sizeof(*t));
		const Decision d = decide(c, *t, width, height, bpp, bytes_per_row,
					  (writes & TGM_LAYOUT_ASK_WRITES) != 0,
					  (writes & TGM_LAYOUT_ASK_UNWRITTEN) != 0, fit,
					  (writes & TGM_LAYOUT_ASK_COMPRESS) != 0);
		t->retry = static_cast<int>(d == PitchMoveFailed);
		__atomic_store_n(&t->tiled, static_cast<int>(d == DecidedTiled), __ATOMIC_RELEASE);
		__atomic_store_n(
			slot, t,
			__ATOMIC_RELEASE);  // complete before anyone outside the entry lock reads it
		if (t->tiled) {
			const tgm_relayout_pages pages = tgm_coh_pages(c);
			__atomic_add_fetch(&gTiledLive, 1, __ATOMIC_ACQ_REL);
			tgm_coh_tiled_index_add(c);
			// Mark and publish before disconnecting PTEs so any concurrent fault or wire sees the tiled state.
			tgm_tiled_mark_pages(pages.pas, pages.npages);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			tgm_cpu_disconnect_pages(pages.pas, pages.npages);
		}
		note(d, tgm_coh_surface_id(c), width, height, bpp, 8u << t->layout.y_log2);
#if TGM_STATS
		if (t->tiled) {
			__atomic_fetch_add(&gLive, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&gLiveBytes, t->layout.bytes, __ATOMIC_RELAXED);
		}
#endif
		tgm_coh_set_pending_kind(c, 0);
	}
	int layout = 0;
	if (t && t->tiled) {
		const bool same = t->layout.width == width && t->layout.height == height &&
				  t->layout.bpp == bpp;
		layout = same ? 1 : -1;
	}
	tgm_coh_unlock(c);
	return layout;
}
}  // namespace

extern "C" int tgm_coherency_layout(struct tgm_coh *c, uint32_t width, uint32_t height,
				    uint32_t bpp, uint32_t bytes_per_row, int writes)
{
	return askLayout(c, width, height, bpp, bytes_per_row, writes, false);
}

extern "C" int tgm_coherency_layout_fitted(struct tgm_coh *c, uint32_t width, uint32_t height,
					   uint32_t bpp, uint32_t bytes_per_row, int writes)
{
	return askLayout(c, width, height, bpp, bytes_per_row, writes, true);
}

namespace
{
// Entry lock held: nonzero leaves the surface block-linear
int untileLocked(tgm_coh *c, tgm_tiled *t)
{
	if (const int prep = tgm_views_untile_prepare(c, t))
		return prep;
	const tgm_relayout_pages pages = tgm_coh_pages(c);
	tgm_relayout_pages rows;
	tgm_scratch *scratch =
		tgm_scratch_get(uint64_t(t->bytes_per_row) * t->layout.height, 0, &rows);
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	const uint32_t n = tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS);
	if (scratch)
		tgm_cpu_inval_pages(rows.pas, rows.npages);
	const int ret = scratch ? tgm_relayout(&pages, &rows, &t->layout, t->bytes_per_row,
					       TGM_RELAYOUT_UNTILE_IN_PLACE, writers, n)
				: -12;
	tgm_scratch_put(scratch);
	if (ret) {
		IOLog("tegra-gm20b: IOSurface %u stays block-linear with no GPU client: "
		      "its texels were not "
		      "moved back to rows (%d)\n",
		      tgm_coh_surface_id(c), ret);
		return ret;
	}
	tgm_cpu_inval_pages(pages.pas, pages.npages);
	tgm_coh_clear_gpu_dirty(c);
	tgm_tiled_count(TGM_RELAYOUT_MOVED);
#if TGM_STATS
	__atomic_fetch_sub(&gLive, 1, __ATOMIC_RELAXED);
	__atomic_fetch_sub(&gLiveBytes, t->layout.bytes, __ATOMIC_RELAXED);
#endif
	__atomic_store_n(&t->tiled, 0, __ATOMIC_RELEASE);
	tgm_coh_tiled_index_remove(c);
	tgm_tiled_unmark_pages(pages.pas, pages.npages);
	__atomic_sub_fetch(&gTiledLive, 1, __ATOMIC_ACQ_REL);
	tgm_views_untile_finish(c, t);
	if (__atomic_load_n(&t->untileRequested, __ATOMIC_ACQUIRE)) {
		t->noRetile = 1;
		__atomic_store_n(&t->untileRequested, 0, __ATOMIC_RELEASE);
	}
	return 0;
}
}  // namespace

extern "C" int tgm_tiled_untile(struct tgm_coh *c)
{
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	const int ret = t && t->tiled && tgm_coh_alone(c, 1) ? untileLocked(c, t) : 0;
	tgm_coh_unlock(c);
	return ret;
}

// The display or a kernel reader may hold it too, reading its texels: then the CPU lock reads them through a view
extern "C" int tgm_tiled_untile_deferred(struct tgm_coh *c)
{
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	const int ret = t && t->tiled && tgm_coh_alone(c, 2) ? untileLocked(c, t) : -16;
	tgm_coh_unlock(c);
	if (!ret)
		tgm_tiled_count(TGM_RELAYOUT_LAZY);
	return ret;
}

extern "C" int tgm_tiled_untile_requested(struct tgm_coh *c, uint32_t caller_refs)
{
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	int ret = -16;
	if (t && t->tiled &&
	    (__atomic_load_n(&t->untileRequested, __ATOMIC_ACQUIRE) || tgm_coh_is_parked(c)) &&
	    tgm_coh_untile_ready(c, caller_refs)) {
		ret = untileLocked(c, t);
		if (!ret) {
			t->noRetile = 1;
			__atomic_store_n(&t->untileRequested, 0, __ATOMIC_RELEASE);
			forbidSurface(c);
		}
	}
	tgm_coh_unlock(c);
	return ret;
}

extern "C" int tgm_tiled_untile_for_pitch(struct tgm_coh *c, uint32_t caller_refs)
{
	if (!c)
		return 0;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	int ret = 0;
	if (t && t->tiled) {
		if (tgm_coh_untile_ready(c, caller_refs)) {
			ret = untileLocked(c, t);
			if (!ret) {
				t->noRetile = 1;
				__atomic_store_n(&t->untileRequested, 0, __ATOMIC_RELEASE);
				forbidSurface(c);
			}
		} else {
			__atomic_store_n(&t->untileRequested, 1, __ATOMIC_RELEASE);
			ret = -16;
		}
	}
	if (!ret)
		tgm_coh_mark_pitch_mapped(c);
	tgm_coh_unlock(c);
	return ret;
}

extern "C" void tgm_tiled_forbid_surface(uint32_t surface_id)
{
	forbidEntry(surface_id, 0u, 0u, 0u, 0u);
}

extern "C" void tgm_tiled_forbid_entry(struct tgm_coh *c)
{
	forbidSurface(c);
}

extern "C" int tgm_tiled_any(void)
{
	return static_cast<int>(__atomic_load_n(&gTiledLive, __ATOMIC_ACQUIRE) != 0);
}

extern "C" void tgm_tiled_free(struct tgm_tiled *t)
{
	if (!t)
		return;
	if (t->tiled)
		__atomic_sub_fetch(&gTiledLive, 1, __ATOMIC_ACQ_REL);
#if TGM_STATS
	if (t->tiled) {
		__atomic_fetch_sub(&gLive, 1, __ATOMIC_RELAXED);
		__atomic_fetch_sub(&gLiveBytes, t->layout.bytes, __ATOMIC_RELAXED);
	}
#endif
	IODelete(t, tgm_tiled, 1);
}

static_assert(Decisions == 5, "tgm_tiled_take_stats' array (TegraGM20BGpu.h)");

extern "C" void tgm_tiled_take_stats(uint64_t out[9])
{
	bzero(out, 9 * sizeof(uint64_t));
#if TGM_STATS
	for (uint32_t i = 0; i < Decisions; i++)
		out[i] = __atomic_exchange_n(&gDecisions[i], 0, __ATOMIC_RELAXED);
	out[5] = __atomic_load_n(&gLive, __ATOMIC_RELAXED);
	out[6] = __atomic_load_n(&gLiveBytes, __ATOMIC_RELAXED);
	tgm_scratch_stats(&out[7], &out[8]);
#endif
}

namespace
{
uint64_t gRelayouts[TGM_RELAYOUT_COUNTS];  // atomic
}

extern "C" void tgm_tiled_count(enum tgm_relayout_count which)
{
	static const switch_gpu_path kPaths[TGM_RELAYOUT_COUNTS] = {
		SWITCH_GPU_PATH_RELAYOUT_FRESH, SWITCH_GPU_PATH_RELAYOUT_DEFERRED,
		SWITCH_GPU_PATH_RELAYOUT_LAZY, SWITCH_GPU_PATH_RELAYOUT_NEVER,
		SWITCH_GPU_PATH_RELAYOUT_MOVED};
	switch_gpu_path_taken(kPaths[which], 1);
	if (TGM_STATS)
		__atomic_fetch_add(&gRelayouts[which], 1, __ATOMIC_RELAXED);
}

static_assert(TGM_RELAYOUT_COUNTS == 5, "tgm_tiled_take_relayouts' array (TegraGM20BGpu.h)");

extern "C" void tgm_tiled_take_relayouts(uint64_t out[5])
{
	for (uint32_t i = 0; i < TGM_RELAYOUT_COUNTS; i++)
		out[i] = __atomic_exchange_n(&gRelayouts[i], 0, __ATOMIC_RELAXED);
}
