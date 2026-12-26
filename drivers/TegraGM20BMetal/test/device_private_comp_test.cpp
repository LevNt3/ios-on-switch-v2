// SPDX-License-Identifier: MIT
// private_comp.cpp on gm20b::Device over the kernel model: private chains, arrays and stored multisampled
// textures on compressed memory made off the render thread (TextureAsk::compressKind). Then the clears of a pass over
// Core Animation's zoom window target (boot 21: 1792x1472 BGRA8) whose memoryless second colour only its draws see
// (clear_box.h).
#include "device_private_comp.h"
#include "../record.h"
#include "../tiled_cache.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

using private_comp::DevicePrivateComp;
using private_comp::kBGRA8;
using private_comp::kH;
using private_comp::kW;

constexpr uint32_t kRGBA16F = 115, kTriangle = 3;

TEST_F(DevicePrivateComp, AChainTakesCompressedMemoryForEveryLevel)
{
    gm20b::Texture first, chain;
    compressedSecond(first, chain, [&](gm20b::Texture &t) {
        return dev.createMipTexture(256, 256, kBGRA8, 5, t, nullptr, gm20b::kCompKindC32);
    });
    EXPECT_TRUE(bound(gm20b::kCompKindC32));
    ASSERT_TRUE(chain.chain);
    EXPECT_EQ(chain.chain->va, chain.va);
    EXPECT_EQ(chain.cpu, nullptr) << "no CPU view of compressed memory";
    gm20b::Texture level;
    ASSERT_TRUE(gm20b::chainLevelImage(chain, 1, level));
    EXPECT_TRUE(level.comptags) << "level 1 is rendered with SET_COLOR_COMPRESSION, as level 0 is";
    ASSERT_TRUE(gm20b::chainLevelTarget(chain, 2, level));
    EXPECT_TRUE(level.comptags);
    dev.destroyTexture(chain);
    dev.destroyTexture(first);
}

TEST_F(DevicePrivateComp, AnArrayTakesCompressedMemoryForEveryLayer)
{
    gm20b::Texture first, array;
    compressedSecond(first, array, [&](gm20b::Texture &t) {
        return dev.createArray(128, 128, 3, kBGRA8, gm20b::fx::kTexTwoDArray, t, 1, nullptr, gm20b::kCompKindC32);
    });
    ASSERT_EQ(array.layers, 3u);
    EXPECT_GE(array.storage.bytes, 3 * array.layerBytes);
    dev.destroyTexture(array);
    dev.destroyTexture(first);
}

TEST_F(DevicePrivateComp, AStoredMultisampledTextureTakesItsSampleCountsKind)
{
    gm20b::Texture first, ms;
    const uint32_t kind = gm20b::compressedKind(4, 0, 4);
    compressedSecond(first, ms, [&](gm20b::Texture &t) {
        return dev.createStoredMultisample(64, 64, kBGRA8, 4, t, nullptr, kind);
    });
    EXPECT_TRUE(bound(kind)) << "C32_MS4_2CRA";
    EXPECT_EQ(ms.samples, 4u);
    dev.destroyTexture(ms);
    dev.destroyTexture(first);
}

TEST_F(DevicePrivateComp, ACompressedTexturesMemoryStaysMadeWhenItGoes)
{
    gm20b::Texture first, t;
    compressedSecond(first, t, [&](gm20b::Texture &x) {
        return dev.createMipTexture(128, 128, kBGRA8, 3, x, nullptr, gm20b::kCompKindC32);
    });
    const size_t freedBefore = kernel_model::model.freed.size(), ready = gm20b::DeviceHarness::compReady(dev);
    dev.destroyTexture(t);
    EXPECT_EQ(kernel_model::model.freed.size(), freedBefore);
    EXPECT_EQ(gm20b::DeviceHarness::compReady(dev), ready + 1) << "made for the next texture of its kind";
    dev.destroyTexture(first);
}

// A client's release (memory pressure, the background, going clean) gives back the compressed memory made for the next
// texture of a kind, and keeps a live texture's
TEST_F(DevicePrivateComp, AClientsReleaseGivesBackCompressedMemoryNoTextureHolds)
{
    const auto make = [&](gm20b::Texture &x) {
        return dev.createMipTexture(128, 128, kBGRA8, 3, x, nullptr, gm20b::kCompKindC32);
    };
    gm20b::Texture first, live, more;
    compressedSecond(first, live, make);
    ASSERT_TRUE(dev.privateCompressed(live));
    ASSERT_TRUE(make(more));
    settle();
    ASSERT_GT(gm20b::DeviceHarness::compReady(dev), 0u) << "no compressed memory was made for the next texture";
    const size_t freed = kernel_model::model.freed.size();
    dev.trim();
    EXPECT_EQ(gm20b::DeviceHarness::compReady(dev), 0u) << "made compressed memory outlives the release";
    EXPECT_GT(kernel_model::model.freed.size(), freed);
    EXPECT_TRUE(dev.privateCompressed(live)) << "the release took a live texture's compressed memory";
    dev.destroyTexture(more);
    dev.destroyTexture(live);
    dev.destroyTexture(first);
}

// Core Animation's zoom window target, made again at each app open and close: the memory a closed one held makes the
// next one compressed at its creation, with no BoAlloc
TEST_F(DevicePrivateComp, AClosedTargetsMemoryServesTheNextOfItsKind)
{
    gm20b::Texture first, opened;
    compressedSecond(first, opened, [&](gm20b::Texture &x) {
        return dev.createCompressedTexture(kW, kH, kBGRA8, gm20b::kCompKindC32, x) ||
               dev.createTexture(kW, kH, kBGRA8, x, false, true);
    });
    const uint64_t va = opened.va, handles = kernel_model::model.nextHandle;
    const size_t freed = kernel_model::model.freed.size();
    dev.destroyTexture(opened);
    EXPECT_EQ(kernel_model::model.freed.size(), freed);
    gm20b::Texture again;
    ASSERT_TRUE(dev.createCompressedTexture(kW, kH, kBGRA8, gm20b::kCompKindC32, again));
    EXPECT_EQ(again.va, va);
    EXPECT_EQ(kernel_model::model.nextHandle, handles) << "no BoAlloc";
    dev.destroyTexture(again);
    dev.destroyTexture(first);
}

