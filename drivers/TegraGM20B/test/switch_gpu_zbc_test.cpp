// SPDX-License-Identifier: MIT
// SwitchGpuZbcPolicy.h and gf100.c's ZBC slot selection: soft compositor reserve reclaims unowned slots before
// dipping into the last GF100_ZBC_COMP_RESERVE empty slots, while never refusing a live allocation with -ENOSPC
// while hardware slots remain empty (fixing gpu.gm20b.compressed_targets' 9-colour allocation on a 15-slot table).
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>

#include "bazel/testing/source_text.h"
#include "drivers/TegraGM20B/SwitchGpuZbcPolicy.h"

namespace
{
constexpr int kSlots = 15;
constexpr int kBootColours = 6;
constexpr int kBootDepths = 2;
constexpr int kCompReserve = 3;

struct Slot {
	uint32_t key = 0;
	bool reserved = false;
	int owner = 0;
	uint64_t lru = 0;
};

struct ZbcTableModel {
	std::array<Slot, kSlots> slots{};
	uint64_t clock = 0;
	int evictions = 0;

	int add(uint32_t key, bool critical, int owner)
	{
		for (int i = 0; i < kSlots; ++i) {
			if (slots[i].key == key) {
				slots[i].lru = ++clock;
				if (critical)
					slots[i].reserved = true;
				else if (!slots[i].reserved)
					slots[i].owner = owner;
				return i + 1;
			}
		}
		int freeIdx = -1;
		int freeCnt = 0;
		int reclaim = -1;
		for (int i = 0; i < kSlots; ++i) {
			if (slots[i].key) {
				if (!slots[i].reserved && slots[i].owner == 0 &&
				    (reclaim < 0 || slots[i].lru < slots[reclaim].lru))
					reclaim = i;
			} else {
				if (freeIdx < 0)
					freeIdx = i;
				++freeCnt;
			}
		}
		int evicting = 0;
		const int idx = switch_gpu_zbc_pick_slot(freeIdx, freeCnt, reclaim,
							 critical ? 1 : 0, kCompReserve, &evicting);
		if (idx < 0)
			return -28;
		if (evicting)
			++evictions;
		slots[idx] = {key, critical, critical ? 0 : owner, ++clock};
		return idx + 1;
	}

	void releaseOwner(int owner)
	{
		for (Slot &s : slots) {
			if (!s.reserved && s.owner == owner)
				s.owner = 0;
		}
	}

	int freeCount() const
	{
		int n = 0;
		for (const Slot &s : slots)
			n += s.key == 0 ? 1 : 0;
		return n;
	}
};

TEST(SwitchGpuZbcPolicy, NonCriticalAppAllocatesAllNineRemainingColourSlotsWhenNoneReclaimable)
{
	ZbcTableModel table;
	for (int i = 1; i <= kBootColours; ++i)
		ASSERT_GT(table.add(uint32_t(i), true, 0), 0);
	ASSERT_EQ(table.freeCount(), 9);

	// Models gpu.gm20b.compressed_targets: 4 required cases + 5 optional arms = 9 entries on one live owner.
	for (int i = 0; i < 9; ++i) {
		const int slot = table.add(uint32_t(100 + i), false, 42);
		EXPECT_GT(slot, 0) << "refused colour entry " << i;
	}
	EXPECT_EQ(table.freeCount(), 0);
	EXPECT_EQ(table.evictions, 0);

	// A 10th live entry with no unowned slots is still refused so live targets are never corrupted.
	EXPECT_LT(table.add(200, false, 42), 0);

	// Closing the app releases all 9 slots for immediate compositor or app reclaim.
	table.releaseOwner(42);
	EXPECT_GT(table.add(300, true, 0), 0);
	EXPECT_EQ(table.evictions, 1);
}

TEST(SwitchGpuZbcPolicy, NonCriticalAppReclaimsUnownedSlotsBeforeUsingCompositorReserve)
{
	ZbcTableModel table;
	for (int i = 1; i <= kBootColours; ++i)
		ASSERT_GT(table.add(uint32_t(i), true, 0), 0);

	// App 1 takes 6 slots (leaving exactly kCompReserve = 3 empty slots), then exits.
	for (int i = 0; i < 6; ++i)
		ASSERT_GT(table.add(uint32_t(100 + i), false, 10), 0);
	ASSERT_EQ(table.freeCount(), kCompReserve);
	table.releaseOwner(10);

	// App 2 asks for a new colour: reclaims App 1's LRU slot rather than consuming the compositor's 3 empty slots.
	const int slot = table.add(200, false, 20);
	EXPECT_EQ(slot, kBootColours + 1);
	EXPECT_EQ(table.evictions, 1);
	EXPECT_EQ(table.freeCount(), kCompReserve);

	// Compositor allocates from the preserved empty reserve with zero eviction stall.
	const int evictionsBefore = table.evictions;
	EXPECT_GT(table.add(300, true, 0), 0);
	EXPECT_EQ(table.evictions, evictionsBefore);
	EXPECT_EQ(table.freeCount(), kCompReserve - 1);
}

TEST(SwitchGpuZbcPolicy, DepthTableUsesAllThirteenRemainingSlotsWithoutRefusal)
{
	ZbcTableModel depth;
	for (int i = 1; i <= kBootDepths; ++i)
		ASSERT_GT(depth.add(uint32_t(i), true, 0), 0);
	for (int i = 0; i < kSlots - kBootDepths; ++i)
		EXPECT_GT(depth.add(uint32_t(50 + i), false, 7), 0) << i;
	EXPECT_EQ(depth.freeCount(), 0);
}

TEST(SwitchGpuZbcPolicy, Gf100ColorAndDepthUseSharedSlotPolicyAndFreeFallback)
{
	const std::string gf100 = switch_ios::test::SourceText("../nouveau/nvkm/engine/gr/gf100.c");
	for (const char *sig : {"gf100_gr_zbc_color_get_ex(struct gf100_gr *gr,",
				"gf100_gr_zbc_depth_get_ex(struct gf100_gr *gr,"}) {
		const auto body = switch_ios::test::Block(gf100, sig);
		EXPECT_TRUE(body.has("switch_gpu_zbc_pick_slot(")) << sig;
		EXPECT_TRUE(body.has("zbc = free_idx;")) << sig;
	}
	const auto init = switch_ios::test::Block(gf100, "gf100_gr_zbc_init(struct gf100_gr *gr)");
	EXPECT_EQ(init.count("gf100_gr_zbc_color_get("), 6u)
		<< "six boot colour slots (including RGBA16F opaque black, no redundant f32_0)";
	EXPECT_TRUE(init.has("FERMI_A_ZBC_COLOR_V0_FMT_RF16_GF16_BF16_AF16"))
		<< "RGBA16F opaque black is a boot ZBC entry";
	EXPECT_TRUE(init.has("0x3c000000")) << "fp16 1.0 alpha in l2[1]";
	const auto color =
		switch_ios::test::Block(gf100, "gf100_gr_zbc_color_get_ex(struct gf100_gr *gr,");
	EXPECT_TRUE(color.has("gr->zbc_color[i].format == 1"))
		<< "all-zero clears reuse FMT_ZERO across formats";
}
}  // namespace
