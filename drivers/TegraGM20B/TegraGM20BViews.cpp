// SPDX-License-Identifier: MIT
// See TegraGM20BViews.h. Every step runs under the surface entry's lock, before IOSurface's own lock or unlock trap:
//  - the first lock of a block-linear surface (any task) takes a scratch from the pool, has the copy engine clear it and
//    write the texels into it as rows behind the surface's GPU writers (semaphore acquires: no CPU wait for them), sleeps
//    on that copy's fence interrupt, and drops the CPU's stale lines of the scratch;
//  - a task's first lock then replaces its mapping of the surface by one of the scratch at the same address
//    (kIOMapOverwrite: every thread of the task sees rows; other tasks, the GPU and the display keep the surface's pages);
//  - a task's last unlock puts its mapping back;
//  - the last unlock (any task) after a lock that may have written cleans the scratch's lines and has the copy engine
//    write the rows back into the texels, behind the GPU's writers, before IOSurface's unlock moves the seed, then gives
//    the scratch back;
//  - a GPU submission that writes the surface while a write lock holds its rows (tgm_views_gpu_writes) first reads the
//    texels back as rows once more (base: what the lock found, the GPU's write not in yet), so that unlock lays only what
//    the CPU changed over what the GPU wrote (TegraGM20BViewMerge.h): a CPU lock does not hold the GPU back, as on
//    Apple's GPUs.
// A view whose user client died (its task exited holding the lock) is dropped at the next trap of the surface. While any
// lock is held the entry holds a reference of its own, so its surface stays block-linear and its scratch stays put.
#include <IOKit/IOLib.h>
#include <os/log.h>
#include <stdint.h>
#include <string.h>
#include "TegraGM20BRelayout.h"
#include "TegraGM20BViewMerge.h"
#include "TegraGM20BViews.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
extern "C" void proc_selfname(char *buf, int size);
extern "C" int proc_selfpid(void);

