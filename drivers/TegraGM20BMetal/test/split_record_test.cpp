// SPDX-License-Identifier: MIT
// A split draw's prologue reads that draw's own push words: each draw of one state in a command buffer, at its own
// uniform buffer offset, gets a batch record holding its own residual push word and a frontier of its own, whatever the
// draws before it bound (split.cpp launchSplit; the shape states' frontier is that residual plus constants).
#include "device_harness.h"
#include "../record.h"

namespace {

constexpr uint32_t kRGBA16Float = 115, kStrip = 4, kResidualWord = 16, kUboSetOffset = 32;

// The glass shape states' layout: the fragment program reads one uniform buffer, fragment slot 1, through residual push
// word 16; its split is a version-1 batch with a 64-byte frontier at constant buffer 2
gm20b::RuntimeRecord shapeRecord(uint64_t key)
{
    const uint8_t ubo = uint8_t(gm20b::CbufUbo | (kUboSetOffset / 16) << 3);
    gm20b::RuntimeRecord r;
    r.keyString = "samples=1 c0=115 ds=0/0 ";
    for (gm20b::CapturedProgram &p : r.programs) {
        p.image.assign(80 + 64, 0);
        p.gprs = 8;
    }
    r.programs[0].id = "vs";
    r.programs[1].id = "fs";
    r.programs[1].cbufTypes = {gm20b::CbufRoot, ubo};
    gm20b::PackPipeline &pp = r.pipeline;
    pp.keyHash = key;
    gm20b::setEntryCount(pp, 1);
    pp.entry[0] = {kUboSetOffset, gm20b::EntryUbo, 2, 1, uint8_t((kResidualWord + 1) << 2), 0, 0};
    pp.vertexSlot = 0xff;
    pp.pushMask = 1u << kResidualWord;
    r.blob = {0x1a00, 0};
    r.splitTried = r.split = true;
    gm20b::PackSplit &s = r.splitRecord;
    s.frontierBytes = 64;
    s.frontierCbuf = 2;
    s.prologueCbufs = 1;
    s.batchVersion = 1;
    s.batchThreads = 32;
    s.qmd[18] = 32u << 16;
    s.qmd[19] = 0x10001;
    r.splitPrograms[0] = r.programs[1];
    r.splitPrograms[0].id = "fs-split";
    r.splitPrograms[0].cbufTypes = {gm20b::CbufRoot, ubo, gm20b::CbufFrontier};
    r.splitPrograms[1].id = "prologue";
    r.splitPrograms[1].image.assign(80 + 64, 0);
    return r;
}

class SplitRecords : public harness::DeviceTest {
protected:
    gm20b::Texture target;
    gm20b::Buffer uniforms;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(256, 256, kRGBA16Float, target));
        ASSERT_TRUE(dev.createBuffer(0x4000, uniforms));
    }
};

}  // namespace

TEST_F(SplitRecords, EachDrawsPrologueReadsItsOwnResidual)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(shapeRecord(0x618b45175101cd20ull), false, why);
    ASSERT_NE(pl, nullptr) << why;
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    cb->forceSplit(true);
    gm20b::PassDesc pass;
    pass.color[0].texture = &target;
    pass.color[0].load = gm20b::ColorAttachment::Clear;
    pass.count = 1;
    gm20b::RenderEncoder *e = cb->render(pass);
    ASSERT_NE(e, nullptr);
    e->setViewport(0, 0, 256, 256, 0, 1);
    e->setScissor(0, 0, 256, 256);
    e->setPipeline(pl);
    // unaligned offsets (residuals 0x40 and 0xc8), the second's offset changed after the first draw, then an aligned one
    // (residual 0, so the word keeps the state's own push word: 0)
    const uint64_t offsets[] = {0x1040, 0x10c8, 0x1100, 0x10c8};
    for (uint64_t offset : offsets) {
        e->setBuffer(2, 1, &uniforms, offset);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
    }
    e->end();
    const std::vector<gm20b::SplitBatchRecord> &records = cb->splitRecords();
    // the fourth draw's inputs equal the second's: it reuses that frontier and takes no record
    ASSERT_EQ(records.size(), 3u);
    EXPECT_EQ(records[0].push[kResidualWord], 0x40u);
    EXPECT_EQ(records[1].push[kResidualWord], 0xc8u);
    EXPECT_EQ(records[2].push[kResidualWord], 0u);
    EXPECT_NE(records[0].frontier, records[1].frontier);
    EXPECT_NE(records[1].frontier, records[2].frontier);
    EXPECT_NE(records[0].frontier, records[2].frontier);
    uint32_t seqno = 0;
    EXPECT_TRUE(cb->commit(seqno));
}

