// SPDX-License-Identifier: MIT
#include "device_harness.h"
#include "TegraGM20BZcullABI.h"
#include "../nvn_probes.h"
#include "../record.h"
#include "../../../kits/SwitchGM20B/SwitchGM20B3D.h"

namespace {

constexpr uint32_t kBgra8 = 80, kDepth32Float = 252, kDepth32FloatStencil8 = 260, kTriangle = 3;
constexpr uint32_t kShaderCachesNoWfi = NVB197_INVALIDATE_SHADER_CACHES_NO_WFI;
constexpr uint32_t kTextureDataNoWfi = NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI;
constexpr uint32_t kSetActiveZcullRegion = 0x1590;
constexpr uint32_t kDataConst = NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE) |
                                NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE);

using Method = kernel_model::Method;

std::vector<Method> submitted(size_t first)
{
    return kernel_model::decodedMethods(first);
}

gm20b::CapturedProgram makeProgram(const char *id, uint8_t mark, uint32_t codeBytes = 64)
{
    return harness::capturedProgram(id, mark, {gm20b::CbufRoot, gm20b::CbufSet}, codeBytes);
}

gm20b::RuntimeRecord uboRecord(uint64_t key, bool withTexture = false)
{
    gm20b::RuntimeRecord r;
    r.keyString = "samples=1 c0=80 ds=0/0 entry " + std::to_string(key);
    r.programs[0] = makeProgram("vs-entry", 1);
    r.programs[1] = makeProgram("fs-entry", 2);
    gm20b::PackPipeline &pp = r.pipeline;
    pp.keyHash = key;
    pp.vertexSlot = 0xff;
    pp.setBytes = withTexture ? 32 : 16;
    for (gm20b::PackUniformRange &u : pp.uniform)
        u.entry = gm20b::kNoUniform;
    gm20b::setEntryCount(pp, withTexture ? 2 : 1);
    pp.entry[0] = {0, gm20b::EntryUbo, 2, 0, 1, 0, 0};
    if (withTexture)
        pp.entry[1] = {16, gm20b::EntryTexture, 2, 0, gm20b::SamplerNone, 0, 0};
    pp.memoryEntries = ~0u;
    r.blob = {0x1a00, 0x1111};
    return r;
}

uint32_t entryShaderInvalBits(const std::vector<uint32_t> &words)
{
    const auto vals = kernel_model::methodValues(words, kShaderCachesNoWfi);
    return vals.empty() ? 0u : vals.front();
}

size_t countMethod(const std::vector<Method> &ms, uint32_t method)
{
    return size_t(std::count_if(ms.begin(), ms.end(), [&](const Method &x) {
        return x.subc == gm20b::SUBC_3D && x.method == method;
    }));
}

std::vector<uint32_t> methodValues(const std::vector<Method> &ms, uint32_t method)
{
    std::vector<uint32_t> out;
    for (const Method &x : ms)
        if (x.subc == gm20b::SUBC_3D && x.method == method)
            out.push_back(x.value);
    return out;
}

class EntrySmCacheTest : public harness::DeviceTest {
protected:
    gm20b::Texture target;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(64, 64, kBgra8, target, false, true));
    }

    gm20b::PassDesc clearTarget()
    {
        gm20b::PassDesc p;
        p.color[0].texture = &target;
        p.color[0].load = gm20b::ColorAttachment::Clear;
        p.count = 1;
        return p;
    }

    void warmChannel()
    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        gm20b::PassUses known;
        known.known = true;
        e->plan(known);
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
    }
};

TEST_F(EntrySmCacheTest, RecycledSetBytesInvalidatesSmCachesWithoutHostL2Maintenance)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(uboRecord(0x7001), false, why);
    ASSERT_NE(pl, nullptr) << why;
    warmChannel();

    gm20b::Buffer chunk;
    ASSERT_TRUE(dev.createBuffer(4096, chunk, /*wc=*/true, /*hostVisible=*/false, /*gpuVolatile=*/true));

    for (int round = 0; round < 2; round++) {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        e->setBytesAt(2, 0, chunk.va, 64, chunk.cpu);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));

        const kernel_model::Job &job = kernel_model::model.jobs.back();
        EXPECT_FALSE(job.hostWritten) << "round " << round;
        EXPECT_EQ(entryShaderInvalBits(job.words) & kDataConst, kDataConst) << "round " << round;
    }
    dev.destroyBuffer(chunk);
}

