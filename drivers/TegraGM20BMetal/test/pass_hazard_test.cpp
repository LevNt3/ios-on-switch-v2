// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include "drivers/TegraGM20BMetal/pass_hazard.h"

namespace {

using gm20b::HazardImage;
using gm20b::HazardLayout;
using gm20b::PassChain;
using gm20b::PassUses;

HazardImage image(uint64_t va, uint32_t format, uint32_t width, uint32_t height,
                  HazardLayout layout = HazardLayout::BlockLinear)
{
    HazardImage i;
    i.va = va;
    i.bytes = uint64_t(width) * height * (format == gm20b::kHazardRgba16f ? 8 : 4);
    i.format = format;
    i.width = width;
    i.height = height;
    i.layout = layout;
    i.plain = true;
    return i;
}

PassUses pass(uint32_t width, uint32_t height)
{
    PassUses p;
    p.known = true;
    p.areaWidth = width;
    p.areaHeight = height;
    return p;
}

PassChain after(const HazardImage &written)
{
    PassUses a = pass(written.width, written.height);
    a.write(written);
    PassChain chain;
    gm20b::advanceChain(chain, a, true);
    return chain;
}

TEST(PassHazard, PlainColorTargetReadAndWriteAreHeldAcrossFormatsLayoutsAndSizes)
{
    constexpr uint32_t kFormats[] = {10, 70, 71, 80, 81, 90, 115};
    for (uint32_t fmt : kFormats) {
        for (HazardLayout layout : {HazardLayout::BlockLinear, HazardLayout::Pitch, HazardLayout::Compressed}) {
            for (const auto [w, h] :
                 std::initializer_list<std::pair<uint32_t, uint32_t>>{{64, 64}, {180, 180}, {320, 180}, {1280, 720}}) {
                const HazardImage t = image(0x10000, fmt, w, h, layout);
                PassUses readSame = pass(w, h);
                readSame.write(image(0x800000, fmt, w, h, layout));
                readSame.sample(t, false);
                EXPECT_TRUE(gm20b::pixelBarrierHolds(after(t), readSame));

                PassUses readHalf = pass(w / 2, h / 2);
                readHalf.write(image(0x800000, fmt, w / 2, h / 2, layout));
                readHalf.sample(t, false);
                EXPECT_TRUE(gm20b::pixelBarrierHolds(after(t), readHalf));

                PassUses over = pass(w, h);
                over.write(t);
                EXPECT_TRUE(gm20b::pixelBarrierHolds(after(t), over));
            }
        }
    }
}

TEST(PassHazard, CrossStageAndNonPlainDependenciesKeepTheDrain)
{
    const HazardImage t = image(0x10000, gm20b::kHazardBgra8, 1280, 720);
    const auto reads = [&](PassUses b) {
        b.sample(t, false);
        return gm20b::pixelBarrierHolds(after(t), b);
    };
    PassUses b = pass(1280, 720);
    b.known = false;
    EXPECT_FALSE(reads(b));
    b = pass(1280, 720);
    b.vertexSamples = true;
    EXPECT_FALSE(reads(b));
    b = pass(1280, 720);
    b.depthStencil = true;
    EXPECT_FALSE(reads(b));
    b = pass(1280, 720);
    b.sample(t, true);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(after(t), b));
    HazardImage nonPlain = t;
    nonPlain.plain = false;
    b = pass(1280, 720);
    b.sample(nonPlain, false);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(after(nonPlain), b));
    PassChain unknown = after(t);
    unknown.valid = false;
    EXPECT_FALSE(gm20b::pixelBarrierHolds(unknown, pass(64, 64)));
}