// An ask refused for a shortage waits for memory given back (comp.h CompQueue::refuse): memory that cannot serve it
// goes back when its texture goes, as before, so that ask may be made again
TEST_F(DevicePrivateComp, AClosedTargetsMemoryGoesBackWhereARefusedAskWantsMore)
{
    gm20b::Texture first, opened, larger;
    compressedSecond(first, opened, [&](gm20b::Texture &x) {
        return dev.createCompressedTexture(kW, kH, kBGRA8, gm20b::kCompKindC32, x) ||
               dev.createTexture(kW, kH, kBGRA8, x, false, true);
    });
    const uint64_t refused = dev.stats.compFailed.load();
    kernel_model::model.refuseAllocCount = 1;
    ASSERT_FALSE(dev.createCompressedTexture(2 * kW, kH, kBGRA8, gm20b::kCompKindC32, larger));
    settle();
    ASSERT_GT(dev.stats.compFailed.load(), refused) << "the larger ask was refused";
    const size_t freed = kernel_model::model.freed.size();
    dev.destroyTexture(opened);
    EXPECT_GT(kernel_model::model.freed.size(), freed) << "given back to the kernel";
    EXPECT_EQ(gm20b::DeviceHarness::compReady(dev), 0u);
    dev.destroyTexture(first);
}

// A block-linear header moved to another address names it, as fx::mipChainTic's of that address does
TEST(PrivateCompHeaders, AMovedHeaderIsTheHeaderOfItsNewAddress)
{
    gm20b::fx::MipChain c;
    ASSERT_TRUE(gm20b::fx::mipChainLayout(256, 128, 4, 4, c));
    for (const auto &[from, to] : {std::pair<uint64_t, uint64_t>{0xc100520000, 0xc100580000},
                                   {0x1000000200, 0xffff0003fe00},
                                   {0xc100520000 + 0x40000, 0xc1005c0000}}) {
        uint32_t moved[8], made[8];
        gm20b::fx::mipChainTic(c, from, 0x12345678, true, 1, 3, moved, gm20b::fx::kTexTwoD);
        EXPECT_EQ(gm20b::ticAddress(moved), from);
        gm20b::ticAt(moved, to);
        gm20b::fx::mipChainTic(c, to, 0x12345678, true, 1, 3, made, gm20b::fx::kTexTwoD);
        EXPECT_EQ(memcmp(moved, made, 32), 0) << std::hex << from << " to " << to;
    }
}

// RAWRT-61: a view of a compressed private texture names its compressed memory through a header of its own over the
// same binding
TEST_F(DevicePrivateComp, AViewKeepsCompressedMemory)
{
    gm20b::Texture first, t, view;
    compressedSecond(first, t, [&](gm20b::Texture &x) {
        return dev.createCompressedTexture(128, 128, kBGRA8, gm20b::kCompKindC32, x) ||
               dev.createTexture(128, 128, kBGRA8, x, false, true);
    });
    ASSERT_TRUE(dev.createView(t, 81, view));  // BGRA8Unorm_sRGB
    EXPECT_TRUE(view.comptags) << "a raw view names the compressed memory";
    EXPECT_EQ(view.va, t.va);
    EXPECT_NE(view.tic, t.tic);
    dev.destroyTexture(view);
    dev.destroyTexture(t);
    dev.destroyTexture(first);
}

// gpu.x1.blend_exact's 4096x2056 BGRA8 target (boot 19 and boot 21: "compressed memory 40960 KiB kind 0xdb not made"):
// its compressed memory is its own comptag lines (2176 block-linear rows of 16 KiB: 272 lines, 34 MiB), not the 40 MiB
// size class a backing would take
TEST_F(DevicePrivateComp, APrivateTextureAsksItsOwnCompTagLines)
{
    gm20b::Texture t;
    ASSERT_FALSE(dev.createCompressedTexture(4096, 2056, kBGRA8, gm20b::kCompKindC32, t)) << "none made yet: asked";
    awaitMade();
    EXPECT_EQ(gm20b::DeviceHarness::compReadyBytes(dev), (std::vector<uint64_t>{272ull << 17}));
}

// comp.h storedZetaKind: a stored one-sample Depth32Float texture on ZF32_2CZ memory the compressed-memory thread
// made, kept made for the next of its kind when the texture goes, as a colour target's is
TEST_F(DevicePrivateComp, AStoredDepth32FloatTakesZF32_2CZAndKeepsItForTheNext)
{
    gm20b::Texture first, zeta;
    compressedSecond(
        first, zeta,
        [&](gm20b::Texture &t) {
            return dev.createOwnedZeta(64, 64, 252, 1, true, t);
        },
        false);
    EXPECT_TRUE(bound(gm20b::kCompKindZF32));
    EXPECT_NE(zeta.tic, 0u);
    const size_t freedBefore = kernel_model::model.freed.size(), ready = gm20b::DeviceHarness::compReady(dev);
    dev.destroyTexture(zeta);
    EXPECT_EQ(kernel_model::model.freed.size(), freedBefore);
    EXPECT_EQ(gm20b::DeviceHarness::compReady(dev), ready + 1) << "made for the next depth texture of its kind";
    gm20b::Texture next;
    ASSERT_TRUE(dev.createOwnedZeta(64, 64, 252, 1, true, next));
    EXPECT_TRUE(next.comptags);
    dev.destroyTexture(next);
    dev.destroyTexture(first);
}

