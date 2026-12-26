// SPDX-License-Identifier: MIT
// A kernel record's views of one level of a texture alone (pack.h kernelTextureLevel, level_view.h) on gm20b::Device:
// each binds the chain's header of its level, where every one bound the texture's own header and a store into any level
// landed in level 0. Core Animation's variable blur builds its pyramid so (QuartzCore 24B119
// variable_blur_downsample_compute_agx2: the pyramid sampled at slot 0 and stored, at the level each dispatch names,
// through slot 1's views).
#include "device_harness.h"
#include "../compute.h"
#include "../compute_record.h"
#include "../push.h"

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kBGRA8 = 80, kBGRA8Srgb = 81, kRGBA16Uint = 113, kRGBA16Float = 115;
constexpr uint32_t kQmdCbufValid = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CONSTANT_BUFFER_VALID(0));
constexpr uint32_t kLevels = 4, kSide = 64;
constexpr uint32_t kTic = 0xfffff;
constexpr uint32_t kBarrier = gm20b::Push::hdr(4, gm20b::SUBC_COMPUTE, NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0);

// RES_VIEW_MIN_MIP_LEVEL and RES_VIEW_MAX_MIP_LEVEL (clb097tex.h TEXHEAD_BL bits 227:224 and 231:228)
uint32_t firstLevel(const std::array<uint32_t, 8> &w)
{
    return w[7] & 0xf;
}

uint32_t lastLevel(const std::array<uint32_t, 8> &w)
{
    return w[7] >> 4 & 0xf;
}

bool convertsSrgb(const std::array<uint32_t, 8> &w)
{
    return w[4] >> 22 & 1;  // S_R_G_B_CONVERSION (bit 150)
}

gm20b::ComputeRecord blank(uint32_t entries)
{
    gm20b::ComputeRecord r;
    r.code.assign(64, 0);
    r.cbufType[0] = gm20b::CbufRoot;
    r.cbufs = 1;
    r.kernel.regionWord = -1;
    r.kernel.qmd[kQmdCbufValid] |= 1;
    r.kernel.setBytes = uint16_t(4 * entries);
    r.kernel.entries = uint8_t(entries);
    r.kernel.entry[0] = {0, gm20b::KernelTexture, 0, 0};
    r.kernel.readOnlyEntries = 1;
    return r;
}

// Texture 0 read at set word 0; texture 1 stored through a view of each of its first `views` levels, set words 1 on,
// each of `window`
gm20b::ComputeRecord pyramidKernel(uint32_t views, uint32_t window = 0)
{
    gm20b::ComputeRecord r = blank(1 + views);
    for (uint32_t i = 0; i < views; i++)
        r.kernel.entry[1 + i] = {uint16_t(4 * (1 + i)), gm20b::kernelLevelView(i), 1, window};
    return r;
}

// Texture 0 read and texture 1 stored through its own header: the base copy
gm20b::ComputeRecord copyKernel()
{
    gm20b::ComputeRecord r = blank(2);
    r.kernel.entry[1] = {4, gm20b::KernelTexture, 1, 0};
    return r;
}

class DeviceLevelViews : public harness::DeviceTest {
protected:
    gm20b::Texture pyramid, plain;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(kSide, kSide, kBGRA8, plain));
    }

    void make(uint32_t format)
    {
        ASSERT_TRUE(dev.createMipTexture(kSide, kSide, format, kLevels, pyramid));
        ASSERT_NE(pyramid.chain, nullptr);
    }

    // One dispatch of `r` with `read` at slot 0 and `stored` at slot 1: its set-0 words, none where it was refused (`why`)
    std::vector<uint32_t> words(const gm20b::ComputeRecord &r, const gm20b::Texture &read, const gm20b::Texture &stored,
                                std::string &why)
    {
        const gm20b::ComputeState *k = gm20b::placeCompute(dev, r);
        EXPECT_NE(k, nullptr);
        gm20b::CommandBuffer *cb = dev.begin();
        EXPECT_NE(cb, nullptr);
        if (!k || !cb)
            return {};
        std::vector<uint32_t> out;
        {
            gm20b::ComputeEncoder e(*cb, dev);
            e.setState(k);
            e.setTexture(0, &read);
            e.setTexture(1, &stored);
            const uint32_t groups[3] = {1, 1, 1}, threads[3] = {1, 1, 1};
            const char *refused = nullptr;
            if (e.dispatch(groups, threads, &refused)) {
                const uint32_t *set = gm20b::DeviceHarness::kernelSet(e);
                if (set)
                    out.assign(set, set + r.kernel.entries);
            } else {
                why = refused ? refused : "?";
            }
            e.end();
        }
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        return out;
    }

    std::array<uint32_t, 8> header(uint32_t word)
    {
        return gm20b::DeviceHarness::header(dev, word & kTic);
    }
};