// A state that spills into argument tables is offered no split: its twin would be built without the tables' words and
// refuse its draws (Device::makeSplit), where the state draws whole
TEST_F(SplitRecords, AStateWithArgumentTablesIsOfferedNoSplit)
{
    std::string why;
    gm20b::Pipeline *whole = dev.addRecord(shapeRecord(0x618b45175101cd21ull), false, why);
    ASSERT_NE(whole, nullptr) << why;
    EXPECT_NE(whole->splitSource, nullptr);
    gm20b::RuntimeRecord r = shapeRecord(0x618b45175101cd22ull);
    gm20b::setEntryCount(r.pipeline, 2);
    r.pipeline.entry[1] = {64, gm20b::EntrySpillTable, 2, 0, 0, 0, 0};
    r.pipeline.setBytes = 80;
    r.pipeline.spillEntry[1] = 2;
    r.pipeline.spillWords[1] = 4;
    r.spill = {0, 0, 0, 0};
    gm20b::Pipeline *spilled = dev.addRecord(r, false, why);
    ASSERT_NE(spilled, nullptr) << why;
    ASSERT_NE(spilled->spill[1], nullptr);
    EXPECT_EQ(spilled->splitSource, nullptr);
}

// A split prologue runs ahead of all of its command buffer's 3D work, so a draw keeps its whole program only where work
// before it in the command buffer wrote the uniform memory the prologue reads: a fill of another buffer leaves the twin
TEST_F(SplitRecords, OnlyAWriteOfTheBoundUniformsKeepsTheWholeProgram)
{
    std::string why;
    gm20b::RuntimeRecord record = shapeRecord(0x618b45175101cd21ull);
    record.splitRecord.uboCount = 1;  // its prologue reads the fragment program's uniform buffer, constant buffer 1
    record.splitRecord.uboCbuf[0] = 1;
    gm20b::Pipeline *pl = dev.addRecord(record, false, why);
    ASSERT_NE(pl, nullptr) << why;
    gm20b::Buffer other;
    ASSERT_TRUE(dev.createBuffer(0x4000, other));
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    cb->forceSplit(true);
    const auto drawOnce = [&](uint64_t offset) {
        gm20b::PassDesc pass;
        pass.color[0].texture = &target;
        pass.color[0].load = gm20b::ColorAttachment::Clear;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        ASSERT_NE(e, nullptr);
        e->setViewport(0, 0, 256, 256, 0, 1);
        e->setScissor(0, 0, 256, 256);
        e->setPipeline(pl);
        e->setBuffer(2, 1, &uniforms, offset);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
        e->end();
    };
    gm20b::BlitEncoder *b = cb->blit();
    cb->use(other, true, false);
    b->fillBytes(other.va, 0x1000, 0x5a);
    b->end();
    drawOnce(0x1040);
    EXPECT_EQ(cb->splitRecords().size(), 1u) << "another buffer's fill";
    b = cb->blit();
    cb->use(uniforms, true, false);
    b->fillBytes(uniforms.va + 0x1000, 0x100, 0x5a);
    b->end();
    drawOnce(0x10c8);
    EXPECT_EQ(cb->splitRecords().size(), 1u) << "a fill of the bound uniforms' memory";
    uint32_t seqno = 0;
    EXPECT_TRUE(cb->commit(seqno));
}

