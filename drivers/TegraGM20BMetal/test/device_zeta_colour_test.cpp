// SPDX-License-Identifier: MIT
// zeta_colour.h's stencil planes on gm20b::Device, read back as the methods it submitted (the kernel model keeps
// each job's push words): a turn copy and a stencil resolve take the route with no probe, bind no colour target over the
// zeta's pages, the copy engine fills a pool image from the zeta before the draw and copies it back after; hw_test_app's
// comparison arm takes the eight draws, its direct arm draws over the zeta's pages with the tiled cache off for its draw.
#include "device_harness.h"
#include "../mme.h"
#include "../record.h"
#include "../stencil_bits.h"
#include "../zeta_colour.h"
#include "../../../kits/SwitchGM20B/SwitchGM20B3D.h"
#include "../../../kits/SwitchGM20B/SwitchGM20BCopy.h"
#include <cstring>

namespace {

using gm20b::StencilSample;

constexpr uint32_t kD32S8 = 260, kS8 = 253, kSide = 64;

using Method = kernel_model::Method;

std::vector<Method> methods(const std::vector<uint32_t> &words)
{
    std::vector<Method> out;
    kernel_model::forEachPushMethod(words.data(), words.size(), [&](uint32_t subc, uint32_t m, uint32_t v) {
        out.push_back({subc, m, v});
    });
    return out;
}

// A call of one of gm20b::mme's draw macros, the form gm20b::RenderEncoder::draw takes
bool drawMacro(uint32_t method)
{
    const uint32_t first = NVB197_CALL_MME_MACRO(0), last = NVB197_CALL_MME_MACRO(127);
    return method >= first && method <= last && (method - first) % 8 == 0 &&
           gm20b::mme::countedAsDraw((method - first) / 8);
}

// What the methods bind and move, in order: each colour target 0 address, copy engine offsets and draw
struct Event {
    enum Kind {
        Target,
        Copy,
        Draw,
        TiledCache
    } kind;

    uint64_t a = 0, b = 0;  // Target: its address; Copy: from, to; TiledCache: enabled
};

std::vector<Event> events(const std::vector<Method> &m)
{
    std::vector<Event> out;
    uint32_t hi[2] = {}, ctHi = 0, length = 0;
    uint64_t in = 0, outVa = 0;
    for (const Method &x : m) {
        if (x.subc == gm20b::SUBC_COPY) {
            if (x.method == NVB0B5_OFFSET_IN_UPPER)
                hi[0] = x.value;
            else if (x.method == NVB0B5_OFFSET_IN_LOWER)
                in = uint64_t(hi[0]) << 32 | x.value;
            else if (x.method == NVB0B5_OFFSET_OUT_UPPER)
                hi[1] = x.value;
            else if (x.method == NVB0B5_OFFSET_OUT_LOWER)
                outVa = uint64_t(hi[1]) << 32 | x.value;
            else if (x.method == NVB0B5_LINE_LENGTH_IN)
                length = x.value;
            else if (x.method == NVB0B5_LAUNCH_DMA && length)
                out.push_back({Event::Copy, in, outVa});
            continue;
        }
        if (x.subc != gm20b::SUBC_3D)
            continue;
        if (x.method == NVB197_SET_COLOR_TARGET_A(0))
            ctHi = x.value;
        else if (x.method == NVB197_SET_COLOR_TARGET_B(0))
            out.push_back({Event::Target, uint64_t(ctHi) << 32 | x.value});
        else if (x.method == NVB197_BEGIN || drawMacro(x.method))
            out.push_back({Event::Draw});
        else if (x.method == SWITCH_NVB197_SET_TILED_CACHE_ENABLE)
            out.push_back({Event::TiledCache, x.value});
    }
    return out;
}

class DeviceZetaColour : public harness::DeviceTest {
protected:
    void SetUp() override
    {
        kernel_model::model = {};
        kernel_model::model.infoFlags = TegraGM20BInfoTiledCache;
        std::string err;
        ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, err, gm20b::Device::Role::Client)) << err;
        for (uint32_t format : {kD32S8, kS8})
            for (uint32_t samples : {1u, 4u})
                ASSERT_NE(state(format, samples, StencilSample::Zero), nullptr) << format << " " << samples;
        ASSERT_NE(state(kD32S8, 4u, StencilSample::LeastDepth), nullptr);
    }

    // The pack's state of the route into `format` from `samples` samples, its write mask the pack line's
    gm20b::Pipeline *state(uint32_t format, uint32_t samples, StencilSample pick)
    {
        const char *name = gm20b::stencilColourState(format, samples, pick);
        gm20b::RuntimeRecord r;
        r.keyString = std::string("samples=1 c0=") + std::to_string(gm20b::zetaColourFormat(format)) + " ds=0/0 ";
        for (gm20b::CapturedProgram &p : r.programs) {
            p.image.assign(80 + 64, 0);
            p.gprs = 8;
        }
        r.programs[1].id = name;
        r.pipeline.keyHash = gm20b::Pack::fnv(name, strlen(name));
        r.blob = {0x1a00, format == kD32S8 && samples > 1 ? 0x10u : 0x1111u};
        std::string why;
        return dev.addRecord(r, false, why);
    }

    gm20b::Texture zeta(uint32_t format, uint32_t samples)
    {
        gm20b::Texture t;
        EXPECT_TRUE(samples > 1 ? dev.createOwnedZeta(kSide, kSide, format, samples, t)
                                : dev.createOwnedZeta(kSide, kSide, format, 1, true, t))
            << format << " " << samples;
        return t;
    }

    // The events of one command buffer whose stencil plane into `into` is `write`'s; empty where it was refused
    template <class Write> std::vector<Event> plane(Write write, std::string *why)
    {
        gm20b::CommandBuffer *cb = dev.begin();
        if (!cb)
            return {};
        const char *refused = nullptr;
        uint32_t seqno = 0;
        if (!write(*cb, &refused) || !cb->commit(seqno)) {
            cb->abandon();
            *why = refused ? refused : "not committed";
            return {};
        }
        return events(methods(kernel_model::model.jobs.back().words));
    }

    template <class Source> std::vector<Event> turnCopy(gm20b::Texture &into, Source &from, std::string *why)
    {
        gm20b::Rotation r;
        r.turn = 1;
        r.width = r.height = kSide;
        const gm20b::TurnMap map = gm20b::within(gm20b::frameToPlane(r), {0, 0, kSide, kSide});
        return plane(
            [&](gm20b::CommandBuffer &cb, const char **refused) {
                return cb.zetaColourTakes(into, from, StencilSample::Zero) && cb.turnCopy(into, from, map, refused);
            },
            why);
    }

    std::vector<Event> resolve(gm20b::Texture &into, gm20b::Texture &from, std::string *why,
                               StencilSample pick = StencilSample::Zero)
    {
        return plane(
            [&](gm20b::CommandBuffer &cb, const char **refused) {
                return cb.stencilResolve(into, from, pick, kSide, kSide, refused);
            },
            why);
    }
};

