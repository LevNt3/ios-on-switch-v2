// SPDX-License-Identifier: MIT
// Host imports kept coherent with the CPU caches, which the GM20B does not snoop on Tegra. The render path pays nothing:
// whoever touches an imported IOSurface on the CPU pays, at its IOSurfaceLock/Unlock. Those are IOKit traps
// (IOConnectTrap3 index 2 lock, 3 unlock, p1 the surface ID, p2 the lock options), which XNU's iokit_user_client_trap
// hands to tegra_gm20b_iosurface_trap after the trap ran.
//  - GPU -> CPU: a SubmitJob marks each import it writes GPU-dirty (tgm_coherency_wrote). The next lock of the surface,
//    in any process, invalidates its lines once and clears the mark, so the CPU reads what the GPU wrote rather than
//    lines it cached before (a fresh surface's zeros came back as 16x1 black runs in a GPU-rendered launch snapshot). A
//    surface the GPU only samples (an app's backing store in the render server) is never marked, so the app's lock to
//    redraw it costs no invalidate.
//  - Lock and GPU work in flight: IOSurfaceLock is where a CPU reader synchronises with the GPU (Apple's: a lock without
//    kIOSurfaceLockAvoidSync waits for the GPU's pending writes; with it, a lock that would have to wait fails with
//    kIOReturnCannotLock), and readers count on it: a snapshot's reader locks its surface right after the render
//    server's reply, its render maybe still running. So a job also records each marking submission (channel, seqno) on
//    the entry, and a lock (tegra_gm20b_iosurface_lock_will, before the trap) sleeps on those channels' fence
//    interrupts until they completed, then the trap invalidates. Only a lock of a surface whose writers are still
//    running waits.
//  - CPU -> GPU: an unlock that was not read-only cleans the surface, so the GPU reads what the CPU wrote. Read-only
//    imports included: the GPU samples what an app redraws into them. The clean runs before IOSurface's own unlock, which
//    moves the seed: Core Animation samples a surface again once its seed moved, and the driver keeps a YCbCr
//    surface's converted image until it moves again, so a clean after it let the render server convert lines still
//    dirty in the writer's cache and keep that image.
//  - Import: the importer cleans the pages for what the CPU wrote before. Memory imported without a surface ID (no-copy
//    buffers, Core Animation's shared-memory images) never sees a lock, so the import clean is all it gets.
// Entries are keyed by the surface's first physical page (the display asks by that, tegra_gm20b_surface_tiled) and,
// when the importer named the IOSurface, by its ID too. An import holds a reference to its entry, so a job's dirty
// mark is one store through the import's own pointer. Cache maintenance runs under the entry's own lock, never the
// registry's, so a large surface's clean does not hold up other surfaces' locks and imports.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include <string.h>
#include "TegraGM20BGpu.h"
#include "TegraGM20BRecord.h"
#include "TegraGM20BTiled.h"
#include "SwitchGpuBacking.h"
#include "SwitchGpuPathStats.h"
#include "../TegraDisplayFlip/TegraScanoutCopy.h"

constexpr uint32_t kInlineWriters = 8;

struct WriterChunk {
	WriterChunk *next;
	uint64_t slots[kInlineWriters];
};

struct TiledPageNode {
	TiledPageNode *next;
	TiledPageNode **pprev;
	uint64_t pa;
	struct tgm_coh *coh;
	uint32_t index;
};

struct tgm_coh {
	tgm_coh *next;    // first-page chain
	tgm_coh *idNext;  // surface-ID chain, while surfaceId != 0
	uint64_t pa;      // the surface's first physical page
	uint32_t surfaceId;
	uint32_t refs;    // registry lock
	uint32_t askers;  // registry lock: refs held across a layout decision (tgm_coh_hold_asker)
	bool parked;
	// registry lock: an import with the surface noted the entry; it was the entry's only import and the first GPU import
	// of memory nothing had written (TegraGM20BRecord.h); its last import went while it was block-linear and its one
	// reference is the record's (the record's memory lives on: it may still be read through a lock or imported again)
	bool noted, fresh, deferred;
	// registry lock; valid while `surface` is held or the entry is deferred on it
	tgm_record *record;
	switch_gpu_backing *backing;
	void *surface;
	void (*releaseSurface)(void *);
	IOLock *lock;   // pas, npages: the cache ops and a larger import's list
	uint64_t *pas;  // the largest page list imported for it
	uint32_t npages;
	TiledPageNode *tiledNodes;  // registry lock: O(1) PA lookup nodes while tiled
	uint32_t tiledNodeCount;
	bool tiledUnindexed;
	int writable;      // some import lets the GPU write it
	int gpuWrites;     // atomic: an import or a SurfaceWrites said the GPU may write it
	int cleaned;       // atomic: an import of it finished its own clean
	int gpuDirty;      // atomic: the GPU may have written it since the last CPU lock
	uint64_t written;  // atomic: submissions that may have written it
	// atomic: the surface's layout once decided (TegraGM20BTiled.cpp), null before
	tgm_tiled *tiled;
	uint32_t
		cpuLocks;  // atomic: CPU locks held now (a surface is not made block-linear under one)
	uint64_t writers[kInlineWriters];  // atomic: channel uid << 32 | seqno (0: free slot)
	WriterChunk *overflowWriters;      // atomic lock-free list when >kInlineWriters active
	int writersLost;                   // atomic: OOM fallback only
	int compressible;
	uint32_t pendingKind;
	uint32_t pitchMapped;
};

