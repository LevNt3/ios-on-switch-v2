// drivers/TegraSMMU/TegraSMMUSpace.h on the host: first-fit placement in 64 KiB granules, reuse of freed runs, the
// refusals (no room, a window that is not one, a release of what was never handed out), and a full 1 GiB window.
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "../TegraSMMUSpace.h"

namespace {
constexpr uint64_t kBase = 0x40000000, kGranule = TegraSMMUSpace::kGranule;

struct Space {
    std::vector<uint32_t> bitmap;
    TegraSMMUSpace space;

    explicit Space(uint64_t bytes) : bitmap(TegraSMMUSpace::bitmapWords(bytes), 0xffffffffu)
    {
        EXPECT_TRUE(space.init(kBase, bytes, bitmap.data(), (uint32_t)bitmap.size()));
    }
};
}  // namespace

TEST(SmmuSpace, PlacesFirstFitInWholeGranules)
{
    Space s(16 * kGranule);
    EXPECT_EQ(s.space.bytesFree(), 16 * kGranule);
    EXPECT_EQ(s.space.alloc(1), kBase);
    EXPECT_EQ(s.space.alloc(kGranule + 1), kBase + kGranule);
    EXPECT_EQ(s.space.alloc(kGranule), kBase + 3 * kGranule);
    EXPECT_EQ(s.space.bytesFree(), 12 * kGranule);
}

TEST(SmmuSpace, ReusesTheLowestRunThatFits)
{
    Space s(8 * kGranule);
    const uint64_t a = s.space.alloc(2 * kGranule);
    const uint64_t b = s.space.alloc(kGranule);
    const uint64_t c = s.space.alloc(3 * kGranule);
    ASSERT_TRUE(a && b && c);
    ASSERT_TRUE(s.space.release(a, 2 * kGranule));
    EXPECT_EQ(s.space.alloc(3 * kGranule), 0u) << "two free at the start and two at the end are not three";
    EXPECT_EQ(s.space.alloc(kGranule), a);
    EXPECT_EQ(s.space.alloc(2 * kGranule), c + 3 * kGranule);
    EXPECT_EQ(s.space.alloc(kGranule), a + kGranule);
    EXPECT_EQ(s.space.bytesFree(), 0u);
    EXPECT_EQ(s.space.alloc(1), 0u);
}

TEST(SmmuSpace, RefusesWhatItNeverHandedOut)
{
    Space s(8 * kGranule);
    const uint64_t a = s.space.alloc(2 * kGranule);
    EXPECT_FALSE(s.space.release(a + kGranule, 2 * kGranule)) << "runs past what was taken";
    EXPECT_FALSE(s.space.release(a + 1, kGranule));
    EXPECT_FALSE(s.space.release(kBase - kGranule, kGranule));
    EXPECT_FALSE(s.space.release(a, 9 * kGranule));
    EXPECT_FALSE(s.space.release(a, 0));
    EXPECT_TRUE(s.space.release(a, 2 * kGranule));
    EXPECT_FALSE(s.space.release(a, 2 * kGranule)) << "twice";
    EXPECT_EQ(s.space.bytesFree(), 8 * kGranule);
}

TEST(SmmuSpace, RefusesWindowsThatAreNotOne)
{
    std::vector<uint32_t> bitmap(64);
    TegraSMMUSpace space;
    EXPECT_FALSE(space.init(kBase + 1, kGranule, bitmap.data(), 64));
    EXPECT_FALSE(space.init(kBase, kGranule + 1, bitmap.data(), 64));
    EXPECT_FALSE(space.init(kBase, 0, bitmap.data(), 64));
    EXPECT_FALSE(space.init(kBase, uint64_t{64} * 32 * kGranule + kGranule, bitmap.data(), 64)) << "bitmap too small";
    EXPECT_FALSE(space.init(0xfff00000, 32 * kGranule, bitmap.data(), 64)) << "past 4 GiB";
    EXPECT_FALSE(space.init(kBase, kGranule, nullptr, 64));
    EXPECT_EQ(space.alloc(kGranule), 0u);
}

TEST(SmmuSpace, FillsAGibibyteWindowOfFourKSurfaces)
{
    Space s(1ULL << 30);
    const uint64_t surface = 3840ULL * 2176 * 3 / 2;  // a 4K HEVC picture, 12,533,760 bytes
    const uint64_t rounded = TegraSMMUSpace::round(surface);
    std::vector<uint64_t> taken;
    for (uint64_t iova = 0; (iova = s.space.alloc(surface));) {
        if (!taken.empty())
            EXPECT_EQ(iova, taken.back() + rounded);
        taken.push_back(iova);
    }
    EXPECT_EQ(taken.size(), (size_t)((1ULL << 30) / rounded));
    EXPECT_LT(s.space.bytesFree(), rounded);
    for (uint64_t const iova : taken)
        ASSERT_TRUE(s.space.release(iova, surface));
    EXPECT_EQ(s.space.bytesFree(), 1ULL << 30);
}

