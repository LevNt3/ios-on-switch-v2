// SPDX-License-Identifier: MIT
// vertex_streams.cpp on gm20b::Device, read off the pushes the device submitted: a state of two fixed-function vertex
// streams binds each stream's location and limit at its own bind, a draw after the second stream's bind moved rebinds that
// stream alone, a second stream of a bind stride takes its bind's stride in its format, and a bind stride past the
// format's 12 bits draws the state's stride twin, which reads it from its pulled layout's push word.
#include "device_harness.h"
#include "../record.h"
#include <algorithm>
#include <map>

namespace {

constexpr uint32_t kRGBA8 = 70, kTriangle = 3;
constexpr uint32_t kFormat1 = 0x1c10, kLocation0 = 0x1c04, kLocation1 = 0x1c14, kLimit0 = 0x1f00, kLimit1 = 0x1f08;
constexpr uint32_t kStreamEnable = 1u << 12;
constexpr uint32_t kCtWrite0 = 0x1a00, kLoadOffset = 0x238c, kLoad = 0x2390;

std::multimap<uint32_t, uint32_t> methods(const std::vector<uint32_t> &words)
{
    std::multimap<uint32_t, uint32_t> out;
    kernel_model::forEachPushMethod(words.data(), words.size(), [&](uint32_t, uint32_t m, uint32_t v) {
        out.emplace(m, v);
    });
    return out;
}

// A state reading attribute 0 from buffer 1 (stream 0, 12 bytes apart) and attribute 1 from buffer 2 (stream 1, 16 bytes
// apart, or its bind's)
gm20b::RuntimeRecord twoStreams(uint64_t key, bool bindStride)
{
    gm20b::RuntimeRecord r;
    r.keyString = "samples=1 c0=70:15:0 ds=0/0 a0=30:0:1:12:1:1 a1=31:0:2:16:1:1 ";
    for (gm20b::CapturedProgram &p : r.programs) {
        p.image.assign(80 + 64, 0);
        p.gprs = 8;
    }
    r.pipeline.keyHash = key;
    r.pipeline.vertexSlot = 1;
    r.pipeline.vertexStride = 12;
    r.pipeline.vertexStreams[0] = uint8_t(2 + 1) | (bindStride ? gm20b::kStreamBindStride : 0);
    r.blob = {0x1a00, 0x1111, 0x1c00, kStreamEnable | 12, kFormat1, kStreamEnable | (bindStride ? 0 : 16)};
    return r;
}

// twoStreams' stride twin: buffer 2's layout pulled in the shader, its stride in root push word 5
gm20b::RuntimeRecord pulledTwin(uint64_t key)
{
    gm20b::RuntimeRecord r = twoStreams(key, false);
    r.pipeline.vertexStreams[0] = 0;
    r.pipeline.pulledStride[0][0] = 2;
    r.pipeline.pulledStride[0][1] = 6;
    r.pipeline.pushMask = 1u << 5;
    r.blob = {kCtWrite0, 0x2222, 0x1c00, kStreamEnable | 12, kFormat1, 0};
    return r;
}

class DeviceStreams : public harness::DeviceTest {
protected:
    gm20b::Texture target;
    gm20b::Buffer positions, colours, moved;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(64, 64, kRGBA8, target));
        ASSERT_TRUE(dev.createBuffer(4096, positions));
        ASSERT_TRUE(dev.createBuffer(4096, colours));
        ASSERT_TRUE(dev.createBuffer(4096, moved));
    }

    // Two draws of `pl` in one pass, the second after `between`; every method the device submitted
    template <class Between> std::multimap<uint32_t, uint32_t> drawTwice(gm20b::Pipeline *pl, Between between)
    {
        const size_t before = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        EXPECT_NE(cb, nullptr);
        if (!cb)
            return {};
        gm20b::PassDesc pass;
        pass.color[0].texture = &target;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        EXPECT_NE(e, nullptr);
        if (!e) {
            cb->abandon();
            return {};
        }
        e->setPipeline(pl);
        e->setBuffer(1, 1, &positions, 0);
        e->setBuffer(1, 2, &colours, 0);
        const char *why = nullptr;
        EXPECT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &why)) << (why ? why : "");
        between(*e);
        EXPECT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &why)) << (why ? why : "");
        e->end();
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        std::vector<uint32_t> words;
        for (size_t j = before; j < kernel_model::model.jobs.size(); j++)
            words.insert(words.end(), kernel_model::model.jobs[j].words.begin(),
                         kernel_model::model.jobs[j].words.end());
        return methods(words);
    }
};

