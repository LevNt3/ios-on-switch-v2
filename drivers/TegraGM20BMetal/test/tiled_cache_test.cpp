// SPDX-License-Identifier: MIT
// tiled_cache.h on the host: with the kernel's TegraGM20BInfoTiledCache the driver's context gets
// deko3d's tiled-cache configuration (gpu_3d_base.cpp:226-231, NVN's on the Tegra X1) and then the enable, each pass's
// draws and each command buffer's tail end in one TiledCacheFlush; without the bit nothing is emitted.
#include <gtest/gtest.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "../tiled_cache.h"

namespace {

using Methods = std::vector<std::pair<uint32_t, uint32_t>>;

// Subchannel 0's (method, value) pairs, as the host reads NV906F headers: IMMD (op 4) and INC (op 1) only
Methods decode(const uint32_t *at, const uint32_t *end)
{
    Methods m;
    while (at < end) {
        const uint32_t h = *at++, op = h >> 29, count = (h >> 16) & 0x1fff, mthd = (h & 0xfff) << 2;
        EXPECT_EQ((h >> 13) & 7, 0u);
        if (op == 4) {
            m.push_back({mthd, count});
            continue;
        }
        EXPECT_EQ(op, 1u);
        for (uint32_t i = 0; i < count; i++)
            m.push_back({mthd + 4 * i, *at++});
    }
    return m;
}

TegraGM20BAbiInfo info(uint32_t flags)
{
    TegraGM20BAbiInfo i{};
    i.flags = flags;
    return i;
}

TEST(GM20BTiledCache, InitIsDeko3dsConfigurationThenTheEnable)
{
    uint32_t words[64];
    gm20b::Push p{words, words + 64};
    gm20b::tiledCacheInit(p, info(TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache));
    const Methods want = {{0x0f64, 0x00800080}, {0x0f68, 0x00001109}, {0x0f6c, 0x08080202}, {0x1108, 0x0000001f},
                          {0x0f70, 0x00080001}, {0x1134, 0},          {0x0f60, 1}};
    EXPECT_EQ(decode(words, p.at), want);
}

TEST(GM20BTiledCache, NothingWithoutTheKernelsTable)
{
    uint32_t words[64];
    gm20b::Push p{words, words + 64};
    gm20b::tiledCacheInit(p, info(TegraGM20BInfoHostImport | TegraGM20BInfoKillRecord));
    EXPECT_EQ(p.at, words);
    EXPECT_FALSE(gm20b::tiledCache(info(0)));
}

TEST(GM20BTiledCache, PassEndDrainsTheCoalescer)
{
    uint32_t words[4];
    gm20b::Push p{words, words + 4};
    gm20b::tiledCacheDrain(p, info(TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache));
    EXPECT_EQ(decode(words, p.at), (Methods{{0x0f80, 0}}));
    gm20b::Push off{words, words + 4};
    gm20b::tiledCacheDrain(off, info(TegraGM20BInfoHostImport));
    EXPECT_EQ(off.at, words);
}

TEST(GM20BTiledCache, TailIsOneFlush)
{
    uint32_t word = 0;
    EXPECT_EQ(gm20b::tiledCacheFlush(&word), &word + 1);
    EXPECT_EQ(decode(&word, &word + 1), (Methods{{0x0f80, 0}}));
}

TEST(GM20BTiledCache, TileSizeTargetsSixtyFourKiBPerTile)
{
    EXPECT_EQ(gm20b::tiledCacheTileSize(0), 128u | (128u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(4), 128u | (128u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(8), 64u | (128u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(12), 64u | (64u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(16), 64u | (64u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(24), 64u | (32u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(32), 64u | (32u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(48), 32u | (32u << 16));
    EXPECT_EQ(gm20b::tiledCacheTileSize(64), 32u | (32u << 16));
}

TEST(GM20BTiledCache, SetSizeShadowCachesAndSkipsWithoutTiledCache)
{
    const TegraGM20BAbiInfo on = info(TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache);
    const TegraGM20BAbiInfo off = info(TegraGM20BInfoHostImport);
    uint32_t shadow = gm20b::kTiledCacheDefaultSize;
    uint32_t words[16];
    gm20b::Push p{words, words + 16};
    gm20b::tiledCacheSetSize(p, on, gm20b::tiledCacheTileSize(4), shadow);
    EXPECT_EQ(p.at, words);
    gm20b::tiledCacheSetSize(p, on, gm20b::tiledCacheTileSize(8), shadow);
    EXPECT_EQ(decode(words, p.at), (Methods{{0x0f64, 0x00800040}}));
    EXPECT_EQ(shadow, 0x00800040u);
    uint32_t *afterFirst = p.at;
    gm20b::tiledCacheSetSize(p, on, gm20b::tiledCacheTileSize(8), shadow);
    EXPECT_EQ(p.at, afterFirst);
    gm20b::tiledCacheSetSize(p, off, gm20b::tiledCacheTileSize(16), shadow);
    EXPECT_EQ(p.at, afterFirst);
    EXPECT_EQ(shadow, 0x00800040u);
}

TEST(GM20BTiledCache, TileSizeCompatibleAllowsSmallerTileForLowerBppWithoutFlush)
{
    const uint32_t t128x128 = gm20b::tiledCacheTileSize(4);
    const uint32_t t64x128 = gm20b::tiledCacheTileSize(8);
    const uint32_t t64x64 = gm20b::tiledCacheTileSize(16);
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t64x128, 4));
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t64x128, 8));
    EXPECT_FALSE(gm20b::tiledCacheSizeCompatible(t64x128, 16));
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t128x128, 4));
    EXPECT_FALSE(gm20b::tiledCacheSizeCompatible(t128x128, 8));
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t64x64, 4));
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t64x64, 16));
    EXPECT_FALSE(gm20b::tiledCacheSizeCompatible(t64x64, 24));
    EXPECT_TRUE(gm20b::tiledCacheSizeCompatible(t128x128, 0));
}

}  // namespace