TEST(PassHazard, PlainFragmentSampledTargetUsesPixelBarrierOnWarWhileVertexAndExplicitDrain)
{
    const HazardImage t = image(0x10000, gm20b::kHazardBgra8, 64, 64), u = image(0x20000, gm20b::kHazardBgra8, 64, 64);
    PassUses a = pass(64, 64);
    a.write(u);
    a.sample(t, false);
    PassChain chain;
    gm20b::advanceChain(chain, a, true);
    PassUses b = pass(64, 64);
    b.write(t);
    EXPECT_EQ(gm20b::drainCause(chain, b), gm20b::DrainCause::None);
    EXPECT_TRUE(gm20b::pixelBarrierHolds(chain, b));
    EXPECT_FALSE(gm20b::passesIndependent(chain, b));

    PassUses vsRead = pass(64, 64);
    vsRead.vertexSamples = true;
    vsRead.write(u);
    vsRead.sample(t, false);
    PassChain vsChain;
    gm20b::advanceChain(vsChain, vsRead, true);
    EXPECT_EQ(gm20b::drainCause(vsChain, b), gm20b::DrainCause::WriteSampled);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(vsChain, b));

    PassUses explicitRead = pass(64, 64);
    explicitRead.write(u);
    explicitRead.sample(t, true);
    PassChain explicitChain;
    gm20b::advanceChain(explicitChain, explicitRead, true);
    EXPECT_EQ(gm20b::drainCause(explicitChain, b), gm20b::DrainCause::WriteSampled);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(explicitChain, b));

    HazardImage nonPlain = t;
    nonPlain.plain = false;
    PassUses npRead = pass(64, 64);
    npRead.write(u);
    npRead.sample(nonPlain, false);
    PassChain npChain;
    gm20b::advanceChain(npChain, npRead, true);
    PassUses npWrite = pass(64, 64);
    npWrite.write(nonPlain);
    EXPECT_EQ(gm20b::drainCause(npChain, npWrite), gm20b::DrainCause::WriteSampled);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(npChain, npWrite));
}

TEST(PassHazard, TheChainHoldsEveryPassSinceTheDrain)
{
    const HazardImage big = image(0x10000, gm20b::kHazardBgra8, 1280, 720),
                      small = image(0x900000, gm20b::kHazardBgra8, 32, 32);
    PassChain chain = after(big);
    PassUses unrelated = pass(32, 32);
    unrelated.write(small);
    ASSERT_TRUE(gm20b::pixelBarrierHolds(chain, unrelated));
    gm20b::advanceChain(chain, unrelated, false);
    PassUses vsReader = pass(640, 360);
    vsReader.vertexSamples = true;
    vsReader.write(image(0xa00000, gm20b::kHazardBgra8, 640, 360));
    vsReader.sample(big, false);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(chain, vsReader));
    gm20b::advanceChain(chain, vsReader, true);
    EXPECT_EQ(chain.writtenCount, 1u);
}

// A memoryless attachment's backing holds nothing a later pass may read (its contents are undefined at each pass's start):
// passes whose scratch shares that memory depend on nothing through it, whatever its size
TEST(PassHazard, ScratchOverTheSameBackingIsNoDependency)
{
    const HazardImage backing = image(0x4000000, gm20b::kHazardRgba16f, 768, 1344);
    PassUses a = pass(722, 1282);
    a.write(image(0x10000, gm20b::kHazardBgra8, 722, 1282));
    a.scratchWrite(backing);
    PassChain chain;
    gm20b::advanceChain(chain, a, true);
    PassUses b = pass(1792, 1472);
    b.write(image(0x2000000, gm20b::kHazardBgra8, 1792, 1472));
    HazardImage larger = backing;
    larger.bytes *= 3;
    b.scratchWrite(larger);
    EXPECT_EQ(gm20b::drainCause(chain, b), gm20b::DrainCause::None);
}

