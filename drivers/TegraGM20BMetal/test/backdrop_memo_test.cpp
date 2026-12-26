// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "../backdrop_memo.h"
#include "../plan/plan_fusion.h"
#include "../plan/plan_recording.h"

namespace {

using namespace gm20b;

Texture makeTexture(uint64_t va, uint32_t w, uint32_t h, uint32_t fmt = 80, Import *imp = nullptr)
{
    Texture t;
    t.va = va;
    t.width = w;
    t.height = h;
    t.format = fmt;
    t.bpp = fmt == 115 ? 8 : 4;
    t.pitch = ((w * t.bpp + 63u) & ~63u);
    t.blockLinear = true;
    t.blockHeight = 4;
    t.import = imp;
    return t;
}

BackdropMemoKey makeKey(const Texture &src, uint64_t srcId, uint64_t pipelineHash, const void *uniforms,
                        size_t uniformBytes, uint32_t dstW = 360, uint32_t dstH = 640, uint32_t dstFmt = 80,
                        uint64_t ownerWriteGen = 0, uint32_t surfaceSeed = 0, uint64_t nativeGen = 0,
                        uint64_t channelGen = 1)
{
    BackdropMemoKey k;
    k.channelGen = channelGen;
    k.pipelineHash = pipelineHash;
    k.sourceCount = 1;
    k.sources[0] = makeBackdropSourceStamp(src, srcId, ownerWriteGen, surfaceSeed, nativeGen);
    k.srcCrop = {0, 0, src.width, src.height};
    k.dstWidth = dstW;
    k.dstHeight = dstH;
    k.dstFormat = dstFmt;
    BackdropUniformHasher hasher;
    if (uniforms && uniformBytes)
        hasher.feed(0, uniforms, uniformBytes);
    hasher.finalize(k.uniformHashLo, k.uniformHashHi, k.uniformBytes);
    return k;
}

BackdropMemoResult makeResult(const Texture &dst, uint64_t dstId, uint64_t ownerWriteGen = 0, uint32_t surfaceSeed = 0,
                              uint64_t nativeGen = 0, bool retainable = true)
{
    BackdropMemoResult r;
    r.textureId = dstId;
    r.va = dst.va;
    r.writeGen = dst.readWriteGeneration() + ownerWriteGen;
    r.importWriteGen = dst.import ? dst.import->readWriteGeneration() : 0;
    r.nativeGen = nativeGen ? nativeGen : dst.nativeGeneration;
    r.surfaceSeed = surfaceSeed;
    r.width = dst.width;
    r.height = dst.height;
    r.format = dst.format;
    r.blockHeight = dst.blockHeight;
    r.blockLinear = dst.blockLinear;
    r.comptags = dst.comptags;
    r.retainableForCopy = retainable;
    return r;
}

struct LiveCheck {
    const Texture *tex = nullptr;
    uint64_t id = 0;
    uint64_t ownerGen = 0;
    uint32_t seed = 0;
    uint64_t nativeGen = 0;
    bool alive = true;
};

bool validateLive(const BackdropMemoResult &cand, void *ctx)
{
    const auto *lc = static_cast<const LiveCheck *>(ctx);
    if (!lc || !lc->alive || !lc->tex)
        return false;
    const BackdropSourceStamp live = makeBackdropSourceStamp(*lc->tex, lc->id, lc->ownerGen, lc->seed, lc->nativeGen);
    return cand.matchesLive(live);
}

TEST(BackdropMemo, ExactHitMissAndInPlaceVsCopy)
{
    setBackdropMemoEnabledForTest(true);
    BackdropMemoCache cache;
    const Texture src = makeTexture(0x10000000ull, 720, 1280);
    const Texture dst = makeTexture(0x20000000ull, 360, 640);
    const float uniforms[4] = {1.0f, 0.5f, 12.0f, 0.25f};

    const BackdropMemoKey key = makeKey(src, 101, 0xabcdef01ull, uniforms, sizeof(uniforms));
    const BackdropMemoResult res = makeResult(dst, 202);

    BackdropMemoHit hit;
    EXPECT_FALSE(cache.lookup(key, 202, nullptr, nullptr, hit));
    ASSERT_TRUE(cache.store(key, res));
    EXPECT_EQ(cache.liveCount(), 1u);

    LiveCheck live = {&dst, 202, 0, 0, 0, true};
    ASSERT_TRUE(cache.lookup(key, 202, validateLive, &live, hit));
    EXPECT_TRUE(hit.inPlace);
    EXPECT_EQ(hit.result.textureId, 202u);

    // Different target texture with identical source+uniforms hits as a cross-texture copy candidate.
    ASSERT_TRUE(cache.lookup(key, 303, validateLive, &live, hit));
    EXPECT_FALSE(hit.inPlace);
    EXPECT_EQ(hit.result.textureId, 202u);

    // Crop, dst dims, dst format, pipelineHash, and channelGen mismatches must miss.
    BackdropMemoKey diffCrop = key;
    diffCrop.srcCrop.x = 16;
    EXPECT_FALSE(cache.lookup(diffCrop, 202, validateLive, &live, hit));

    BackdropMemoKey diffDim = key;
    diffDim.dstWidth = 362;
    EXPECT_FALSE(cache.lookup(diffDim, 202, validateLive, &live, hit));

    BackdropMemoKey diffFmt = key;
    diffFmt.dstFormat = 115;
    EXPECT_FALSE(cache.lookup(diffFmt, 202, validateLive, &live, hit));

    BackdropMemoKey diffPipe = key;
    diffPipe.pipelineHash ^= 1ull;
    EXPECT_FALSE(cache.lookup(diffPipe, 202, validateLive, &live, hit));

    BackdropMemoKey diffChan = key;
    diffChan.channelGen = 2;
    EXPECT_FALSE(cache.lookup(diffChan, 202, validateLive, &live, hit));
}

TEST(BackdropMemo, InstantInvalidationOnAnySourceWrite)
{
    setBackdropMemoEnabledForTest(true);
    BackdropMemoCache cache;
    Import imp;
    Texture src = makeTexture(0x10000000ull, 720, 1280, 80, &imp);
    Texture aliasSrc = makeTexture(0x10000000ull, 720, 1280, 80, &imp);
    const Texture dst = makeTexture(0x20000000ull, 360, 640);
    const uint32_t uniforms[4] = {10, 20, 30, 40};

    const BackdropMemoKey k0 = makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms));
    ASSERT_TRUE(cache.store(k0, makeResult(dst, 20)));

    BackdropMemoHit hit;
    ASSERT_TRUE(cache.lookup(k0, 20, nullptr, nullptr, hit));

    // Direct write to source texture bumps texture writeGeneration -> immediate miss.
    src.noteWrite();
    const BackdropMemoKey kAfterTexWrite = makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms));
    EXPECT_FALSE(cache.lookup(kAfterTexWrite, 20, nullptr, nullptr, hit));

    // Store fresh entry, then write through an aliased texture sharing the same Import -> bumps Import writeGeneration.
    ASSERT_TRUE(cache.store(kAfterTexWrite, makeResult(dst, 20)));
    ASSERT_TRUE(cache.lookup(kAfterTexWrite, 20, nullptr, nullptr, hit));
    aliasSrc.noteWrite();
    const BackdropMemoKey kAfterAliasWrite = makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms));
    EXPECT_FALSE(cache.lookup(kAfterAliasWrite, 20, nullptr, nullptr, hit));

    // Owner write gen, IOSurface seed, and nativeGen changes must each invalidate.
    ASSERT_TRUE(cache.store(kAfterAliasWrite, makeResult(dst, 20)));
    EXPECT_FALSE(cache.lookup(makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms), 360, 640, 80, 1, 0, 0), 20,
                              nullptr, nullptr, hit));
    EXPECT_FALSE(cache.lookup(makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms), 360, 640, 80, 0, 1, 0), 20,
                              nullptr, nullptr, hit));
    EXPECT_FALSE(cache.lookup(makeKey(src, 10, 0x1111ull, uniforms, sizeof(uniforms), 360, 640, 80, 0, 0, 2), 20,
                              nullptr, nullptr, hit));
}