namespace
{
constexpr uint32_t kBuckets = 256;
constexpr uint32_t kPageShards = 32;
constexpr uint32_t kIdShards = 32;
constexpr uint32_t kTiledPageBuckets = 2048;
constexpr uint32_t kTiledShards = 32;
constexpr uint32_t kTrapLock = 2, kTrapUnlock = 3, kLockReadOnly = 0x1, kLockAvoidSync = 0x2;
constexpr uint32_t kBatch = 4;

uint32_t gRegistryReady;
IOLock *gPageLocks[kPageShards];
IOLock *gIdLocks[kIdShards];
IOLock *gTiledLocks[kTiledShards];
IOLock *gRecordLock;
tgm_coh *gByPage[kBuckets], *gById[kBuckets];
TiledPageNode *gTiledPages[kTiledPageBuckets];
uint32_t gTiledUnindexed;
uint32_t gWithId;  // atomic: entries reachable by surface ID; 0 lets every trap return at once
uint32_t
	gDeferred;  // atomic: entries deferred on their records; 0 lets every import and engine go on at once
int gExternalScanout;

uint32_t pageBucket(uint64_t pa)
{
	return static_cast<uint32_t>((pa >> 12) ^ (pa >> 20)) & (kBuckets - 1);
}

IOLock *pageLock(uint64_t pa)
{
	return gPageLocks[pageBucket(pa) & (kPageShards - 1)];
}

uint32_t idBucketIndex(uint32_t surfaceId)
{
	return (surfaceId ^ (surfaceId >> 8)) & (kBuckets - 1);
}

IOLock *idLock(uint32_t surfaceId)
{
	return gIdLocks[idBucketIndex(surfaceId) & (kIdShards - 1)];
}

uint32_t tiledPageBucket(uint64_t pa)
{
	return static_cast<uint32_t>((pa >> 12) ^ (pa >> 23)) & (kTiledPageBuckets - 1);
}

IOLock *tiledLock(uint64_t pa)
{
	return gTiledLocks[tiledPageBucket(pa) & (kTiledShards - 1)];
}

bool tryRetain(tgm_coh *c)
{
	uint32_t cur = __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE);
	while (cur > 0u) {
		if (__atomic_compare_exchange_n(&c->refs, &cur, cur + 1u, true, __ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			return true;
	}
	return false;
}

void tiledIndexRemove(tgm_coh *c, TiledPageNode **oldNodes, uint32_t *oldCount)
{
	*oldNodes = __atomic_exchange_n(&c->tiledNodes, nullptr, __ATOMIC_ACQ_REL);
	*oldCount = c->tiledNodeCount;
	c->tiledNodeCount = 0;
	if (*oldNodes) {
		for (uint32_t i = 0; i < *oldCount; ++i) {
			TiledPageNode *n = &(*oldNodes)[i];
			IOLock *lock = tiledLock(n->pa);
			IOLockLock(lock);
			if (n->pprev) {
				*n->pprev = n->next;
				if (n->next)
					n->next->pprev = n->pprev;
				n->next = nullptr;
				n->pprev = nullptr;
			}
			IOLockUnlock(lock);
		}
	}
	if (__atomic_exchange_n(&c->tiledUnindexed, false, __ATOMIC_ACQ_REL))
		__atomic_sub_fetch(&gTiledUnindexed, 1u, __ATOMIC_ACQ_REL);
}

#if TGM_STATS
struct {
	uint64_t invalN, invalBytes, cleanN, cleanBytes, waitedN, cannotLockN;
} gStats;

void count(bool unlock, uint64_t n, uint64_t bytes)
{
	if (!n && !bytes)
		return;
	__atomic_fetch_add(unlock ? &gStats.cleanN : &gStats.invalN, n, __ATOMIC_RELAXED);
	__atomic_fetch_add(unlock ? &gStats.cleanBytes : &gStats.invalBytes, bytes,
			   __ATOMIC_RELAXED);
}
#endif

tgm_coh **pageSlot(uint64_t pa)
{
	tgm_coh **p = &gByPage[pageBucket(pa)];
	while (*p && (*p)->pa != pa)
		p = &(*p)->next;
	return p;
}

tgm_coh **idBucket(uint32_t surfaceId)
{
	return &gById[idBucketIndex(surfaceId)];
}

void idLink(tgm_coh *c, uint32_t surfaceId)
{
	IOLock *lock = idLock(surfaceId);
	IOLockLock(lock);
	c->surfaceId = surfaceId;
	tgm_coh **b = idBucket(surfaceId);
	c->idNext = *b;
	*b = c;
	__atomic_add_fetch(&gWithId, 1u, __ATOMIC_RELAXED);
	IOLockUnlock(lock);
}

void idUnlink(const tgm_coh *c)
{
	IOLock *lock = idLock(c->surfaceId);
	IOLockLock(lock);
	for (tgm_coh **p = idBucket(c->surfaceId); *p; p = &(*p)->idNext) {
		if (*p == c) {
			*p = c->idNext;
			__atomic_sub_fetch(&gWithId, 1u, __ATOMIC_RELAXED);
			break;
		}
	}
	IOLockUnlock(lock);
}

void entryFree(tgm_coh *c)
{
	tgm_coh_tiled_index_remove(c);
	if (c->tiled && c->tiled->tiled)
		tgm_tiled_unmark_pages(c->pas, c->npages);
	switch_gpu_backing_release(c->backing);
	if (c->releaseSurface)
		c->releaseSurface(c->surface);
	tgm_tiled_free(c->tiled);
	while (WriterChunk *chunk = c->overflowWriters) {
		c->overflowWriters = chunk->next;
		IODelete(chunk, WriterChunk, 1);
	}
	IOLockFree(c->lock);
	IODelete(c->pas, uint64_t, c->npages);
	IODelete(c, tgm_coh, 1);
}

bool releaseLocked(tgm_coh *c)  // pageLock(c->pa) held
{
	uint32_t cur = __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE);
	for (;;) {
		if (cur > 1u) {
			if (__atomic_compare_exchange_n(&c->refs, &cur, cur - 1u, true,
							__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
				return false;
			continue;
		}
		if (__atomic_compare_exchange_n(&c->refs, &cur, 0u, false, __ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE)) {
			tgm_coh **p = pageSlot(c->pa);
			if (*p == c)
				*p = c->next;
			if (c->surfaceId)
				idUnlink(c);
			return true;
		}
	}
}

bool tiledNow(const tgm_coh *c)
{
	const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
	return (t != nullptr) && (t->tiled != 0);
}

// pageLock(c->pa) held: the entry keeps its texels and its one reference passes to its memory's record, giving up its
// hold on the surface (*surface, for the caller to release outside the lock), so the surface can go
bool deferLocked(tgm_coh *c, void **surface, void (**releaseSurface)(void *))
{
	if (!c->record || !c->surface || __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE))
		return false;
	IOLockLock(gRecordLock);
	__atomic_store_n(&c->deferred, true, __ATOMIC_RELEASE);
	__atomic_add_fetch(&gDeferred, 1u, __ATOMIC_ACQ_REL);
	tgm_record_park(c->record, c);
	IOLockUnlock(gRecordLock);
	*surface = c->surface;
	*releaseSurface = c->releaseSurface;
	c->surface = nullptr;
	c->releaseSurface = nullptr;
	tgm_tiled_count(TGM_RELAYOUT_DEFERRED);
	return true;
}

// Drops one reference to each of `n` entries (at most kBatch).
void drop(tgm_coh *const *cs, uint32_t n)
{
	tgm_coh *last[kBatch], *dead[kBatch];
	void *surfaces[kBatch];
	void (*releases[kBatch])(void *);
	uint32_t nlast = 0, ndead = 0, ndeferred = 0;
	for (uint32_t i = 0; i < n; i++) {
		auto *c = cs[i];
		uint32_t cur = __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE);
		bool droppedFast = false;
		while (cur > 2u || (cur == 2u && !__atomic_load_n(&c->parked, __ATOMIC_ACQUIRE))) {
			if (__atomic_compare_exchange_n(&c->refs, &cur, cur - 1u, true,
							__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				droppedFast = true;
				break;
			}
		}
		if (droppedFast)
			continue;
		IOLock *pLock = pageLock(c->pa);
		IOLockLock(pLock);
		if (__atomic_load_n(&c->parked, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE) == 2u) {
			uint32_t two = 2u;
			if (__atomic_compare_exchange_n(&c->refs, &two, 1u, false, __ATOMIC_ACQ_REL,
							__ATOMIC_ACQUIRE))
				__atomic_store_n(&c->parked, false, __ATOMIC_RELEASE);
		}
		if (__atomic_load_n(&c->refs, __ATOMIC_ACQUIRE) == 1u && tiledNow(c)) {
			const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
			if ((!t || (!__atomic_load_n(&t->unlockedViews, __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&t->untileRequested, __ATOMIC_ACQUIRE))) &&
			    deferLocked(c, &surfaces[ndeferred], &releases[ndeferred]))
				ndeferred++;
			else
				last[nlast++] = c;
		} else if (releaseLocked(c)) {
			dead[ndead++] = c;
		}
		IOLockUnlock(pLock);
	}
	// the surface's last reference may be this one: its record goes with its memory, and the entry with the record
	for (uint32_t i = 0; i < ndeferred; ++i)
		releases[i](surfaces[i]);
	for (uint32_t i = 0; i < ndead; ++i)
		entryFree(dead[i]);
	for (uint32_t i = 0; i < nlast; i++) {
		const int result = tgm_tiled_untile(last[i]);
		IOLock *pLock = pageLock(last[i]->pa);
		IOLockLock(pLock);
		bool destroy = false;
		if (result && __atomic_load_n(&last[i]->refs, __ATOMIC_ACQUIRE) == 1u)
			__atomic_store_n(&last[i]->parked, true, __ATOMIC_RELEASE);
		else
			destroy = releaseLocked(last[i]);
		IOLockUnlock(pLock);
		if (destroy)
			entryFree(last[i]);
	}
}

uint64_t maintain(const tgm_coh *c, bool unlock)
{
	IOLockLock(c->lock);
	if (unlock)
		tgm_cpu_clean_pages(c->pas, c->npages);
	else
		tgm_cpu_inval_pages(c->pas, c->npages);
	const uint64_t bytes = static_cast<uint64_t>(c->npages) << 12;
	IOLockUnlock(c->lock);
	return bytes;
}

// The entries of `surfaceId` from the `skip`th on, at most kBatch, each with a reference the caller drops. A surface has
// one entry unless its imports began at different pages.
uint32_t findById(uint32_t surfaceId, uint32_t skip, tgm_coh **out)
{
	uint32_t n = 0;
	uint32_t seen = 0;
	IOLock *lock = idLock(surfaceId);
	IOLockLock(lock);
	for (tgm_coh *c = *idBucket(surfaceId); c && n < kBatch; c = c->idNext) {
		if (c->surfaceId == surfaceId && seen++ >= skip && tryRetain(c))
			out[n++] = c;
	}
	IOLockUnlock(lock);
	return n;
}

// A lock invalidates the entries the GPU may have written since the last lock; an unlock that wrote cleans them all.
void surfaceTrapped(uint32_t surfaceId, bool unlock, bool readOnly)
{
	tgm_coh *found[kBatch];
	uint32_t n = kBatch;
	for (uint32_t skip = 0; n == kBatch; skip += n) {
		n = findById(surfaceId, skip, found);
		if (!n)
			break;
#if TGM_STATS
		uint64_t bytes = 0;
		uint64_t done = 0;
#endif
		for (uint32_t i = 0; i < n; i++) {
			if (!unlock) {
				__atomic_add_fetch(&found[i]->cpuLocks, 1, __ATOMIC_ACQ_REL);
			} else if (__atomic_load_n(&found[i]->cpuLocks, __ATOMIC_ACQUIRE)) {
				__atomic_sub_fetch(&found[i]->cpuLocks, 1, __ATOMIC_ACQ_REL);
			}
			// a block-linear surface's CPU locks read and write a scratch (TegraGM20BViews.cpp), never its pages
			if (tiledNow(found[i]))
				continue;
			const bool maintained =
				(unlock && !readOnly) ||
				(!unlock && __atomic_exchange_n(&found[i]->gpuDirty, 0,
								__ATOMIC_ACQ_REL) != 0);
			auto *backing = switch_gpu_backing_find_pa(found[i]->pa);
			if (maintained && !backing) {
#if TGM_STATS
				bytes += maintain(found[i], unlock);
				done++;
#else
				(void)maintain(found[i], unlock);
#endif
			}
			if (backing)
				switch_gpu_backing_release(backing);
		}
#if TGM_STATS
		count(unlock, done, bytes);
#endif
		drop(found, n);
	}
}

// A larger import of a surface already registered: its list replaces the entry's (entry lock held).
void adopt(tgm_coh *c, const uint64_t *pas, uint32_t npages)
{
	uint64_t *copy = IONew(uint64_t, npages);
	if (!copy)
		return;
	memcpy(copy, pas, static_cast<size_t>(npages) * sizeof(uint64_t));
	const bool indexed = __atomic_load_n(&c->tiledNodes, __ATOMIC_ACQUIRE) != nullptr ||
			     __atomic_load_n(&c->tiledUnindexed, __ATOMIC_ACQUIRE);
	if (indexed)
		tgm_coh_tiled_index_remove(c);
	IODelete(c->pas, uint64_t, c->npages);
	c->pas = copy;
	c->npages = npages;
	if (indexed)
		tgm_coh_tiled_index_add(c);
}

tgm_coh *entryNew(uint64_t pa, const uint64_t *pas, uint32_t npages)
{
	tgm_coh *c = IONew(tgm_coh, 1);
	if (!c)
		return nullptr;
	bzero(c, sizeof(*c));
	c->pa = pa;
	c->lock = IOLockAlloc();
	c->pas = IONew(uint64_t, npages);
	if (!c->lock || !c->pas) {
		if (c->lock)
			IOLockFree(c->lock);
		if (c->pas)
			IODelete(c->pas, uint64_t, npages);
		IODelete(c, tgm_coh, 1);
		return nullptr;
	}
	memcpy(c->pas, pas, static_cast<size_t>(npages) * sizeof(uint64_t));
	c->npages = npages;
	return c;
}

void rowsFor(tgm_coh *c);
}  // namespace

extern "C" int tgm_coh_is_block_linear(const struct tgm_coh *c)
{
	const tgm_tiled *t = c ? __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE) : nullptr;
	return static_cast<int>(t && t->tiled);
}