// Scratch over memory a real image of the chain names, or a real image over an earlier pass's scratch, keeps the drain
TEST(PassHazard, ScratchOverARealImageKeepsTheDrain)
{
    const HazardImage target = image(0x10000, gm20b::kHazardBgra8, 320, 180);
    PassUses a = pass(320, 180);
    a.write(target);
    PassChain chain;
    gm20b::advanceChain(chain, a, true);
    PassUses b = pass(320, 180);
    b.scratchWrite(target);
    EXPECT_EQ(gm20b::drainCause(chain, b), gm20b::DrainCause::Scratch);
    PassUses c = pass(320, 180);
    c.scratchWrite(image(0x900000, gm20b::kHazardRgba16f, 320, 180));
    gm20b::advanceChain(chain, c, true);
    PassUses d = pass(320, 180);
    d.sample(image(0x900000, gm20b::kHazardRgba16f, 320, 180), false);
    EXPECT_EQ(gm20b::drainCause(chain, d), gm20b::DrainCause::Scratch);
    PassUses e = pass(320, 180);
    e.write(image(0x900000, gm20b::kHazardRgba16f, 320, 180));
    EXPECT_EQ(gm20b::drainCause(chain, e), gm20b::DrainCause::Scratch);
}

// The same textures sampled by every pass are listed once: forty passes of four textures of a set of five stay one chain
TEST(PassHazard, TheChainListsEachImageOnce)
{
    PassChain chain;
    for (uint32_t p = 0; p < 40; p++) {
        PassUses next = pass(722, 1282);
        next.write(image(0x10000000 + uint64_t(p) * 0x1000000, gm20b::kHazardBgra8, 722, 1282));
        for (uint32_t t = 0; t < 4; t++)
            next.sample(image(0x100000 + uint64_t((p + t) % 5) * 0x10000, gm20b::kHazardBgra8, 64, 64), false);
        ASSERT_TRUE(p == 0 || gm20b::pixelBarrierHolds(chain, next)) << p;
        gm20b::advanceChain(chain, next, p == 0);
    }
    EXPECT_TRUE(chain.valid);
    EXPECT_EQ(chain.sampledCount, 5u);
    EXPECT_EQ(chain.writtenCount, 40u);
}

TEST(PassHazard, EachDrainSaysWhy)
{
    const HazardImage big = image(0x10000, gm20b::kHazardBgra8, 1280, 720);
    HazardImage nonPlain = big;
    nonPlain.plain = false;
    PassUses unknown = pass(64, 64);
    unknown.known = false;
    EXPECT_EQ(gm20b::drainCause(after(big), unknown), gm20b::DrainCause::Unknown);
    PassChain invalid = after(big);
    invalid.valid = false;
    EXPECT_EQ(gm20b::drainCause(invalid, pass(64, 64)), gm20b::DrainCause::Chain);
    PassUses reader = pass(640, 360);
    reader.vertexSamples = true;
    reader.sample(big, false);
    EXPECT_EQ(gm20b::drainCause(after(big), reader), gm20b::DrainCause::Read);
    PassUses over = pass(1280, 720);
    over.write(nonPlain);
    EXPECT_EQ(gm20b::drainCause(after(nonPlain), over), gm20b::DrainCause::Write);
    PassUses depth = pass(64, 64);
    depth.depthStencil = true;
    EXPECT_EQ(gm20b::drainCause(after(big), depth), gm20b::DrainCause::Depth);
}

TEST(PassHazard, IndependentPassesNeedNoBarrierWhileSharedScratchKeepsPixelBarrier)
{
    const HazardImage a = image(0x10000, gm20b::kHazardBgra8, 1280, 720),
                      b = image(0x900000, gm20b::kHazardBgra8, 640, 360),
                      sharedTex = image(0x1200000, gm20b::kHazardBgra8, 64, 64),
                      backing = image(0x2000000, gm20b::kHazardRgba16f, 320, 180);
    PassUses first = pass(1280, 720);
    first.write(a);
    first.sample(sharedTex, false);
    PassChain chain;
    gm20b::advanceChain(chain, first, true);

    PassUses disjoint = pass(640, 360);
    disjoint.write(b);
    disjoint.sample(sharedTex, false);
    EXPECT_TRUE(gm20b::passesIndependent(chain, disjoint));

    PassUses readsA = pass(640, 360);
    readsA.write(b);
    readsA.sample(a, false);
    EXPECT_FALSE(gm20b::passesIndependent(chain, readsA));

    PassUses writesSharedTex = pass(64, 64);
    writesSharedTex.write(sharedTex);
    EXPECT_FALSE(gm20b::passesIndependent(chain, writesSharedTex));

    PassUses withScratch = pass(320, 180);
    withScratch.write(a);
    withScratch.scratchWrite(backing);
    PassChain scratchChain;
    gm20b::advanceChain(scratchChain, withScratch, true);
    PassUses nextScratch = pass(320, 180);
    nextScratch.write(b);
    nextScratch.scratchWrite(backing);
    EXPECT_FALSE(gm20b::passesIndependent(scratchChain, nextScratch));
    EXPECT_TRUE(gm20b::pixelBarrierHolds(scratchChain, nextScratch));
}