// The draw binds a colour target off the zeta's pages, filled from the zeta by the copy engine before it and copied back
// into the zeta after it
void expectPoolImage(const std::vector<Event> &ev, uint64_t zeta, const char *what)
{
    size_t draw = ev.size();
    for (size_t i = 0; i < ev.size(); i++) {
        if (ev[i].kind == Event::Target)
            EXPECT_NE(ev[i].a, zeta) << what << ": a colour target over the zeta's pages";
        if (ev[i].kind == Event::Draw && draw == ev.size())
            draw = i;
    }
    ASSERT_LT(draw, ev.size()) << what << ": no draw";
    uint64_t target = 0;
    for (size_t i = 0; i < draw; i++)
        if (ev[i].kind == Event::Target)
            target = ev[i].a;
    bool filled = false, stored = false;
    for (size_t i = 0; i < ev.size(); i++)
        if (ev[i].kind == Event::Copy) {
            filled |= i < draw && ev[i].a == zeta && ev[i].b == target;
            stored |= i > draw && ev[i].a == target && ev[i].b == zeta;
        }
    EXPECT_TRUE(filled) << what << ": the pool image is not filled from the zeta before the draw";
    EXPECT_TRUE(stored) << what << ": the pool image is not copied back into the zeta after the draw";
}

TEST_F(DeviceZetaColour, ATurnCopyRendersThroughAPoolImageTheCopyEngineMoves)
{
    for (uint32_t format : {kD32S8, kS8}) {
        gm20b::Texture from = zeta(format, 1), into = zeta(format, 1);
        std::string why;
        const std::vector<Event> ev = turnCopy(into, from, &why);
        ASSERT_FALSE(ev.empty()) << format << ": " << why;
        expectPoolImage(ev, into.va, format == kS8 ? "s8 turn copy" : "d32s8 turn copy");
    }
}

TEST_F(DeviceZetaColour, APreparedSourceKeepsTheOwnersTurnCopyCommandsAndHeader)
{
    const auto normalized = [](const std::vector<Event> &ev) {
        uint64_t scratch = 0;
        for (const Event &e : ev)
            if (e.kind == Event::Target && e.a)
                scratch = e.a;
        std::vector<std::array<uint64_t, 3>> out;
        for (const Event &e : ev)
            out.push_back({uint64_t(e.kind), e.a == scratch ? UINT64_MAX : e.a, e.b == scratch ? UINT64_MAX : e.b});
        return out;
    };
    for (uint32_t format : {kD32S8, kS8}) {
        SCOPED_TRACE(format);
        gm20b::Texture from, into = zeta(format, 1);
        ASSERT_TRUE(dev.createOwnedZeta(kSide, kSide, format, 1, false, from));
        std::string why;
        const std::vector<Event> owned = turnCopy(into, from, &why);
        ASSERT_FALSE(owned.empty()) << why;
        const uint32_t tic = from.tic;
        ASSERT_NE(tic, 0u);
        const auto header = gm20b::DeviceHarness::header(dev, tic);
        const gm20b::Texture prepared = from;
        const std::vector<Event> ready = turnCopy(into, prepared, &why);
        ASSERT_FALSE(ready.empty()) << why;
        expectPoolImage(owned, into.va, "owned source");
        expectPoolImage(ready, into.va, "prepared source");
        EXPECT_EQ(normalized(owned), normalized(ready));
        EXPECT_EQ(from.tic, tic);
        EXPECT_EQ(prepared.tic, tic);
        EXPECT_EQ(gm20b::DeviceHarness::header(dev, tic), header);
        dev.destroyTexture(from);
        EXPECT_EQ(gm20b::DeviceHarness::header(dev, tic), gm20b::DeviceHarness::header(dev, 0));
        dev.destroyTexture(into);
    }
}