extern "C" int tgm_coh_pitch_mapped(const struct tgm_coh *c)
{
	return static_cast<int>(c && __atomic_load_n(&c->pitchMapped, __ATOMIC_ACQUIRE) != 0u);
}

extern "C" void tgm_coh_mark_pitch_mapped(struct tgm_coh *c)
{
	if (c)
		__atomic_store_n(&c->pitchMapped, 1u, __ATOMIC_RELEASE);
}

extern "C" int tgm_coherency_init(void)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE)) {
		bool ok = true;
		for (uint32_t i = 0; i < kPageShards; ++i) {
			if (!gPageLocks[i])
				gPageLocks[i] = IOLockAlloc();
			ok = ok && gPageLocks[i] != nullptr;
		}
		for (uint32_t i = 0; i < kIdShards; ++i) {
			if (!gIdLocks[i])
				gIdLocks[i] = IOLockAlloc();
			ok = ok && gIdLocks[i] != nullptr;
		}
		for (uint32_t i = 0; i < kTiledShards; ++i) {
			if (!gTiledLocks[i])
				gTiledLocks[i] = IOLockAlloc();
			ok = ok && gTiledLocks[i] != nullptr;
		}
		if (!gRecordLock)
			gRecordLock = IOLockAlloc();
		ok = ok && gRecordLock != nullptr;
		if (!ok)
			return -12;
		__atomic_store_n(&gRegistryReady, 1u, __ATOMIC_RELEASE);
	}
	return !tgm_relayout_init() ? 0 : -12;
}

