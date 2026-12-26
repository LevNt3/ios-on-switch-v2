// SPDX-License-Identifier: MIT
#include "device_harness.h"
#include "../gm20b_cache.h"
#include "../record.h"
#include "../split_cost.h"
#include "../../../kits/SwitchGM20B/SwitchGM20BCompute.h"

namespace {

constexpr uint32_t kBgra8 = 80, kTriangle = 3, kResidualWord = 16;

using Method = kernel_model::Method;

std::vector<Method> submitted(size_t first)
{
    return kernel_model::decodedMethods(first);
}

gm20b::CapturedProgram makeProgram(const char *id, uint8_t mark, std::vector<uint8_t> cbufs)
{
    return harness::capturedProgram(id, mark, std::move(cbufs));
}

gm20b::PackSplit makeSplitMeta(uint32_t prologueCycles, uint32_t savedIns, uint32_t launchCycles = 4000,
                               uint32_t drainCycles = 4000)
{
    gm20b::PackSplit s = {};
    s.thresholdPixels = 10000;
    s.frontierBytes = 64;
    s.frontierCbuf = 2;
    s.prologueCbufs = 1;
    s.batchVersion = 1;
    s.batchThreads = 32;
    s.qmd[18] = 32u << 16;
    s.qmd[19] = 0x10001;
    s.cost = {1, 0, launchCycles, drainCycles, prologueCycles, prologueCycles, savedIns, savedIns, 16};
    return s;
}

gm20b::RuntimeRecord recordWithAlignedSplit(uint64_t key, const gm20b::PackSplit &genericSplit,
                                            const gm20b::PackSplit &alignedSplit)
{
    gm20b::RuntimeRecord r;
    r.keyString = "samples=1 c0=80 ds=0/0 splitvar " + std::to_string(key);
    r.programs[0] = makeProgram("vs", 1, {gm20b::CbufRoot, gm20b::CbufSet});
    r.programs[1] = makeProgram("fs-generic", 2, {gm20b::CbufRoot, gm20b::CbufSet});
    gm20b::PackPipeline &pp = r.pipeline;
    pp.keyHash = key;
    pp.vertexSlot = 0xff;
    pp.setBytes = 16;
    pp.pushMask = 1u << kResidualWord;
    for (gm20b::PackUniformRange &u : pp.uniform)
        u.entry = gm20b::kNoUniform;
    gm20b::setEntryCount(pp, 1);
    pp.entry[0] = {0, gm20b::EntryUbo, 2, 1, uint8_t((kResidualWord + 1) << 2), 0, 0};
    pp.uniform[0] = {0, 1, 0, 0};
    pp.memoryEntries = ~0u;
    r.blob = {0x1a00, 0x1111};

    r.splitTried = true;
    r.split = true;
    r.splitRecord = genericSplit;
    r.splitPrograms[0] = makeProgram("fs-generic-split", 3, {gm20b::CbufRoot, gm20b::CbufSet, gm20b::CbufFrontier});
    r.splitPrograms[1] = makeProgram("pro-generic", 11, {gm20b::CbufRoot});

    gm20b::RuntimeRecord::Variant v;
    v.assume = gm20b::AssumeUniformAligned;
    v.program = makeProgram("fs-aligned", 4, {gm20b::CbufRoot, gm20b::CbufSet});
    v.split = true;
    v.splitRecord = alignedSplit;
    v.splitPrograms[0] = makeProgram("fs-aligned-split", 5, {gm20b::CbufRoot, gm20b::CbufSet, gm20b::CbufFrontier});
    v.splitPrograms[1] = makeProgram("pro-aligned", 12, {gm20b::CbufRoot});
    r.variants.push_back(std::move(v));
    pp.variantCount[1] = 1;
    return r;
}

class SplitPlanCbTest : public harness::DeviceTest {
protected:
    gm20b::Texture tile;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(285, 175, kBgra8, tile, false, true));
    }

    gm20b::PassDesc clearTile()
    {
        gm20b::PassDesc p;
        p.color[0].texture = &tile;
        p.color[0].load = gm20b::ColorAttachment::Clear;
        p.count = 1;
        return p;
    }
};