TEST(BackdropMemo, UniformSingleBitAndSlotSensitivity)
{
    setBackdropMemoEnabledForTest(true);
    BackdropMemoCache cache;
    const Texture src = makeTexture(0x10000000ull, 720, 1280);
    const Texture dst = makeTexture(0x20000000ull, 360, 640);
    uint8_t u0[32] = {};
    for (uint8_t i = 0; i < 32; ++i)
        u0[i] = uint8_t(i * 7 + 3);
    uint8_t u1[32];
    std::memcpy(u1, u0, sizeof(u0));
    u1[17] ^= 0x01u;

    const BackdropMemoKey k0 = makeKey(src, 1, 0x2222ull, u0, sizeof(u0));
    const BackdropMemoKey k1 = makeKey(src, 1, 0x2222ull, u1, sizeof(u1));
    EXPECT_NE(k0.uniformHashLo, k1.uniformHashLo);

    ASSERT_TRUE(cache.store(k0, makeResult(dst, 2)));
    BackdropMemoHit hit;
    EXPECT_TRUE(cache.lookup(k0, 2, nullptr, nullptr, hit));
    EXPECT_FALSE(cache.lookup(k1, 2, nullptr, nullptr, hit));

    // Same bytes bound at a different buffer slot must hash differently.
    BackdropUniformHasher hSlot0, hSlot1;
    hSlot0.feed(0, u0, sizeof(u0));
    hSlot1.feed(1, u0, sizeof(u0));
    uint64_t lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
    uint32_t b0 = 0, b1 = 0;
    hSlot0.finalize(lo0, hi0, b0);
    hSlot1.finalize(lo1, hi1, b1);
    EXPECT_TRUE(lo0 != lo1 || hi0 != hi1);
}