TEST_F(DeviceLevelViews, EachViewBindsItsLevelsHeader)
{
    make(kBGRA8);
    static const gm20b::ComputeRecord r = pyramidKernel(kLevels);
    std::string why;
    const std::vector<uint32_t> set = words(r, pyramid, pyramid, why);
    ASSERT_EQ(set.size(), 1 + kLevels) << why;
    EXPECT_EQ(set[0] & kTic, pyramid.tic) << "the sampled pyramid is its own header, every level";
    std::set<uint32_t> headers = {pyramid.tic};
    for (uint32_t level = 0; level < kLevels; level++) {
        const std::array<uint32_t, 8> w = header(set[1 + level]);
        EXPECT_EQ(firstLevel(w), level);
        EXPECT_EQ(lastLevel(w), level);
        EXPECT_EQ(set[1 + level] & kTic, dev.levelTic(pyramid, level)) << level;
        EXPECT_EQ(w[0], header(pyramid.tic)[0]) << level;
        EXPECT_EQ(w[1], header(pyramid.tic)[1]) << "the chain's memory";
        EXPECT_TRUE(headers.insert(set[1 + level] & kTic).second) << "a header of its own for level " << level;
    }
}

// m2v stores into an sRGB texture through its UNORM twin, encoding in the function (view.h viewHeader): the level's
// codes. A view of the texture's own sRGB format converts.
TEST_F(DeviceLevelViews, AnSrgbPyramidsUnormViewsStoreCodes)
{
    make(kBGRA8Srgb);
    const uint32_t word0 = gm20b::formatInfo(kBGRA8Srgb)->tic0;
    static const gm20b::ComputeRecord codes = pyramidKernel(kLevels, word0);
    static const gm20b::ComputeRecord own = pyramidKernel(kLevels, word0 | gm20b::kKernelWindowSrgb);
    std::string why;
    const std::vector<uint32_t> stored = words(codes, pyramid, pyramid, why);
    ASSERT_EQ(stored.size(), 1 + kLevels) << why;
    const std::vector<uint32_t> converted = words(own, pyramid, pyramid, why);
    ASSERT_EQ(converted.size(), 1 + kLevels) << why;
    for (uint32_t level = 0; level < kLevels; level++) {
        EXPECT_FALSE(convertsSrgb(header(stored[1 + level]))) << level;
        EXPECT_EQ(firstLevel(header(stored[1 + level])), level);
        EXPECT_EQ(stored[1 + level] & kTic, dev.levelTic(pyramid, level, true)) << level;
        EXPECT_TRUE(convertsSrgb(header(converted[1 + level]))) << level;
        EXPECT_EQ(firstLevel(header(converted[1 + level])), level);
        EXPECT_EQ(converted[1 + level] & kTic, dev.levelTic(pyramid, level)) << level;
    }
}