TEST_F(SplitPlanCbTest, AlignedVariantSplitIsAttachedSelectedAndRoundTrippedThroughCache)
{
    const gm20b::PackSplit genericSplit = makeSplitMeta(200, 200);
    const gm20b::PackSplit alignedSplit = makeSplitMeta(100, 220);
    const gm20b::RuntimeRecord rec = recordWithAlignedSplit(0x8101, genericSplit, alignedSplit);

    const auto slots = gm20b::slotPrograms(rec);
    EXPECT_NE(std::find(slots.begin(), slots.end(), &rec.variants[0].splitPrograms[0]), slots.end());

    gm20b::CacheKey key;
    key.stack = 0x51a7;
    key.key = rec.keyString;
    const std::string encoded = gm20b::encodeEntry(key, &rec, "");
    gm20b::RuntimeRecord decoded;
    std::string refusal;
    ASSERT_EQ(gm20b::decodeEntry(encoded, key, decoded, refusal), gm20b::RecordCache::Found::Record);
    ASSERT_EQ(decoded.variants.size(), 1u);
    EXPECT_TRUE(decoded.variants[0].split);
    EXPECT_EQ(memcmp(&decoded.variants[0].splitRecord, &alignedSplit, sizeof alignedSplit), 0);
    EXPECT_EQ(decoded.variants[0].splitPrograms[0].image, rec.variants[0].splitPrograms[0].image);
    EXPECT_EQ(decoded.variants[0].splitPrograms[1].image, rec.variants[0].splitPrograms[1].image);

    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(decoded, false, why);
    ASSERT_NE(pl, nullptr) << why;
    ASSERT_NE(pl->variantTable, nullptr);
    EXPECT_TRUE(pl->variantTable->hasSplit);
    gm20b::Pipeline *alignedPl = dev.variant(*pl, gm20b::AssumeUniformAligned);
    ASSERT_NE(alignedPl, pl);
    ASSERT_NE(alignedPl->splitSource, nullptr);

    gm20b::RuntimeRecord noSplitRec = decoded;
    noSplitRec.keyString = "split-plan-cb-nosplit";
    noSplitRec.pipeline.keyHash = 0x8199;
    noSplitRec.split = false;
    noSplitRec.variants[0].split = false;
    gm20b::Pipeline *noSplitPl = dev.addRecord(noSplitRec, false, why);
    ASSERT_NE(noSplitPl, nullptr) << why;
    ASSERT_NE(noSplitPl->variantTable, nullptr);
    EXPECT_FALSE(noSplitPl->variantTable->hasSplit);
    const uint32_t savedIns = alignedPl->splitSource->rec.cost.savedPixelInstructions;
    EXPECT_EQ(savedIns, 220u);

    gm20b::Buffer ubo;
    ASSERT_TRUE(dev.createBuffer(4096, ubo, false, false, false));

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTile());
        ASSERT_NE(e, nullptr);
        e->addSplitCandidates(pl, 1, 285u * 175u, pl);
        e->addSplitCandidates(alignedPl, 1, 285u * 175u, pl);
        e->finishSplitPlan();
        e->setPipeline(pl);
        e->setBuffer(2, 1, &ubo, 0);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_NE(alignedPl->split, nullptr);
        EXPECT_EQ(pl->split, nullptr);
    }

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTile());
        ASSERT_NE(e, nullptr);
        e->addSplitCandidates(pl, 1, 285u * 175u, pl);
        e->addSplitCandidates(alignedPl, 1, 285u * 175u, pl);
        e->finishSplitPlan();
        e->setPipeline(pl);
        e->setBuffer(2, 1, &ubo, 16);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_NE(pl->split, nullptr);
    }

    dev.destroyBuffer(ubo);
}