TEST(BackdropMemo, TargetOverwriteValidatorAndExplicitInvalidations)
{
    setBackdropMemoEnabledForTest(true);
    BackdropMemoCache cache;
    const Texture srcA = makeTexture(0x10000000ull, 720, 1280);
    const Texture srcB = makeTexture(0x11000000ull, 720, 1280);
    Texture dstA = makeTexture(0x20000000ull, 360, 640);
    const Texture dstB = makeTexture(0x21000000ull, 360, 640);
    const uint32_t u = 42;

    const BackdropMemoKey kA = makeKey(srcA, 1, 0x3333ull, &u, sizeof(u), 360, 640, 80, 0, 0, 0, 1);
    const BackdropMemoKey kB = makeKey(srcB, 2, 0x3333ull, &u, sizeof(u), 360, 640, 80, 0, 0, 0, 2);
    ASSERT_TRUE(cache.store(kA, makeResult(dstA, 100)));
    ASSERT_TRUE(cache.store(kB, makeResult(dstB, 200)));
    EXPECT_EQ(cache.liveCount(), 2u);

    // Overwriting dstA causes validateLive to reject & evict kA while keeping kB.
    dstA.noteWrite();
    LiveCheck liveA = {&dstA, 100, 0, 0, 0, true};
    BackdropMemoHit hit;
    EXPECT_FALSE(cache.lookup(kA, 100, validateLive, &liveA, hit));
    EXPECT_EQ(cache.liveCount(), 1u);
    EXPECT_TRUE(cache.lookup(kB, 200, nullptr, nullptr, hit));

    // Re-insert kA, then invalidateTexture on result id 100 evicts only kA.
    ASSERT_TRUE(cache.store(kA, makeResult(dstA, 100)));
    EXPECT_EQ(cache.liveCount(), 2u);
    cache.invalidateTexture(100);
    EXPECT_EQ(cache.liveCount(), 1u);
    EXPECT_FALSE(cache.lookup(kA, 100, nullptr, nullptr, hit));
    EXPECT_TRUE(cache.lookup(kB, 200, nullptr, nullptr, hit));

    // invalidateVa on source B VA evicts kB.
    cache.invalidateVa(srcB.va);
    EXPECT_EQ(cache.liveCount(), 0u);

    // invalidateChannel keeps only matching channelGen.
    ASSERT_TRUE(cache.store(kA, makeResult(dstA, 100)));
    ASSERT_TRUE(cache.store(kB, makeResult(dstB, 200)));
    cache.invalidateChannel(2);
    EXPECT_EQ(cache.liveCount(), 1u);
    EXPECT_FALSE(cache.lookup(kA, 100, nullptr, nullptr, hit));
    EXPECT_TRUE(cache.lookup(kB, 200, nullptr, nullptr, hit));

    cache.invalidateAll();
    EXPECT_EQ(cache.liveCount(), 0u);
}