TEST(SmmuSpace, RespectsReserveBytesWithoutStarvingUnreservedAllocations)
{
    Space s(8 * kGranule);
    const uint64_t reserve = 3 * kGranule;

    const uint64_t a = s.space.alloc(3 * kGranule, reserve);
    ASSERT_EQ(a, kBase);
    EXPECT_EQ(s.space.bytesFree(), 5 * kGranule);

    EXPECT_EQ(s.space.alloc(3 * kGranule, reserve), 0u) << "would leave only 2 granules < 3 reserve";
    const uint64_t b = s.space.alloc(2 * kGranule, reserve);
    ASSERT_EQ(b, kBase + 3 * kGranule);
    EXPECT_EQ(s.space.bytesFree(), reserve);
    EXPECT_EQ(s.space.alloc(kGranule, reserve), 0u) << "at exact reserve floor";

    const uint64_t reservedUse = s.space.alloc(3 * kGranule);
    ASSERT_EQ(reservedUse, kBase + 5 * kGranule);
    EXPECT_EQ(s.space.bytesFree(), 0u);

    ASSERT_TRUE(s.space.release(reservedUse, 3 * kGranule));
    ASSERT_TRUE(s.space.release(b, 2 * kGranule));
    ASSERT_TRUE(s.space.release(a, 3 * kGranule));
    EXPECT_EQ(s.space.bytesFree(), 8 * kGranule);
}

TEST(SmmuSpace, AlignsSectionEligibleRequestsToFourMiBWithoutWastingLowerFreeGranules)
{
    constexpr uint64_t kSection = TegraSMMUSpace::kSection;
    Space s(24ULL << 20);
    const uint64_t small0 = s.space.alloc(kGranule);
    ASSERT_EQ(small0, kBase);

    const uint64_t sec0 = s.space.alloc(kSection, 0, kSection);
    ASSERT_EQ(sec0, kBase + kSection);
    EXPECT_EQ(sec0 % kSection, 0u);

    // Lower unaligned free granules below sec0 stay reusable for normal 64 KiB allocations.
    const uint64_t small1 = s.space.alloc(kGranule);
    EXPECT_EQ(small1, kBase + kGranule);

    const uint64_t sec12M = s.space.alloc(3 * kSection, 0, kSection);
    ASSERT_EQ(sec12M, kBase + 2 * kSection);
    EXPECT_EQ(sec12M % kSection, 0u);

    EXPECT_EQ(s.space.alloc(kSection, 0, 0), 0u);
    EXPECT_EQ(s.space.alloc(kSection, 0, kGranule / 2), 0u);
    EXPECT_EQ(s.space.alloc(kSection, 0, 3 * kGranule), 0u);

    ASSERT_TRUE(s.space.release(sec12M, 3 * kSection));
    ASSERT_TRUE(s.space.release(sec0, kSection));
    ASSERT_TRUE(s.space.release(small1, kGranule));
    ASSERT_TRUE(s.space.release(small0, kGranule));
    EXPECT_EQ(s.space.bytesFree(), 24ULL << 20);
}

TEST(SmmuSpace, AlignsFourMiBRequestsInsideUnalignedWindowBaseAndFallsBackWhenFragmented)
{
    constexpr uint64_t kSection = TegraSMMUSpace::kSection;
    std::vector<uint32_t> bitmap(TegraSMMUSpace::bitmapWords(12ULL << 20), 0xffffffffu);
    TegraSMMUSpace space;
    ASSERT_TRUE(space.init(kBase + kGranule, 12ULL << 20, bitmap.data(), static_cast<uint32_t>(bitmap.size())));
    const uint64_t aligned = space.alloc(kSection, 0, kSection);
    EXPECT_EQ(aligned, kBase + kSection);
    ASSERT_TRUE(space.release(aligned, kSection));

    // Fragment an 8 MiB window so 4 MiB is contiguous across the boundary, but neither 4 MiB-aligned slot is free.
    Space frag(2 * kSection);
    const uint64_t pinLow = frag.space.alloc(kGranule);
    ASSERT_EQ(pinLow, kBase);
    const uint64_t middle = frag.space.alloc(2 * kSection - 2 * kGranule);
    ASSERT_EQ(middle, kBase + kGranule);
    const uint64_t pinHigh = frag.space.alloc(kGranule);
    ASSERT_EQ(pinHigh, kBase + 2 * kSection - kGranule);
    ASSERT_TRUE(frag.space.release(middle, 2 * kSection - 2 * kGranule));

    EXPECT_EQ(frag.space.alloc(kSection, 0, kSection), 0u);
    const uint64_t fallback = frag.space.alloc(kSection);
    EXPECT_EQ(fallback, kBase + kGranule);
}
