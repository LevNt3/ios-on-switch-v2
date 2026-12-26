// SPDX-License-Identifier: MIT
#include "../plan_cache.h"
#include "../plan_template.h"
#include "fixtures.h"
#include "kits/SwitchGM20BEmit/test/method_checks.h"

#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include <vector>

namespace gm20b::plan::test {
namespace {

struct FrameStorage {
    Recording recording;
    std::vector<ResourceBinding> resources;
    std::vector<RunBinding> runs;
    std::vector<ViewportRect> viewports;
    std::vector<PassRect> scissors;
    std::vector<PassRect> clearRects;
    uint64_t rootVa = 0;

    TemplateParams params(bool withViewports = true, bool withScissors = true, bool withClearRects = true) const
    {
        TemplateParams p;
        p.recording = &recording;
        p.resources = resources.data();
        p.resourceCount = resources.size();
        p.runs = runs.data();
        p.runCount = runs.size();
        if (withViewports && !viewports.empty()) {
            p.viewports = viewports.data();
            p.viewportCount = viewports.size();
        }
        if (withScissors && !scissors.empty()) {
            p.scissors = scissors.data();
            p.scissorCount = scissors.size();
        }
        if (withClearRects && !clearRects.empty()) {
            p.clearRects = clearRects.data();
            p.clearRectCount = clearRects.size();
        }
        p.rootVa = rootVa;
        return p;
    }
};

FrameStorage makeFrame(Recording base, uint32_t seed, size_t runCount)
{
    FrameStorage f;
    f.recording = std::move(base);
    f.rootVa = (0x10ull + (seed % 7)) << 32 | (0x00200000ull + uint64_t(seed) * 0x1000ull);
    f.resources.resize(f.recording.resources.size());
    for (size_t i = 0; i < f.resources.size(); ++i) {
        const uint64_t hi = (0x20ull + ((seed + i) & 0x3full)) << 32;
        const uint64_t lo = ((0x00100000ull + i * 0x40000ull + uint64_t(seed) * 0x1000ull) & 0xfffff000ull);
        f.resources[i].va = hi | lo;
    }
    for (size_t i = 0; i < f.recording.passes.size(); ++i) {
        PassDesc &p = f.recording.passes[i];
        for (uint32_t j = 0; j < 8; ++j) {
            if (p.color[j].texture != kNone && p.color[j].load == Load::Clear) {
                p.color[j].clear = {
                    0.05f * float((seed + j) % 19) - 0.2f,
                    0.125f * float((seed * 3 + i) % 9),
                    0.03125f * float((seed * 5 + j) % 31),
                    1.0f - 0.01f * float(seed % 10),
                };
            }
        }
        const uint16_t maxW = uint16_t(std::min(p.width, 65535u));
        const uint16_t maxH = uint16_t(std::min(p.height, 65535u));
        const uint16_t x0 = maxW > 16 ? uint16_t((seed * 3 + i) % (maxW / 4)) : 0;
        const uint16_t y0 = maxH > 16 ? uint16_t((seed * 5 + i) % (maxH / 4)) : 0;
        f.clearRects.push_back({x0, maxW, y0, maxH});
    }
    for (size_t i = 0; i < f.recording.bindings.size(); ++i) {
        Binding &b = f.recording.bindings[i];
        if (b.resource != kNone && (b.path == Path::Constant || b.path == Path::Vertex)) {
            const uint64_t maxOff = f.recording.resources[b.resource].bytes;
            const uint64_t off = (uint64_t(seed + i) * 256ull) % (maxOff > 256 ? maxOff - 256 : 256);
            b.offset = off & ~255ull;
        }
    }
    for (size_t i = 0; i < f.recording.draws.size(); ++i) {
        Draw &d = f.recording.draws[i];
        d.first = uint32_t((seed * 7 + i * 3) % 128);
        d.count = uint32_t(3 + ((seed * 11 + i * 5) % 96));
        d.instances = uint32_t(1 + ((seed + i) % 4));
        d.baseInstance = uint32_t((seed * 13 + i) % 17);
        if (d.indexSize) {
            d.baseVertex = int32_t((seed + i) % 2 ? int32_t(seed + i) : -int32_t(seed + i + 1));
            d.indexOffset = uint64_t((seed + i) % 16) * d.indexSize;
        }
    }
    f.runs.resize(runCount);
    f.viewports.resize(runCount);
    f.scissors.resize(runCount);
    for (size_t i = 0; i < runCount; ++i) {
        const uint64_t hi = (0x80ull + ((seed + i) & 0x1full)) << 32;
        const uint64_t lo = (0x04000000ull + (seed * 0x200ull + i * 0x400ull)) & 0xffffff00ull;
        f.runs[i].setVa = hi | lo;
        f.runs[i].setBytes = (seed + i) % 2 ? 512u : 256u;
        f.runs[i].cbufOffset = 0x38u + uint32_t(((seed + i) % 8) * 16u);

        const float w = 64.0f + float((seed * 17 + i * 13) % 600);
        const float h = 32.0f + float((seed * 19 + i * 11) % 300);
        f.viewports[i] = {{0.5f * w, -0.5f * h, 1.0f},
                          {0.5f * w + float(seed % 7), 0.5f * h + float(i % 5), 0.0f},
                          uint16_t(seed % 16),
                          uint16_t(w),
                          uint16_t(i % 16),
                          uint16_t(h)};
        const uint16_t sx0 = uint16_t((seed * 3 + i) % 32);
        const uint16_t sy0 = uint16_t((seed * 5 + i) % 32);
        f.scissors[i] = {sx0, uint16_t(sx0 + 32 + ((seed + i) % 256)), sy0, uint16_t(sy0 + 24 + ((seed + i) % 180))};
    }
    return f;
}

TEST(PlanTemplate, LifecycleCompilesOnHit2AndReplaysOnHit3)
{
    PlanCache cache;
    const Caps caps = chipCaps();
    const Recording base = glassFrame1();

    const Plan &miss = cache.get(base, caps, Answers{});
    EXPECT_EQ(miss.hitCount, 0u);
    EXPECT_FALSE(miss.compiled.attempted);
    EXPECT_FALSE(miss.compiled.ready());
    EXPECT_EQ(cache.templateCompiles(), 0u);

    const FrameStorage f0 = makeFrame(base, 1, miss.built.graph.runs.size());
    std::vector<uint32_t> buf(4096);
    bool usedTemplate = true;
    const size_t n0 = emitPlan(miss, f0.params(), buf.data(), buf.size(), &usedTemplate);
    EXPECT_GT(n0, 0u);
    EXPECT_FALSE(usedTemplate);

    const Plan &hit1 = cache.get(base, caps, Answers{});
    EXPECT_EQ(&hit1, &miss);
    EXPECT_EQ(hit1.hitCount, 1u);
    EXPECT_FALSE(hit1.compiled.attempted);
    EXPECT_EQ(cache.templateCompiles(), 0u);

    const size_t n1 = emitPlan(hit1, f0.params(), buf.data(), buf.size(), &usedTemplate);
    EXPECT_EQ(n1, n0);
    EXPECT_FALSE(usedTemplate);

    const Plan &hit2 = cache.get(base, caps, Answers{});
    EXPECT_EQ(&hit2, &miss);
    EXPECT_EQ(hit2.hitCount, kTemplateCompileHits);
    EXPECT_TRUE(hit2.compiled.attempted);
    EXPECT_TRUE(hit2.compiled.ready());
    EXPECT_GT(hit2.compiled.words.size(), 0u);
    EXPECT_GT(hit2.compiled.relocs.size(), 0u);
    EXPECT_EQ(cache.templateCompiles(), 1u);

    const size_t n2 = emitPlan(hit2, f0.params(), buf.data(), buf.size(), &usedTemplate);
    EXPECT_EQ(n2, n0);
    EXPECT_FALSE(usedTemplate);

    const Plan &hit3 = cache.get(base, caps, Answers{});
    EXPECT_EQ(&hit3, &miss);
    EXPECT_EQ(hit3.hitCount, kTemplateReplayHits);
    EXPECT_EQ(cache.templateCompiles(), 1u);

    std::vector<uint32_t> replayed(4096);
    const size_t n3 = emitPlan(hit3, f0.params(), replayed.data(), replayed.size(), &usedTemplate);
    EXPECT_TRUE(usedTemplate);
    ASSERT_EQ(n3, n0);
    buf.resize(n0);
    replayed.resize(n3);
    EXPECT_EQ(replayed, buf);
    EXPECT_TRUE(switch_gm20b_test::expectPushMethods(replayed.data(), replayed.size()));
}

TEST(PlanTemplate, ReplayMatchesFullLoweringBitForBitAcrossFixturesAndVaryingParams)
{
    const Caps caps = chipCaps(kProvenOnChip);
    for (const Recording &fixture : {glassFrame0(), glassFrame1(), scrollFrame(true), scrollFrame(false)}) {
        PlanCache cache;
        const Plan *plan = nullptr;
        for (uint32_t call = 0; call <= kTemplateReplayHits; ++call)
            plan = &cache.get(fixture, caps, Answers{});
        ASSERT_NE(plan, nullptr);
        ASSERT_TRUE(plan->compiled.ready());
        ASSERT_EQ(plan->hitCount, kTemplateReplayHits);

        const size_t cap = plan->compiled.words.size() + 64;
        std::vector<uint32_t> full(cap), fast(cap);

        for (uint32_t seed = 0; seed < 12; ++seed) {
            const FrameStorage frame = makeFrame(fixture, seed, plan->built.graph.runs.size());
            const bool customVp = (seed % 3) != 0;
            const bool customSc = (seed % 2) == 0;
            const bool customClear = (seed % 4) != 0;
            const TemplateParams params = frame.params(customVp, customSc, customClear);

            const Plan &hit = cache.get(frame.recording, caps, Answers{});
            ASSERT_EQ(&hit, plan) << "varying runtime params must hit the same structural plan";

            const size_t fullCount = lowerPushbuffer(hit, params, full.data(), full.size());
            bool usedTemplate = false;
            const size_t fastCount = emitPlan(hit, params, fast.data(), fast.size(), &usedTemplate);
            ASSERT_TRUE(usedTemplate);
            ASSERT_EQ(fastCount, fullCount);
            ASSERT_GT(fullCount, 0u);
            for (size_t w = 0; w < fullCount; ++w)
                ASSERT_EQ(fast[w], full[w]) << "seed=" << seed << " word=" << w;
            EXPECT_TRUE(switch_gm20b_test::expectPushMethods(fast.data(), fastCount));
        }
    }
}

TEST(PlanTemplate, CoversAllRelocKindsIndividually)
{
    Rec rec;
    const uint32_t rt = rec.texture(80, 640, 360, ResourceFacts::Rendered);
    const uint32_t vb = rec.buffer(4096);
    const uint32_t ub = rec.buffer(2048);
    const uint32_t ib = rec.buffer(1024);
    const uint32_t prog = rec.program(caState(0x4242, {80}));
    const uint32_t st = rec.state(prog, {vertices(vb), constants(ub, 0, 1), constants(ub, 1, 2)});
    rec.render(pass({colour(rt, Load::Clear, Store::Store)}, 640, 360));
    rec.draw(st, 12, 2, ib);
    rec.draw(st, 6, 0);
    rec.end();

    PlanCache cache;
    const Caps caps = chipCaps();
    const Plan *p = nullptr;
    for (uint32_t i = 0; i <= kTemplateReplayHits; ++i)
        p = &cache.get(rec.r, caps, Answers{});
    ASSERT_TRUE(p->compiled.ready());

    const FrameStorage a = makeFrame(rec.r, 1, p->built.graph.runs.size());
    FrameStorage b = makeFrame(rec.r, 2, p->built.graph.runs.size());
    b.recording.draws[0].baseVertex = -37;
    b.recording.draws[0].instances = 5;
    b.recording.draws[1].first = 99;
    b.recording.draws[1].count = 33;
    b.recording.draws[1].baseInstance = 7;

    std::vector<uint32_t> fullA(p->compiled.words.size()), fastA(p->compiled.words.size());
    std::vector<uint32_t> fullB(p->compiled.words.size()), fastB(p->compiled.words.size());
    ASSERT_EQ(lowerPushbuffer(*p, a.params(), fullA.data(), fullA.size()), fullA.size());
    ASSERT_EQ(replayTemplate(p->compiled, a.params(), fastA.data(), fastA.size()), fastA.size());
    ASSERT_EQ(lowerPushbuffer(*p, b.params(), fullB.data(), fullB.size()), fullB.size());
    ASSERT_EQ(replayTemplate(p->compiled, b.params(), fastB.data(), fastB.size()), fastB.size());

    EXPECT_EQ(fastA, fullA);
    EXPECT_EQ(fastB, fullB);
    EXPECT_NE(fastA, fastB);
    EXPECT_TRUE(switch_gm20b_test::expectPushMethods(fastA.data(), fastA.size()));
    EXPECT_TRUE(switch_gm20b_test::expectPushMethods(fastB.data(), fastB.size()));
}

TEST(PlanTemplate, CacheEvictionDropsTemplateAndRecompilesAfterReinsertion)
{
    PlanCache cache(1);
    const Caps caps = chipCaps();
    const Recording frameA = glassFrame1();
    const Recording frameB = scrollFrame();

    for (uint32_t i = 0; i <= kTemplateReplayHits; ++i)
        cache.get(frameA, caps, Answers{});
    EXPECT_EQ(cache.templateCompiles(), 1u);

    const Plan &evictor = cache.get(frameB, caps, Answers{});
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(evictor.hitCount, 0u);
    EXPECT_FALSE(evictor.compiled.ready());

    const Plan &re0 = cache.get(frameA, caps, Answers{});
    EXPECT_EQ(re0.hitCount, 0u);
    EXPECT_FALSE(re0.compiled.attempted);
    EXPECT_EQ(cache.get(frameA, caps, Answers{}).hitCount, 1u);
    EXPECT_FALSE(re0.compiled.attempted);
    const Plan &re2 = cache.get(frameA, caps, Answers{});
    EXPECT_EQ(re2.hitCount, kTemplateCompileHits);
    EXPECT_TRUE(re2.compiled.ready());
    EXPECT_EQ(cache.templateCompiles(), 2u);

    const Plan &re3 = cache.get(frameA, caps, Answers{});
    const FrameStorage f = makeFrame(frameA, 9, re3.built.graph.runs.size());
    std::vector<uint32_t> full(re3.compiled.words.size()), fast(re3.compiled.words.size());
    bool usedTemplate = false;
    ASSERT_EQ(lowerPushbuffer(re3, f.params(), full.data(), full.size()), full.size());
    ASSERT_EQ(emitPlan(re3, f.params(), fast.data(), fast.size(), &usedTemplate), fast.size());
    EXPECT_TRUE(usedTemplate);
    EXPECT_EQ(fast, full);
}

TEST(PlanTemplate, IneligiblePlansNeverCompileAndFallbackCleanly)
{
    const Caps caps = chipCaps();
    Rec indirectRec;
    const uint32_t rt = indirectRec.texture(80, 128, 128, ResourceFacts::Rendered);
    const uint32_t args = indirectRec.buffer(256);
    indirectRec.render(pass({colour(rt, Load::Clear, Store::Store)}, 128, 128));
    indirectRec.drawIndirect(indirectRec.state(indirectRec.program(caState(0x99, {80})), {}), args);
    indirectRec.end();

    for (const Recording &r : {mixedFrame(), glassFrame0Compute(), indirectRec.r}) {
        PlanCache cache;
        const Plan *p = nullptr;
        for (uint32_t i = 0; i <= kTemplateReplayHits + 2; ++i)
            p = &cache.get(r, caps, Answers{});
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(p->finding.plannable());
        EXPECT_TRUE(p->compiled.attempted);
        EXPECT_FALSE(p->compiled.eligible);
        EXPECT_FALSE(p->compiled.ready());
        EXPECT_TRUE(p->compiled.words.empty());
        EXPECT_TRUE(p->compiled.relocs.empty());
        EXPECT_EQ(cache.templateCompiles(), 0u);

        std::array<uint32_t, 64> out{};
        TemplateParams params;
        params.recording = &r;
        bool usedTemplate = true;
        EXPECT_EQ(emitPlan(*p, params, out.data(), out.size(), &usedTemplate), 0u);
        EXPECT_FALSE(usedTemplate);
        EXPECT_EQ(replayTemplate(p->compiled, params, out.data(), out.size()), 0u);
    }

    Recording bad = mixedFrame();
    bad.transfers[1].destinationOffset = 250;
    PlanCache cache;
    const Plan *p = nullptr;
    for (uint32_t i = 0; i <= kTemplateReplayHits; ++i)
        p = &cache.get(bad, caps, Answers{});
    EXPECT_FALSE(p->finding.plannable());
    EXPECT_TRUE(p->compiled.attempted);
    EXPECT_FALSE(p->compiled.ready());
}

TEST(PlanTemplate, ShortOutputBufferFailsSafelyWithoutOverrun)
{
    PlanCache cache;
    const Caps caps = chipCaps();
    const Recording base = glassFrame1();
    const Plan *p = nullptr;
    for (uint32_t i = 0; i <= kTemplateReplayHits; ++i)
        p = &cache.get(base, caps, Answers{});
    ASSERT_TRUE(p->compiled.ready());
    static_assert(noexcept(replayTemplate(p->compiled, TemplateParams{}, nullptr, 0)),
                  "replayTemplate must be noexcept and allocation-free");
    const FrameStorage f = makeFrame(base, 3, p->built.graph.runs.size());
    const size_t shortCap = p->compiled.words.size() - 1;
    std::vector<uint32_t> buf(shortCap + 4, 0xdeadbeefu);
    EXPECT_EQ(replayTemplate(p->compiled, f.params(), buf.data(), shortCap), 0u);
    for (uint32_t w : buf)
        EXPECT_EQ(w, 0xdeadbeefu);
    EXPECT_EQ(lowerPushbuffer(*p, f.params(), buf.data(), shortCap), 0u);
    for (size_t i = shortCap; i < buf.size(); ++i)
        EXPECT_EQ(buf[i], 0xdeadbeefu);
}

}  // namespace
}  // namespace gm20b::plan::test