TEST(BackdropMemo, LruEvictionPastSixteenEntries)
{
    setBackdropMemoEnabledForTest(true);
    BackdropMemoCache cache;
    const Texture src = makeTexture(0x10000000ull, 720, 1280);
    const Texture dst = makeTexture(0x20000000ull, 360, 640);

    std::vector<BackdropMemoKey> keys;
    for (uint32_t i = 0; i < kBackdropMemoSlots; ++i) {
        const BackdropMemoKey k = makeKey(src, 1000 + i, 0x4444ull, &i, sizeof(i));
        keys.push_back(k);
        uint64_t evicted = 0;
        ASSERT_TRUE(cache.store(k, makeResult(dst, 2000 + i), nullptr, &evicted));
        EXPECT_EQ(evicted, 0u);
    }
    EXPECT_EQ(cache.liveCount(), kBackdropMemoSlots);

    // Touch entry 0 so entry 1 becomes the least recently used.
    BackdropMemoHit hit;
    ASSERT_TRUE(cache.lookup(keys[0], 2000, nullptr, nullptr, hit));

    const uint32_t extra = 99;
    const BackdropMemoKey kExtra = makeKey(src, 1099, 0x4444ull, &extra, sizeof(extra));
    uint64_t evicted = 0;
    ASSERT_TRUE(cache.store(kExtra, makeResult(dst, 2099), nullptr, &evicted));
    EXPECT_EQ(cache.liveCount(), kBackdropMemoSlots);
    EXPECT_EQ(evicted, 2001u);  // entry 1 was LRU

    EXPECT_TRUE(cache.lookup(keys[0], 2000, nullptr, nullptr, hit));
    EXPECT_FALSE(cache.lookup(keys[1], 2001, nullptr, nullptr, hit));
    EXPECT_TRUE(cache.lookup(kExtra, 2099, nullptr, nullptr, hit));
}

TEST(BackdropMemo, OptOutDisableToggle)
{
    BackdropMemoCache cache;
    const Texture src = makeTexture(0x10000000ull, 720, 1280);
    const Texture dst = makeTexture(0x20000000ull, 360, 640);
    const uint32_t u = 7;
    const BackdropMemoKey k = makeKey(src, 1, 0x5555ull, &u, sizeof(u));

    setBackdropMemoEnabledForTest(false);
    EXPECT_FALSE(backdropMemoEnabled());
    EXPECT_FALSE(cache.store(k, makeResult(dst, 2)));
    BackdropMemoHit hit;
    EXPECT_FALSE(cache.lookup(k, 2, nullptr, nullptr, hit));

    setBackdropMemoEnabledForTest(true);
    EXPECT_TRUE(backdropMemoEnabled());
    ASSERT_TRUE(cache.store(k, makeResult(dst, 2)));
    EXPECT_TRUE(cache.lookup(k, 2, nullptr, nullptr, hit));
    resetBackdropMemoEnabledForTest();
}