namespace
{
int drain(tgm_coh *c, tgm_tiled &t);

constexpr uint32_t kLock = 2, kLockReadOnly = 0x1, kLockAvoidSync = 0x2, kProtWrite = 0x2;
constexpr uint32_t kUntileMovesPerSec = 2;
uint32_t gUnlockedWrites;
uint32_t gScratchMarked;
#if TGM_STATS
constexpr uint32_t kBusyLocks =
	4;  // debug: more locks than this in a second name the surface (a CPU producer)
#endif

void markScratch(tgm_tiled &t)
{
	if (t.scratchMarked || !t.scratch)
		return;
	tgm_relayout_pages rows;
	tgm_scratch_pages(t.scratch, &rows);
	__atomic_store_n(&t.scratchMarked, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&gScratchMarked, 1u, __ATOMIC_ACQ_REL);
	tgm_tiled_mark_pages(rows.pas, rows.npages);
}

void unmarkScratch(tgm_tiled &t)
{
	if (!t.scratchMarked || !t.scratch)
		return;
	tgm_relayout_pages rows;
	tgm_scratch_pages(t.scratch, &rows);
	tgm_tiled_unmark_pages(rows.pas, rows.npages);
	__atomic_store_n(&t.scratchMarked, 0, __ATOMIC_RELEASE);
	__atomic_sub_fetch(&gScratchMarked, 1u, __ATOMIC_ACQ_REL);
}

void markUnlockedWrite(tgm_tiled &t)
{
	t.wrote = 1;
	if (!__atomic_load_n(&t.unlockedWrote, __ATOMIC_RELAXED)) {
		__atomic_store_n(&t.unlockedWrote, 1, __ATOMIC_RELEASE);
		__atomic_add_fetch(&gUnlockedWrites, 1u, __ATOMIC_ACQ_REL);
	}
	unmarkScratch(t);
}

void clearUnlockedWrite(tgm_tiled &t)
{
	if (__atomic_load_n(&t.unlockedWrote, __ATOMIC_RELAXED)) {
		__atomic_store_n(&t.unlockedWrote, 0, __ATOMIC_RELEASE);
		__atomic_sub_fetch(&gUnlockedWrites, 1u, __ATOMIC_ACQ_REL);
	}
}

int findView(const tgm_tiled &t, const tgm_cpu_view &v)
{
	for (uint32_t i = 0; i < t.nviews; i++) {
		if (t.views[i].view.task == v.task && t.views[i].view.address == v.address)
			return static_cast<int>(i);
	}
	return -1;
}

void removeView(tgm_tiled &t, uint32_t i)
{
	tgm_cpu_view_hold(&t.views[i].view, 0);
	t.views[i] = t.views[--t.nviews];
}

void restoreView(tgm_tiled &t, const tgm_cpu_view &v, void *client, uint32_t id)
{
	void *own = v.memory ? v.memory : (client ? tgm_surface_memory(client, id) : nullptr);
	const int ret = own ? tgm_cpu_view_remap(&v, own, v.offset, 0) : -2;
	if (!v.memory)
		tgm_memory_release(own);
	if (ret) {
		switch_refusal("iosurface-layout", "restore-failed",
			       "IOSurface %u: a task's mapping could not be given its "
			       "surface back (%d): it "
			       "keeps the rows of its last lock",
			       id, ret);
		t.stranded = 1;
	}
}

void dropUnlockedViews(tgm_tiled &t, uint32_t id)
{
	for (uint32_t i = 0; i < t.nviews;) {
		if (!t.views[i].unlocked) {
			i++;
			continue;
		}
		restoreView(t, t.views[i].view, t.views[i].view.client, id);
		if (t.unlockedViews)
			__atomic_sub_fetch(&t.unlockedViews, 1u, __ATOMIC_RELEASE);
		removeView(t, i);
	}
}

// Locks held through user clients that died: their mappings died with their tasks
void dropDead(tgm_coh *c, tgm_tiled &t, bool &released)
{
	const bool hadLocks = t.locks != 0u;
	for (uint32_t i = 0; i < t.nviews;) {
		if (tgm_cpu_view_live(&t.views[i].view)) {
			i++;
			continue;
		}
		if (t.views[i].unlocked) {
			if (t.unlockedViews)
				__atomic_sub_fetch(&t.unlockedViews, 1u, __ATOMIC_RELEASE);
		} else {
			t.locks -= t.views[i].locks < t.locks ? t.views[i].locks : t.locks;
		}
		removeView(t, i);
	}
	if (!t.locks && !t.unlockedViews && t.scratch) {
		drain(c, t);
		released = hadLocks;
	} else if (hadLocks && !t.locks) {
		released = true;
	}
}

void noteBusy(tgm_coh *c, tgm_tiled &t, uint32_t id, bool moved)
{
	const uint64_t now = tgm_timestamp_ns();
	if (!t.window_locks || now - t.window_ns > 1000000000ULL) {
		t.window_ns = now;
		t.window_locks = 0;
		t.window_moves = 0;
	}
	++t.window_locks;
	if (moved && ++t.window_moves > kUntileMovesPerSec && !t.untileRequested) {
		__atomic_store_n(&t.untileRequested, 1, __ATOMIC_RELEASE);
		t.noRetile = 1;
		tgm_tiled_forbid_entry(c);
	}
#if TGM_STATS
	if (t.window_locks > kBusyLocks && !t.named) {
		t.named = 1;
		char name[32];
		proc_selfname(name, sizeof(name));
		os_log(OS_LOG_DEFAULT,
		       "tegra-gm20b: IOSurface %u is block-linear and CPU-locked more than %u "
		       "times a second (%s[%d]): "
		       "a lock after each GPU write moves its texels",
		       id, kBusyLocks, name, proc_selfpid());
	}
#else
	(void)id;
#endif
}

void noteReused(const tgm_coh *c, bool same)
{
#if TGM_STATS
	static int announced;
	if (!same || __atomic_exchange_n(&announced, 1, __ATOMIC_RELAXED))
		return;
	char name[32];
	proc_selfname(name, sizeof(name));
	os_log(OS_LOG_DEFAULT,
	       "tegra-gm20b: IOSurface %u: a CPU lock reused the rows its last lock moved, no "
	       "texels moved (%s[%d])",
	       tgm_coh_surface_id(c), name, proc_selfpid());
#else
	(void)c;
	(void)same;
#endif
}

// A first lock's fill, its steps' ends in ns: its scratch got, the scratch's pages cleaned from the CPU caches before
// the copy engine writes them, the copy engine's move, and the pages cleaned again before the CPU reads them.
struct FillTimes {
	uint64_t began, got, cleaned, moved, done;
};

// Debug kernels: a first lock's fill past 2 ms, split into getting its scratch (one the pool lacks is made, wired and
// pinned), the two CPU cache cleans of the scratch and the copy engine's move between them, so a slow CPU lock of a
// block-linear surface names where it waited; once a surface
void noteSlowFill(const tgm_coh *c, tgm_tiled &t, const FillTimes &f, bool reused)
{
#if TGM_STATS
	if (f.done - f.began < 2000000 || t.slow_fill_named)
		return;
	t.slow_fill_named = 1;
	char name[32];
	proc_selfname(name, sizeof(name));
	os_log(OS_LOG_DEFAULT,
	       "tegra-gm20b: IOSurface %u: a CPU lock's rows took %llu us (%s[%d]): scratch %llu "
	       "us (%s), clean %llu us, move %llu us, clean %llu us",
	       tgm_coh_surface_id(c), (f.done - f.began) / 1000, name, proc_selfpid(),
	       (f.got - f.began) / 1000, reused ? "its last lock's" : "the pool's",
	       (f.cleaned - f.got) / 1000, (f.moved - f.cleaned) / 1000, (f.done - f.moved) / 1000);
#else
	(void)c;
	(void)t;
	(void)f;
	(void)reused;
#endif
}

int move(tgm_coh *c, const tgm_tiled &t, const tgm_relayout_pages &rows, int op)
{
	const tgm_relayout_pages pages = tgm_coh_pages(c);
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	const uint32_t n = tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS);
	const int ret = tgm_relayout(&pages, &rows, &t.layout, t.bytes_per_row, op, writers, n);
	if (!ret)
		return 0;
	if (t.kind != 0u && t.kind != TGM_LAYOUT_KIND) {
		switch_refusal(
			"iosurface-layout", "ce-move-failed",
			"IOSurface %u: the copy engine did not move its compressed texels (%d)",
			tgm_coh_surface_id(c), ret);
		return ret;
	}
	switch_refusal("iosurface-layout", "ce-move-failed",
		       "IOSurface %u: the copy engine did not move its texels for the CPU (%d): "
		       "the CPU did",
		       tgm_coh_surface_id(c), ret);
	tgm_coh_wait_visible(c);
	tgm_relayout_by_cpu(&pages, &rows, &t.layout, t.bytes_per_row, op, writers, n);
	return 0;
}

