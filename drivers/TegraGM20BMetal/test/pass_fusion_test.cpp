// SPDX-License-Identifier: MIT
#include "../pass_fusion.h"
#include "../attachment_lifetime.h"
#include <gtest/gtest.h>
#include <set>
#include <vector>

namespace {
struct Image {
    uint64_t va = 4096;
    uint32_t pitch = 256, height = 64, depth = 1, layers = 1, format = 80;
    uint64_t layerBytes = 0;

    struct Span {
        uint64_t bytes = 0;
    } span;

    struct Chain {
        Span layout;
    } *chain = nullptr;

    bool blockLinear = false, shadowTarget = false, memoryless = false;
    bool sampled = false, standIn = false, planarStandIn = false, conversion = false;

    bool converted() const
    {
        return conversion;
    }
};

gm20b::FusionPass pass()
{
    gm20b::FusionPass p;
    p.bodySafe = true;
    p.width = 720;
    p.height = 1280;
    p.attachments[0] = {0x100, 0, true, true, true, false};
    return p;
}

TEST(PassFusion, StoredAttachmentCanContinueAcrossClearOrDiscardInitialLoads)
{
    auto a = pass(), b = pass();
    a.attachments[0].loads = false;
    EXPECT_TRUE(gm20b::canFusePasses(a, b));
    b.attachments[0].stores = false;
    EXPECT_TRUE(gm20b::canFusePasses(a, b));
    EXPECT_FALSE(gm20b::canFusePasses(b, pass()));
}

TEST(PassFusion, ResolvesClearsAndDiscardedResultsKeepTheirBoundaries)
{
    const auto a = pass();
    auto b = a;
    b.attachments[0].loads = false;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    b = a;
    b.attachments[0].resolves = true;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    EXPECT_FALSE(gm20b::canFusePasses(b, a));
    b = a;
    b.attachments[0].stores = false;
    EXPECT_FALSE(gm20b::canFusePasses(b, a));
}

TEST(PassFusion, ConsecutiveClearOnlyPassesCoalesceWhileDrawPassesKeepClearBoundaries)
{
    auto a = pass(), b = pass();
    a.clearOnly = true;
    b.clearOnly = true;
    a.attachments[0].loads = false;
    a.attachments[0].clears = true;
    b.attachments[0].loads = false;
    b.attachments[0].clears = true;
    EXPECT_TRUE(gm20b::canFusePasses(a, b));

    // A clear-only pass with a subsequent load-only pass keeps the first pass's clear when stored.
    b.attachments[0].clears = false;
    b.attachments[0].loads = true;
    EXPECT_TRUE(gm20b::canFusePasses(a, b));
    a.attachments[0].stores = false;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));

    // A pass with draws must not fuse into a subsequent clearing pass.
    a = pass();
    b = pass();
    a.clearOnly = false;
    b.clearOnly = true;
    b.attachments[0].loads = false;
    b.attachments[0].clears = true;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
}

TEST(PassFusion, EveryColorDepthAndStencilAttachmentMustMatch)
{
    auto a = pass();
    for (size_t i = 0; i < a.attachments.size(); ++i) {
        a.attachments[i] = {0x100 + i, 0, true, true, true, false};
        auto b = a;
        EXPECT_TRUE(gm20b::canFusePasses(a, b));
        b.attachments[i].identity++;
        EXPECT_FALSE(gm20b::canFusePasses(a, b));
        b = a;
        b.attachments[i].level++;
        EXPECT_FALSE(gm20b::canFusePasses(a, b));
        b = a;
        b.attachments[i].slice++;
        EXPECT_FALSE(gm20b::canFusePasses(a, b));
        b = a;
        b.attachments[i].native = false;
        EXPECT_FALSE(gm20b::canFusePasses(a, b));
    }
}

TEST(PassFusion, PassesOfOtherLayersKeepTheirBoundaries)
{
    auto a = pass(), b = a;
    a.layers = b.layers = 6;
    EXPECT_TRUE(gm20b::canFusePasses(a, b));
    b.layers = 1;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    EXPECT_FALSE(gm20b::canFusePasses(b, a));
}

TEST(PassFusion, ResourceSideEffectsAndRenderAreaChangesKeepTheirBoundaries)
{
    auto a = pass(), b = a;
    b.bodySafe = false;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    EXPECT_FALSE(gm20b::canFusePasses(b, a));
    b = a;
    b.width++;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    b = a;
    b.height++;
    EXPECT_FALSE(gm20b::canFusePasses(a, b));
    a.attachments = {};
    EXPECT_FALSE(gm20b::canFusePasses(a, a));
}