std::vector<uint32_t> values(const std::multimap<uint32_t, uint32_t> &m, uint32_t method)
{
    std::vector<uint32_t> out;
    for (auto [at, end] = m.equal_range(method); at != end; ++at)
        out.push_back(at->second);
    return out;
}

TEST_F(DeviceStreams, EachStreamIsBoundAtItsOwnBindAndAMovedOneAlone)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(twoStreams(0x57e2, false), false, why);
    ASSERT_NE(pl, nullptr) << why;
    EXPECT_EQ(pl->streamStride[1], 16u);
    const auto pushed = drawTwice(pl, [&](gm20b::RenderEncoder &e) {
        e.setBuffer(1, 2, &moved, 0);
    });
    EXPECT_EQ(values(pushed, kLocation0 + 4), std::vector<uint32_t>{uint32_t(positions.va)});
    EXPECT_EQ(values(pushed, kLimit0 + 4), std::vector<uint32_t>{uint32_t(positions.va + positions.length - 1)});
    EXPECT_EQ(values(pushed, kLocation1 + 4), (std::vector<uint32_t>{uint32_t(colours.va), uint32_t(moved.va)}));
    EXPECT_EQ(values(pushed, kLimit1 + 4), (std::vector<uint32_t>{uint32_t(colours.va + colours.length - 1),
                                                                  uint32_t(moved.va + moved.length - 1)}));
    for (const uint32_t format : values(pushed, kFormat1))
        EXPECT_EQ(format, kStreamEnable | 16);
}

TEST_F(DeviceStreams, ASecondStreamOfABindStrideTakesItsBindsStride)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(twoStreams(0x57e3, true), false, why);
    ASSERT_NE(pl, nullptr) << why;
    const auto pushed = drawTwice(pl, [](gm20b::RenderEncoder &e) {
        e.setVertexStride(2, 20);
    });
    EXPECT_EQ(values(pushed, kLocation1 + 4), std::vector<uint32_t>{uint32_t(colours.va)});
    const std::vector<uint32_t> formats = values(pushed, kFormat1);
    ASSERT_FALSE(formats.empty());
    EXPECT_EQ(formats.back(), kStreamEnable | 20);
}

TEST_F(DeviceStreams, ABindStridePastTheFormatFieldDrawsTheStrideTwin)
{
    gm20b::RuntimeRecord r = twoStreams(0x57e4, true);
    r.strideTwin = std::make_shared<gm20b::RuntimeRecord>(pulledTwin(0x57e5));
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(r, false, why);
    ASSERT_NE(pl, nullptr) << why;
    ASSERT_NE(pl->strideTwin, nullptr);
    const auto first = drawTwice(pl, [](gm20b::RenderEncoder &e) {
        e.setVertexStride(2, 0xfff);
    });
    EXPECT_EQ(values(first, kCtWrite0), std::vector<uint32_t>{0x1111});
    EXPECT_EQ(values(first, kFormat1).back(), kStreamEnable | 0xfff);
    const auto twin = drawTwice(pl, [](gm20b::RenderEncoder &e) {
        e.setVertexStride(2, 0x1010);
    });
    const std::vector<uint32_t> written = values(twin, kCtWrite0);
    ASSERT_FALSE(written.empty());
    EXPECT_EQ(written.back(), 0x2222u);
    for (const uint32_t format : values(twin, kFormat1))
        EXPECT_NE(format & 0xfff, 0x1010u & 0xfff);
    const std::vector<uint32_t> offsets = values(twin, kLoadOffset), loads = values(twin, kLoad);
    EXPECT_NE(std::find(offsets.begin(), offsets.end(), 0x700u + 4 * 5), offsets.end());
    EXPECT_NE(std::find(loads.begin(), loads.end(), 0x1010u), loads.end());
}

TEST_F(DeviceStreams, ABindStridePastTheFormatFieldOfAStateWithNoTwinIsRefused)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(twoStreams(0x57e6, true), false, why);
    ASSERT_NE(pl, nullptr) << why;
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    gm20b::PassDesc pass;
    pass.color[0].texture = &target;
    pass.count = 1;
    gm20b::RenderEncoder *e = cb->render(pass);
    ASSERT_NE(e, nullptr);
    e->setPipeline(pl);
    e->setBuffer(1, 1, &positions, 0);
    e->setBuffer(1, 2, &colours, 0);
    e->setVertexStride(2, 0x1000);
    const char *refused = nullptr;
    EXPECT_FALSE(e->draw(kTriangle, 0, 3, 1, 0, &refused));
    EXPECT_NE(refused, nullptr);
    e->end();
    cb->abandon();
}

}  // namespace