// The rows the last read-only locks gave back, if no GPU submission may have written the texels since they were moved
// and the scratch still holds them (iconservicesagent reads each icon render back with three locks in a row): no move.
tgm_scratch *reuse(tgm_coh *c, tgm_tiled &t, uint64_t written, tgm_relayout_pages &rows, bool &same)
{
	same = false;
	tgm_scratch *kept = t.kept;
	t.kept = nullptr;
	int intact = 0;
	tgm_scratch *scratch = kept ? tgm_scratch_reclaim(kept, t.kept_handout, &intact) : nullptr;
	if (!scratch)
		return nullptr;
	tgm_scratch_pages(scratch, &rows);
	same = intact && t.kept_written == written;
	noteReused(c, same);
	return scratch;
}

// The first lock: the texels into a cleared scratch as rows, behind the GPU's writers. Nonzero: refused, with nothing
// done: kIOSurfaceLockAvoidSync while the GPU writes it, or no scratch to hold the rows (the CPU never sees texels).
int fill(tgm_coh *c, tgm_tiled &t, uint32_t options, bool *moved = nullptr)
{
	if (moved)
		*moved = false;
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	if ((options & kLockAvoidSync) && tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS))
		return 1;
	FillTimes times = {};
	times.began = TGM_STATS ? tgm_timestamp_ns() : 0;
	const uint64_t written = tgm_coh_written(c);
	tgm_relayout_pages rows;
	bool same = false;
	tgm_scratch *scratch = reuse(c, t, written, rows, same);
	t.filled_written = written;
	if (same) {
		t.scratch = scratch;
		return 0;
	}
	const bool reused = scratch != nullptr;
	if (!scratch)
		scratch = tgm_scratch_get(static_cast<uint64_t>(tgm_coh_pages(c).npages) << 12, 1,
					  &rows);
	times.got = TGM_STATS ? tgm_timestamp_ns() : 0;
	if (!scratch) {
		switch_refusal("iosurface-layout", "no-scratch",
			       "IOSurface %u: no memory for a CPU lock's rows: the lock is refused",
			       tgm_coh_surface_id(c));
		return 1;
	}
	tgm_cpu_inval_pages(rows.pas, rows.npages);
	times.cleaned = TGM_STATS ? tgm_timestamp_ns() : 0;
	if (move(c, t, rows, TGM_RELAYOUT_TO_ROWS)) {
		tgm_scratch_put(scratch);
		return 1;
	}
	times.moved = TGM_STATS ? tgm_timestamp_ns() : 0;
	tgm_cpu_inval_pages(rows.pas, rows.npages);
	if (TGM_STATS) {
		times.done = tgm_timestamp_ns();
		noteSlowFill(c, t, times, reused);
	}
	if (moved)
		*moved = true;
	t.scratch = scratch;
	return 0;
}