TEST_F(DeviceZetaColour, ADepthPickedStencilResolveRendersThroughAPoolImageEvenWhenCompressed)
{
    for (const bool compressed : {false, true}) {
        gm20b::Texture from = zeta(kD32S8, 4), into = zeta(kD32S8, 1);
        into.comptags = compressed;
        std::string why;
        const std::vector<Event> ev = resolve(into, from, &why, StencilSample::LeastDepth);
        ASSERT_FALSE(ev.empty()) << compressed << ": " << why;
        expectPoolImage(ev, into.va, compressed ? "compressed d32s8 min resolve" : "d32s8 min resolve");
    }
}

TEST_F(DeviceZetaColour, AFixedSampleStencilResolveRunsOnTheCopyEngineWithZeroDraws)
{
    const struct {
        uint32_t fromFormat, intoFormat, samples;
        StencilSample pick;
        size_t expectedCopies;
    } cases[] = {
        {kD32S8, kD32S8, 2, StencilSample::Zero, 1}, {kD32S8, kD32S8, 2, StencilSample::Last, 1},
        {kS8, kS8, 2, StencilSample::Zero, 1},       {kS8, kS8, 2, StencilSample::Last, 1},
        {kD32S8, kS8, 2, StencilSample::Zero, 2},    {kD32S8, kD32S8, 4, StencilSample::Zero, 2},
        {kD32S8, kD32S8, 4, StencilSample::Last, 2}, {kS8, kS8, 4, StencilSample::Zero, 2},
        {kD32S8, kS8, 4, StencilSample::Zero, 2},    {kD32S8, kS8, 4, StencilSample::Last, 2},
    };

    for (const auto &c : cases) {
        gm20b::Texture from = zeta(c.fromFormat, c.samples), into = zeta(c.intoFormat, 1);
        std::string why;
        const std::vector<Event> ev = resolve(into, from, &why, c.pick);
        ASSERT_FALSE(ev.empty()) << c.fromFormat << "->" << c.intoFormat << " " << c.samples << "x: " << why;
        std::vector<Event> copies;
        for (const Event &e : ev) {
            EXPECT_NE(e.kind, Event::Draw) << "CE stencil resolve must emit zero 3D draws";
            EXPECT_NE(e.kind, Event::Target) << "CE stencil resolve must bind zero 3D targets";
            if (e.kind == Event::Copy)
                copies.push_back(e);
        }
        ASSERT_EQ(copies.size(), c.expectedCopies) << c.fromFormat << "->" << c.intoFormat << " " << c.samples << "x";
        EXPECT_EQ(copies.front().a, from.va);
        EXPECT_EQ(copies.back().b, into.va);
    }
}

// hw_test_app's comparison arm takes the eight draws, the route's state at hand
TEST_F(DeviceZetaColour, TheComparisonArmTakesTheEightDraws)
{
    gm20b::Texture from = zeta(kD32S8, 1), into = zeta(kD32S8, 1);
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    EXPECT_TRUE(cb->zetaColourTakes(into, from, StencilSample::Zero));
    dev.probeStencilBits = true;
    EXPECT_FALSE(cb->zetaColourTakes(into, from, StencilSample::Zero));
    cb->abandon();
}

// hw_test_app's direct arm: the zeta's own pages the colour target, the tiled cache off around the draw alone
TEST_F(DeviceZetaColour, TheDirectArmDrawsOverTheZetaUntiled)
{
    dev.probeZetaDirect = true;
    gm20b::Texture from = zeta(kD32S8, 1), into = zeta(kD32S8, 1);
    std::string why;
    const std::vector<Event> ev = turnCopy(into, from, &why);
    ASSERT_FALSE(ev.empty()) << why;
    size_t draws = 0;
    int64_t tiled = -1;
    uint64_t target = 0;
    for (const Event &e : ev) {
        if (e.kind == Event::Target)
            target = e.a;
        if (e.kind == Event::Copy)
            EXPECT_TRUE(e.a != into.va && e.b != into.va) << "a copy of the zeta in the direct arm";
        if (e.kind == Event::TiledCache)
            tiled = int64_t(e.a);
        if (e.kind == Event::Draw) {
            draws++;
            EXPECT_EQ(target, into.va);
            EXPECT_EQ(tiled, 0) << "the tiled cache on at the draw";
        }
    }
    EXPECT_EQ(draws, 1u);
    EXPECT_EQ(tiled, 1) << "the tiled cache left off after the draw";
}

}  // namespace
