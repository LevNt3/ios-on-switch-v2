// SPDX-License-Identifier: MIT
// The GPU clock's anchors (TegraGM20BClockABI.h): one reading of PTIMER against the CPU's clock per power-up, mirrored
// into every connection's fence page.
#include "gpu_internal.h"
#include "TegraGM20BClockABI.h"

static DEFINE_MUTEX(anchors_lock);
static struct TegraGM20BAbiClockAnchors anchors;
static u32 anchor_seq;
static u64 anchor_units;
static u64 anchor_ns;

static struct TegraGM20BAbiClockAnchor anchor_read(struct nvkm_device *device)
{
	struct TegraGM20BAbiClockAnchor best = {0, 0};
	u64 narrowest = U64_MAX;
	int i = 0;

	for (i = 0; i < 3; i++) {
		u64 before = nvxnu_nanotime();
		u64 units = nvkm_timer_read(device->timer);
		u64 after = nvxnu_nanotime();

		if (after - before < narrowest) {
			narrowest = after - before;
			best.units = units;
			best.ns = before + (after - before) / 2;
		}
	}
	return best;
}

static struct TegraGM20BAbiClockAnchors *page_anchors(u32 page)
{
	return (struct TegraGM20BAbiClockAnchors *)((u8 *)tgm_fence_pages.va +
						    (size_t)page * TGM_FENCE_SLOT +
						    TegraGM20BClockAnchorOffset);
}

/* Right after a power-up's timer init (and its reseed), before any channel runs: every GPU time of the power-up is at or
 * above this anchor */
void tgm_clock_anchor_publish(struct nvkm_device *device)
{
	struct TegraGM20BAbiClockAnchor a = anchor_read(device);
	u32 n = 0;
	u32 page = 0;

	mutex_lock(&anchors_lock);
	n = anchors.published;
	*tgm_clock_anchor_slot(&anchors, n) = a;
	anchors.published = n + 1;
	{
		const u32 seq = __atomic_load_n(&anchor_seq, __ATOMIC_RELAXED);

		__atomic_store_n(&anchor_seq, seq + 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		__atomic_store_n(&anchor_units, a.units, __ATOMIC_RELAXED);
		__atomic_store_n(&anchor_ns, a.ns, __ATOMIC_RELAXED);
		__atomic_store_n(&anchor_seq, seq + 2u, __ATOMIC_RELEASE);
	}
	for (page = 0; tgm_fence_pages.va && page < TGM_FENCE_USER_PAGES; page++)
		tgm_clock_anchor_mirror(page_anchors(page), &anchors, n);
	mutex_unlock(&anchors_lock);
}

u64 tgm_clock_ptimer_now(void)
{
	u64 units = 0;
	u64 ns = 0;
	u64 now = 0;

	for (;;) {
		const u32 seq = __atomic_load_n(&anchor_seq, __ATOMIC_ACQUIRE);

		if (seq & 1u)
			continue;
		units = __atomic_load_n(&anchor_units, __ATOMIC_RELAXED);
		ns = __atomic_load_n(&anchor_ns, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&anchor_seq, __ATOMIC_RELAXED) == seq)
			break;
	}
	now = nvxnu_nanotime();
	if (!ns || now <= ns)
		return units;
	/* Tegra210 PTIMER runs at 19.2 MHz / 31.25 MHz = 384 / 625 units per ns. */
	{
		const u64 dt = now - ns;

		return units + (dt / 625ULL) * 384ULL + ((dt % 625ULL) * 384ULL) / 625ULL;
	}
}

/* A fence page just handed out and zeroed (tgm_fence_page_get): every anchor kept */
void tgm_clock_anchors_fill(u32 page)
{
	struct TegraGM20BAbiClockAnchors *to = page_anchors(page);
	u32 n = 0;

	mutex_lock(&anchors_lock);
	for (n = anchors.published > TegraGM20BClockAnchorSlots
			 ? anchors.published - TegraGM20BClockAnchorSlots
			 : 0;
	     n < anchors.published; n++)
		tgm_clock_anchor_mirror(to, &anchors, n);
	mutex_unlock(&anchors_lock);
}