// The compression thread's ZBC add held open in the kernel model (kernel_model::arriving, outside callLock) until
// released, then answered as a full table
class HeldZbc {
public:
    void arm()
    {
        std::lock_guard<std::mutex> l(lock_);
        held_ = open_ = false;
        kernel_model::arriving.store(&arrive, std::memory_order_release);
    }

    void awaitHeld()
    {
        std::unique_lock<std::mutex> l(lock_);
        wake_.wait(l, [] {
            return held_;
        });
    }

    void release()
    {
        std::lock_guard<std::mutex> l(lock_);
        open_ = true;
        wake_.notify_all();
    }

    ~HeldZbc()
    {
        release();
    }

private:
    static int arrive(uint32_t method, const void *)
    {
        if (method != TegraGM20BMethodZbc)
            return KERN_SUCCESS;
        std::unique_lock<std::mutex> l(lock_);
        held_ = true;
        wake_.notify_all();
        wake_.wait(l, [] {
            return open_;
        });
        return kIOReturnNoResources;
    }

    static inline std::mutex lock_;
    static inline std::condition_variable wake_;
    static inline bool held_ = false, open_ = false;
};

// The compression-settled event waits for the ZBC entries asked so far as for compressed memory: a block asked while
// the kernel holds the table's add runs once the add is answered, so HW Test's ZBC rounds need no gap between them
TEST_F(DevicePrivateComp, TheSettledEventWaitsForTheZbcEntriesAsked)
{
    HeldZbc zbc;
    zbc.arm();
    TegraGM20BAbiZbc e = {};
    e.type = TegraGM20BZbcColor;
    e.format = gm20b::kZbcA8R8G8B8;
    e.ds[0] = e.l2[0] = 0x3f000000;
    for (uint8_t i = 0; i < gm20b::ZbcTable::kZbcRepeats; i++)
        EXPECT_FALSE(gm20b::DeviceHarness::zbcHeld(dev, e));
    zbc.awaitHeld();
    std::atomic<bool> ran{false};
    std::promise<void> settled;
    dev.compWhenSettled([&] {
        ran.store(true);
        settled.set_value();
    });
    EXPECT_FALSE(ran.load()) << "ran while the ZBC entry was in the kernel's hands";
    zbc.release();
    settled.get_future().wait();
    EXPECT_FALSE(gm20b::DeviceHarness::zbcHeld(dev, e)) << "refused: the table is full";
}

class DeviceClearBox : public harness::DeviceTest {
protected:
    using Load = decltype(gm20b::ColorAttachment::load);
    gm20b::Texture c0, c1;

    void SetUp() override
    {
        DeviceTest::SetUp();
        ASSERT_TRUE(dev.createTexture(kW, kH, kBGRA8, c0, false, true));
    }

    gm20b::Pipeline *state(const char *key, uint64_t hash)
    {
        gm20b::RuntimeRecord r;
        r.keyString = key;
        for (gm20b::CapturedProgram &p : r.programs) {
            p.image.assign(80 + 64, 0);
            p.gprs = 8;
        }
        r.pipeline.keyHash = hash;
        r.blob = {0x1a00, 0x1111};
        std::string why;
        gm20b::Pipeline *pl = dev.addRecord(r, false, why);
        EXPECT_NE(pl, nullptr) << why;
        return pl;
    }

    // One pass, c0 Clear and stored, c1 loaded as `load` and stored or not, one triangle under `scissor`: its clears
    std::vector<std::array<uint32_t, 5>> pass(Load load, bool store, bool c1Read, const uint32_t scissor[4])
    {
        gm20b::PassDesc p;
        p.color[0].texture = &c0;
        p.color[0].load = gm20b::ColorAttachment::Clear;
        p.color[0].store = true;
        p.color[1].texture = &c1;
        p.color[1].load = load;
        p.color[1].store = store;
        p.count = 2;
        gm20b::CommandBuffer *cb = dev.begin();
        gm20b::RenderEncoder *e = cb ? cb->render(p) : nullptr;
        if (!e) {
            ADD_FAILURE() << "no pass";
            return {};
        }
        e->setPipeline(c1Read ? state("samples=1 c0=80:15:0 c1=115:7:0 ds=0/0 ", 0xc1)
                              : state("samples=1 c0=80:15:0 c1=115:15:0 ds=0/0 ", 0xc0));
        e->setScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        const char *why = nullptr;
        EXPECT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &why)) << (why ? why : "");
        e->end();
        const auto cleared = gm20b::DeviceHarness::clears(*e);
        uint32_t seqno = 0;
        EXPECT_TRUE(cb->commit(seqno));
        return cleared;
    }
};

using Clears = std::vector<std::array<uint32_t, 5>>;
const Clears kCardClears = {{0, 0, 0, kW, kH}, {1, 224, 128, 800, 384}};

TEST_F(DeviceClearBox, AMemorylessClearOnlyTheDrawsSeeCoversTheirTiles)
{
    ASSERT_TRUE(dev.createMemoryless(kW, kH, kRGBA16F, c1));
    const uint32_t card[4] = {250, 130, 520, 250};  // pixels 250,130 to 770,380: tiles 224,128 to 800,384
    const uint64_t narrowed = dev.stats.clearsNarrowed.load();
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, false, true, card), kCardClears)
        << "the stored c0 keeps Metal's reach";
    EXPECT_EQ(dev.stats.clearsNarrowed.load(), narrowed + 1);
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, false, false, card), (Clears{{0, 0, 0, kW, kH}}))
        << "no draw reads c1: nothing sees its clear";
    EXPECT_EQ(pass(gm20b::ColorAttachment::DontCare, false, true, card), kCardClears)
        << "a DontCare memoryless c1 a draw reads: zero over the draws' tiles";
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, true, true, card), (Clears{{0, 0, 0, kW, kH}, {1, 0, 0, kW, kH}}))
        << "a memoryless c1 kept for a later pass (stored) clears whole";
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, true, false, card), (Clears{{0, 0, 0, kW, kH}, {1, 0, 0, kW, kH}}));
    const uint32_t whole[4] = {0, 0, kW, kH};
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, false, true, whole), (Clears{{0, 0, 0, kW, kH}, {1, 0, 0, kW, kH}}));
}