// m2v's view of a half-float texture in the unsigned integer format of its texel size: the level's header with that
// word 0, one for the texture's life
TEST_F(DeviceLevelViews, AViewInAnotherFormatOfTheTexelSizeKeepsItsLevel)
{
    make(kRGBA16Float);
    const uint32_t word0 = gm20b::formatInfo(kRGBA16Uint)->tic0;
    ASSERT_NE(word0, gm20b::formatInfo(kRGBA16Float)->tic0);
    static const gm20b::ComputeRecord r = pyramidKernel(kLevels, word0);
    std::string why;
    const std::vector<uint32_t> first = words(r, pyramid, pyramid, why);
    ASSERT_EQ(first.size(), 1 + kLevels) << why;
    for (uint32_t level = 0; level < kLevels; level++) {
        const std::array<uint32_t, 8> w = header(first[1 + level]);
        EXPECT_EQ(w[0], word0) << level;
        EXPECT_EQ(firstLevel(w), level);
        EXPECT_EQ(lastLevel(w), level);
        EXPECT_NE(first[1 + level] & kTic, dev.levelTic(pyramid, level)) << level;
        EXPECT_EQ(w[1], header(pyramid.tic)[1]) << "the chain's memory";
    }
    EXPECT_EQ(words(r, pyramid, pyramid, why), first) << "a later dispatch makes no header";
    const uint32_t made = first[kLevels] & kTic;
    dev.destroyTexture(pyramid);
    EXPECT_EQ(gm20b::DeviceHarness::header(dev, made), gm20b::DeviceHarness::header(dev, 0))
        << "freed with the texture's own";
}

TEST_F(DeviceLevelViews, ALevelTheTextureDoesNotHoldIsRefused)
{
    make(kBGRA8);
    static const gm20b::ComputeRecord r = pyramidKernel(kLevels + 1);
    std::string why;
    EXPECT_TRUE(words(r, pyramid, pyramid, why).empty());
    EXPECT_EQ(why, "a kernel's view of a level its texture does not hold");
}

TEST_F(DeviceLevelViews, ALevelOfATextureThatIsNoChainIsRefused)
{
    static const gm20b::ComputeRecord two = pyramidKernel(2);
    std::string why;
    EXPECT_TRUE(words(two, plain, plain, why).empty());
    EXPECT_EQ(why, "a kernel's view of one level of a texture that is not a plain 2D chain");

    make(kBGRA8);
    gm20b::Texture view;
    ASSERT_TRUE(dev.createView(pyramid, kBGRA8, view));
    why.clear();
    EXPECT_TRUE(words(two, pyramid, view, why).empty());
    EXPECT_EQ(why, "a kernel's view of one level of a texture that is not a plain 2D chain");
}

TEST_F(DeviceLevelViews, AOneLevelTexturesLevelZeroIsItsOwnHeader)
{
    static const gm20b::ComputeRecord one = pyramidKernel(1);
    std::string why;
    const std::vector<uint32_t> set = words(one, plain, plain, why);
    ASSERT_EQ(set.size(), 2u) << why;
    EXPECT_EQ(set[1] & kTic, plain.tic);
}