TEST(BackdropMemo, ShaderClassificationMatchesQuartzCoreBackdropAndBlurPatterns)
{
    EXPECT_EQ(classifyBackdropShader("backdrop_capture_compute_tile_0"), BackdropPassKind::BackdropCapture);
    EXPECT_EQ(classifyBackdropShader("backdrop_capture_compute_tile_4x4"), BackdropPassKind::BackdropCapture);
    EXPECT_EQ(classifyBackdropShader("blur_copy_compute"), BackdropPassKind::BlurDownsample);
    EXPECT_EQ(classifyBackdropShader("downsample_blur_frag"), BackdropPassKind::BlurDownsample);
    EXPECT_EQ(classifyBackdropShader("downsample_4_frag"), BackdropPassKind::BlurDownsample);
    EXPECT_EQ(classifyBackdropShader("variable_blur_downsample_compute"), BackdropPassKind::BlurDownsample);
    EXPECT_EQ(classifyBackdropShader("narrow_blur_horizontal"), BackdropPassKind::BlurFilter);
    EXPECT_EQ(classifyBackdropShader("single_pass_blur_13"), BackdropPassKind::BlurFilter);
    EXPECT_EQ(classifyBackdropShader("variable_blur_frag_0"), BackdropPassKind::BlurFilter);
    EXPECT_EQ(classifyBackdropShader("glass_background_pass"), BackdropPassKind::GlassMaterial);
    EXPECT_EQ(classifyBackdropShader("glass_foreground_specular"), BackdropPassKind::GlassMaterial);

    EXPECT_EQ(classifyBackdropShader("solid_fill_fragment"), BackdropPassKind::None);
    EXPECT_EQ(classifyBackdropShader("text_glyph_render"), BackdropPassKind::None);
    EXPECT_EQ(classifyBackdropShader(""), BackdropPassKind::None);
    EXPECT_EQ(classifyBackdropShader(nullptr), BackdropPassKind::None);
    EXPECT_FALSE(isBackdropOrBlurShader("solid_fill_fragment"));
}

TEST(BackdropMemo, PlanBackdropPassCandidateIdentifiesPureSingleTargetPasses)
{
    using namespace gm20b::plan;
    Recording r;
    ResourceFacts srcRes;
    srcRes.kind = ResourceFacts::Texture;
    srcRes.width = 720;
    srcRes.height = 1280;
    srcRes.format = 80;
    ResourceFacts dstRes;
    dstRes.kind = ResourceFacts::Texture;
    dstRes.width = 360;
    dstRes.height = 640;
    dstRes.format = 80;
    r.resources.push_back(srcRes);  // 0
    r.resources.push_back(dstRes);  // 1

    PassDesc pass;
    pass.width = 360;
    pass.height = 640;
    pass.color[0].texture = 1;
    pass.color[0].load = Load::DontCare;
    pass.color[0].store = Store::Store;
    r.passes.push_back(pass);

    Binding readSrc;
    readSrc.resource = 0;
    readSrc.stage = 1;
    readSrc.path = Path::Texture;
    readSrc.write = false;
    r.bindings.push_back(readSrc);

    DrawState ds;
    ds.bindings = {0, 1};
    r.states.push_back(ds);

    Draw draw;
    draw.state = 0;
    r.draws.push_back(draw);
    r.ops.push_back({OpKind::Draw, 0});

    Encoder e;
    e.kind = EncoderKind::Render;
    e.pass = 0;
    e.ops = {0, 1};

    BackdropPassSummary summary;
    ASSERT_TRUE(backdropPassCandidate(r, e, summary));
    EXPECT_EQ(summary.target, 1u);
    EXPECT_EQ(summary.sourceCount, 1u);
    EXPECT_EQ(summary.sources[0], 0u);
    EXPECT_EQ(summary.width, 360u);
    EXPECT_EQ(summary.height, 640u);

    // Self-aliasing (reading the target itself) must be rejected.
    Binding aliasRead = readSrc;
    aliasRead.resource = 1;
    r.bindings.push_back(aliasRead);
    r.states[0].bindings = {0, 2};
    EXPECT_FALSE(backdropPassCandidate(r, e, summary));

    // Depth/stencil or MSAA resolve must be rejected.
    r.states[0].bindings = {0, 1};
    r.passes[0].depth.texture = 0;
    EXPECT_FALSE(backdropPassCandidate(r, e, summary));
    r.passes[0].depth.texture = kNone;
    r.passes[0].color[0].resolve = 0;
    EXPECT_FALSE(backdropPassCandidate(r, e, summary));
}

}  // namespace