TEST_F(DeviceClearBox, AStoredClearKeepsMetalsReach)
{
    ASSERT_TRUE(dev.createTexture(kW, kH, kRGBA16F, c1, false, true));
    const uint32_t card[4] = {250, 130, 520, 250};
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, true, true, card), (Clears{{0, 0, 0, kW, kH}, {1, 0, 0, kW, kH}}));
    EXPECT_EQ(pass(gm20b::ColorAttachment::Clear, false, true, card), kCardClears)
        << "a DontCare store: nothing after the pass reads it";
}

TEST_F(DevicePrivateComp, CompMakeDropsDeviceLockDuringBindCompressedAndSetAdd)
{
    gm20b::Buffer warm;
    ASSERT_TRUE(dev.createBuffer(4096, warm));
    dev.destroyBuffer(warm);

    {
        kernel_model::IoctlGate bindGate(TegraGM20BMethodVmBind, [](const void *input) {
            const auto *b = static_cast<const TegraGM20BAbiVmBind *>(input);
            return b && b->count && b->ops[0].kind == gm20b::kCompKindC32;
        });
        gm20b::Texture first;
        ASSERT_FALSE(dev.createCompressedTexture(128, 128, kBGRA8, gm20b::kCompKindC32, first));
        ASSERT_TRUE(bindGate.waitHeld());
        EXPECT_TRUE(dev.lockFree());
        gm20b::Buffer probe;
        ASSERT_TRUE(dev.createBuffer(4096, probe));
        dev.destroyBuffer(probe);
        bindGate.release();
        awaitMade();
    }

    {
        kernel_model::IoctlGate setGate(TegraGM20BMethodResourceSetCreate);
        gm20b::Texture second;
        ASSERT_FALSE(dev.createCompressedTexture(256, 256, kBGRA8, gm20b::kCompKindC32, second));
        ASSERT_TRUE(setGate.waitHeld());
        EXPECT_TRUE(dev.lockFree());
        gm20b::Buffer probe;
        ASSERT_TRUE(dev.createBuffer(4096, probe));
        dev.destroyBuffer(probe);
        setGate.release();
        awaitMade();
    }
}

TEST(DeviceRenderServerComp, PrewarmsC32AndC64ChunksForFirstFrameSuballocation)
{
    kernel_model::model = {};
    kernel_model::model.infoFlags |= TegraGM20BInfoCompression;
    gm20b::Device dev;
    std::string why;
    ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, why, gm20b::Device::Role::RenderServer)) << why;
    const uint64_t handlesAfterOpen = kernel_model::model.nextHandle;
    const size_t freedAfterOpen = kernel_model::model.freed.size();

    gm20b::Texture a, b, fp16;
    ASSERT_TRUE(dev.createCompressedTexture(256, 256, kBGRA8, gm20b::kCompKindC32, a));
    ASSERT_TRUE(dev.createCompressedTexture(256, 256, kBGRA8, gm20b::kCompKindC32, b));
    ASSERT_TRUE(dev.createCompressedTexture(256, 256, kRGBA16F, gm20b::kCompKindC64, fp16));
    EXPECT_TRUE(a.comptags);
    EXPECT_TRUE(b.comptags);
    EXPECT_TRUE(fp16.comptags);
    EXPECT_NE(a.va, b.va);
    EXPECT_EQ(a.va & ~(gm20b::kCompTileAlign - 1), a.va);
    EXPECT_EQ(b.va & ~(gm20b::kCompTileAlign - 1), b.va);
    EXPECT_EQ(fp16.va & ~(gm20b::kCompTileAlign - 1), fp16.va);
    EXPECT_EQ(kernel_model::model.nextHandle, handlesAfterOpen)
        << "first-frame targets sub-allocate with zero BoAllocs";

    dev.destroyTexture(a);
    dev.destroyTexture(b);
    dev.destroyTexture(fp16);
    EXPECT_EQ(kernel_model::model.freed.size(), freedAfterOpen) << "sub-allocated spans return to the pool chunk";
}

TEST_F(DevicePrivateComp, HeapCompressedTextureMakeAliasableReusesSpanAndRespectsShortageLease)
{
    gm20b::TextureAsk ask;
    ask.kind = gm20b::TextureAsk::Plain;
    ask.width = 256;
    ask.height = 256;
    ask.format = kBGRA8;
    ask.tiled = true;

    gm20b::Texture probe;
    ASSERT_FALSE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, probe));
    settle();
    ASSERT_GT(gm20b::DeviceHarness::compPoolChunks(dev, gm20b::kCompKindC32), 0u);

    gm20b::Texture t0;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, t0));
    ASSERT_TRUE(t0.comptags);
    ASSERT_FALSE(t0.arena);
    const uint64_t va0 = t0.va;
    const uint64_t handlesBeforeAlias = kernel_model::model.nextHandle;

    dev.makeArenaAliasable(t0);
    dev.makeArenaAliasable(t0);

    gm20b::Texture t1;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, t1));
    EXPECT_TRUE(t1.comptags);
    EXPECT_EQ(t1.va, va0);
    EXPECT_EQ(kernel_model::model.nextHandle, handlesBeforeAlias) << "zero new BoAllocs on aliased reuse";

    const uint64_t refusedBefore = dev.stats.compFailed.load();
    kernel_model::model.refuseAllocCount = 1;
    gm20b::Texture larger;
    ASSERT_FALSE(dev.createCompressedTexture(2 * kW, kH, kBGRA8, gm20b::kCompKindC32, larger));
    settle();
    ASSERT_GT(dev.stats.compFailed.load(), refusedBefore);

    const size_t freedWhileAliased = kernel_model::model.freed.size();
    dev.destroyTexture(t1);
    EXPECT_EQ(kernel_model::model.freed.size(), freedWhileAliased)
        << "chunk stays mapped while aliased t0 is still alive";

    dev.destroyTexture(t0);
    EXPECT_GT(kernel_model::model.freed.size(), freedWhileAliased)
        << "dropping t0 releases the alias lease and frees the chunk for the shortage";
}