extern "C" struct tgm_coh *tgm_coherency_add(uint64_t pa, uint32_t surface_id, const uint64_t *pas,
					     uint32_t npages, int writable, int gpu_writes,
					     int *covered)
{
	*covered = 0;
	if (!npages || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return nullptr;
	tgm_coh *fresh = entryNew(pa, pas, npages);
	tgm_coh *c = nullptr;
	IOLock *pLock = pageLock(pa);
	for (;;) {
		tgm_coh *mismatch = nullptr;
		IOLockLock(pLock);
		tgm_coh **p = pageSlot(pa);
		c = *p;
		if (c && __atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) &&
		    (!surface_id || c->surfaceId != surface_id || c->npages < npages)) {
			__atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
			mismatch = c;
			c = nullptr;
			IOLockUnlock(pLock);
			rowsFor(mismatch);
			continue;
		}
		// A live or deferred import of the same surface that finished its own clean: every CPU write since came
		// through an IOSurfaceUnlock that cleaned these pages, so they are clean already.
		if (c && surface_id && c->surfaceId == surface_id && c->npages >= npages &&
		    __atomic_load_n(&c->cleaned, __ATOMIC_ACQUIRE))
			*covered = 1;
		if (!c && fresh) {
			c = *p = fresh;
			fresh = nullptr;
		}
		if (c) {
			if (__atomic_load_n(&c->parked, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&c->parked, false, __ATOMIC_RELEASE);
			} else if (__atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE)) {
				IOLockLock(gRecordLock);
				__atomic_store_n(&c->deferred, false, __ATOMIC_RELEASE);
				__atomic_sub_fetch(&gDeferred, 1u, __ATOMIC_ACQ_REL);
				tgm_record_take(c->record);
				IOLockUnlock(gRecordLock);
			} else {
				__atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
			}
			if (writable)
				c->writable = 1;
			if (gpu_writes)
				__atomic_store_n(&c->gpuWrites, 1, __ATOMIC_RELAXED);
			if (surface_id && !c->surfaceId)
				idLink(c, surface_id);
		}
		IOLockUnlock(pLock);
		break;
	}
	if (fresh)
		entryFree(fresh);
	if (*covered) {
		IOLockLock(c->lock);
		*covered = static_cast<int>(
			memcmp(c->pas, pas, size_t(npages) * sizeof(uint64_t)) == 0);
		IOLockUnlock(c->lock);
	}
	if (c && npages > c->npages) {
		IOLockLock(c->lock);
		if (npages > c->npages)
			adopt(c, pas, npages);
		IOLockUnlock(c->lock);
	}
	return c;
}

extern "C" int tgm_coherency_pin(struct tgm_coh *c, struct switch_gpu_backing *backing,
				 void *surface, void (*release_surface)(void *))
{
	if (!c || !backing || (surface != nullptr) != (release_surface != nullptr))
		return -22;
	IOLockLock(c->lock);
	const int result = c->backing && c->backing != backing ? -22 : 0;
	if (!result && !c->backing) {
		switch_gpu_backing_retain(backing);
		c->backing = backing;
	}
	if (!result && surface && !c->surface) {
		c->surface = surface;
		c->releaseSurface = release_surface;
		surface = nullptr;
	}
	IOLockUnlock(c->lock);
	if (!result && surface)
		release_surface(surface);
	return result;
}

extern "C" int tgm_coh_pinned(const struct tgm_coh *c)
{
	return c->backing != nullptr;
}

extern "C" struct switch_gpu_backing *tgm_coh_backing(const struct tgm_coh *c)
{
	return c ? c->backing : nullptr;
}

extern "C" void tgm_coherency_cleaned(struct tgm_coh *c)
{
	if (c)
		__atomic_store_n(&c->cleaned, 1, __ATOMIC_RELEASE);
}

extern "C" void tgm_coherency_set_compressible(struct tgm_coh *c, int compressible)
{
	if (c)
		__atomic_store_n(&c->compressible, compressible ? 1 : 0, __ATOMIC_RELEASE);
}

extern "C" int tgm_coh_compressible(const struct tgm_coh *c)
{
	return c ? __atomic_load_n(&c->compressible, __ATOMIC_ACQUIRE) : 0;
}

extern "C" void tgm_coh_set_pending_kind(struct tgm_coh *c, uint32_t kind)
{
	if (c)
		__atomic_store_n(&c->pendingKind, kind, __ATOMIC_SEQ_CST);
}

extern "C" void tgm_coherency_put(struct tgm_coh *c)
{
	if (!c)
		return;
	if (tiledNow(c))
		tgm_views_sweep(c);
	drop(&c, 1);
}