TEST_F(SplitPlanCbTest, CbWideSplitPlanAmortizesLaunchAndDrainAcrossEightRenderPasses)
{
    constexpr uint64_t kTilePixels = 285u * 175u;
    const gm20b::PackSplit splitMeta = makeSplitMeta(3500, 50, 4000, 4000);

    gm20b::SplitPassPlan singlePass;
    singlePass.add(&splitMeta, splitMeta, 1, kTilePixels);
    singlePass.finish();
    EXPECT_FALSE(singlePass.accepts(&splitMeta, splitMeta, kTilePixels));

    gm20b::SplitPassPlan eightPasses;
    for (int i = 0; i < 8; i++)
        eightPasses.add(&splitMeta, splitMeta, 1, kTilePixels);
    eightPasses.finish();
    EXPECT_TRUE(eightPasses.accepts(&splitMeta, splitMeta, kTilePixels));

    gm20b::RuntimeRecord rec = recordWithAlignedSplit(0x8102, splitMeta, splitMeta);
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(rec, false, why);
    ASSERT_NE(pl, nullptr) << why;
    gm20b::Pipeline *alignedPl = dev.variant(*pl, gm20b::AssumeUniformAligned);
    ASSERT_NE(alignedPl, pl);

    gm20b::Buffer ubo;
    ASSERT_TRUE(dev.createBuffer(4096, ubo, false, false, false));

    const size_t firstJob = kernel_model::model.jobs.size();
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    for (int p = 0; p < 8; p++) {
        gm20b::RenderEncoder *e = cb->render(clearTile());
        ASSERT_NE(e, nullptr);
        if (p == 0) {
            for (int k = 0; k < 8; k++) {
                e->addSplitCandidates(pl, 1, kTilePixels, pl);
                e->addSplitCandidates(alignedPl, 1, kTilePixels, pl);
            }
            e->finishSplitPlan();
        }
        e->setPipeline(pl);
        e->setBuffer(2, 1, &ubo, 0);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
    }
    uint32_t seqno = 0;
    ASSERT_TRUE(cb->commit(seqno));
    EXPECT_NE(alignedPl->split, nullptr);

    const auto ms = submitted(firstJob);
    size_t computeLaunches = 0;
    for (const Method &m : ms)
        if (m.subc == gm20b::SUBC_COMPUTE && m.method == NVB1C0_SEND_SIGNALING_PCAS_B)
            computeLaunches++;
    EXPECT_EQ(computeLaunches, 1u);

    gm20b::CommandBuffer *nextCb = dev.begin();
    ASSERT_NE(nextCb, nullptr);
    gm20b::RenderEncoder *nextEnc = nextCb->render(clearTile());
    ASSERT_NE(nextEnc, nullptr);
    nextEnc->addSplitCandidates(alignedPl, 1, kTilePixels, pl);
    nextEnc->finishSplitPlan();
    const size_t singleJob = kernel_model::model.jobs.size();
    nextEnc->setPipeline(pl);
    nextEnc->setBuffer(2, 1, &ubo, 0);
    const char *refused = nullptr;
    ASSERT_TRUE(nextEnc->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
    nextEnc->end();
    ASSERT_TRUE(nextCb->commit(seqno));
    size_t singleLaunches = 0;
    for (const Method &m : submitted(singleJob))
        if (m.subc == gm20b::SUBC_COMPUTE && m.method == NVB1C0_SEND_SIGNALING_PCAS_B)
            singleLaunches++;
    EXPECT_EQ(singleLaunches, 0u);

    dev.destroyBuffer(ubo);
}

TEST(SplitCostOwnerDedup, SameOwnerVariantsDoNotDoubleCountAgainstDrain)
{
    const gm20b::PackSplit marginal = makeSplitMeta(2000, 128, 4000, 4000);
    const gm20b::PackSplit fast = makeSplitMeta(500, 160, 4000, 4000);
    int owner = 0, variantA = 1, variantB = 2;

    gm20b::SplitPassPlan single;
    single.add(&variantA, marginal, 1, 16400, &owner);
    single.finish();
    EXPECT_FALSE(single.accepts(&variantA, marginal, 16400));

    gm20b::SplitPassPlan sharedOwner;
    sharedOwner.add(&variantA, marginal, 1, 16400, &owner);
    sharedOwner.add(&variantB, marginal, 1, 16400, &owner);
    sharedOwner.finish();
    EXPECT_FALSE(sharedOwner.accepts(&variantA, marginal, 16400));
    EXPECT_FALSE(sharedOwner.accepts(&variantB, marginal, 16400));

    gm20b::SplitPassPlan distinctOwners;
    distinctOwners.add(&variantA, marginal, 1, 16400);
    distinctOwners.add(&variantB, marginal, 1, 16400);
    distinctOwners.finish();
    EXPECT_TRUE(distinctOwners.accepts(&variantA, marginal, 16400));
    EXPECT_TRUE(distinctOwners.accepts(&variantB, marginal, 16400));

    gm20b::SplitPassPlan mixedOwner;
    mixedOwner.add(&variantA, marginal, 1, 16400, &owner);
    mixedOwner.add(&variantB, fast, 1, 16400, &owner);
    mixedOwner.finish();
    EXPECT_FALSE(mixedOwner.accepts(&variantA, marginal, 16400));
    EXPECT_TRUE(mixedOwner.accepts(&variantB, fast, 16400));
}

}  // namespace