TEST(PassFusion, AliasRangesUseOverflowSafeHalfOpenBounds)
{
    EXPECT_TRUE(gm20b::fusionRangesOverlap(0x1000, 0x1000, 0x1800, 0x100));
    EXPECT_TRUE(gm20b::fusionRangesOverlap(0x1800, 0x100, 0x1000, 0x1000));
    EXPECT_FALSE(gm20b::fusionRangesOverlap(0x1000, 0x1000, 0x2000, 0x1000));
    EXPECT_FALSE(gm20b::fusionRangesOverlap(0, 0x1000, 0, 0x1000));
    EXPECT_TRUE(gm20b::fusionRangesOverlap(UINT64_MAX - 32, 16, UINT64_MAX - 20, 8));
}

TEST(AttachmentLifetime, PitchAndShadowTargetsCanKeepTheSameImageAcrossPasses)
{
    Image image;
    EXPECT_TRUE(gm20b::fusionTargetEligible(image, 0));
    image.shadowTarget = true;
    EXPECT_TRUE(gm20b::fusionTargetEligible(image, 0));
    image.blockLinear = true;
    EXPECT_TRUE(gm20b::fusionTargetEligible(image, 0));
    EXPECT_FALSE(gm20b::fusionTargetEligible(image, 1));
    image.va = 0;
    EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0));
    image.va = 4096;
    for (bool Image::*flag :
         {&Image::memoryless, &Image::sampled, &Image::standIn, &Image::planarStandIn, &Image::conversion}) {
        image.*flag = true;
        EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0));
        image.*flag = false;
    }
}

// A target of a format the GM20B renders none of is rendered through a stand-in each pass fills and puts back
// (format_standin.h): a pass fused into the one before would neither
TEST(AttachmentLifetime, AFormatStandInsTargetIsNotFused)
{
    Image image;
    for (uint32_t format : {11u, 41u, 42u, 93u}) {
        image.format = format;
        EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0)) << format;
    }
    image.format = 71;
    EXPECT_TRUE(gm20b::fusionTargetEligible(image, 0));
}

TEST(AttachmentLifetime, EverySimultaneousScratchMaskHasDisjointStorage)
{
    for (unsigned mask = 0; mask < 256; ++mask) {
        const auto tags = gm20b::transientColorTags(uint8_t(mask));
        std::set<uint32_t> used;
        for (unsigned slot = 0; slot < 8; ++slot) {
            if (mask & (1u << slot)) {
                ASSERT_TRUE(used.insert(tags[slot]).second) << mask;
                ASSERT_GE(tags[slot], gm20b::kTransientColorTag);
                ASSERT_LT(tags[slot], gm20b::kTransientColorTag + 8);
            } else {
                ASSERT_EQ(tags[slot], 0u);
            }
        }
    }
}

// A pass the driver makes (a resolve, a YCbCr or planar target's store passes, a turn copy) takes none of Metal's pass's
// transient colour tags: backings of one tag share memory, and its pool-image targets' copy-in would land in a memoryless
// backing of that pass a later one of them reads
TEST(AttachmentLifetime, ADriverPassesScratchTagsAreNoMetalPassesTags)
{
    for (unsigned reader = 1; reader < 256; ++reader) {
        std::set<uint32_t> read;
        for (const auto tag : gm20b::transientColorTags(uint8_t(reader), gm20b::kDriverPassColorTag))
            if (tag) {
                ASSERT_GE(tag, gm20b::kDriverPassColorTag);
                ASSERT_LT(tag, gm20b::kDriverPassColorTag + 8);
                read.insert(tag);
            }
        for (unsigned pass = 1; pass < 256; ++pass)
            for (const auto tag : gm20b::transientColorTags(uint8_t(pass)))
                ASSERT_EQ(read.count(tag), 0u) << reader << " " << pass;
    }
}

TEST(AttachmentLifetime, DisjointPassesUsePeakLiveStorageAcrossAllSlotPermutations)
{
    for (unsigned first = 0; first < 256; ++first)
        for (unsigned next = 0; next < 256; ++next) {
            std::set<uint32_t> held;
            for (const auto mask : {first, next})
                for (const auto tag : gm20b::transientColorTags(uint8_t(mask)))
                    if (tag)
                        held.insert(tag);
            EXPECT_EQ(held.size(), unsigned(std::max(__builtin_popcount(first), __builtin_popcount(next))));
        }
}