static bool matchWriterSlots(uint64_t *slots, uint32_t uid, uint32_t seqno, uint64_t mine)
{
	for (uint32_t i = 0; i < kInlineWriters; i++) {
		uint64_t seen = __atomic_load_n(&slots[i], __ATOMIC_ACQUIRE);
		while (seen && static_cast<uint32_t>(seen >> 32) == uid) {
			if (static_cast<int32_t>(seqno - static_cast<uint32_t>(seen)) <= 0 ||
			    __atomic_compare_exchange_n(&slots[i], &seen, mine, false,
							__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
				return true;
		}
	}
	return false;
}

static bool claimFreeWriterSlots(uint64_t *slots, uint64_t mine)
{
	for (uint32_t i = 0; i < kInlineWriters; i++) {
		uint64_t free = 0;
		if (__atomic_compare_exchange_n(&slots[i], &free, mine, false, __ATOMIC_ACQ_REL,
						__ATOMIC_RELAXED))
			return true;
	}
	return false;
}

static bool reclaimDoneWriterSlots(uint64_t *slots, uint64_t mine)
{
	for (uint32_t i = 0; i < kInlineWriters; i++) {
		uint64_t seen = __atomic_load_n(&slots[i], __ATOMIC_ACQUIRE);
		if (seen &&
		    tgm_writer_done(static_cast<uint32_t>(seen >> 32),
				    static_cast<uint32_t>(seen)) &&
		    __atomic_compare_exchange_n(&slots[i], &seen, mine, false, __ATOMIC_ACQ_REL,
						__ATOMIC_RELAXED))
			return true;
	}
	return false;
}

static bool noteWriter(tgm_coh *c, uint32_t uid, uint32_t seqno)
{
	const uint64_t mine = static_cast<uint64_t>(uid) << 32 | seqno;
	WriterChunk *head = __atomic_load_n(&c->overflowWriters, __ATOMIC_ACQUIRE);
	if (matchWriterSlots(c->writers, uid, seqno, mine))
		return true;
	for (WriterChunk *ch = head; ch; ch = ch->next) {
		if (matchWriterSlots(ch->slots, uid, seqno, mine))
			return true;
	}
	if (claimFreeWriterSlots(c->writers, mine))
		return true;
	for (WriterChunk *ch = head; ch; ch = ch->next) {
		if (claimFreeWriterSlots(ch->slots, mine))
			return true;
	}
	if (reclaimDoneWriterSlots(c->writers, mine))
		return true;
	for (WriterChunk *ch = head; ch; ch = ch->next) {
		if (reclaimDoneWriterSlots(ch->slots, mine))
			return true;
	}
	WriterChunk *added = IONew(WriterChunk, 1);
	if (!added)
		return false;
	bzero(added, sizeof(*added));
	added->slots[0] = mine;
	WriterChunk *cur = __atomic_load_n(&c->overflowWriters, __ATOMIC_ACQUIRE);
	do {
		added->next = cur;
	} while (!__atomic_compare_exchange_n(&c->overflowWriters, &cur, added, false,
					      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
	return true;
}

static void wrote(tgm_coh *c, uint32_t uid, uint32_t seqno)
{
	if (!noteWriter(c, uid, seqno))
		__atomic_store_n(&c->writersLost, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&c->written, 1, __ATOMIC_ACQ_REL);
	__atomic_store_n(&c->gpuDirty, 1, __ATOMIC_RELEASE);
}

extern "C" void tgm_coherency_wrote(struct tgm_coh *c, uint32_t uid, uint32_t seqno)
{
	if (c)
		wrote(c, uid, seqno);
}

static bool scanWriterSlots(uint64_t *slots, bool wait, bool &pending)
{
	for (uint32_t i = 0; i < kInlineWriters; i++) {
		uint64_t seen = __atomic_load_n(&slots[i], __ATOMIC_ACQUIRE);
		if (!seen || tgm_writer_done(static_cast<uint32_t>(seen >> 32),
					     static_cast<uint32_t>(seen))) {
			if (seen) {
				__atomic_compare_exchange_n(&slots[i], &seen, 0, false,
							    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
			}
			continue;
		}
		if (!wait)
			return true;
		tgm_writer_wait(static_cast<uint32_t>(seen >> 32), static_cast<uint32_t>(seen));
		__atomic_compare_exchange_n(&slots[i], &seen, 0, false, __ATOMIC_ACQ_REL,
					    __ATOMIC_RELAXED);
		pending = true;
	}
	return false;
}

// Whether `c` has a writer still running; with `wait`, sleeps until none has, and frees the completed slots.
static bool writersPending(tgm_coh *c, bool wait)
{
	bool pending = false;
	if (__atomic_load_n(&c->writersLost, __ATOMIC_ACQUIRE)) {
		if (!wait)
			return tgm_writers_all_done() == 0;
		__atomic_store_n(&c->writersLost, 0, __ATOMIC_RELAXED);
		tgm_writers_wait_all();
		pending = true;
	}
	if (scanWriterSlots(c->writers, wait, pending))
		return true;
	for (WriterChunk *ch = __atomic_load_n(&c->overflowWriters, __ATOMIC_ACQUIRE); ch;
	     ch = ch->next) {
		if (scanWriterSlots(ch->slots, wait, pending))
			return true;
	}
	return pending;
}

extern "C" int tegra_gm20b_iosurface_lock_will(uint32_t surface_id, uint32_t options)
{
	if (!surface_id || !__atomic_load_n(&gWithId, __ATOMIC_RELAXED))
		return 0;
	const bool avoidSync = (options & kLockAvoidSync) != 0u;
	tgm_coh *found[kBatch];
	uint32_t n = kBatch;
	bool waited = false;
	bool refused = false;
	for (uint32_t skip = 0; n == kBatch && !refused; skip += n) {
		n = findById(surface_id, skip, found);
		if (!n)
			break;
		for (uint32_t i = 0; i < n && !refused; i++) {
			if (tiledNow(found[i]))
				continue;  // its view's copy waits for the writers on the GPU (TegraGM20BViews.cpp)
			if (avoidSync) {
				refused = writersPending(found[i], false);
			} else {
				waited |= writersPending(found[i], true);
			}
		}
		drop(found, n);
	}
#if TGM_STATS
	if (waited)
		__atomic_fetch_add(&gStats.waitedN, static_cast<uint64_t>(waited),
				   __ATOMIC_RELAXED);
	if (refused)
		__atomic_fetch_add(&gStats.cannotLockN, static_cast<uint64_t>(refused),
				   __ATOMIC_RELAXED);
#else
	(void)waited;
#endif
	return static_cast<int>(refused);
}

extern "C" void tgm_coherency_gpu_writes(uint32_t surface_id)
{
	if (!surface_id || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	IOLock *lock = idLock(surface_id);
	IOLockLock(lock);
	for (tgm_coh *c = *idBucket(surface_id); c; c = c->idNext) {
		if (c->surfaceId == surface_id)
			__atomic_store_n(&c->gpuWrites, 1, __ATOMIC_RELAXED);
	}
	IOLockUnlock(lock);
}

extern "C" int tegra_gm20b_surface_tiled(uint64_t pa)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return 0;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	const tgm_coh *c = *pageSlot(pa);
	const tgm_tiled *t = c ? __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE) : nullptr;
	const bool tiled = t != nullptr && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE) != 0;
	IOLockUnlock(lock);
	return static_cast<int>(tiled);
}

static int readCohInfo(const tgm_coh *c, struct tgm_layout *layout, int *compressed)
{
	if (compressed)
		*compressed = 0;
	if (!c)
		return 0;
	const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
	const bool isTiled = t != nullptr && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE) != 0;
	if (isTiled) {
		if (layout)
			*layout = t->layout;
		if (compressed) {
			const uint32_t kind = t->kind ? t->kind : TGM_LAYOUT_KIND;
			*compressed = (kind != 0u && kind != TGM_LAYOUT_KIND) ? 1 : 0;
		}
		return 1;
	}
	if (compressed) {
		const uint32_t kind = __atomic_load_n(&c->pendingKind, __ATOMIC_SEQ_CST);
		*compressed = (kind != 0u && kind != TGM_LAYOUT_KIND) ? 1 : 0;
	}
	return 0;
}

// The display's hold is one more reference on the entry: even before a layout is decided it prevents in-place tiling
// (tgm_coh_unshared), synchronizes with any in-flight askLayout on c->lock, and keeps a tiled layout past the last
// import until the display lets go (tgm_coherency_put).
extern "C" void *tegra_gm20b_surface_hold(uint64_t pa, int *tiled)
{
	*tiled = 0;
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return nullptr;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	tgm_coh *c = *pageSlot(pa);
	if (!c || !tryRetain(c))
		c = nullptr;
	IOLockUnlock(lock);
	if (!c)
		return nullptr;
	IOLockLock(c->lock);
	*tiled = readCohInfo(c, nullptr, nullptr);
	IOLockUnlock(c->lock);
	return c;
}

extern "C" void tegra_gm20b_surface_unhold(void *hold)
{
	tgm_coherency_put(static_cast<tgm_coh *>(hold));
}

extern "C" int tegra_gm20b_surface_layout(uint64_t pa, struct tgm_layout *out)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE) || !out)
		return 0;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	const tgm_coh *c = *pageSlot(pa);
	const tgm_tiled *t = c ? __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE) : nullptr;
	const bool tiled = t != nullptr && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE) != 0;
	if (tiled)
		*out = t->layout;
	IOLockUnlock(lock);
	return static_cast<int>(tiled);
}