TEST(PassHazard, VolatilePitchTextureIsExcludedFromPlainAndPixelBarrier)
{
    struct MockTexture {
        struct Import {
            uint64_t base = 0, bytes = 0;
        };

        struct Chain {
            struct {
                uint64_t bytes = 0;
            } layout;
        };

        struct {
            uint64_t bytes = 0;
        } span;

        struct {
            bool gpuVolatile = false;
        } storage;

        uint64_t va = 0, layerBytes = 0;
        uint32_t format = 0, width = 0, height = 0, pitch = 0, depth = 1, layers = 1;
        uint8_t samples = 1;
        bool comptags = false, blockLinear = false, memoryless = false, zeta = false, planar = false;
        const Import *import = nullptr;
        const Chain *chain = nullptr;
    };

    MockTexture cached;
    cached.va = 0x10000;
    cached.format = gm20b::kHazardBgra8;
    cached.width = 320;
    cached.height = 180;
    cached.pitch = 320 * 4;
    cached.storage.gpuVolatile = false;

    MockTexture vol = cached;
    vol.storage.gpuVolatile = true;

    const HazardImage cachedImg = gm20b::hazardImage(cached);
    const HazardImage volImg = gm20b::hazardImage(vol);
    EXPECT_TRUE(cachedImg.plain);
    EXPECT_EQ(cachedImg.layout, HazardLayout::Pitch);
    EXPECT_FALSE(volImg.plain);
    EXPECT_EQ(volImg.layout, HazardLayout::Pitch);

    PassUses cachedLevel = pass(160, 90);
    cachedLevel.write(image(0x200000, gm20b::kHazardBgra8, 160, 90));
    cachedLevel.sample(cachedImg, false);
    EXPECT_TRUE(gm20b::pixelBarrierHolds(after(cachedImg), cachedLevel));

    PassUses volLevel = pass(160, 90);
    volLevel.write(image(0x200000, gm20b::kHazardBgra8, 160, 90));
    volLevel.sample(volImg, false);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(after(volImg), volLevel));
    EXPECT_EQ(gm20b::drainCause(after(volImg), volLevel), gm20b::DrainCause::Read);
}

TEST(PassHazard, DisjointDepthImagesStayIndependentWhileOverlappingDepthDrains)
{
    const HazardImage colorA = image(0x10000, gm20b::kHazardBgra8, 320, 180),
                      colorB = image(0x900000, gm20b::kHazardBgra8, 320, 180),
                      depthA = image(0x2000000, gm20b::kHazardBgra8, 320, 180),
                      depthB = image(0x3000000, gm20b::kHazardBgra8, 320, 180);
    PassUses first = pass(320, 180);
    first.write(colorA);
    first.depthStencil = true;
    first.depth = depthA;
    PassChain chain;
    gm20b::advanceChain(chain, first, true);

    PassUses disjoint = pass(320, 180);
    disjoint.write(colorB);
    disjoint.depthStencil = true;
    disjoint.depth = depthB;
    EXPECT_EQ(gm20b::drainCause(chain, disjoint), gm20b::DrainCause::None);
    EXPECT_TRUE(gm20b::passesIndependent(chain, disjoint));

    PassUses sameDepth = pass(320, 180);
    sameDepth.write(colorB);
    sameDepth.depthStencil = true;
    sameDepth.depth = depthA;
    EXPECT_EQ(gm20b::drainCause(chain, sameDepth), gm20b::DrainCause::Depth);
    EXPECT_FALSE(gm20b::passesIndependent(chain, sameDepth));
}