// A state whose fragment root table holds [[buffer(1)]] (m2v's Psb slot, as Core Animation's states reach its uniform
// ring), its program `stores` or not (an STG in every instruction slot)
gm20b::RuntimeRecord rootSlotRecord(uint64_t key, bool stores)
{
    gm20b::RuntimeRecord r;
    r.keyString = stores ? "samples=1 c0=115 ds=0/0 slot stores " : "samples=1 c0=115 ds=0/0 slot ";
    for (gm20b::CapturedProgram &p : r.programs) {
        p.image.assign(80 + 64, 0);
        p.gprs = 8;
        p.cbufTypes = {gm20b::CbufRoot, gm20b::CbufSet};
    }
    r.programs[0].id = "root-vs";
    r.programs[1].id = stores ? "root-fs-stores" : "root-fs";
    if (stores)
        for (size_t at = 80; at + 8 <= r.programs[1].image.size(); at += 8)
            r.programs[1].image[at + 7] = 0xee, r.programs[1].image[at + 6] = 0xd8;
    r.pipeline.keyHash = key;
    r.pipeline.rootTableWord[1] = 17;
    r.pipeline.statusWord[1] = 19;
    r.pipeline.rootSlots[1] = 1u << 1;
    r.pipeline.pushMask = 0xF << 16;
    r.blob = {0x1a00, 0x1111};
    return r;
}

// Core Animation's frame: draws whose root tables reach its uniform ring, then the glass state's at a later offset of the
// same ring. A program that stores nothing writes none of the ring, so the twin's prologue reads it as the draw would: the
// glass state takes its twin in every frame; after a draw of a program that stores, it draws whole
TEST_F(SplitRecords, TheGlassStateTakesItsTwinAfterDrawsReachingTheRingThroughTheirRootTables)
{
    std::string why;
    gm20b::RuntimeRecord glassRecord = shapeRecord(0x4c33d27bde9b894aull);
    glassRecord.splitRecord.uboCount = 1;
    glassRecord.splitRecord.uboCbuf[0] = 1;
    gm20b::Pipeline *glass = dev.addRecord(glassRecord, false, why);
    ASSERT_NE(glass, nullptr) << why;
    gm20b::Pipeline *reader = dev.addRecord(rootSlotRecord(0xca01, false), false, why);
    ASSERT_NE(reader, nullptr) << why;
    gm20b::Pipeline *writer = dev.addRecord(rootSlotRecord(0xca02, true), false, why);
    ASSERT_NE(writer, nullptr) << why;
    EXPECT_FALSE(reader->writesMemory[1]);
    EXPECT_TRUE(writer->writesMemory[1]);
    const auto frame = [&](gm20b::Pipeline *before, uint32_t frame) {
        gm20b::CommandBuffer *cb = dev.begin();
        EXPECT_NE(cb, nullptr);
        cb->forceSplit(true);
        gm20b::PassDesc pass;
        pass.color[0].texture = &target;
        pass.color[0].load = gm20b::ColorAttachment::Clear;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        e->setViewport(0, 0, 256, 256, 0, 1);
        e->setScissor(0, 0, 256, 256);
        const char *refused = nullptr;
        e->setPipeline(before);
        for (uint64_t d = 0; d < 4; d++) {
            e->setBuffer(2, 1, &uniforms, 0x100 * d + 0x400 * frame);
            EXPECT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
        }
        e->setPipeline(glass);
        e->setBuffer(2, 1, &uniforms, 0x2000 + 0x40 * frame);
        EXPECT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
        e->end();
        const size_t twins = cb->splitRecords().size();
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        return twins;
    };
    for (uint32_t f = 0; f < 3; f++)
        EXPECT_EQ(frame(reader, f), 1u) << "frame " << f;
    EXPECT_EQ(frame(writer, 3), 0u) << "a program that stores may write the ring";
}

