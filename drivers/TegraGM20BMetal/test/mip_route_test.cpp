// SPDX-License-Identifier: MIT
// fx/fx_mip_route.h on the host: which engine makes each level of a chain, and the 2D runs' push words through the 2D
// engine model (fx/test/twod_sim), which rounds as referenceDownsample does; the device's own rounding is the HW Test's.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "../fx/fx_image.h"
#include "../fx/fx_mip_probe.h"
#include "../fx/fx_mip_route.h"
#include "../fx/test/twod_sim.h"
#include "../mip.h"

namespace {

using gm20b::fx::MipChain;
using gm20b::fx::MipEngine;
using gm20b::fx::MipRun;

constexpr uint32_t kBgra8 = 0xcf;
constexpr uint64_t kChainVa = 0x2000000000ull;

std::vector<MipRun> runs(const MipChain &c, bool twod, bool threeD, bool *routed = nullptr)
{
    std::vector<MipRun> out;
    const bool ok = gm20b::fx::eachMipRun(c, 0, c.levels - 1, twod, threeD, [&](const MipRun &r) {
        out.push_back(r);
    });
    if (routed)
        *routed = ok;
    return out;
}

MipChain chain(uint32_t w, uint32_t h, uint32_t bpp = 4)
{
    MipChain c;
    EXPECT_TRUE(gm20b::fx::mipChainLayout(w, h, gm20b::fx::fullLevels(w, h), bpp, c));
    return c;
}

TEST(MipRoute, ProvenStepsAreThoseWhoseWeightsAreQuarters)
{
    for (uint32_t s : {1u, 2u, 3u, 4u, 5u, 6u, 388u, 776u, 1280u})
        EXPECT_TRUE(gm20b::fx::twodStepProven(s, s > 1 ? s / 2 : 1)) << s;
    for (uint32_t s : {7u, 9u, 11u, 45u, 97u, 255u, 1023u})
        EXPECT_FALSE(gm20b::fx::twodStepProven(s, s / 2)) << s;
    for (uint32_t s = 7; s < 4096; s += 2) {  // fractions (x + 1/2) s / d - 1/2 against the closed form
        const uint32_t d = s / 2;
        bool quarters = true;
        for (uint32_t x = 0; x < d && quarters; x++)
            quarters = ((2 * x + 1) * s - d) * 2 % d == 0;
        EXPECT_EQ(quarters, gm20b::fx::twodStepProven(s, d)) << s;
    }
}

// Core Animation's 776x24 chain (backboardd's on every boot): 97 -> 48 is the one step no probe covered
TEST(MipRoute, CoreAnimationStripChain)
{
    const MipChain c = chain(776, 24);
    ASSERT_EQ(c.levels, 10u);
    ASSERT_EQ(c.level[3].width, 97u);

    const std::vector<MipRun> five = runs(c, true, false);
    ASSERT_EQ(five.size(), 1u);
    EXPECT_EQ(five[0].engine, MipEngine::TwoD);
    EXPECT_EQ(five[0].first, 0u);
    EXPECT_EQ(five[0].last, 9u);
    EXPECT_EQ(five[0].unproven, 1u);

    const std::vector<MipRun> srgb = runs(c, true, true);
    ASSERT_EQ(srgb.size(), 3u);
    EXPECT_EQ(srgb[0].engine, MipEngine::TwoD);
    EXPECT_EQ(srgb[0].last, 3u);
    EXPECT_EQ(srgb[1].engine, MipEngine::ThreeD);
    EXPECT_EQ(srgb[1].first, 3u);
    EXPECT_EQ(srgb[1].last, 4u);
    EXPECT_EQ(srgb[2].engine, MipEngine::TwoD);
    EXPECT_EQ(srgb[2].first, 4u);
    EXPECT_EQ(srgb[2].last, 9u);
    for (const MipRun &r : srgb)
        EXPECT_EQ(r.unproven, 0u);

    const std::vector<MipRun> passes = runs(c, false, true);
    ASSERT_EQ(passes.size(), 1u);
    EXPECT_EQ(passes[0].engine, MipEngine::ThreeD);
    EXPECT_EQ(passes[0].last, 9u);

    bool routed = true;
    EXPECT_TRUE(runs(c, false, false, &routed).empty());
    EXPECT_FALSE(routed);
    EXPECT_FALSE(gm20b::fx::mipRoutable(c, false, false));
}

// Each 2D format's unproven steps are its mip state's, which takes Metal's taps (pack/mip.metal)
TEST(MipRoute, TwoDFormatsAndTheirThreeDStates)
{
    const struct {
        uint32_t mtl, fmt2d;
    } formats[] = {{80, 0xcf}, {70, 0xd5}, {115, 0xca}, {10, 0xf3}, {30, 0xea}, {81, 0xd0}, {71, 0xd6}};

    for (const auto &f : formats) {
        EXPECT_EQ(gm20b::fx::twodFormat(f.mtl), f.fmt2d) << f.mtl;
        EXPECT_NE(gm20b::mipState(f.mtl), nullptr) << f.mtl;
        const MipChain c = chain(776, 24);
        for (const MipRun &r : runs(c, true, gm20b::mipState(f.mtl) != nullptr))
            EXPECT_EQ(r.unproven, 0u) << f.mtl << ": 97 -> 48 on the 2D engine";
    }
    for (uint32_t mtl : {1u, 20u, 25u, 40u, 43u, 55u, 60u, 65u, 90u, 92u, 94u, 105u, 110u, 125u}) {
        EXPECT_EQ(gm20b::fx::twodFormat(mtl), 0u) << mtl;
        EXPECT_NE(gm20b::mipState(mtl), nullptr) << mtl;
    }
}

// The pack's mip state formats whose proven 2D steps read within one code (gpu.gm20b.mip_twod_candidates, boots 19 and 21)
// chain on the 2D engine there and on their state at every other step
TEST(MipRoute, ChainFormatsHalveOnTheTwoDEngineAtProvenStepsOnly)
{
    const struct {
        uint32_t mtl, fmt2d;
    } formats[] = {{80, 0xcf}, {70, 0xd5}, {115, 0xca}, {10, 0xf3},  {30, 0xea},  {81, 0},     {71, 0},
                   {1, 0xf7},  {20, 0xee}, {25, 0xf2},  {40, 0xe8},  {55, 0xe5},  {60, 0xda},  {65, 0xde},
                   {90, 0xd1}, {92, 0xe0}, {94, 0xdf},  {105, 0xcb}, {110, 0xc6}, {125, 0xc0}, {43, 0xe9}};

    for (const auto &f : formats)
        EXPECT_EQ(gm20b::fx::twodChainFormat(f.mtl), f.fmt2d) << f.mtl;

    const MipChain c = chain(255, 129, 4);
    const std::vector<MipRun> r =
        runs(c, gm20b::fx::twodChainFormat(55) != 0, gm20b::mipState(55) != nullptr);  // R32Float
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r[0].engine, MipEngine::ThreeD) << "255 -> 127 and 129 -> 64 are unproven";
    bool twod = false;
    for (const MipRun &run : r) {
        EXPECT_EQ(run.unproven, 0u);
        twod |= run.engine == MipEngine::TwoD;
    }
    EXPECT_TRUE(twod) << "15 -> 7 ... 3 -> 1 are proven";