TEST_F(DevicePrivateComp, HeapCompressedZetaMakeAliasableReusesSpanWithoutVaCollision)
{
    constexpr uint32_t kDepth32F = 252;
    gm20b::TextureAsk ask;
    ask.kind = gm20b::TextureAsk::Zeta;
    ask.width = 256;
    ask.height = 256;
    ask.format = kDepth32F;
    ask.levels = 1;
    ask.layers = 1;
    ask.samples = 1;

    gm20b::Texture warm;
    ASSERT_FALSE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindZF32, warm));
    settle();
    ASSERT_GT(gm20b::DeviceHarness::compPoolChunks(dev, gm20b::kCompKindZF32), 0u);

    gm20b::Texture z0;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindZF32, z0));
    ASSERT_TRUE(z0.comptags);
    ASSERT_TRUE(z0.zeta);
    const uint64_t va0 = z0.va;
    const uint64_t handlesBefore = kernel_model::model.nextHandle;

    dev.makeArenaAliasable(z0);
    gm20b::Texture z1;
    ASSERT_TRUE(dev.createOwnedZeta(256, 256, kDepth32F, 1, true, z1));
    EXPECT_TRUE(z1.comptags);
    EXPECT_EQ(z1.va, va0);
    EXPECT_EQ(kernel_model::model.nextHandle, handlesBefore);

    const size_t freedBefore = kernel_model::model.freed.size();
    dev.destroyTexture(z0);
    EXPECT_EQ(kernel_model::model.freed.size(), freedBefore);

    gm20b::Texture z2;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindZF32, z2));
    EXPECT_NE(z2.va, z1.va) << "z1's span is still reserved and not handed out again";

    dev.destroyTexture(z2);
    dev.destroyTexture(z1);
}

TEST_F(DevicePrivateComp, StandaloneHeapCompressedTextureMakeAliasableAdoptsAndReusesBo)
{
    // 2048x1024 BGRA8 is 8 MiB, exceeding compChunkMaxAlloc(), so it takes a standalone Bo.
    gm20b::TextureAsk ask;
    ask.kind = gm20b::TextureAsk::Plain;
    ask.width = 2048;
    ask.height = 1024;
    ask.format = kBGRA8;
    ask.tiled = true;

    gm20b::Texture warm;
    ASSERT_FALSE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, warm));
    awaitMade();

    gm20b::Texture big0;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, big0));
    ASSERT_TRUE(big0.comptags);
    const uint64_t va0 = big0.va;
    const uint64_t handlesBefore = kernel_model::model.nextHandle;

    dev.makeArenaAliasable(big0);
    gm20b::Texture big1;
    ASSERT_TRUE(dev.createHeapCompressedTexture(ask, gm20b::kCompKindC32, big1));
    EXPECT_TRUE(big1.comptags);
    EXPECT_EQ(big1.va, va0);
    EXPECT_EQ(kernel_model::model.nextHandle, handlesBefore) << "standalone BO adopted into pool and reused";

    dev.destroyTexture(big1);
    dev.destroyTexture(big0);
}

namespace {

std::vector<std::pair<uint32_t, uint32_t>> decodeSubc0(size_t firstJob)
{
    std::vector<std::pair<uint32_t, uint32_t>> out;
    const auto &jobs = kernel_model::model.jobs;
    for (size_t j = firstJob; j < jobs.size(); ++j)
        for (const TegraGM20BAbiPush &push : jobs[j].pushes) {
            const auto *w = reinterpret_cast<const uint32_t *>(kernel_model::model.host(push.va));
            for (uint32_t i = 0; w && i < push.dwords;) {
                const uint32_t hdr = w[i++], op = hdr >> 29, subc = (hdr >> 13) & 7, m = (hdr & 0xfff) << 2,
                               n = (hdr >> 16) & 0x1fff;
                if (!hdr)
                    continue;
                if (op == 7)
                    break;
                if (op == 4) {
                    if (subc == 0)
                        out.push_back({m, n});
                    continue;
                }
                for (uint32_t k = 0; k < n && i < push.dwords; ++k, ++i) {
                    const uint32_t method = m + 4 * (op == 1 ? k : op == 5 && k ? 1 : 0);
                    if (subc == 0)
                        out.push_back({method, w[i]});
                }
            }
        }
    return out;
}

gm20b::Pipeline *makePassPipeline(gm20b::Device &dev, const char *key, uint64_t hash)
{
    gm20b::RuntimeRecord r;
    r.keyString = key;
    for (gm20b::CapturedProgram &p : r.programs) {
        p.image.assign(80 + 64, 0);
        p.gprs = 8;
    }
    r.pipeline.keyHash = hash;
    r.blob = {0x1a00, 0x1111};
    std::string why;
    gm20b::Pipeline *pl = dev.addRecord(r, false, why);
    EXPECT_NE(pl, nullptr) << why;
    return pl;
}

}  // namespace