TEST(PassHazard, BlockLinearMipChainUsesPixelBarrierAcrossDisjointLevelsAndDrainsOnWar)
{
    struct MockLevel {
        uint64_t offset = 0;
    };

    struct MockTexture {
        struct Import {
            uint64_t base = 0, bytes = 0;
        };

        struct Chain {
            struct {
                uint64_t bytes = 0;
                uint32_t levels = 4, layers = 1;
                MockLevel level[4] = {{0x00000}, {0x80000}, {0xc0000}, {0xe0000}};
            } layout;
        };

        struct {
            uint64_t bytes = 0;
        } span;

        struct {
            bool gpuVolatile = false;
        } storage;

        uint64_t va = 0, layerBytes = 0;
        uint32_t format = 0, width = 0, height = 0, pitch = 0, depth = 1, layers = 1;
        uint8_t samples = 1;
        bool comptags = false, blockLinear = false, memoryless = false, zeta = false, planar = false;
        const Import *import = nullptr;
        const Chain *chain = nullptr;
    };

    MockTexture::Chain chainLayout;
    chainLayout.layout.bytes = 0x100000;

    MockTexture mip;
    mip.va = 0x10000;
    mip.format = gm20b::kHazardRgba16f;
    mip.width = 320;
    mip.height = 180;
    mip.pitch = 320 * 8;
    mip.blockLinear = true;
    mip.chain = &chainLayout;

    const HazardImage wholeMip = gm20b::hazardImage(mip);
    EXPECT_TRUE(wholeMip.plain);
    EXPECT_EQ(wholeMip.bytes, 0x100000u);

    MockTexture pitchMip = mip;
    pitchMip.blockLinear = false;
    EXPECT_FALSE(gm20b::hazardImage(pitchMip).plain);

    MockTexture volMip = mip;
    volMip.storage.gpuVolatile = true;
    EXPECT_FALSE(gm20b::hazardImage(volMip).plain);

    MockTexture msaaMip = mip;
    msaaMip.samples = 4;
    EXPECT_FALSE(gm20b::hazardImage(msaaMip).plain);

    MockTexture layeredMip = mip;
    layeredMip.layers = 2;
    EXPECT_FALSE(gm20b::hazardImage(layeredMip).plain);

    MockTexture zetaMip = mip;
    zetaMip.zeta = true;
    EXPECT_FALSE(gm20b::hazardImage(zetaMip).plain);

    EXPECT_EQ(gm20b::mipLevelRangeBytes(chainLayout.layout, 0, 1), 0x80000u);
    EXPECT_EQ(gm20b::mipLevelRangeBytes(chainLayout.layout, 1, 1), 0x40000u);
    EXPECT_EQ(gm20b::mipLevelRangeBytes(chainLayout.layout, 2, 1), 0x20000u);
    EXPECT_EQ(gm20b::mipLevelRangeBytes(chainLayout.layout, 3, 1), 0x20000u);
    EXPECT_EQ(gm20b::mipLevelRangeBytes(chainLayout.layout, 1, 2), 0x60000u);

    auto levelImg = [&](uint32_t level) {
        HazardImage img = wholeMip;
        img.va = mip.va + chainLayout.layout.level[level].offset;
        img.bytes = gm20b::mipLevelRangeBytes(chainLayout.layout, level, 1);
        return img;
    };

    PassChain pc;
    PassUses p0 = pass(320, 180);
    p0.write(levelImg(0));
    gm20b::advanceChain(pc, p0, true);

    for (uint32_t l = 1; l < 4; ++l) {
        PassUses pl = pass(320 >> l, 180 >> l);
        pl.write(levelImg(l));
        pl.sample(levelImg(l - 1), false);
        EXPECT_EQ(gm20b::drainCause(pc, pl), gm20b::DrainCause::None) << "level " << l;
        EXPECT_TRUE(gm20b::pixelBarrierHolds(pc, pl)) << "level " << l;
        gm20b::advanceChain(pc, pl, false);
    }

    PassUses composite = pass(1280, 720);
    composite.write(image(0x900000, gm20b::kHazardBgra8, 1280, 720));
    composite.sample(wholeMip, false);
    EXPECT_EQ(gm20b::drainCause(pc, composite), gm20b::DrainCause::None);
    EXPECT_TRUE(gm20b::pixelBarrierHolds(pc, composite));
    gm20b::advanceChain(pc, composite, false);

    PassUses overwriteL0 = pass(320, 180);
    overwriteL0.write(levelImg(0));
    EXPECT_EQ(gm20b::drainCause(pc, overwriteL0), gm20b::DrainCause::None);
    EXPECT_TRUE(gm20b::pixelBarrierHolds(pc, overwriteL0));
    EXPECT_FALSE(gm20b::passesIndependent(pc, overwriteL0));

    PassUses vsComposite = pass(1280, 720);
    vsComposite.vertexSamples = true;
    vsComposite.write(image(0x900000, gm20b::kHazardBgra8, 1280, 720));
    vsComposite.sample(wholeMip, false);
    PassChain vsPc;
    gm20b::advanceChain(vsPc, vsComposite, true);
    EXPECT_EQ(gm20b::drainCause(vsPc, overwriteL0), gm20b::DrainCause::WriteSampled);
    EXPECT_FALSE(gm20b::pixelBarrierHolds(vsPc, overwriteL0));
}