TEST_F(SplitRecords, RelaxedEntryPrologueLaunchAvoidsLeadingWfi)
{
    const auto decodeSubcMethods = [](const std::vector<uint32_t> &words) {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        kernel_model::forEachPushMethod(words.data(), words.size(), [&](uint32_t subc, uint32_t m, uint32_t) {
            out.emplace_back(subc, m);
        });
        return out;
    };

    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(shapeRecord(0x618b45175101cd29ull), false, why);
    ASSERT_NE(pl, nullptr) << why;
    const auto runOnce = [&](gm20b::EntryForm entry) {
        dev.nextForms = {};
        dev.nextForms.entry = entry;
        gm20b::CommandBuffer *cb = dev.begin();
        EXPECT_NE(cb, nullptr);
        cb->forceSplit(true);
        gm20b::PassDesc pass;
        pass.color[0].texture = &target;
        pass.color[0].load = gm20b::ColorAttachment::Clear;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        EXPECT_NE(e, nullptr);
        e->setViewport(0, 0, 256, 256, 0, 1);
        e->setScissor(0, 0, 256, 256);
        e->setPipeline(pl);
        e->setBuffer(2, 1, &uniforms, 0x1040);
        const char *refused = nullptr;
        EXPECT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
        e->end();
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        return decodeSubcMethods(kernel_model::model.jobs.back().words);
    };

    const auto relaxed = runOnce(gm20b::EntryForm::Rule);
    const auto pcas = std::find(relaxed.begin(), relaxed.end(), std::make_pair(1u, uint32_t(NVB1C0_SEND_PCAS_A)));
    ASSERT_NE(pcas, relaxed.end());
    EXPECT_EQ(std::count(relaxed.begin(), pcas, std::make_pair(0u, uint32_t(NVB197_WAIT_FOR_IDLE))), 0);
    EXPECT_EQ(std::count(relaxed.begin(), pcas, std::make_pair(1u, uint32_t(NVB1C0_INVALIDATE_SHADER_CACHES))), 0);
    EXPECT_EQ(std::count(relaxed.begin(), pcas, std::make_pair(1u, uint32_t(NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI))),
              1);
    const auto texInval = std::make_pair(1u, uint32_t(NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI));
    EXPECT_EQ(std::count(relaxed.begin(), pcas, texInval), 1);

    const auto strict = runOnce(gm20b::EntryForm::Today);
    const auto strictPcas = std::find(strict.begin(), strict.end(), std::make_pair(1u, uint32_t(NVB1C0_SEND_PCAS_A)));
    ASSERT_NE(strictPcas, strict.end());
    EXPECT_EQ(std::count(strict.begin(), strictPcas, std::make_pair(0u, uint32_t(NVB197_WAIT_FOR_IDLE))), 0);
    EXPECT_EQ(std::count(strict.begin(), strictPcas, std::make_pair(1u, uint32_t(NVB1C0_INVALIDATE_SHADER_CACHES))), 1);
    EXPECT_EQ(std::count(strict.begin(), strictPcas, texInval), 1);
}

TEST(SplitRecordsTiledCache, TailTiledCacheFlushSkippedAfterFlushedDrawPass)
{
    kernel_model::model = {};
    kernel_model::model.infoFlags = TegraGM20BInfoTiledCache;
    gm20b::Device tiledDev;
    std::string err;
    ASSERT_TRUE(tiledDev.open(harness::emptyPack().c_str(), 0, err, gm20b::Device::Role::Client)) << err;
    gm20b::Texture tiledTarget;
    gm20b::Buffer tiledUniforms;
    ASSERT_TRUE(tiledDev.createTexture(256, 256, kRGBA16Float, tiledTarget));
    ASSERT_TRUE(tiledDev.createBuffer(0x4000, tiledUniforms));
    std::string why;
    gm20b::Pipeline *tiledPl = tiledDev.addRecord(shapeRecord(0x618b45175101cd2aull), false, why);
    ASSERT_NE(tiledPl, nullptr) << why;
    gm20b::CommandBuffer *cb = tiledDev.begin();
    ASSERT_NE(cb, nullptr);
    gm20b::PassDesc pass;
    pass.color[0].texture = &tiledTarget;
    pass.color[0].load = gm20b::ColorAttachment::Clear;
    pass.count = 1;
    gm20b::RenderEncoder *e = cb->render(pass);
    ASSERT_NE(e, nullptr);
    e->setViewport(0, 0, 256, 256, 0, 1);
    e->setScissor(0, 0, 256, 256);
    e->setPipeline(tiledPl);
    e->setBuffer(2, 1, &tiledUniforms, 0x1040);
    const char *refused = nullptr;
    ASSERT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
    e->end();
    uint32_t seqno = 0;
    ASSERT_TRUE(cb->commit(seqno));
    const auto flushes =
        kernel_model::methodValues(kernel_model::model.jobs.back().words, SWITCH_NVB197_TILED_CACHE_FLUSH);
    EXPECT_EQ(flushes.size(), 1u);
    tiledDev.destroyBuffer(tiledUniforms);
    tiledDev.destroyTexture(tiledTarget);
}