TEST(DeviceMemorylessElision, UntouchedC1C2SkipBackingsCTBindingAndKeep128x128TiledCache)
{
    constexpr uint32_t kR32F = 55;
    kernel_model::model = {};
    kernel_model::model.infoFlags = TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache | TegraGM20BInfoCompression;
    gm20b::Device dev;
    std::string why;
    ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, why)) << why;

    gm20b::Texture c0, c1, c2;
    ASSERT_TRUE(dev.createTexture(256, 256, kBGRA8, c0, false, true));
    ASSERT_TRUE(dev.createMemoryless(256, 256, kRGBA16F, c1));
    ASSERT_TRUE(dev.createMemoryless(256, 256, kR32F, c2));

    gm20b::Pipeline *a1Pipe = makePassPipeline(dev, "samples=1 c0=80:15:0 ds=0/0 ", 0xa101);
    gm20b::Pipeline *a3Pipe = makePassPipeline(dev, "samples=1 c0=80:15:0 c1=115:0:0 c2=55:0:0 ds=0/0 ", 0xa301);
    ASSERT_NE(a1Pipe, nullptr);
    ASSERT_NE(a3Pipe, nullptr);

    {
        gm20b::CommandBuffer *warm = dev.begin();
        uint32_t seq = 0;
        ASSERT_TRUE(warm->commit(seq));
    }

    const uint64_t handlesBefore = kernel_model::model.nextHandle;
    const size_t firstJob = kernel_model::model.jobs.size();
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);

    {
        gm20b::PassDesc p;
        p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Clear, true, false, {0, 0, 0, 1}};
        p.count = 1;
        p.mayFetch = false;
        gm20b::RenderEncoder *e = cb->render(p);
        ASSERT_NE(e, nullptr);
        e->setPipeline(a1Pipe);
        const char *drawWhy = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &drawWhy)) << (drawWhy ? drawWhy : "");
        e->end();
    }

    {
        gm20b::PassDesc p;
        p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Load, true, false, {}};
        p.color[1] = {&c1, nullptr, 0, 0, gm20b::ColorAttachment::Clear, false, true, {}};
        p.color[2] = {&c2, nullptr, 0, 0, gm20b::ColorAttachment::Clear, false, true, {}};
        p.count = 3;
        p.mayFetch = false;
        gm20b::RenderEncoder *e = nullptr;
        {
            gm20b::ScopedPassMemorylessHints hints({0b110u, false});
            e = cb->render(p);
        }
        ASSERT_NE(e, nullptr);
        e->setPipeline(a3Pipe);
        const char *drawWhy = nullptr;
        ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &drawWhy)) << (drawWhy ? drawWhy : "");
        e->end();
        EXPECT_EQ(cb->skips, 0u) << "A3 draw must NOT be skipped for format mismatch";
        EXPECT_NE(e->target(0), nullptr);
        EXPECT_EQ(e->target(1), nullptr);
        EXPECT_EQ(e->target(2), nullptr);
        EXPECT_TRUE(gm20b::DeviceHarness::clears(*e).empty());
    }

    uint32_t seq = 0;
    ASSERT_TRUE(cb->commit(seq));
    EXPECT_EQ(kernel_model::model.nextHandle, handlesBefore) << "zero DRAM backings allocated for untouched c1/c2";

    const auto methods = decodeSubc0(firstJob);
    std::vector<uint32_t> ctSelects, tileSizes;
    for (const auto &[m, v] : methods) {
        if (m == NVB197_SET_CT_SELECT)
            ctSelects.push_back(v);
        else if (m == gm20b::SET_TILED_CACHE_TILE_SIZE)
            tileSizes.push_back(v);
    }
    ASSERT_EQ(ctSelects.size(), 2u);
    EXPECT_EQ(ctSelects[0], gm20b::targetSelect(1));
    EXPECT_EQ(ctSelects[1], gm20b::targetSelect(1)) << "A3 elides c1/c2 so CT_SELECT stays count=1";
    EXPECT_TRUE(tileSizes.empty()) << "128x128 tile size never shrinks from 4 B/px to 16 B/px";

    dev.destroyTexture(c2);
    dev.destroyTexture(c1);
    dev.destroyTexture(c0);
}

TEST(DeviceMemorylessElision, SparseUntouchedMemorylessPreservesMrtSlotIndicesAndBpp)
{
    constexpr uint32_t kR32F = 55;
    kernel_model::model = {};
    kernel_model::model.infoFlags = TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache | TegraGM20BInfoCompression;
    gm20b::Device dev;
    std::string why;
    ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, why)) << why;

    gm20b::Texture c0, c1, c2;
    ASSERT_TRUE(dev.createTexture(128, 128, kBGRA8, c0, false, true));
    ASSERT_TRUE(dev.createMemoryless(128, 128, kRGBA16F, c1));
    ASSERT_TRUE(dev.createMemoryless(128, 128, kR32F, c2));
    gm20b::Pipeline *pipe = makePassPipeline(dev, "samples=1 c0=80:15:0 c1=115:0:0 c2=55:15:0 ds=0/0 ", 0xa302);
    ASSERT_NE(pipe, nullptr);

    const size_t firstJob = kernel_model::model.jobs.size();
    gm20b::CommandBuffer *cb = dev.begin();
    gm20b::PassDesc p;
    p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Clear, true, false, {}};
    p.color[1] = {&c1, nullptr, 0, 0, gm20b::ColorAttachment::Clear, false, true, {}};
    p.color[2] = {&c2, nullptr, 0, 0, gm20b::ColorAttachment::Clear, false, true, {}};
    p.count = 3;
    p.mayFetch = false;
    gm20b::RenderEncoder *e = nullptr;
    {
        gm20b::ScopedPassMemorylessHints hints({0b010u, false});
        e = cb->render(p);
    }
    ASSERT_NE(e, nullptr);
    e->setPipeline(pipe);
    const char *drawWhy = nullptr;
    ASSERT_TRUE(e->draw(kTriangle, 0, 3, 1, 0, &drawWhy)) << (drawWhy ? drawWhy : "");
    e->end();
    EXPECT_NE(e->target(0), nullptr);
    EXPECT_EQ(e->target(1), nullptr);
    EXPECT_NE(e->target(2), nullptr) << "touched c2 stays backed at slot 2";
    uint32_t seq = 0;
    ASSERT_TRUE(cb->commit(seq));

    const auto methods = decodeSubc0(firstJob);
    uint32_t ctSelect = 0, slot1Fmt = ~0u, slot2Fmt = 0, tileSize = gm20b::kTiledCacheDefaultSize;
    for (const auto &[m, v] : methods) {
        if (m == NVB197_SET_CT_SELECT)
            ctSelect = v;
        else if (m == NVB197_SET_COLOR_TARGET_FORMAT(1))
            slot1Fmt = v;
        else if (m == NVB197_SET_COLOR_TARGET_FORMAT(2))
            slot2Fmt = v;
        else if (m == gm20b::SET_TILED_CACHE_TILE_SIZE)
            tileSize = v;
    }
    EXPECT_EQ(ctSelect, gm20b::targetSelect(3)) << "slot 2 stays at index 2 without renumbering";
    EXPECT_EQ(slot1Fmt, 0u) << "elided hole at slot 1 is written with FORMAT=DISABLED";
    EXPECT_NE(slot2Fmt, 0u) << "slot 2 carries R32F target format";
    EXPECT_EQ(tileSize, gm20b::tiledCacheTileSize(8)) << "totalBpp = 4 (c0) + 4 (c2) = 8, excluding elided 8 B/px c1";

    dev.destroyTexture(c2);
    dev.destroyTexture(c1);
    dev.destroyTexture(c0);
}