    for (uint32_t srgb : {71u, 81u}) {
        const std::vector<MipRun> all =
            runs(chain(512, 512), gm20b::fx::twodChainFormat(srgb) != 0, gm20b::mipState(srgb) != nullptr);
        ASSERT_EQ(all.size(), 1u) << srgb;
        EXPECT_EQ(all[0].engine, MipEngine::ThreeD) << srgb << ": every step of an sRGB chain is its mip state's";
    }
}

TEST(MipRoute, PowerOfTwoChainsAreOneTwoDRun)
{
    for (const auto &[w, h] : {std::pair{1024u, 1024u}, {128u, 128u}, {1280u, 720u}}) {
        const MipChain c = chain(w, h);
        const std::vector<MipRun> r = runs(c, true, true);
        if (w == 1280) {  // 1280x720 reaches 45 -> 22 and 5x2 -> 2x1 (5 -> 2 proven)
            EXPECT_GT(r.size(), 1u);
            continue;
        }
        ASSERT_EQ(r.size(), 1u) << w;
        EXPECT_EQ(r[0].engine, MipEngine::TwoD);
        EXPECT_EQ(r[0].last, c.levels - 1);
    }
}

// Texel byte (xB, y) of level `l` of layer `layer`
uint8_t &texel(std::vector<uint8_t> &mem, const MipChain &c, uint32_t layer, uint32_t l, uint32_t xB, uint32_t y)
{
    return mem[size_t(layer * c.arrayStride + gm20b::fx::texelOffset(c, l, xB, y))];
}