TEST_F(EntrySmCacheTest, UploadRingAndVolatileSharedBufferInvalidateSmCachesWithoutHostL2Maintenance)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(uboRecord(0x7002), false, why);
    ASSERT_NE(pl, nullptr) << why;
    warmChannel();

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        const uint32_t payload[4] = {1280, 720, 1, 0};
        e->setBytes(2, 0, payload, sizeof payload);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));

        const kernel_model::Job &job = kernel_model::model.jobs.back();
        EXPECT_FALSE(job.hostWritten);
        EXPECT_EQ(entryShaderInvalBits(job.words) & kDataConst, kDataConst);
    }

    gm20b::Buffer vol;
    ASSERT_TRUE(dev.createBuffer(4096, vol, /*wc=*/true, /*hostVisible=*/true, /*gpuVolatile=*/true));
    ASSERT_TRUE(vol.gpuVolatile);
    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        e->setBuffer(2, 0, &vol, 0);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));

        const kernel_model::Job &job = kernel_model::model.jobs.back();
        EXPECT_FALSE(job.hostWritten);
        EXPECT_EQ(entryShaderInvalBits(job.words) & kDataConst, kDataConst);
    }
    dev.destroyBuffer(vol);
}

TEST_F(EntrySmCacheTest, VolatileTextureInvalidatesTexDataWhileClearOnlyRopStillSkipsShaderData)
{
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(uboRecord(0x7003, true), false, why);
    ASSERT_NE(pl, nullptr) << why;
    gm20b::Buffer buf;
    ASSERT_TRUE(dev.createBuffer(4096, buf, /*wc=*/false, /*hostVisible=*/false, /*gpuVolatile=*/false));
    gm20b::Texture sampled;
    ASSERT_TRUE(dev.createTexture(64, 64, kBgra8, sampled));
    sampled.storage.gpuVolatile = true;
    warmChannel();

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        gm20b::PassUses known;
        known.known = true;
        e->plan(known);
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        const kernel_model::Job &job = kernel_model::model.jobs.back();
        EXPECT_FALSE(job.hostWritten);
        EXPECT_EQ(entryShaderInvalBits(job.words) & kDataConst, 0u);
    }

    {
        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e = cb->render(clearTarget());
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        e->setBuffer(2, 0, &buf, 0);
        e->setTexture(2, 0, &sampled);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &refused)) << (refused ? refused : "");
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_GE(countMethod(submitted(first), kTextureDataNoWfi), 1u);
    }

    dev.destroyTexture(sampled);
    dev.destroyBuffer(buf);
}

constexpr TegraGM20BAbiZcullInfo kX1Zcull = {32, 32, 1024, 2048, 32, 32, 192, 16, 32, 64, 0x1500, 0x1000};

class EntryZcullTest : public EntrySmCacheTest {
protected:
    void SetUp() override
    {
        kernel_model::model = {};
        kernel_model::model.otherMethod = [](uint32_t method, void *output) -> kern_return_t {
            if (method != TegraGM20BMethodZcullInfo)
                return kIOReturnUnsupported;
            *static_cast<TegraGM20BAbiZcullInfo *>(output) = kX1Zcull;
            return KERN_SUCCESS;
        };
        std::string err;
        ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, err, gm20b::Device::Role::Client)) << err;
        ASSERT_TRUE(dev.createTexture(64, 64, kBgra8, target, false, true));
    }
};