TEST(PassHazard, VariableBlurMipPyramidPingPongAndWideCompositeStayOnPixelBarrier)
{
    const HazardImage wholeMip = image(0x100000, gm20b::kHazardRgba16f, 320, 180);
    PassChain pyramid;
    for (uint32_t l = 0; l < 5; ++l) {
        HazardImage level = wholeMip;
        level.va = wholeMip.va + uint64_t(l) * 0x10000;
        level.bytes = 0x10000;
        PassUses p = pass(std::max(320u >> l, 1u), std::max(180u >> l, 1u));
        p.write(level);
        if (l > 0)
            p.sample(wholeMip, false);
        if (l > 0) {
            EXPECT_EQ(gm20b::drainCause(pyramid, p), gm20b::DrainCause::None) << "level " << l;
            EXPECT_TRUE(gm20b::pixelBarrierHolds(pyramid, p)) << "level " << l;
        }
        gm20b::advanceChain(pyramid, p, l == 0);
    }

    const HazardImage ping = image(0x1000000, gm20b::kHazardRgba16f, 320, 180),
                      pong = image(0x2000000, gm20b::kHazardRgba16f, 320, 180);
    PassChain blur;
    for (uint32_t step = 0; step < 8; ++step) {
        PassUses p = pass(320, 180);
        p.write((step & 1) ? pong : ping);
        if (step > 0) {
            p.sample((step & 1) ? ping : pong, false);
            EXPECT_EQ(gm20b::drainCause(blur, p), gm20b::DrainCause::None) << "ping-pong " << step;
            EXPECT_TRUE(gm20b::pixelBarrierHolds(blur, p)) << "ping-pong " << step;
            EXPECT_FALSE(gm20b::passesIndependent(blur, p)) << "ping-pong " << step;
        }
        gm20b::advanceChain(blur, p, step == 0);
    }

    PassUses wide = pass(1280, 720);
    wide.write(image(0x8000000, gm20b::kHazardBgra8, 1280, 720));
    for (uint32_t i = 0; i < 32; ++i)
        wide.sample(image(0x4000000 + uint64_t(i) * 0x10000, gm20b::kHazardBgra8, 64, 64), false);
    EXPECT_TRUE(wide.known);
    EXPECT_EQ(wide.sampledCount, 32u);
    EXPECT_EQ(gm20b::drainCause(blur, wide), gm20b::DrainCause::None);
    EXPECT_TRUE(gm20b::pixelBarrierHolds(blur, wide));
}