// A chain a kernel may store has each level's storage view's header from its creation (Device::makeStoreViews), in the
// word 0 the translator's views name: a dispatch binds it and makes none, so the submit worker takes no lock for it
TEST_F(DeviceLevelViews, AStorableChainsViewsAreMadeWithItAndADispatchMakesNone)
{
    struct Case {
        uint32_t format, window;
    };

    // as the records of Core Animation's pyramid kernels name them (compiler_ca_compute_test.cpp): BGRA8's own word,
    // an sRGB chain's with no sRGB conversion, RGBA16Float's unsigned integer twin
    const Case cases[] = {{kBGRA8, gm20b::formatInfo(kBGRA8)->tic0},
                          {kBGRA8Srgb, gm20b::formatInfo(kBGRA8Srgb)->tic0},
                          {kRGBA16Float, gm20b::formatInfo(kRGBA16Uint)->tic0}};
    for (const Case &c : cases) {
        SCOPED_TRACE(c.format);
        gm20b::Texture storable;
        ASSERT_TRUE(dev.createMipTexture(kSide, kSide, c.format, kLevels, storable, nullptr, 0, true));
        ASSERT_NE(storable.chain, nullptr);
        EXPECT_EQ(storable.chain->storeWord0, c.window);
        static gm20b::ComputeRecord records[3];
        gm20b::ComputeRecord &r = records[&c - cases];
        r = pyramidKernel(kLevels, c.window);
        const uint32_t before = dev.headersLeft();
        std::string why;
        const std::vector<uint32_t> set = words(r, storable, storable, why);
        ASSERT_EQ(set.size(), 1 + kLevels) << why;
        EXPECT_EQ(dev.headersLeft(), before) << "the dispatch made a header";
        for (uint32_t level = 0; level < kLevels; level++) {
            EXPECT_EQ(set[1 + level] & kTic, storable.chain->levelStoreTic[level]) << level;
            const std::array<uint32_t, 8> w = header(set[1 + level]);
            EXPECT_EQ(w[0], c.window) << level;
            EXPECT_EQ(firstLevel(w), level);
            EXPECT_EQ(lastLevel(w), level);
            EXPECT_FALSE(convertsSrgb(w)) << level;
            EXPECT_EQ(w[1], header(storable.tic)[1]) << "the chain's memory";
        }
        // word for word the header the same view takes on a chain with none made (the dispatch's own, at its bind)
        gm20b::Texture lazy;
        ASSERT_TRUE(dev.createMipTexture(kSide, kSide, c.format, kLevels, lazy));
        EXPECT_EQ(lazy.chain->storeWord0, 0u);
        const std::vector<uint32_t> late = words(r, lazy, lazy, why);
        ASSERT_EQ(late.size(), 1 + kLevels) << why;
        for (uint32_t level = 0; level < kLevels; level++) {
            std::array<uint32_t, 8> stored = header(set[1 + level]), bound = header(late[1 + level]);
            // ADDRESS_BITS31TO9 and ADDRESS_BITS47TO32 (words 1 and 2): each chain's own memory
            stored[1] = bound[1] = 0;
            stored[2] &= ~0xffffu;
            bound[2] &= ~0xffffu;
            EXPECT_EQ(stored, bound) << level;
        }
        dev.destroyTexture(lazy);
        const uint32_t made = storable.chain->levelStoreTic[kLevels - 1];
        const uint32_t left = dev.headersLeft();
        dev.destroyTexture(storable);
        EXPECT_EQ(dev.headersLeft(), left + 1 + kLevels) << "freed with the texture's own";
        EXPECT_EQ(gm20b::DeviceHarness::header(dev, made), gm20b::DeviceHarness::header(dev, 0));
    }
}

// The pyramid as Core Animation builds it in one serial encoder: the base copy into level 0, then each level from the
// one above, which the kernel samples through the pyramid's own header. Each dispatch reads what the last one stored, so
// each after the first waits for it.
TEST_F(DeviceLevelViews, EachLevelWaitsForTheOneItReads)
{
    make(kBGRA8);
    static const gm20b::ComputeRecord copy = copyKernel(), down = pyramidKernel(kLevels);
    const gm20b::ComputeState *base = gm20b::placeCompute(dev, copy), *step = gm20b::placeCompute(dev, down);
    ASSERT_NE(base, nullptr);
    ASSERT_NE(step, nullptr);
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    std::vector<uint32_t> barriers;
    {
        gm20b::ComputeEncoder e(*cb, dev);
        e.setSerial(true);
        const uint32_t groups[3] = {1, 1, 1}, threads[3] = {1, 1, 1};
        const auto dispatch = [&] {
            const uint32_t *from = gm20b::DeviceHarness::pushed(e);
            const char *refused = nullptr;
            ASSERT_TRUE(e.dispatch(groups, threads, &refused)) << (refused ? refused : "?");
            const uint32_t *to = gm20b::DeviceHarness::pushed(e);
            ASSERT_GT(to, from);
            barriers.push_back(uint32_t(std::count(from, to, kBarrier)));
        };
        e.setState(base);
        e.setTexture(0, &plain);
        e.setTexture(1, &pyramid);
        dispatch();
        e.setState(step);
        e.setTexture(0, &pyramid);
        for (uint32_t level = 1; level < kLevels; level++)
            dispatch();
        e.end();
    }
    uint32_t seqno = 0;
    EXPECT_TRUE(cb->commit(seqno));
    EXPECT_EQ(barriers, (std::vector<uint32_t>{0, 1, 1, 1}));
}

}  // namespace
