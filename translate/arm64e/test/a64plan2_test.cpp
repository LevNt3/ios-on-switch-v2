#include <gtest/gtest.h>

#include <cstdint>

extern "C" {
#include "../a64x/a64x.h"
#include "a64plan2_harness.h"
}

namespace {

constexpr uint32_t kCasMalloc = 0xC8A97EAAu;     // cas x9, x10, [x21]
constexpr uint32_t kCasal = 0xC8E1FC02u;         // casal x1, x2, [x0]
constexpr uint32_t kSwpW = 0xB8218002u;          // swp w1, w2, [x0]
constexpr uint32_t kSwpalX = 0xF8E18002u;        // swpal x1, x2, [x0]
constexpr uint32_t kLdaddal = 0xF8E20003u;       // ldaddal x2, x3, [x0]
constexpr uint32_t kLdaddalAlias = 0xF8E80008u;  // ldaddal x8, x8, [x0] (3 scratch regs)
constexpr uint32_t kCaspal = 0x4860FC82u;        // caspal x0, x1, x2, x3, [x4] (3 scratch regs)

constexpr uint64_t kBase = 0x180000000ull;
constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;

uint64_t abs_dist(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

class A64Plan2Test : public ::testing::Test {
protected:
    void SetUp() override
    {
        plan2_test_reset();
    }

    void TearDown() override
    {
        plan2_test_reset();
    }
};

TEST_F(A64Plan2Test, HotImageMatchesSwiftUICoreRenderBoxAndCoreFrameworks)
{
    const char *const expected_hot[] = {
        "/System/Library/Frameworks/SwiftUICore.framework/SwiftUICore",
        "/System/Library/PrivateFrameworks/SwiftUICore.framework/SwiftUICore",
        "/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox",
        "/System/Library/Frameworks/SwiftUI.framework/SwiftUI",
        "/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
        "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore",
        "/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics",
        "/System/Library/PrivateFrameworks/SpringBoardHome.framework/SpringBoardHome",
        "/System/Library/PrivateFrameworks/ChronoUIServices.framework/ChronoUIServices",
        "/System/Library/PrivateFrameworks/ControlCenterUI.framework/ControlCenterUI",
        "/System/Library/PrivateFrameworks/BoardServices.framework/BoardServices",
        "/System/Library/PrivateFrameworks/BackBoardHIDEventFoundation.framework/BackBoardHIDEventFoundation",
        "/System/Library/PrivateFrameworks/BackBoardHIDTouchEventProcessor.framework/BackBoardHIDTouchEventProcessor",
        "/System/Library/Frameworks/CoreImage.framework/CoreImage",
        "/System/Library/PrivateFrameworks/FontServices.framework/libFontParser.dylib",
        "/usr/lib/libobjc.A.dylib",
        "/usr/lib/system/libsystem_malloc.dylib",
        "/usr/lib/system/libdispatch.dylib",
        "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
        "/usr/lib/swift/libswiftCore.dylib",
        "/usr/lib/swift/libswiftSynchronization.dylib",
    };
    for (const char *path : expected_hot) {
        EXPECT_TRUE(plan2_test_is_hot_image(path)) << path;
    }

    const char *const expected_cold[] = {
        nullptr,
        "",
        "/System/Library/PrivateFrameworks/WebCore.framework/WebCore",
        "/System/Library/Frameworks/WebKit.framework/WebKit",
        "/System/Library/Frameworks/JavaScriptCore.framework/JavaScriptCore",
        "/System/Library/PrivateFrameworks/Recon3D.framework/Recon3D",
        "/System/Library/AccessibilityBundles/SwiftUI.axbundle/SwiftUI",
        "/System/Library/AccessibilityBundles/ControlCenterUI.axbundle/ControlCenterUI",
    };
    for (const char *path : expected_cold) {
        EXPECT_FALSE(plan2_test_is_hot_image(path)) << (path ? path : "<null>");
    }
}

TEST_F(A64Plan2Test, HotSiteAllocatesLocalCopyInsteadOfJumping63MiBAndNearbySiteReusesIt)
{
    ASSERT_EQ(a64x_classify(kCasal), A64X_LSE_CAS);
    const uint64_t libobjc_site = kBase + 4 * kMiB;
    const uint64_t qc_site_a = libobjc_site + 63 * kMiB;
    const uint64_t qc_site_b = qc_site_a + 16 * kKiB;

    plan2_test_add_island(libobjc_site + 4 * kKiB, 32);
    plan2_test_add_island(qc_site_a + 8 * kKiB, 32);
    plan2_test_finalize_layout();

    int p0 = 0, p1 = 0, p2 = 0;
    bool sp0 = false, sp1 = false, sp2 = false;
    uint64_t va0 = plan2_test_shared_stub(kCasal, 1, libobjc_site, true, &p0, &sp0);
    ASSERT_NE(va0, 0u);
    EXPECT_EQ(va0, libobjc_site + 4 * kKiB);
    EXPECT_EQ(p0, 1);
    EXPECT_FALSE(sp0);

    uint64_t va1 = plan2_test_shared_stub(kCasal, 1, qc_site_a, true, &p1, &sp1);
    ASSERT_NE(va1, 0u);
    EXPECT_EQ(va1, qc_site_a + 8 * kKiB);
    EXPECT_LE(abs_dist(va1, qc_site_a), 256 * kKiB);
    EXPECT_EQ(p1, 1);
    EXPECT_FALSE(sp1);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    uint64_t va2 = plan2_test_shared_stub(kCasal, 1, qc_site_b, true, &p2, &sp2);
    EXPECT_EQ(va2, va1);
    EXPECT_EQ(p2, 1);
    EXPECT_FALSE(sp2);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(libobjc_site, kCasal, va0, true, &dup));
    EXPECT_FALSE(dup);
    EXPECT_TRUE(plan2_test_verify_site(qc_site_a, kCasal, va1, true, &dup));
    EXPECT_FALSE(dup);
    EXPECT_TRUE(plan2_test_verify_site(qc_site_b, kCasal, va2, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, FallbackSelectsClosestExistingStubRegardlessOfBucketOrder)
{
    const uint64_t near_existing_site = kBase + 50 * kMiB;
    const uint64_t far_existing_site = kBase + 130 * kMiB;
    const uint64_t query_site = kBase + 60 * kMiB;

    plan2_test_add_island(near_existing_site, 32);
    plan2_test_add_island(far_existing_site, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va_near = plan2_test_shared_stub(kCasMalloc, 1, near_existing_site, true, &pieces, &spills);
    ASSERT_EQ(va_near, near_existing_site);

    // Inserted second so it occupies the head of sh_tab[key].
    uint64_t va_far = plan2_test_shared_stub(kCasMalloc, 1, far_existing_site, true, &pieces, &spills);
    ASSERT_EQ(va_far, far_existing_site);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    uint64_t va_q = plan2_test_shared_stub(kCasMalloc, 1, query_site, true, &pieces, &spills);
    EXPECT_EQ(va_q, va_near);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(query_site, kCasMalloc, va_q, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, GracefulFallbackWhenLocalIslandCapacityIsFull)
{
    const uint64_t far_base = kBase;
    const uint64_t local_site = kBase + 20 * kMiB;

    plan2_test_add_island(far_base, 64);
    plan2_test_add_island(local_site + 4 * kKiB, 12);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t far_casal = plan2_test_shared_stub(kCasal, 1, far_base, true, &pieces, &spills);
    uint64_t far_ldadd = plan2_test_shared_stub(kLdaddal, 1, far_base + 4, true, &pieces, &spills);
    ASSERT_NE(far_casal, 0u);
    ASSERT_NE(far_ldadd, 0u);

    uint64_t loc_casal = plan2_test_shared_stub(kCasal, 1, local_site, true, &pieces, &spills);
    EXPECT_EQ(loc_casal, local_site + 4 * kKiB);
    EXPECT_EQ(plan2_test_island_used(1), 10u);

    uint64_t fallback_ldadd = plan2_test_shared_stub(kLdaddal, 1, local_site + 8, true, &pieces, &spills);
    EXPECT_EQ(fallback_ldadd, far_ldadd);
    EXPECT_EQ(plan2_test_shared_copies(), 3u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(local_site, kCasal, loc_casal, true, &dup));
    EXPECT_FALSE(dup);
    EXPECT_TRUE(plan2_test_verify_site(local_site + 8, kLdaddal, fallback_ldadd, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, ColdSiteDoesNotFragmentMultiHoleBinsWhenExistingStubInRange)
{
    const uint64_t far_site = kBase;
    const uint64_t cold_site = kBase + 20 * kMiB;

    plan2_test_add_island(far_site, 32);
    plan2_test_add_hole(cold_site + 0x100, 5);
    plan2_test_add_hole(cold_site + 0x200, 5);
    plan2_test_add_hole(cold_site + 0x300, 5);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va0 = plan2_test_shared_stub(kCasal, 1, far_site, true, &pieces, &spills);
    ASSERT_EQ(va0, far_site);

    uint64_t va_cold = plan2_test_shared_stub(kCasal, 1, cold_site, false, &pieces, &spills);
    EXPECT_EQ(va_cold, va0);
    EXPECT_EQ(plan2_test_piece_sites(), 0u);
    EXPECT_EQ(plan2_test_shared_copies(), 1u);

    uint64_t va_hot = plan2_test_shared_stub(kCasal, 1, cold_site, true, &pieces, &spills);
    EXPECT_EQ(va_hot, cold_site + 0x100);
    EXPECT_EQ(pieces, 3);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(cold_site, kCasal, va_hot, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, LocalHolesBeatDistantIslandOnFirstPlacement)
{
    const uint64_t site = kBase + 10 * kMiB;
    plan2_test_add_island(site + 80 * kMiB, 64);
    plan2_test_add_hole(site + 0x100, 5);
    plan2_test_add_hole(site + 0x200, 5);
    plan2_test_add_hole(site + 0x300, 5);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kCasal, 1, site, true, &pieces, &spills);
    EXPECT_EQ(va, site + 0x100);
    EXPECT_EQ(pieces, 3);
    EXPECT_EQ(plan2_test_island_stubs(), 0u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kCasal, va, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, SmallStubPrefersSamePageHoleOverIslandToPreserveIslandCapacity)
{
    ASSERT_EQ(a64x_classify(kSwpalX), A64X_LSE_SWP);
    ASSERT_EQ(a64x_classify(kSwpW), A64X_LSE_SWP);

    const uint64_t site = kBase + 10 * kMiB;
    plan2_test_add_hole(site + 0x400, 5);
    plan2_test_add_island(site + 64 * kKiB, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kSwpalX, 1, site, true, &pieces, &spills);
    EXPECT_EQ(va, site + 0x400);
    EXPECT_EQ(pieces, 1);
    EXPECT_EQ(plan2_test_single_hole_stubs(), 1u);
    EXPECT_EQ(plan2_test_island_stubs(), 0u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kSwpalX, va, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, OnlyDuplicatesWhenLocalPlacementIsMeaningfullyCloser)
{
    const uint64_t existing_site = kBase + 10 * kMiB;
    const uint64_t site_marginal = existing_site + 100 * kKiB;
    const uint64_t site_close = existing_site + 100 * kKiB;

    plan2_test_add_island(existing_site, 32);
    plan2_test_add_island(site_marginal + 80 * kKiB, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va0 = plan2_test_shared_stub(kLdaddal, 1, existing_site, true, &pieces, &spills);
    ASSERT_EQ(va0, existing_site);

    uint64_t va1 = plan2_test_shared_stub(kLdaddal, 1, site_marginal, true, &pieces, &spills);
    EXPECT_EQ(va1, va0);
    EXPECT_EQ(plan2_test_shared_copies(), 1u);

    plan2_test_reset();
    plan2_test_add_island(existing_site, 32);
    plan2_test_add_island(site_close + 16 * kKiB, 32);
    plan2_test_finalize_layout();

    va0 = plan2_test_shared_stub(kLdaddal, 1, existing_site, true, &pieces, &spills);
    ASSERT_EQ(va0, existing_site);
    va1 = plan2_test_shared_stub(kLdaddal, 1, site_close, true, &pieces, &spills);
    EXPECT_EQ(va1, site_close + 16 * kKiB);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);
}

TEST_F(A64Plan2Test, HotSpillFreeLseUsesExtraDeadRegisterLocallyAndVerifiesOrdering)
{
    ASSERT_EQ(a64x_classify(kLdaddalAlias), A64X_LSE_LDOP);
    ASSERT_EQ(a64x_classify(kCaspal), A64X_LSE_CASP);

    const uint64_t site1 = kBase + 10 * kMiB;
    const uint64_t site2 = site1 + 0x1000;
    const uint32_t dead3 = (1u << 16) | (1u << 17) | (1u << 9);

    plan2_test_add_island(site1 + 0x2000, 48);
    plan2_test_finalize_layout();

    int p1 = 0, p2 = 0;
    uint64_t va1 = plan2_test_try_hot_spillfree_lse(site1, kLdaddalAlias, dead3, true, &p1);
    ASSERT_NE(va1, 0u);
    EXPECT_EQ(p1, 1);
    EXPECT_LE(abs_dist(va1, site1), 256 * kKiB);
    EXPECT_FALSE(plan2_test_target_spills(va1));

    uint64_t va2 = plan2_test_try_hot_spillfree_lse(site2, kCaspal, dead3, true, &p2);
    ASSERT_NE(va2, 0u);
    EXPECT_EQ(p2, 1);
    EXPECT_LE(abs_dist(va2, site2), 256 * kKiB);
    EXPECT_FALSE(plan2_test_target_spills(va2));

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site1, kLdaddalAlias, va1, false, &dup));
    EXPECT_FALSE(dup);
    EXPECT_TRUE(plan2_test_verify_site(site2, kCaspal, va2, false, &dup));
    EXPECT_FALSE(dup);

    EXPECT_EQ(plan2_test_try_hot_spillfree_lse(site1 + 0x100, kLdaddalAlias, dead3, false, &p1), 0u);
    EXPECT_EQ(plan2_test_try_hot_spillfree_lse(site1 + 0x200, kLdaddal, dead3, true, &p1), 0u);
}

TEST_F(A64Plan2Test, SpillingSharedStubPreserves128ByteRedZone)
{
    const uint64_t site = kBase + 10 * kMiB;
    plan2_test_add_island(site + 0x400, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kCasal, 0, site, true, &pieces, &spills);
    ASSERT_NE(va, 0u);
    EXPECT_TRUE(spills);
    EXPECT_TRUE(plan2_test_target_spills(va));

    bool found = false;
    uint32_t first = plan2_test_word_at(va, &found);
    ASSERT_TRUE(found);
    ASSERT_EQ(first & 0xFFE003E0u, 0xA9A003E0u);
    int32_t imm7 = static_cast<int32_t>(((first >> 15) & 0x7Fu) << 25) >> 25;
    EXPECT_LE(imm7 * 8, -144);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kCasal, va, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, PlaceIslandPrefersCloserActualBaseOverLargeLeftIsland)
{
    const uint64_t site = kBase + 10 * kMiB + 0x5000;
    plan2_test_add_island(site - 0x5000, 4096);
    plan2_test_add_island(site + 0x1800, 64);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kCasal, 1, site, true, &pieces, &spills);
    EXPECT_EQ(va, site + 0x1800);
}

TEST_F(A64Plan2Test, ColdReuseThresholdAndLocalIslandDuplicateBehavior)
{
    const uint64_t far_site = kBase;
    const uint64_t near_cold_site = kBase + 2 * kMiB;
    const uint64_t mid_cold_site = kBase + 20 * kMiB;

    plan2_test_add_island(far_site, 32);
    plan2_test_add_island(near_cold_site + 16 * kKiB, 32);
    plan2_test_add_island(mid_cold_site + 64 * kKiB, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va0 = plan2_test_shared_stub(kCasal, 1, far_site, true, &pieces, &spills);
    ASSERT_EQ(va0, far_site);

    uint64_t va_near_cold = plan2_test_shared_stub(kCasal, 1, near_cold_site, false, &pieces, &spills);
    EXPECT_EQ(va_near_cold, va0);
    EXPECT_EQ(plan2_test_island_used(1), 0u);
    EXPECT_EQ(plan2_test_shared_copies(), 1u);

    uint64_t va_mid_cold = plan2_test_shared_stub(kCasal, 1, mid_cold_site, false, &pieces, &spills);
    EXPECT_EQ(va_mid_cold, mid_cold_site + 64 * kKiB);
    EXPECT_EQ(pieces, 1);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(mid_cold_site, kCasal, va_mid_cold, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, LocalMultiHolePlacementCrosses1MiBBinBoundary)
{
    const uint64_t site = kBase + 10 * kMiB - 0x1000;
    plan2_test_add_hole(site - 0x800, 5);
    plan2_test_add_hole(site + 0x1400, 5);
    plan2_test_add_hole(site + 0x1800, 5);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kCasal, 1, site, true, &pieces, &spills);
    EXPECT_EQ(va, site - 0x800);
    EXPECT_EQ(pieces, 3);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kCasal, va, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, OutOfRangeStubBeyond120MiBIsNotReused)
{
    const uint64_t site_a = kBase;
    const uint64_t site_b = kBase + 125 * kMiB;

    plan2_test_add_island(site_a, 32);
    plan2_test_add_island(site_b + 4 * kKiB, 32);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va_a = plan2_test_shared_stub(kCasal, 1, site_a, false, &pieces, &spills);
    ASSERT_EQ(va_a, site_a);

    uint64_t va_b = plan2_test_shared_stub(kCasal, 1, site_b, false, &pieces, &spills);
    EXPECT_EQ(va_b, site_b + 4 * kKiB);
    EXPECT_EQ(plan2_test_shared_copies(), 2u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site_b, kCasal, va_b, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, CloserLocalIslandBeatsDistantSingleHoleForSmallStub)
{
    const uint64_t site = kBase + 10 * kMiB;
    plan2_test_add_island(site + 1 * kKiB, 32);
    plan2_test_add_hole(site + 128 * kKiB, 5);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    uint64_t va = plan2_test_shared_stub(kSwpalX, 1, site, true, &pieces, &spills);
    EXPECT_EQ(va, site + 1 * kKiB);
    EXPECT_EQ(pieces, 1);
    EXPECT_EQ(plan2_test_island_stubs(), 1u);
    EXPECT_EQ(plan2_test_single_hole_stubs(), 0u);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kSwpalX, va, true, &dup));
    EXPECT_FALSE(dup);
}

TEST_F(A64Plan2Test, SingleScratchSharedVariantAndHoistedFourSixWordHoles)
{
    const uint64_t site = kBase + 10 * kMiB;
    plan2_test_add_hole(site + 0x100, 4);
    plan2_test_add_hole(site + 0x200, 6);
    plan2_test_finalize_layout();

    int pieces = 0;
    bool spills = false;
    // variant 4 = x16-only dead: SWP needs only 1 scratch reg -> 4-word spill-free shared BL stub fits in the 4w hole.
    uint64_t va_swp = plan2_test_shared_stub(kSwpW, 4, site, true, &pieces, &spills);
    ASSERT_EQ(va_swp, site + 0x100);
    EXPECT_EQ(pieces, 1);
    EXPECT_FALSE(spills);

    // 6-word hole fits a 6-word LDADDAL shared stub in 1 piece instead of splitting across two holes.
    uint64_t va_add = plan2_test_shared_stub(kLdaddal, 1, site + 0x20, true, &pieces, &spills);
    ASSERT_EQ(va_add, site + 0x200);
    EXPECT_EQ(pieces, 1);
    EXPECT_FALSE(spills);

    bool dup = false;
    EXPECT_TRUE(plan2_test_verify_site(site, kSwpW, va_swp, true, &dup));
    EXPECT_FALSE(dup);
    EXPECT_TRUE(plan2_test_verify_site(site + 0x20, kLdaddal, va_add, true, &dup));
    EXPECT_FALSE(dup);
}

}  // namespace