TEST(DeviceMemorylessElision, TouchedOrLoadedOrStoredOrUntouchedDepthRespectAllInvariants)
{
    constexpr uint32_t kDepth32F = 252;
    kernel_model::model = {};
    kernel_model::model.infoFlags = TegraGM20BInfoHostImport | TegraGM20BInfoTiledCache | TegraGM20BInfoCompression;
    gm20b::Device dev;
    std::string why;
    ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, why)) << why;

    gm20b::Texture c0, c1, z;
    ASSERT_TRUE(dev.createTexture(128, 128, kBGRA8, c0, false, true));
    ASSERT_TRUE(dev.createMemoryless(128, 128, kRGBA16F, c1));
    ASSERT_TRUE(dev.createMemoryless(64, 64, kDepth32F, z));

    for (int mode = 0; mode < 4; ++mode) {
        SCOPED_TRACE(mode);
        gm20b::CommandBuffer *cb = dev.begin();
        gm20b::PassDesc p;
        p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Clear, true, false, {}};
        p.color[1] = {
            &c1,       nullptr,   0, 0, mode == 1 ? gm20b::ColorAttachment::Load : gm20b::ColorAttachment::Clear,
            mode == 2, mode != 2, {}};
        p.count = 2;
        if (mode == 3)
            p.storageMask = 0b10u;
        gm20b::RenderEncoder *e = nullptr;
        {
            gm20b::ScopedPassMemorylessHints hints({mode == 0 ? uint8_t(0) : uint8_t(0b10u), false});
            e = cb->render(p);
        }
        ASSERT_NE(e, nullptr);
        e->end();
        EXPECT_NE(e->target(1), nullptr) << "must not elide when touched/loaded/stored/storage-bound";
        uint32_t seq = 0;
        ASSERT_TRUE(cb->commit(seq));
    }

    {
        const size_t firstJob = kernel_model::model.jobs.size();
        gm20b::CommandBuffer *cb = dev.begin();
        gm20b::PassDesc p;
        p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Clear, true, false, {}};
        p.count = 1;
        p.depthStencil = {&z, true, false, 1.0f, 0, false, false, false, true, false};
        gm20b::RenderEncoder *e = nullptr;
        {
            gm20b::ScopedPassMemorylessHints hints({0, true});
            e = cb->render(p);
        }
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->areaWidth(), 64u);
        EXPECT_EQ(e->areaHeight(), 64u);
        EXPECT_EQ(e->depthTarget(), nullptr);
        e->end();
        uint32_t seq = 0;
        ASSERT_TRUE(cb->commit(seq));
        const auto methods = decodeSubc0(firstJob);
        uint32_t ztSelect = ~0u;
        for (const auto &[m, v] : methods)
            if (m == NVB197_SET_ZT_SELECT)
                ztSelect = v;
        EXPECT_EQ(ztSelect, 0u);
    }

    {
        gm20b::CommandBuffer *cb = dev.begin();
        gm20b::PassDesc p;
        p.color[0] = {&c0, nullptr, 0, 0, gm20b::ColorAttachment::Clear, true, false, {}};
        p.count = 1;
        p.depthStencil = {&z, true, false, 1.0f, 0, false, true, false, true, false};
        gm20b::RenderEncoder *e = nullptr;
        {
            gm20b::ScopedPassMemorylessHints hints({0, true});
            e = cb->render(p);
        }
        ASSERT_NE(e, nullptr);
        EXPECT_NE(e->depthTarget(), nullptr);
        e->end();
        uint32_t seq = 0;
        ASSERT_TRUE(cb->commit(seq));
    }

    dev.destroyTexture(z);
    dev.destroyTexture(c1);
    dev.destroyTexture(c0);
}

class DevicePrivateCompServer : public DevicePrivateComp {
protected:
    gm20b::Device::Role role() const override
    {
        return gm20b::Device::Role::RenderServer;
    }
};