extern "C" uint32_t tegra_gm20b_surface_kind(uint64_t pa)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return 0;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	const tgm_coh *c = *pageSlot(pa);
	uint32_t kind = 0;
	if (c) {
		const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
		if (t && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE))
			kind = t->kind ? t->kind : TGM_LAYOUT_KIND;
		else
			kind = __atomic_load_n(&c->pendingKind, __ATOMIC_SEQ_CST);
	}
	IOLockUnlock(lock);
	return kind;
}

extern "C" int tegra_gm20b_surface_compressed(uint64_t pa)
{
	const uint32_t kind = tegra_gm20b_surface_kind(pa);
	return static_cast<int>(kind != 0u && kind != TGM_LAYOUT_KIND);
}

extern "C" int tegra_gm20b_surface_query(uint64_t pa, struct tgm_layout *layout, int *compressed)
{
	if (compressed)
		*compressed = 0;
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return 0;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	const int tiled = readCohInfo(*pageSlot(pa), layout, compressed);
	IOLockUnlock(lock);
	return tiled;
}

// The display's hold pins the tgm_coh entry and prevents untile/retile, so its tiled layout and kind can be read lock-free.
extern "C" int tegra_gm20b_surface_held_info(const void *hold, struct tgm_layout *layout,
					     int *compressed)
{
	if (!hold)
		return -1;
	return readCohInfo(static_cast<const tgm_coh *>(hold), layout, compressed);
}

extern "C" void *tegra_gm20b_surface_hold_info(uint64_t pa, int *tiled, struct tgm_layout *layout,
					       int *compressed)
{
	if (tiled)
		*tiled = 0;
	if (compressed)
		*compressed = 0;
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return nullptr;
	IOLock *lock = pageLock(pa);
	IOLockLock(lock);
	tgm_coh *c = *pageSlot(pa);
	if (!c || !tryRetain(c))
		c = nullptr;
	IOLockUnlock(lock);
	if (!c)
		return nullptr;
	IOLockLock(c->lock);
	const int isTiled = readCohInfo(c, layout, compressed);
	IOLockUnlock(c->lock);
	if (tiled)
		*tiled = isTiled;
	return c;
}

extern "C" void tegra_gm20b_set_external_scanout(int active)
{
	__atomic_store_n(&gExternalScanout, active ? 1 : 0, __ATOMIC_RELEASE);
}

extern "C" int tegra_gm20b_external_scanout(void)
{
	return __atomic_load_n(&gExternalScanout, __ATOMIC_ACQUIRE);
}

// NOLINTNEXTLINE(misc-const-correctness): the host tests' stubs and the C callers share this signature
extern "C" void tgm_coh_lock(struct tgm_coh *c)
{
	IOLockLock(c->lock);
}

// NOLINTNEXTLINE(misc-const-correctness): the host tests' stubs and the C callers share this signature
extern "C" void tgm_coh_unlock(struct tgm_coh *c)
{
	IOLockUnlock(c->lock);
}

extern "C" struct tgm_tiled **tgm_coh_tiled(struct tgm_coh *c)
{
	return &c->tiled;
}

extern "C" int tgm_coh_alone(struct tgm_coh *c, uint32_t refs)
{
	return static_cast<int>(__atomic_load_n(&c->refs, __ATOMIC_ACQUIRE) == refs &&
				__atomic_load_n(&c->cpuLocks, __ATOMIC_ACQUIRE) == 0u);
}

extern "C" int tgm_coh_unshared(const struct tgm_coh *c)
{
	const uint32_t refs = __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE);
	const uint32_t askers = __atomic_load_n(&c->askers, __ATOMIC_ACQUIRE);
	return static_cast<int>(refs - askers == 1u &&
				__atomic_load_n(&c->cpuLocks, __ATOMIC_ACQUIRE) == 0u);
}

extern "C" struct tgm_relayout_pages tgm_coh_pages(const struct tgm_coh *c)
{
	return {c->pas, c->npages};
}

extern "C" struct tgm_coh *tgm_coh_find_tiled(uint32_t id)
{
	if (!tgm_tiled_any())
		return nullptr;
	tgm_coh *found[kBatch];
	tgm_coh *tiled = nullptr;
	const uint32_t n = id && __atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE)
				   ? findById(id, 0, found)
				   : 0;
	// a deferred entry of a surface that is going may still carry an ID a new surface has taken
	for (uint32_t i = 0; i < n; i++) {
		if (tiledNow(found[i]) &&
		    (!tiled || (__atomic_load_n(&tiled->deferred, __ATOMIC_ACQUIRE) &&
				!__atomic_load_n(&found[i]->deferred, __ATOMIC_ACQUIRE))))
			tiled = found[i];
	}
	tgm_coh *others[kBatch];
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (found[i] != tiled)
			others[m++] = found[i];
	}
	drop(others, m);
	return tiled;
}

extern "C" void tgm_coh_tiled_index_add(struct tgm_coh *c)
{
	if (!c || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE) || !c->npages)
		return;
	const uint32_t npages = c->npages;
	TiledPageNode *nodes = IONew(TiledPageNode, npages);
	TiledPageNode *oldNodes = nullptr;
	uint32_t oldCount = 0;
	tiledIndexRemove(c, &oldNodes, &oldCount);
	if (nodes) {
		for (uint32_t i = 0; i < npages; ++i) {
			const uint64_t page = c->pas[i] & ~0xfffULL;
			const uint32_t b = tiledPageBucket(page);
			IOLock *lock = gTiledLocks[b & (kTiledShards - 1)];
			TiledPageNode *n = &nodes[i];
			n->pa = page;
			n->coh = c;
			n->index = i;
			IOLockLock(lock);
			TiledPageNode **head = &gTiledPages[b];
			n->next = *head;
			n->pprev = head;
			if (*head)
				(*head)->pprev = &n->next;
			*head = n;
			IOLockUnlock(lock);
		}
		c->tiledNodeCount = npages;
		__atomic_store_n(&c->tiledNodes, nodes, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&c->tiledUnindexed, true, __ATOMIC_RELEASE);
		__atomic_add_fetch(&gTiledUnindexed, 1u, __ATOMIC_ACQ_REL);
	}
	if (oldNodes)
		IODelete(oldNodes, TiledPageNode, oldCount);
}