// The texels as the GPU left them, as rows, with every byte the CPU changed since base laid over them, back into the
// texels. False, with nothing moved back, when there is no memory for it.
bool mergeBack(tgm_coh *c, const tgm_tiled &t)
{
	const uint64_t bytes = static_cast<uint64_t>(tgm_coh_pages(c).npages) << 12;
	tgm_relayout_pages gpuRows;
	tgm_scratch *gpu = tgm_scratch_get(bytes, 0, &gpuRows);
	if (!gpu)
		return false;
	tgm_cpu_inval_pages(gpuRows.pas, gpuRows.npages);
	if (move(c, t, gpuRows, TGM_RELAYOUT_TO_ROWS)) {
		tgm_scratch_put(gpu);
		return false;
	}
	tgm_cpu_inval_pages(gpuRows.pas, gpuRows.npages);
	void *maps[3] = {};
	auto *merged = static_cast<uint64_t *>(tgm_scratch_map(gpu, &maps[0]));
	const auto *rows = static_cast<const uint64_t *>(tgm_scratch_map(t.scratch, &maps[1]));
	const auto *base = static_cast<const uint64_t *>(tgm_scratch_map(t.base, &maps[2]));
	const bool mapped = merged && rows && base;
	if (mapped)
		tgm_view_merge(merged, rows, base, bytes / sizeof(uint64_t));
	for (void *map : maps)
		tgm_scratch_unmap(map);
	bool wroteBack = false;
	if (mapped) {
		tgm_cpu_clean_pages(gpuRows.pas, gpuRows.npages);
		wroteBack = move(c, t, gpuRows, TGM_RELAYOUT_TO_TILED) == 0;
	}
	tgm_scratch_put(gpu);
	return wroteBack;
}

// The last unlock: what a writer left in the scratch back into the texels, behind the GPU's writers
int flushScratch(tgm_coh *c, tgm_tiled &t)
{
	int failed = 0;
	if (t.wrote) {
		tgm_relayout_pages rows;
		tgm_scratch_pages(t.scratch, &rows);
		tgm_cpu_clean_pages(rows.pas, rows.npages);
		const bool merged = t.base && mergeBack(c, t);
		if (t.base && !merged) {
			switch_refusal("iosurface-layout", "merge-failed",
				       "IOSurface %u: no memory or mapping to merge a GPU write "
				       "made under a "
				       "CPU write lock: the unlock writes the lock's rows over it",
				       tgm_coh_surface_id(c));
		}
		if (!merged) {
			failed = move(c, t, rows, TGM_RELAYOUT_TO_TILED);
			if (failed)
				switch_refusal("iosurface-layout", "unlock-writeback-failed",
					       "IOSurface %u: compressed unlock writeback failed "
					       "(%d)",
					       tgm_coh_surface_id(c), failed);
		}
	}
	if (t.base) {
		tgm_scratch_put(t.base);
		t.base = nullptr;
	}
	clearUnlockedWrite(t);
	return failed;
}

int drain(tgm_coh *c, tgm_tiled &t)
{
	unmarkScratch(t);
	const bool wrote = t.wrote != 0;
	const int failed = flushScratch(c, t);
	if (t.stranded) {
		tgm_scratch_discard(t.scratch);
	} else {
		t.kept = wrote ? nullptr : t.scratch;
		t.kept_handout = tgm_scratch_handout(t.scratch);
		t.kept_written = t.filled_written;
		tgm_scratch_put(t.scratch);
	}
	t.scratch = nullptr;
	t.wrote = t.stranded = 0;
	return failed;
}