TEST(AttachmentLifetime, CeShadowsNeverReuseCompressedMemorylessBindings)
{
    const int oldMemory = 0, latestMemory = 1;
    EXPECT_TRUE(gm20b::backingCompressionMatches(false, nullptr, nullptr, false));
    EXPECT_FALSE(gm20b::backingCompressionMatches(true, &latestMemory, nullptr, false));
    EXPECT_FALSE(gm20b::backingCompressionMatches(false, nullptr, &latestMemory, true));
    EXPECT_FALSE(gm20b::backingCompressionMatches(true, &oldMemory, &latestMemory, true));
    EXPECT_TRUE(gm20b::backingCompressionMatches(true, &latestMemory, &latestMemory, true));
}

TEST(AttachmentLifetime, BufferTexturesExposeTheirRowsToAliasChecks)
{
    Image texture;
    EXPECT_EQ(gm20b::fusionImageBytes(texture), 16384u);
    EXPECT_TRUE(gm20b::fusionRangesOverlap(texture.va, gm20b::fusionImageBytes(texture), texture.va + 8192, 256));
    EXPECT_FALSE(gm20b::fusionRangesOverlap(texture.va, gm20b::fusionImageBytes(texture), texture.va + 16384, 256));
    texture.layerBytes = 32768;
    texture.layers = 3;
    EXPECT_EQ(gm20b::fusionImageBytes(texture), 98304u);
    Image::Chain chain;
    chain.layout.bytes = 131072;
    texture.chain = &chain;
    EXPECT_EQ(gm20b::fusionImageBytes(texture), 131072u);
    texture.span.bytes = 262144;
    EXPECT_EQ(gm20b::fusionImageBytes(texture), 262144u);
    texture.layerBytes = UINT64_MAX;
    EXPECT_EQ(gm20b::fusionImageBytes(texture), UINT64_MAX);
}

TEST(AttachmentLifetime, OnlyACompleteInitialClearEliminatesTheShadowInputCopy)
{
    struct Clear {
        uint32_t target, x0, y0, x1, y1;
    };

    std::vector<Clear> clears;
    EXPECT_FALSE(gm20b::attachmentStartsCleared(0, 64, 64, clears));
    clears.push_back({1, 0, 0, 64, 64});
    EXPECT_FALSE(gm20b::attachmentStartsCleared(0, 64, 64, clears));
    clears.push_back({0, 0, 0, 64, 32});
    EXPECT_FALSE(gm20b::attachmentStartsCleared(0, 64, 64, clears));
    clears.push_back({0, 0, 32, 64, 64});
    EXPECT_FALSE(gm20b::attachmentStartsCleared(0, 64, 64, clears));
    clears.push_back({0, 0, 0, 64, 64});
    EXPECT_TRUE(gm20b::attachmentStartsCleared(0, 64, 64, clears));
    EXPECT_TRUE(gm20b::attachmentStartsCleared(0, 31, 29, clears));
    EXPECT_FALSE(gm20b::attachmentStartsCleared(0, 65, 64, clears));
}

TEST(AttachmentLifetime, UntouchedMemorylessElisionAndFusionEligibilityGuardInvariants)
{
    Image image;
    image.va = 0;
    image.memoryless = true;
    EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0));
    EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0, false));
    EXPECT_TRUE(gm20b::fusionTargetEligible(image, 0, true));
    image.memoryless = false;
    EXPECT_FALSE(gm20b::fusionTargetEligible(image, 0, true));

    EXPECT_TRUE(gm20b::canElideMemorylessColor(true, true, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(false, true, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(true, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(true, true, true, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(true, true, false, true, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(true, true, false, false, true, false));
    EXPECT_FALSE(gm20b::canElideMemorylessColor(true, true, false, false, false, true));

    EXPECT_TRUE(gm20b::canElideMemorylessZeta(true, true, false, false, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(false, true, false, false, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, false, false, false, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, true, false, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, true, false, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, false, true, false, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, false, false, true, false, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, false, false, false, true, false, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, false, false, false, false, true, false));
    EXPECT_FALSE(gm20b::canElideMemorylessZeta(true, true, false, false, false, false, false, false, true));
}
}  // namespace