extern "C" void tgm_coh_tiled_index_remove(struct tgm_coh *c)
{
	if (!c || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	if (!__atomic_load_n(&c->tiledNodes, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&c->tiledUnindexed, __ATOMIC_ACQUIRE))
		return;
	TiledPageNode *oldNodes = nullptr;
	uint32_t oldCount = 0;
	tiledIndexRemove(c, &oldNodes, &oldCount);
	if (oldNodes)
		IODelete(oldNodes, TiledPageNode, oldCount);
}

extern "C" struct tgm_coh *tgm_coh_find_tiled_pa(uint64_t pa, uint64_t *offset)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE) || !tgm_tiled_any())
		return nullptr;
	const uint64_t page = pa & ~0xfffULL;
	const uint32_t b = tiledPageBucket(page);
	IOLock *lock = gTiledLocks[b & (kTiledShards - 1)];
	IOLockLock(lock);
	tgm_coh *found = nullptr;
	for (TiledPageNode *n = gTiledPages[b]; n; n = n->next) {
		if (n->pa == page && tiledNow(n->coh) && tryRetain(n->coh)) {
			found = n->coh;
			*offset = (uint64_t(n->index) << 12) | (pa & 0xfff);
			break;
		}
	}
	IOLockUnlock(lock);
	if (!found && __atomic_load_n(&gTiledUnindexed, __ATOMIC_ACQUIRE)) {
		for (uint32_t pb = 0; pb < kBuckets && !found; pb++) {
			IOLock *pLock = gPageLocks[pb & (kPageShards - 1)];
			IOLockLock(pLock);
			for (tgm_coh *c = gByPage[pb]; c && !found; c = c->next) {
				if (!__atomic_load_n(&c->tiledUnindexed, __ATOMIC_ACQUIRE) ||
				    !tiledNow(c))
					continue;
				for (uint32_t i = 0; i < c->npages; i++) {
					if (c->pas[i] == page && tryRetain(c)) {
						found = c;
						*offset = (uint64_t(i) << 12) | (pa & 0xfff);
						break;
					}
				}
			}
			IOLockUnlock(pLock);
		}
	}
	return found;
}

extern "C" struct tgm_coh *tgm_coh_find_tiled_scratch_pa(uint64_t pa)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE) || !tgm_tiled_any())
		return nullptr;
	const uint64_t page = pa & ~0xfffULL;
	tgm_coh *matched = nullptr;
	for (uint32_t skip = 0; !matched;) {
		tgm_coh *candidates[kBatch];
		uint32_t n = 0, seen = 0;
		for (uint32_t b = 0; b < kBuckets && n < kBatch; b++) {
			IOLock *pLock = gPageLocks[b & (kPageShards - 1)];
			IOLockLock(pLock);
			for (tgm_coh *c = gByPage[b]; c && n < kBatch; c = c->next) {
				const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
				if (t && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE) &&
				    __atomic_load_n(&t->scratchMarked, __ATOMIC_ACQUIRE) &&
				    seen++ >= skip && tryRetain(c)) {
					candidates[n++] = c;
				}
			}
			IOLockUnlock(pLock);
		}
		for (uint32_t i = 0; i < n; i++) {
			tgm_coh *c = candidates[i];
			if (!matched) {
				IOLockLock(c->lock);
				const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
				if (t && t->tiled && t->scratch && t->scratchMarked) {
					tgm_relayout_pages rows = {};
					tgm_scratch_pages(t->scratch, &rows);
					for (uint32_t p = 0; p < rows.npages; p++) {
						if (rows.pas[p] == page) {
							matched = c;
							break;
						}
					}
				}
				IOLockUnlock(c->lock);
			}
			if (c != matched)
				tgm_coherency_put(c);
		}
		if (n < kBatch)
			break;
		skip += n;
	}
	return matched;
}

extern "C" void tgm_coh_for_each_unlocked_write(void (*fn)(struct tgm_coh *))
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE) || !tgm_tiled_any() || !fn)
		return;
	tgm_coh *batch[kBatch];
	for (;;) {
		uint32_t n = 0;
		for (uint32_t b = 0; b < kBuckets && n < kBatch; b++) {
			IOLock *pLock = gPageLocks[b & (kPageShards - 1)];
			IOLockLock(pLock);
			for (tgm_coh *c = gByPage[b]; c && n < kBatch; c = c->next) {
				const tgm_tiled *t = __atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
				if (t && __atomic_load_n(&t->tiled, __ATOMIC_ACQUIRE) &&
				    __atomic_load_n(&t->unlockedWrote, __ATOMIC_ACQUIRE) &&
				    tryRetain(c)) {
					batch[n++] = c;
				}
			}
			IOLockUnlock(pLock);
		}
		if (!n)
			return;
		for (uint32_t i = 0; i < n; i++)
			fn(batch[i]);
		drop(batch, n);
		if (n < kBatch)
			return;
	}
}

extern "C" void *tgm_coh_surface(const struct tgm_coh *c)
{
	return c ? c->surface : nullptr;
}

extern "C" int tgm_coh_is_deferred(struct tgm_coh *c)
{
	return c && __atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" int tgm_coh_is_parked(struct tgm_coh *c)
{
	return c && __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" int tgm_coh_untile_ready(struct tgm_coh *c, uint32_t caller_refs)
{
	if (!c || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return 0;
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	const uint32_t expected = caller_refs +
				  (__atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) ? 1u : 0u) +
				  (__atomic_load_n(&c->parked, __ATOMIC_ACQUIRE) ? 1u : 0u);
	const int ready =
		static_cast<int>(__atomic_load_n(&c->refs, __ATOMIC_ACQUIRE) == expected &&
				 __atomic_load_n(&c->cpuLocks, __ATOMIC_ACQUIRE) == 0u);
	IOLockUnlock(pLock);
	return ready;
}

extern "C" void tgm_coh_unpark(struct tgm_coh *c)
{
	if (!c || !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	const bool parked = __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE);
	if (parked)
		__atomic_store_n(&c->parked, false, __ATOMIC_RELEASE);
	IOLockUnlock(pLock);
	if (parked)
		drop(&c, 1);
}

extern "C" void tgm_coh_clear_gpu_dirty(struct tgm_coh *c)
{
	if (c)
		__atomic_store_n(&c->gpuDirty, 0, __ATOMIC_RELEASE);
}

extern "C" struct tgm_coh *tgm_coh_find_pa(uint64_t pa)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return nullptr;
	const uint64_t aligned = pa & ~0xfffULL;
	IOLock *pLock = pageLock(aligned);
	IOLockLock(pLock);
	tgm_coh *c = *pageSlot(aligned);
	if (c && !tryRetain(c))
		c = nullptr;
	IOLockUnlock(pLock);
	return c;
}

extern "C" void tgm_coh_hold(struct tgm_coh *c)
{
	__atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
}

extern "C" void tgm_coh_hold_asker(struct tgm_coh *c)
{
	__atomic_add_fetch(&c->refs, 1u, __ATOMIC_RELAXED);
	__atomic_add_fetch(&c->askers, 1u, __ATOMIC_RELEASE);
}

// The count drops before the reference, which may be the entry's last: in between, the asker counts as another user of
// the surface (a decision then says pitch), never the other way round.
extern "C" void tgm_coh_put_asker(struct tgm_coh *c)
{
	__atomic_sub_fetch(&c->askers, 1u, __ATOMIC_ACQ_REL);
	tgm_coherency_put(c);
}

extern "C" uint32_t tgm_coh_surface_id(const struct tgm_coh *c)
{
	return c->surfaceId;
}

extern "C" uint64_t tgm_coh_written(const struct tgm_coh *c)
{
	switch_gpu_backing_info info = {};
	if (c->backing)
		switch_gpu_backing_describe(c->backing, &info);
	return __atomic_load_n(&c->written, __ATOMIC_ACQUIRE) + info.content_generation;
}

extern "C" void tgm_coh_wait_visible(struct tgm_coh *c)
{
	if (!c->backing)
		return;
	switch_gpu_path_taken(SWITCH_GPU_PATH_VISIBLE_WAIT, 1);
	(void)switch_gpu_backing_wait_visible(c->backing);
}

static void collectWriterSlots(uint64_t *slots, struct tgm_relayout_writer *out, uint32_t max,
			       uint32_t &n)
{
	for (uint32_t i = 0; i < kInlineWriters; i++) {
		const uint64_t seen = __atomic_load_n(&slots[i], __ATOMIC_ACQUIRE);
		if (!seen || tgm_writer_done(uint32_t(seen >> 32), uint32_t(seen)))
			continue;
		if (n == max) {
			tgm_writer_wait(uint32_t(seen >> 32), uint32_t(seen));
			continue;
		}
		out[n++] = {uint32_t(seen >> 32), uint32_t(seen)};
	}
}

extern "C" uint32_t tgm_coh_writers(struct tgm_coh *c, struct tgm_relayout_writer *out,
				    uint32_t max)
{
	if (__atomic_exchange_n(&c->writersLost, 0, __ATOMIC_ACQ_REL)) {
		tgm_writers_wait_all();
		return 0;
	}
	uint32_t n = 0;
	collectWriterSlots(c->writers, out, max, n);
	for (WriterChunk *ch = __atomic_load_n(&c->overflowWriters, __ATOMIC_ACQUIRE); ch;
	     ch = ch->next)
		collectWriterSlots(ch->slots, out, max, n);
	return n;
}

extern "C" void tgm_coherency_take_stats(uint64_t out[6])
{
	bzero(out, 6 * sizeof(uint64_t));
#if TGM_STATS
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	out[0] = __atomic_exchange_n(&gStats.invalN, 0u, __ATOMIC_RELAXED);
	out[1] = __atomic_exchange_n(&gStats.invalBytes, 0u, __ATOMIC_RELAXED);
	out[2] = __atomic_exchange_n(&gStats.cleanN, 0u, __ATOMIC_RELAXED);
	out[3] = __atomic_exchange_n(&gStats.cleanBytes, 0u, __ATOMIC_RELAXED);
	out[4] = __atomic_exchange_n(&gStats.waitedN, 0u, __ATOMIC_RELAXED);
	out[5] = __atomic_exchange_n(&gStats.cannotLockN, 0u, __ATOMIC_RELAXED);
#endif
}

extern "C" void tegra_gm20b_iosurface_trap(uint32_t index, uint32_t surface_id, uint32_t options)
{
	if (!surface_id || !__atomic_load_n(&gWithId, __ATOMIC_RELAXED))
		return;
	if (index == kTrapLock) {
		surfaceTrapped(surface_id, false, (options & kLockReadOnly) != 0u);
	} else if (index == kTrapUnlock) {
		surfaceTrapped(surface_id, true, (options & kLockReadOnly) != 0u);
	}
}

extern "C" void tgm_coherency_import(struct tgm_coh *c, struct tgm_record *record, int fresh)
{
	if (!c)
		return;
	IOLockLock(c->lock);
	const bool held = c->surface != nullptr;
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	if (held && !c->record)
		c->record = record;
	if (!c->noted) {
		c->noted = true;
		c->fresh = fresh && __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE) == 1u &&
			   !__atomic_load_n(&c->tiled, __ATOMIC_ACQUIRE);
	}
	IOLockUnlock(pLock);
	IOLockUnlock(c->lock);
}