// Every refusal comes before anything is held, so a refused lock leaves the surface as it found it, and a lock that goes
// on always shows its task rows. A lock through an IOSurfaceClient that maps nothing has no CPU address to show rows at,
// then or later: IOSurfaceClient::mapInTask runs once, from the client's init at create or lookup (21H461
// 0xfffffff005ba59b4, 24B119 0xfffffff009af7df0), and maps nothing for good for an IOSurfaceHostOnly or protected
// surface; its unlock is the same no-op.
int lock(tgm_coh *c, tgm_tiled &t, void *client, uint32_t id, uint32_t options, bool &held)
{
	tgm_cpu_view v;
	const int mapped = tgm_cpu_view_of(client, id, &v);
	if (mapped < 0) {
		switch_refusal("iosurface-layout", "partial-map",
			       "IOSurface %u: a task maps part of its memory: the lock is refused",
			       id);
		return 1;
	}
	if (!mapped)
		return 0;
	int i = findView(t, v);
	if (i < 0 && t.nviews == TGM_VIEWS) {
		switch_refusal(
			"iosurface-layout", "too-many-tasks",
			"IOSurface %u: more than %u tasks lock it at once: the lock is refused", id,
			TGM_VIEWS);
		return 1;
	}
	bool moved = false;
	if (!t.locks && !t.scratch) {
		if (const int refused = fill(c, t, options, &moved))
			return refused;
	}
	const bool upgrading = i >= 0 && t.views[i].unlocked;
	const bool writeLock = (options & kLockReadOnly) == 0;
	if (i < 0 || (!t.views[i].locks && (!upgrading || writeLock))) {
		if (const int ret = tgm_cpu_view_remap(&v, tgm_scratch_memory(t.scratch), 0, 1)) {
			switch_refusal("iosurface-layout", "remap-failed",
				       "IOSurface %u: a task's mapping could not show its rows "
				       "(%d): the lock is "
				       "refused",
				       id, ret);
			if (!t.locks && !t.unlockedViews) {
				tgm_scratch_put(t.scratch);
				t.scratch = nullptr;
			}
			return 1;
		}
	}
	held = ((t.locks++) == 0u);
	if (writeLock) {
		t.wrote = 1;
		unmarkScratch(t);
	}
	noteBusy(c, t, id, moved || writeLock);
	if (i < 0) {
		i = static_cast<int>(t.nviews++);
		t.views[i].view = v;
		t.views[i].locks = 0;
		t.views[i].unlocked = 0;
		tgm_cpu_view_hold(&t.views[i].view, 1);
	} else if (upgrading) {
		tgm_cpu_view_hold(&t.views[i].view, 0);
		t.views[i].view = v;
		t.views[i].unlocked = 0;
		tgm_cpu_view_hold(&t.views[i].view, 1);
		if (t.unlockedViews)
			__atomic_sub_fetch(&t.unlockedViews, 1u, __ATOMIC_RELEASE);
	}
	t.views[i].locks++;
	return 0;
}

int unlock(tgm_coh *c, tgm_tiled &t, void *client, uint32_t id, uint32_t options, bool &released)
{
	tgm_cpu_view v;
	if ((!t.locks && !t.unlockedViews) || tgm_cpu_view_of(client, id, &v) <= 0)
		return 0;
	const int i = findView(t, v);
	if (i >= 0 && t.views[i].unlocked && !t.views[i].locks) {
		if (!(options & kLockReadOnly))
			t.wrote = 1;
		restoreView(t, t.views[i].view, client, id);
		if (t.unlockedViews)
			__atomic_sub_fetch(&t.unlockedViews, 1u, __ATOMIC_RELEASE);
		removeView(t, static_cast<uint32_t>(i));
		return !t.locks && !t.unlockedViews && t.scratch ? drain(c, t) : 0;
	}
	if (!t.locks)
		return 0;
	if (!(options & kLockReadOnly))
		t.wrote = 1;
	if (i >= 0 && !--t.views[i].locks) {
		restoreView(t, v, client, id);
		removeView(t, static_cast<uint32_t>(i));
	}
	int failed = 0;
	if (!--t.locks) {
		if (t.scratch) {
			if (!t.unlockedViews) {
				failed = drain(c, t);
			} else {
				failed = flushScratch(c, t);
				t.wrote = 0;
			}
		}
		released = true;
	}
	return failed;
}