void fill(std::vector<uint8_t> &mem, const MipChain &c, uint32_t layer, uint32_t l, uint32_t seed)
{
    for (uint32_t y = 0; y < c.level[l].height; y++)
        for (uint32_t xB = 0; xB < c.level[l].width * c.bpp; xB++)
            texel(mem, c, layer, l, xB, y) = uint8_t((xB * 37 + y * 101 + seed * 53) ^ (xB >> 2));
}

std::vector<uint8_t> level(const std::vector<uint8_t> &mem, const MipChain &c, uint32_t layer, uint32_t l)
{
    std::vector<uint8_t> out(size_t(c.level[l].width) * c.level[l].height * c.bpp);
    for (uint32_t y = 0; y < c.level[l].height; y++)
        for (uint32_t xB = 0; xB < c.level[l].width * c.bpp; xB++)
            out[size_t(y) * c.level[l].width * c.bpp + xB] =
                mem[size_t(layer * c.arrayStride + gm20b::fx::texelOffset(c, l, xB, y))];
    return out;
}

// emitGenerateLayers of levels first + 1 .. last through the model: each such level is the reference step from the level above
// as the model left it, the levels outside the run keep their bytes, and the run is ordered and ends sampleable
void checkRun(const MipChain &c, uint32_t first, uint32_t last, uint32_t firstLayer, uint32_t layers)
{
    std::vector<uint8_t> mem(c.bytes * c.layers, 0);
    for (uint32_t layer = 0; layer < c.layers; layer++)
        for (uint32_t l = 0; l < c.levels; l++)
            fill(mem, c, layer, l, layer * 16 + l);
    const std::vector<uint8_t> before = mem;
    std::vector<uint32_t> push(gm20b::fx::twodInitWords() + gm20b::fx::generateWords(c, first, last) * layers);
    gm20b::Push p{push.data(), push.data() + push.size()};
    gm20b::fx::emitTwodInit(p);
    gm20b::fx::emitGenerateLayers(p, c, kChainVa, kBgra8, first, last, firstLayer, layers);
    ASSERT_LE(p.at, push.data() + push.size());
    twodsim::Sim sim;
    sim.map(kChainVa, mem);
    ASSERT_TRUE(sim.run(push.data(), size_t(p.at - push.data()))) << sim.error();
    EXPECT_TRUE(sim.endsSampleable);
    EXPECT_EQ(sim.launches, (last - first) * layers);
    EXPECT_EQ(sim.texInvalidates2d, last - first);
    EXPECT_EQ(sim.waits2d, 0u);
    for (uint32_t layer = 0; layer < c.layers; layer++)
        for (uint32_t l = 0; l < c.levels; l++) {
            const std::vector<uint8_t> got = level(mem, c, layer, l);
            if (layer < firstLayer || layer >= firstLayer + layers || l <= first || l > last) {
                EXPECT_EQ(got, level(before, c, layer, l))
                    << "layer " << layer << " level " << l << " outside the run changed";
                continue;
            }
            const std::vector<uint8_t> above = level(mem, c, layer, l - 1);
            std::vector<uint8_t> want(got.size());
            gm20b::fx::referenceDownsample(above.data(), c.level[l - 1].width * c.bpp, c.level[l - 1].width,
                                           c.level[l - 1].height, want.data(), c.level[l].width * c.bpp,
                                           c.level[l].width, c.level[l].height, c.bpp);
            EXPECT_EQ(got, want) << "layer " << layer << " level " << l;
        }
}