// The render server's critical release gives back the compressed chunk it made ahead at its open while no target is in
// it, and a mild one keeps it (compTrim takes only made buffers no backing took and chunks nothing is placed in)
TEST_F(DevicePrivateCompServer, ACriticalReleaseGivesBackCompressedMemoryMadeAhead)
{
    settle();
    const uint32_t prearmed = gm20b::DeviceHarness::compPoolChunks(dev);
    ASSERT_GT(prearmed, 0u) << "the render server made no compressed memory ahead";
    dev.trim(false);
    EXPECT_EQ(gm20b::DeviceHarness::compPoolChunks(dev), prearmed) << "a mild release gave back compressed memory";
    dev.trim(true);
    EXPECT_EQ(gm20b::DeviceHarness::compPoolChunks(dev), 0u) << "compressed memory made ahead outlives the release";
}

// What its critical release leaves: a target placed in a compressed chunk keeps the chunk and its compression
TEST_F(DevicePrivateCompServer, ACriticalReleaseKeepsALiveTargetsCompressedMemory)
{
    settle();
    gm20b::Texture live;
    ASSERT_TRUE(dev.createMipTexture(128, 128, kBGRA8, 3, live, nullptr, gm20b::kCompKindC32));
    ASSERT_TRUE(dev.privateCompressed(live)) << "the target took none of the compressed memory made ahead";
    settle();
    dev.trim(true);
    EXPECT_TRUE(dev.privateCompressed(live)) << "the release took a live target's compressed memory";
    EXPECT_GT(gm20b::DeviceHarness::compPoolChunks(dev), 0u) << "the chunk a live target is placed in went back";
    dev.destroyTexture(live);
}

TEST_F(DevicePrivateComp, PreparedHeapTextureHeadersMatchFullLayout)
{
    uint32_t arena = 0;
    ASSERT_TRUE(dev.createArena(16u << 20, true, arena));

    auto makeAsk = [](gm20b::TextureAsk::Kind kind, uint32_t w, uint32_t h, uint32_t fmt, uint32_t levels = 1,
                      uint32_t layers = 1, uint32_t samples = 1, bool storeViews = false) {
        gm20b::TextureAsk ask;
        ask.kind = kind;
        ask.width = w;
        ask.height = h;
        ask.format = fmt;
        ask.tiled = true;
        ask.levels = levels;
        ask.layers = layers;
        ask.samples = samples;
        ask.storeViews = storeViews;
        ask.sampled = true;
        ask.type = layers > 1 ? gm20b::fx::kTexTwoDArray : gm20b::fx::kTexTwoD;
        return ask;
    };

    const gm20b::TextureAsk cases[] = {
        makeAsk(gm20b::TextureAsk::Plain, 640, 360, kBGRA8),
        makeAsk(gm20b::TextureAsk::Plain, 320, 180, 81),  // BGRA8Unorm_sRGB
        makeAsk(gm20b::TextureAsk::Plain, 160, 90, 115),  // RGBA16Float
        makeAsk(gm20b::TextureAsk::Mips, 96, 64, kBGRA8, 4, 1, 1, true),
        makeAsk(gm20b::TextureAsk::Mips, 128, 128, 81, 4, 1, 1, true),
        makeAsk(gm20b::TextureAsk::Array, 64, 64, kBGRA8, 1, 3, 1, false),
        makeAsk(gm20b::TextureAsk::Multisample, 64, 64, kBGRA8, 1, 1, 4, false),
        makeAsk(gm20b::TextureAsk::Zeta, 128, 128, 252, 1, 1, 1, false),
    };

    for (const gm20b::TextureAsk &ask : cases) {
        gm20b::Device::PreparedHeapTexture prepared;
        ASSERT_TRUE(gm20b::Device::prepareHeapTexture(ask, 0, prepared))
            << "kind=" << int(ask.kind) << " fmt=" << ask.format;

        gm20b::Texture full, fast;
        ASSERT_TRUE(dev.arenaTexture({arena, std::nullopt}, ask, full));
        ASSERT_TRUE(dev.createPreparedHeapArena(arena, prepared, fast));

        EXPECT_EQ(fast.width, full.width);
        EXPECT_EQ(fast.height, full.height);
        EXPECT_EQ(fast.pitch, full.pitch);
        EXPECT_EQ(fast.blockLinear, full.blockLinear);
        EXPECT_EQ(fast.blockHeight, full.blockHeight);
        EXPECT_EQ(fast.layerBytes, full.layerBytes);
        EXPECT_EQ(fast.type, full.type);
        EXPECT_EQ(fast.layers, full.layers);
        EXPECT_EQ(fast.samples, full.samples);
        EXPECT_EQ(fast.zeta, full.zeta);

        auto fullTic = gm20b::DeviceHarness::header(dev, full.tic);
        auto fastTic = gm20b::DeviceHarness::header(dev, fast.tic);
        gm20b::ticAt(fullTic.data(), 0x12345678000ull);
        gm20b::ticAt(fastTic.data(), 0x12345678000ull);
        EXPECT_EQ(fastTic, fullTic) << "main TIC mismatch kind=" << int(ask.kind) << " fmt=" << ask.format;

        if (ask.storeViews) {
            ASSERT_NE(full.chain, nullptr);
            ASSERT_NE(fast.chain, nullptr);
            EXPECT_EQ(fast.chain->storeWord0, full.chain->storeWord0);
            for (uint32_t level = 0; level < ask.levels; ++level) {
                ASSERT_NE(full.chain->levelStoreTic[level], 0u);
                ASSERT_NE(fast.chain->levelStoreTic[level], 0u);
                auto fullStore = gm20b::DeviceHarness::header(dev, full.chain->levelStoreTic[level]);
                auto fastStore = gm20b::DeviceHarness::header(dev, fast.chain->levelStoreTic[level]);
                gm20b::ticAt(fullStore.data(), 0x12345678000ull);
                gm20b::ticAt(fastStore.data(), 0x12345678000ull);
                EXPECT_EQ(fastStore, fullStore) << "level " << level << " store TIC mismatch";
            }
        }
        dev.destroyTexture(fast);
        dev.destroyTexture(full);
    }
    dev.destroyArena(arena);
}
}  // namespace