// A deferred surface (TegraGM20BCoherency.cpp: its last GPU import went while it was block-linear) has its texels moved
// back to rows in place at its first lock, and is pitch from then on: the move its last import's release would have made.
// A deferred entry another surface's ID finds is that surface's no longer: nothing to do for this lock.
// A kIOSurfaceLockAvoidSync lock while its GPU writers still run goes to the view, which refuses it.
bool lockedDeferred(tgm_coh *c, uint32_t index, uint32_t id, uint32_t options)
{
	const int deferred = tgm_coh_deferred_for(c, id);
	if (deferred <= 0 || index != kLock)
		return deferred < 0;
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	if ((options & kLockAvoidSync) && tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS))
		return false;
	if (tgm_tiled_untile_deferred(c))
		return false;
	tgm_coh_undefer(c);
	return true;
}

bool tryUntileRequested(tgm_coh *c, uint32_t options)
{
	tgm_relayout_writer writers[TGM_RELAYOUT_MAX_WAITS];
	if ((options & kLockAvoidSync) && tgm_coh_writers(c, writers, TGM_RELAYOUT_MAX_WAITS))
		return false;
	if (tgm_tiled_untile_requested(c, 1))
		return false;
	tgm_coh_undefer(c);
	tgm_coh_unpark(c);
	return true;
}
}  // namespace

extern "C" void tgm_views_deferred_lock(uint32_t id, uint32_t options)
{
	if (!tgm_coh_any_deferred())
		return;
	if (tgm_coh *c = tgm_coh_find_tiled(id)) {
		if (!lockedDeferred(c, kLock, id, options))
			tryUntileRequested(c, options);
		tgm_coherency_put(c);
	}
}

extern "C" int tgm_views_trap(void *client, uint32_t index, uint32_t id, uint32_t options)
{
	tgm_coh *c = tgm_coh_find_tiled(id);
	if (!c)
		return 0;
	if (lockedDeferred(c, index, id, options)) {
		tgm_coherency_put(c);
		return 0;
	}
	if (index == kLock && tryUntileRequested(c, options)) {
		tgm_coherency_put(c);
		return 0;
	}
	int refused = 0;
	bool held = false;
	bool released = false;
	bool wantUntile = false;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled) {
		const bool wasHeld = t->locks != 0u;
		dropDead(c, *t, released);
		if (index == kLock) {
			refused = lock(c, *t, client, id, options, held);
		} else {
			refused = unlock(c, *t, client, id, options, released);
		}
		released = released && wasHeld;
		if (held) {
			tgm_coh_hold(
				c);  // (the entry lock, then the registry's: the order the decision takes them in)
		}
		wantUntile = index != kLock && !t->locks && !t->unlockedViews &&
			     __atomic_load_n(&t->untileRequested, __ATOMIC_ACQUIRE) != 0;
	}
	tgm_coh_unlock(c);
	if (released)
		tgm_coherency_put(c);
	if (wantUntile)
		tryUntileRequested(c, 0);
	tgm_coherency_put(c);
	return refused;
}

extern "C" void tgm_views_gpu_writes(struct tgm_coh *c)
{
	const tgm_tiled *seen = c ? __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE) : nullptr;
	if (!seen || (!__atomic_load_n(&seen->locks, __ATOMIC_ACQUIRE) &&
		      !__atomic_load_n(&seen->unlockedViews, __ATOMIC_ACQUIRE)))
		return;
	bool released = false;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled) {
		const bool wasHeld = t->locks != 0u;
		dropDead(c, *t, released);
		released = released && wasHeld;
		if (t->unlockedViews) {
			dropUnlockedViews(*t, tgm_coh_surface_id(c));
			if (!t->locks && t->scratch)
				drain(c, *t);
		}
		if (t->locks && t->wrote && t->scratch && !t->base) {
			tgm_relayout_pages rows;
			tgm_scratch *base = tgm_scratch_get(
				static_cast<uint64_t>(tgm_coh_pages(c).npages) << 12, 0, &rows);
			if (base) {
				tgm_cpu_inval_pages(rows.pas, rows.npages);
				if (move(c, *t, rows, TGM_RELAYOUT_TO_ROWS)) {
					tgm_scratch_put(base);
					tgm_coh_unlock(c);
					if (released)
						tgm_coherency_put(c);
					return;
				}
				tgm_cpu_inval_pages(rows.pas, rows.npages);
				t->base = base;
				if (!t->merged) {
					t->merged = 1;
					char name[32];
					proc_selfname(name, sizeof(name));
					os_log(OS_LOG_DEFAULT,
					       "tegra-gm20b: IOSurface %u written on the GPU by %s "
					       "while a CPU write lock holds it: its unlock keeps "
					       "both writers' bytes",
					       tgm_coh_surface_id(c), name);
				}
			} else {
				switch_refusal(
					"iosurface-layout", "no-merge-scratch",
					"IOSurface %u: no memory to keep a CPU lock's rows beside "
					"a GPU write: its unlock writes the rows over it",
					tgm_coh_surface_id(c));
			}
		}
	}
	tgm_coh_unlock(c);
	if (released)
		tgm_coherency_put(c);
}