extern "C" int tgm_coh_fresh(const struct tgm_coh *c)
{
	return static_cast<int>(c->fresh && c->surface && tgm_coh_written(c) == 0 &&
				tgm_surface_unwritten(c->surface));
}

extern "C" int tgm_coh_deferred_for(struct tgm_coh *c, uint32_t id)
{
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	const tgm_record *record =
		__atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) ? c->record : nullptr;
	IOLockUnlock(pLock);
	if (!record)
		return 0;
	return tgm_record_is_surface(record, id) ? 1 : -1;
}

extern "C" void tgm_coh_undefer(struct tgm_coh *c)
{
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	const bool deferred = __atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE);
	if (deferred) {
		IOLockLock(gRecordLock);
		__atomic_store_n(&c->deferred, false, __ATOMIC_RELEASE);
		__atomic_sub_fetch(&gDeferred, 1u, __ATOMIC_ACQ_REL);
		tgm_record_take(c->record);
		IOLockUnlock(gRecordLock);
	}
	IOLockUnlock(pLock);
	if (deferred)
		drop(&c, 1);
}

namespace
{
// The caller's reference on a deferred entry: its texels back to rows unless another holder reads them block-linear
void rowsFor(tgm_coh *c)
{
	if (!tgm_tiled_untile_deferred(c))
		tgm_coh_undefer(c);
	tgm_coherency_put(c);
}
}  // namespace

extern "C" int tgm_coh_any_deferred(void)
{
	return static_cast<int>(__atomic_load_n(&gDeferred, __ATOMIC_RELAXED) != 0);
}

extern "C" void tgm_coherency_rows_at(uint64_t pa)
{
	if (!__atomic_load_n(&gDeferred, __ATOMIC_RELAXED) ||
	    !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	IOLock *pLock = pageLock(pa);
	IOLockLock(pLock);
	tgm_coh *c = *pageSlot(pa);
	if (c && __atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) && tryRetain(c))
		;
	else
		c = nullptr;
	IOLockUnlock(pLock);
	if (c)
		rowsFor(c);
}

extern "C" void tgm_coherency_engine_rows(struct tgm_record *record)
{
	if (!__atomic_load_n(&gDeferred, __ATOMIC_RELAXED) ||
	    !__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	IOLockLock(gRecordLock);
	tgm_coh *c = tgm_record_take(record);
	tgm_record_park(record, c);
	if (c && !tryRetain(c))
		c = nullptr;
	IOLockUnlock(gRecordLock);
	if (c)
		rowsFor(c);
}

extern "C" void tgm_coherency_record_gone(struct tgm_record *record)
{
	if (!__atomic_load_n(&gRegistryReady, __ATOMIC_ACQUIRE))
		return;
	IOLockLock(gRecordLock);
	tgm_coh *c = tgm_record_take(record);
	if (c) {
		tgm_record_park(record, c);
		if (!tryRetain(c))
			c = nullptr;
	}
	IOLockUnlock(gRecordLock);
	if (!c)
		return;
	IOLock *pLock = pageLock(c->pa);
	IOLockLock(pLock);
	bool dead = false;
	bool needDrop = false;
	IOLockLock(gRecordLock);
	if (__atomic_load_n(&c->deferred, __ATOMIC_ACQUIRE) && c->record == record) {
		tgm_record_take(record);
		__atomic_store_n(&c->deferred, false, __ATOMIC_RELEASE);
		__atomic_sub_fetch(&gDeferred, 1u, __ATOMIC_ACQ_REL);
		c->record = nullptr;
		IOLockUnlock(gRecordLock);
		__atomic_sub_fetch(&c->refs, 1u, __ATOMIC_ACQ_REL);
		dead = releaseLocked(c);
	} else {
		IOLockUnlock(gRecordLock);
		needDrop = true;
	}
	IOLockUnlock(pLock);
	if (dead) {
		tgm_tiled_count(TGM_RELAYOUT_NEVER_UNTILED);
		entryFree(c);
	} else if (needDrop) {
		drop(&c, 1);
	}
}