TEST_F(EntryZcullTest, DepthOnlyPassSkipsStencilZcullAndDepthlessPassesDeduplicateRegionOff)
{
    gm20b::Texture depthOnly, depthStencil;
    ASSERT_TRUE(dev.createOwnedZeta(64, 64, kDepth32Float, 1, true, depthOnly));
    ASSERT_TRUE(dev.createOwnedZeta(64, 64, kDepth32FloatStencil8, 1, true, depthStencil));

    {
        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        for (int i = 0; i < 3; i++) {
            gm20b::RenderEncoder *e = cb->render(clearTarget());
            ASSERT_NE(e, nullptr);
            e->end();
        }
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_EQ(methodValues(submitted(first), kSetActiveZcullRegion), (std::vector<uint32_t>{0x3fu}));
    }

    {
        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        for (int i = 0; i < 2; i++) {
            gm20b::RenderEncoder *e = cb->render(clearTarget());
            ASSERT_NE(e, nullptr);
            e->end();
        }
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_TRUE(methodValues(submitted(first), kSetActiveZcullRegion).empty());
    }

    {
        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::PassDesc p = clearTarget();
        p.depthStencil = {&depthOnly, true, false, 1.0f, 0};
        p.depthStencil.depthEnabled = true;
        p.depthStencil.stencilEnabled = true;
        gm20b::RenderEncoder *e1 = cb->render(p);
        ASSERT_NE(e1, nullptr);
        e1->end();
        gm20b::RenderEncoder *e2 = cb->render(clearTarget());
        ASSERT_NE(e2, nullptr);
        e2->end();
        gm20b::RenderEncoder *e3 = cb->render(clearTarget());
        ASSERT_NE(e3, nullptr);
        e3->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        const auto ms = submitted(first);
        EXPECT_TRUE(methodValues(ms, NVB197_SET_ZCULL).empty());
        EXPECT_EQ(methodValues(ms, kSetActiveZcullRegion), (std::vector<uint32_t>{0u, 0x3fu}));
    }

    {
        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::PassDesc p = clearTarget();
        p.depthStencil = {&depthStencil, true, true, 1.0f, 0};
        p.depthStencil.depthEnabled = true;
        p.depthStencil.stencilEnabled = true;
        gm20b::RenderEncoder *e = cb->render(p);
        ASSERT_NE(e, nullptr);
        e->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        const auto zculls = methodValues(submitted(first), NVB197_SET_ZCULL);
        EXPECT_EQ(zculls, (std::vector<uint32_t>{gm20b::kZcullDepthAndStencil, gm20b::kZcullDepth}));
    }

    {
        gm20b::CommandBuffer *abandoned = dev.begin();
        ASSERT_NE(abandoned, nullptr);
        gm20b::RenderEncoder *e = abandoned->render(clearTarget());
        ASSERT_NE(e, nullptr);
        e->end();
        abandoned->abandon();

        const size_t first = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::RenderEncoder *e2 = cb->render(clearTarget());
        ASSERT_NE(e2, nullptr);
        e2->end();
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
        EXPECT_EQ(methodValues(submitted(first), kSetActiveZcullRegion), (std::vector<uint32_t>{0x3fu}));
    }

    dev.destroyTexture(depthStencil);
    dev.destroyTexture(depthOnly);
}

TEST_F(EntrySmCacheTest, SingleViewportInstancedAmplificationBandsWhileMultiViewportStaysWhole)
{
    gm20b::Texture big;
    ASSERT_TRUE(dev.createTexture(352, 160, kBgra8, big, false, true));

    gm20b::RuntimeRecord r;
    r.keyString = "samples=1 c0=80 ds=0/0 ampband";
    r.programs[0] = makeProgram("vs-amp", 1);
    r.programs[1] = makeProgram("fs-amp", 2, 4096);
    r.pipeline.keyHash = 0x7010;
    r.pipeline.vertexSlot = 0xff;
    r.pipeline.flags |= gm20b::PipelineAmplificationInstanced;
    r.pipeline.amplificationMax = 2;
    r.pipeline.amplificationCountWord = 4;
    r.pipeline.amplificationLayerWord = 7;
    r.pipeline.amplificationViewportWord = 9;
    r.pipeline.pushMask = (1u << 3) | (3u << 6) | (3u << 8);
    r.blob = {0x1a00, 0x1111};
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(r, false, why);
    ASSERT_NE(pl, nullptr) << why;

    dev.bandBudgetNs_.store(100'000);
    const uint32_t vpMap[gm20b::RenderEncoder::kAmplificationMaps] = {0, 1, 0, 0, 0, 0, 0, 0};
    const uint32_t layerMap[gm20b::RenderEncoder::kAmplificationMaps] = {0, 0, 0, 0, 0, 0, 0, 0};

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::PassDesc p;
        p.color[0].texture = &big;
        p.color[0].load = gm20b::ColorAttachment::Clear;
        p.count = 1;
        gm20b::RenderEncoder *e = cb->render(p);
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        e->setAmplification(2, vpMap, layerMap);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 17, 0, &refused)) << (refused ? refused : "");
        e->end();
        EXPECT_GT(cb->bands, 0u);
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
    }

    {
        gm20b::CommandBuffer *cb = dev.begin();
        ASSERT_NE(cb, nullptr);
        gm20b::PassDesc p;
        p.color[0].texture = &big;
        p.color[0].load = gm20b::ColorAttachment::Clear;
        p.count = 1;
        gm20b::RenderEncoder *e = cb->render(p);
        ASSERT_NE(e, nullptr);
        e->setPipeline(pl);
        const double vps[2][6] = {{0, 0, 176, 160, 0, 1}, {176, 0, 176, 160, 0, 1}};
        e->setViewports(vps, 2);
        e->setAmplification(2, vpMap, layerMap);
        const char *refused = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 17, 0, &refused)) << (refused ? refused : "");
        e->end();
        EXPECT_EQ(cb->bands, 0u);
        uint32_t seqno = 0;
        ASSERT_TRUE(cb->commit(seqno));
    }

    dev.destroyTexture(big);
}

}  // namespace