namespace
{
void flushUnlockedWrite(tgm_coh *c)
{
	bool released = false;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled && t->unlockedWrote) {
		const bool wasHeld = t->locks != 0u;
		dropDead(c, *t, released);
		released = released && wasHeld;
		if (t->unlockedWrote && t->scratch) {
			dropUnlockedViews(*t, tgm_coh_surface_id(c));
			if (!t->locks)
				drain(c, *t);
			else
				flushScratch(c, *t);
		}
	}
	tgm_coh_unlock(c);
	if (released)
		tgm_coherency_put(c);
}
}  // namespace

extern "C" int tgm_views_job_writes_needed(struct tgm_coh *const *written, uint32_t count)
{
	if (__builtin_expect(__atomic_load_n(&gUnlockedWrites, __ATOMIC_ACQUIRE) != 0u, 0))
		return 1;
	for (uint32_t i = 0; i < count; ++i) {
		const tgm_tiled *seen =
			written[i] ? __atomic_load_n(tgm_coh_tiled(written[i]), __ATOMIC_ACQUIRE)
				   : nullptr;
		if (seen && (__atomic_load_n(&seen->locks, __ATOMIC_ACQUIRE) ||
			     __atomic_load_n(&seen->unlockedViews, __ATOMIC_ACQUIRE)))
			return 1;
	}
	return 0;
}

extern "C" void tgm_views_job_writes(struct tgm_coh *const *written, uint32_t count)
{
	if (__builtin_expect(__atomic_load_n(&gUnlockedWrites, __ATOMIC_ACQUIRE) != 0u, 0))
		tgm_coh_for_each_unlocked_write(flushUnlockedWrite);
	for (uint32_t i = 0; i < count; ++i)
		tgm_views_gpu_writes(written[i]);
}

extern "C" int tgm_views_untile_prepare(struct tgm_coh *c, struct tgm_tiled *t)
{
	if (!t || !t->unlockedViews)
		return 0;
	bool ignored = false;
	dropDead(c, *t, ignored);
	if (!t->unlockedViews || !t->scratch || !t->wrote)
		return 0;
	const int ret = flushScratch(c, *t);
	if (!ret)
		t->wrote = 0;
	return ret;
}

extern "C" void tgm_views_untile_finish(struct tgm_coh *c, struct tgm_tiled *t)
{
	if (!t || (!t->unlockedViews && !t->scratch))
		return;
	dropUnlockedViews(*t, tgm_coh_surface_id(c));
	if (t->scratch) {
		unmarkScratch(*t);
		clearUnlockedWrite(*t);
		if (t->stranded)
			tgm_scratch_discard(t->scratch);
		else
			tgm_scratch_put(t->scratch);
		t->scratch = nullptr;
		t->wrote = t->stranded = 0;
	}
}