TEST(PassHazard, SinglePassBarrierResultMatchesIndependentAndDrain)
{
    const auto expected = [](const PassChain &chain, const PassUses &next) {
        if (gm20b::passesIndependent(chain, next))
            return gm20b::PassBarrier::Independent;
        return gm20b::pixelBarrierHolds(chain, next) ? gm20b::PassBarrier::PixelOrdered : gm20b::PassBarrier::Drain;
    };

    const HazardImage a = image(0x10000, gm20b::kHazardBgra8, 320, 180),
                      b = image(0x200000, gm20b::kHazardBgra8, 320, 180),
                      c = image(0x400000, gm20b::kHazardBgra8, 320, 180),
                      scratch = image(0x800000, gm20b::kHazardBgra8, 320, 180),
                      depth = image(0x1000000, gm20b::kHazardBgra8, 320, 180);
    HazardImage nonPlain = a;
    nonPlain.plain = false;

    PassUses p0 = pass(320, 180);
    p0.write(a);
    p0.scratchWrite(scratch);
    p0.depthStencil = true;
    p0.depth = depth;
    PassChain chain;
    gm20b::advanceChain(chain, p0, true);

    PassUses indep = pass(320, 180);
    indep.write(b);
    indep.sample(c, false);
    EXPECT_EQ(gm20b::passBarrierResult(chain, indep), gm20b::PassBarrier::Independent);
    EXPECT_EQ(gm20b::passBarrierResult(chain, indep), expected(chain, indep));

    PassUses sharedScratch = pass(320, 180);
    sharedScratch.write(b);
    sharedScratch.scratchWrite(scratch);
    EXPECT_EQ(gm20b::passBarrierResult(chain, sharedScratch), gm20b::PassBarrier::PixelOrdered);
    EXPECT_EQ(gm20b::passBarrierResult(chain, sharedScratch), expected(chain, sharedScratch));

    PassUses rawRead = pass(320, 180);
    rawRead.write(b);
    rawRead.sample(a, false);
    EXPECT_EQ(gm20b::passBarrierResult(chain, rawRead), gm20b::PassBarrier::PixelOrdered);
    EXPECT_EQ(gm20b::passBarrierResult(chain, rawRead), expected(chain, rawRead));

    PassUses vertexRead = rawRead;
    vertexRead.vertexSamples = true;
    EXPECT_EQ(gm20b::passBarrierResult(chain, vertexRead), gm20b::PassBarrier::Drain);
    EXPECT_EQ(gm20b::passBarrierResult(chain, vertexRead), expected(chain, vertexRead));

    PassUses nonPlainWrite = pass(320, 180);
    nonPlainWrite.write(nonPlain);
    EXPECT_EQ(gm20b::passBarrierResult(chain, nonPlainWrite), gm20b::PassBarrier::Drain);
    EXPECT_EQ(gm20b::passBarrierResult(chain, nonPlainWrite), expected(chain, nonPlainWrite));

    PassUses sameDepth = pass(320, 180);
    sameDepth.write(b);
    sameDepth.depthStencil = true;
    sameDepth.depth = depth;
    EXPECT_EQ(gm20b::passBarrierResult(chain, sameDepth), gm20b::PassBarrier::Drain);
    EXPECT_EQ(gm20b::passBarrierResult(chain, sameDepth), expected(chain, sameDepth));

    PassUses scratchOverReal = pass(320, 180);
    scratchOverReal.write(b);
    scratchOverReal.scratchWrite(a);
    EXPECT_EQ(gm20b::passBarrierResult(chain, scratchOverReal), gm20b::PassBarrier::Drain);
    EXPECT_EQ(gm20b::passBarrierResult(chain, scratchOverReal), expected(chain, scratchOverReal));
}

}  // namespace