TEST_F(SplitRecords, SmallBoundedQuadInFullScissorSkipsSplitPrologue)
{
    gm20b::RuntimeRecord rec = shapeRecord(0x618b45175101cd2bull);
    rec.keyString = "samples=1 c0=115:15:0 ds=0/0 a0=31:0:0:16:1:1 ";
    rec.pipeline.vertexSlot = 0;
    rec.pipeline.vertexStride = 16;
    rec.splitRecord.thresholdPixels = 10000;
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(rec, true, why);
    ASSERT_NE(pl, nullptr) << why;
    ASSERT_TRUE(pl->caTransform && pl->positionComponents == 4);

    const float matrix[16] = {
        2.f / 256.f, 0.f,          0.f, 0.f,  //
        0.f,         -2.f / 256.f, 0.f, 0.f,  //
        0.f,         0.f,          1.f, 0.f,  //
        -1.f,        1.f,          0.f, 1.f,
    };
    const auto drawQuad = [&](float side) {
        const float quad[16] = {
            0.f,  0.f,  0.f, 1.f,  //
            side, 0.f,  0.f, 1.f,  //
            0.f,  side, 0.f, 1.f,  //
            side, side, 0.f, 1.f,
        };
        gm20b::CommandBuffer *cb = dev.begin();
        EXPECT_NE(cb, nullptr);
        gm20b::PassDesc pass;
        pass.color[0].texture = &target;
        pass.color[0].load = gm20b::ColorAttachment::Clear;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        EXPECT_NE(e, nullptr);
        e->setViewport(0, 0, 256, 256, 0, 1);
        e->setScissor(0, 0, 256, 256);
        e->setPipeline(pl);
        e->setBytes(1, 0, quad, sizeof quad);
        e->setBytes(1, 2, matrix, sizeof matrix);
        e->setBuffer(2, 1, &uniforms, 0x1040);
        const char *refused = nullptr;
        EXPECT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
        e->end();
        const size_t splits = cb->splitRecords().size();
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        return splits;
    };
    EXPECT_EQ(drawQuad(16.f), 0u);
    EXPECT_EQ(drawQuad(256.f), 1u);
}

TEST_F(SplitRecords, ManyAlternatingTextureWritesAndNamingResourcesDoNotPoisonSplits)
{
    gm20b::RuntimeRecord glassRecord = shapeRecord(0x4c33d27bde9b894bull);
    glassRecord.splitRecord.uboCount = 1;
    glassRecord.splitRecord.uboCbuf[0] = 1;
    std::string why;
    gm20b::Pipeline *glass = dev.addRecord(glassRecord, false, why);
    ASSERT_NE(glass, nullptr) << why;

    gm20b::Texture scratchTex;
    ASSERT_TRUE(dev.createTexture(64, 64, 115, scratchTex));

    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    cb->forceSplit(true);
    cb->namingResources(true);
    cb->use(uniforms, true);
    cb->use(target, true);
    cb->use(scratchTex, true);
    cb->namingResources(false);

    const char *refused = nullptr;
    for (int i = 0; i < 40; ++i) {
        gm20b::PassDesc pass;
        pass.color[0].texture = (i & 1) ? &scratchTex : &target;
        pass.color[0].load = gm20b::ColorAttachment::Clear;
        pass.count = 1;
        gm20b::RenderEncoder *e = cb->render(pass);
        ASSERT_NE(e, nullptr);
        e->end();
    }
    gm20b::PassDesc glassPass;
    glassPass.color[0].texture = &target;
    glassPass.color[0].load = gm20b::ColorAttachment::Load;
    glassPass.count = 1;
    gm20b::RenderEncoder *e = cb->render(glassPass);
    ASSERT_NE(e, nullptr);
    e->setViewport(0, 0, 256, 256, 0, 1);
    e->setScissor(0, 0, 256, 256);
    e->setPipeline(glass);
    e->setBuffer(2, 1, &uniforms, 0x1000);
    ASSERT_TRUE(e->draw(kStrip, 0, 4, 1, 0, &refused)) << (refused ? refused : "?");
    e->end();
    EXPECT_EQ(cb->splitRecords().size(), 1u);
    uint32_t seqno = 0;
    EXPECT_TRUE(cb->commit(seqno));
    dev.destroyTexture(scratchTex);
}