extern "C" int tegra_gm20b_tiled_cpu_fault(void *task, uint64_t vaddr, uint64_t pa, uint32_t prot)
{
	if (!tgm_tiled_any())
		return 0;
	uint64_t offset = 0;
	tgm_coh *c = tgm_coh_find_tiled_pa(pa, &offset);
	if (c) {
		if (tgm_coh_is_deferred(c)) {
			if (!tgm_tiled_untile_deferred(c)) {
				tgm_coh_undefer(c);
				tgm_coherency_put(c);
				return 1;
			}
		}
		int result = 1;
		bool released = false;
		tgm_coh_lock(c);
		tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
		if (t && t->tiled) {
			const bool wasHeld = t->locks != 0u;
			dropDead(c, *t, released);
			released = released && wasHeld;
			tgm_cpu_view v = {};
			if (tgm_cpu_view_at(task, c, vaddr, offset, &v) <= 0) {
				result = -1;
			} else {
				int i = findView(*t, v);
				if (i < 0) {
					if (t->nviews == TGM_VIEWS ||
					    (!t->scratch && fill(c, *t, 0))) {
						tgm_memory_release(v.memory);
						result = -1;
					} else if (tgm_cpu_view_remap(
							   &v, tgm_scratch_memory(t->scratch), 0,
							   1)) {
						tgm_memory_release(v.memory);
						if (!t->locks && !t->unlockedViews) {
							tgm_scratch_put(t->scratch);
							t->scratch = nullptr;
						}
						result = -1;
					} else {
						i = static_cast<int>(t->nviews++);
						t->views[i].view = v;
						t->views[i].locks = 0;
						t->views[i].unlocked = 1;
						tgm_cpu_view_hold(&t->views[i].view, 1);
						__atomic_add_fetch(&t->unlockedViews, 1u,
								   __ATOMIC_RELEASE);
						if (prot & kProtWrite) {
							markUnlockedWrite(*t);
						} else if (!t->wrote) {
							markScratch(*t);
							tgm_cpu_view_protect_ro(&t->views[i].view);
							result = 2;
						}
					}
				} else {
					tgm_memory_release(v.memory);
					if ((prot & kProtWrite) && t->views[i].unlocked)
						markUnlockedWrite(*t);
					else if (!(prot & kProtWrite) && !t->wrote &&
						 t->views[i].unlocked)
						result = 2;
				}
			}
		}
		tgm_coh_unlock(c);
		if (released)
			tgm_coherency_put(c);
		tgm_coherency_put(c);
		return result;
	}
	if (!(prot & kProtWrite) ||
	    __builtin_expect(__atomic_load_n(&gScratchMarked, __ATOMIC_ACQUIRE) == 0u, 1))
		return 0;
	c = tgm_coh_find_tiled_scratch_pa(pa);
	if (!c)
		return 0;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled && t->scratch) {
		for (uint32_t i = 0; i < t->nviews; i++) {
			const tgm_cpu_view &v = t->views[i].view;
			if (t->views[i].unlocked && v.task == task && vaddr >= v.address &&
			    vaddr < v.address + v.length) {
				markUnlockedWrite(*t);
				break;
			}
		}
	}
	tgm_coh_unlock(c);
	tgm_coherency_put(c);
	return 0;
}

extern "C" int tegra_gm20b_iosurface_view(void *client, uint32_t index, uint32_t surface_id,
					  uint32_t options)
{
	return tgm_views_trap(client, index, surface_id, options);
}

extern "C" int tegra_gm20b_surface_rows(uint64_t pa, void **rows, void **memory, uint64_t *offset)
{
	tgm_coh *c = tgm_coh_find_tiled_pa(pa, offset);
	if (!c)
		return 0;
	int got = 0;
	tgm_coh_lock(c);
	const tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled) {
		tgm_relayout_pages pages;
		tgm_scratch *scratch =
			tgm_scratch_get(uint64_t(tgm_coh_pages(c).npages) << 12, 0, &pages);
		if (scratch) {
			tgm_cpu_inval_pages(pages.pas, pages.npages);
			if (move(c, *t, pages, TGM_RELAYOUT_TO_ROWS)) {
				tgm_scratch_put(scratch);
				got = -5;
			} else {
				tgm_cpu_inval_pages(pages.pas, pages.npages);
				*rows = scratch;
				*memory = tgm_scratch_memory(scratch);
				got = 1;
			}
		} else {
			switch_refusal(
				"iosurface-layout", "no-scratch",
				"IOSurface %u: no memory for a kernel reader's rows: the read is "
				"refused",
				tgm_coh_surface_id(c));
			got = -12;
		}
	}
	tgm_coh_unlock(c);
	tgm_coherency_put(c);
	return got;
}

extern "C" void tegra_gm20b_surface_rows_done(void *rows)
{
	tgm_scratch_put(static_cast<tgm_scratch *>(rows));
}

extern "C" void tgm_views_sweep(struct tgm_coh *c)
{
	bool released = false;
	tgm_coh_lock(c);
	tgm_tiled *t = __atomic_load_n(tgm_coh_tiled(c), __ATOMIC_ACQUIRE);
	if (t && t->tiled && (t->locks || t->unlockedViews))
		dropDead(c, *t, released);
	tgm_coh_unlock(c);
	if (released)
		tgm_coherency_put(c);
}