TEST(MipRoute, TwoDRunsWriteOnlyTheirLevels)
{
    const MipChain c = chain(20, 12);
    checkRun(c, 0, c.levels - 1, 0, c.layers);
    checkRun(c, 1, 3, 0, c.layers);
    checkRun(c, 2, 3, 0, c.layers);
}

TEST(MipRoute, TwoDRunsAroundAThreeDRun)
{
    const MipChain c = chain(776, 24);
    checkRun(c, 0, 3, 0, c.layers);
    checkRun(c, 4, 9, 0, c.layers);
}

TEST(MipRoute, EveryLayerOfAnArrayChain)
{
    MipChain c;
    ASSERT_TRUE(gm20b::fx::arrayLayout(16, 8, 3, 5, 4, c));
    ASSERT_EQ(c.layers, 3u);
    checkRun(c, 0, 4, 0, c.layers);
    checkRun(c, 1, 2, 0, c.layers);
}

TEST(MipRoute, AViewWritesOnlyItsLaterLevelsAndSelectedLayers)
{
    MipChain c;
    ASSERT_TRUE(gm20b::fx::arrayLayout(32, 16, 4, 6, 4, c));
    checkRun(c, 1, 3, 1, 2);
    checkRun(c, 2, 4, 3, 1);
}

TEST(MipRoute, AViewRoutesOnlyItsLevelInterval)
{
    const MipChain c = chain(776, 24);
    std::vector<MipRun> selected;
    ASSERT_TRUE(gm20b::fx::eachMipRun(c, 3, 6, true, true, [&](const MipRun &r) {
        selected.push_back(r);
    }));
    ASSERT_EQ(selected.size(), 2u);
    EXPECT_EQ(selected[0].engine, MipEngine::ThreeD);
    EXPECT_EQ(selected[0].first, 3u);
    EXPECT_EQ(selected[0].last, 4u);
    EXPECT_EQ(selected[1].engine, MipEngine::TwoD);
    EXPECT_EQ(selected[1].first, 4u);
    EXPECT_EQ(selected[1].last, 6u);
}

TEST(MipRoute, SpdBatchCountBatchesConsecutiveEvenHalvingsUpToFive)
{
    const MipChain c512 = chain(512, 512);
    EXPECT_EQ(gm20b::mipSpdBatchCount(c512, 0, c512.levels - 1), gm20b::kMipSpdMaxLevels);
    EXPECT_EQ(gm20b::mipSpdBatchCount(c512, 5, c512.levels - 1), 4u);

    // 776x24: 776->388->194->97 (3 even steps), then 97->48 (odd width: 0), then 48x3->24x1 (odd height: 0).
    const MipChain strip = chain(776, 24);
    EXPECT_EQ(gm20b::mipSpdBatchCount(strip, 0, strip.levels - 1), 3u);
    EXPECT_EQ(gm20b::mipSpdBatchCount(strip, 3, strip.levels - 1), 0u);
    EXPECT_EQ(gm20b::mipSpdBatchCount(strip, 4, strip.levels - 1), 0u);

    // 32x32 -> 1x1: all 5 levels in one SPD dispatch.
    const MipChain c32 = chain(32, 32);
    EXPECT_EQ(gm20b::mipSpdBatchCount(c32, 0, c32.levels - 1), 5u);

    // Non-square power-of-two stops once shorter axis reaches 1.
    const MipChain rect = chain(64, 8);
    EXPECT_EQ(gm20b::mipSpdBatchCount(rect, 0, rect.levels - 1), 3u);
    EXPECT_EQ(gm20b::mipSpdBatchCount(rect, 3, rect.levels - 1), 0u);

    for (uint32_t fmt : {70u, 71u, 80u, 81u, 115u, 125u, 12u, 72u, 112u})
        EXPECT_NE(gm20b::mipSpdKernel(fmt), nullptr) << fmt;
    EXPECT_EQ(gm20b::mipSpdKernel(90u), nullptr);
}

}  // namespace
