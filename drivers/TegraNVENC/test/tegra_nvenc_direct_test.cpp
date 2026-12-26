// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraNVENCDirect.cpp's ownership of a native picture NVENC reads in place, through its own begin and end over the
// real SwitchGpuOwnership.cpp: tegra_nvenc_run calls begin, writes and submits the job's stream, then calls end, which
// commits (or, for a job not queued, aborts) the transaction begin opened.
#include "drivers/TegraGM20B/test/switch_gpu_backing_fixture.h"
#include "drivers/TegraNVENC/TegraNVENCDirect.cpp"
#include <vector>

namespace {
constexpr uint32_t kSyncpt = 170, kBridgeSyncpt = 190;
int gBridgesLive, gBridgesSubmitted, gBridgeSubmitError, gBridgeFailed;
std::vector<const switch_gpu_bridge *> gBridgesWatched;
IOReturn gLookupResult = -1;
int gAcquireResult = -95;
OSObject *gAcquireOwner = nullptr;
SwitchNativeSurfaceView gAcquireView = {};
void *gMapResult = nullptr;

int nvencStatus(const switch_gpu_backing_token *token)
{
    return status(token);
}

// tegra_nvenc_run's work between begin and end (the stream written, the submit, the inputs' record) reuses the stack
// begin returned from.
__attribute__((noinline)) void runBetweenBeginAndEnd()
{
    volatile uint8_t stack[16384];
    for (auto &byte : stack)
        byte = 0;
}

struct Picture {
    switch_gpu_backing *native = backing(), *logical = backing();
    volatile uint64_t generation = 1, representation = 1;

    ~Picture()
    {
        switch_gpu_backing_release(native);
        switch_gpu_backing_release(logical);
    }

    TegraNVENCDirect direct()
    {
        TegraNVENCDirect d = {};
        d.view.native = native;
        d.view.logical = logical;
        d.view.guard = {logical, &generation, 1};
        d.view.representation = {native, &representation, 1};
        d.map = reinterpret_cast<void *>(0x1);
        return d;
    }
};

// What a GM20B job on queue 9 would wait for before writing `allocation`.
std::vector<switch_gpu_backing_token> writerWaits(switch_gpu_backing *allocation)
{
    switch_gpu_backing_use use = {allocation, SWITCH_GPU_BACKING_WRITE, 0};
    const auto completion = token(9, 100);
    switch_gpu_backing_transaction transaction = {};
    EXPECT_EQ(switch_gpu_backing_begin(&use, 1, &completion, &transaction), 0);
    switch_gpu_backing_token waits[4] = {};
    uint32_t count = 0;
    EXPECT_EQ(switch_gpu_backing_dependencies(&transaction, waits, 4, &count), 0);
    switch_gpu_backing_abort(&transaction);
    return {waits, waits + count};
}

class NVENCDirect : public Backing {
protected:
    void SetUp() override
    {
        Backing::SetUp();
        static bool registered;
        if (!registered) {
            const switch_gpu_backing_engine nvenc = {nvencStatus, wait, retain, release, 32};
            ASSERT_EQ(switch_gpu_backing_register_engine(SWITCH_GPU_ENGINE_NVENC, &nvenc), 0);
            registered = true;
        }
        gLookupResult = -1;
        gAcquireResult = -95;
        gAcquireOwner = nullptr;
        gAcquireView = {};
        gMapResult = nullptr;
        gBridgeSubmitError = 0;
        gBridgeFailed = 0;
    }

    void TearDown() override
    {
        Backing::TearDown();
    }
};
}  // namespace

extern "C" {
uint32_t tegra_nvenc_syncpt(void)
{
    return kSyncpt;
}

void tegra_nvenc_native_unmap(void *)
{}

void *tegra_nvenc_native_map(switch_gpu_backing *, uint64_t *iova, uint64_t *size)
{
    if (!gMapResult)
        return nullptr;
    *iova = 0x20000000u;
    *size = 4u << 20;
    return gMapResult;
}

IOReturn tegra_vic_surface_lookup(uint32_t, task_t, TegraVICSurface *)
{
    return gLookupResult;
}

void tegra_vic_surface_release(TegraVICSurface *)
{}
}

// The GPU-to-host1x bridge (SwitchGpuBridge.h, its own test in TegraGM20B/test): covers the tokens it was given, and
// increments kBridgeSyncpt to its threshold once they have all completed.
struct switch_gpu_bridge {
    std::vector<switch_gpu_backing_token> tokens;
    uint32_t threshold;
};

extern "C" {
int switch_gpu_bridge_submit(const switch_gpu_backing_token *tokens, uint32_t count, switch_gpu_bridge **bridge)
{
    if (gBridgeSubmitError)
        return gBridgeSubmitError;
    *bridge = new switch_gpu_bridge{{tokens, tokens + count}, 1000u + static_cast<uint32_t>(gBridgesSubmitted++)};
    gBridgesLive++;
    return 0;
}

int switch_gpu_bridge_wait_room(void)
{
    return 0;
}

int switch_gpu_bridge_covers(const switch_gpu_bridge *bridge, const switch_gpu_backing_token *token)
{
    for (const auto &held : bridge->tokens)
        if (held.engine == token->engine && held.queue == token->queue && held.value == token->value)
            return 1;
    return 0;
}

void switch_gpu_bridge_syncpoint(const switch_gpu_bridge *bridge, uint32_t *syncpoint, uint32_t *threshold)
{
    *syncpoint = kBridgeSyncpt;
    *threshold = bridge->threshold;
}

int switch_gpu_bridge_failed(const switch_gpu_bridge *)
{
    return gBridgeFailed;
}

int switch_gpu_bridge_source_failure(const switch_gpu_bridge *)
{
    return 0;
}

int switch_gpu_bridge_submit_watched(const switch_gpu_backing_token *tokens, uint32_t count, switch_gpu_bridge **bridge)
{
    const int error = switch_gpu_bridge_submit(tokens, count, bridge);
    if (!error)
        gBridgesWatched.push_back(*bridge);
    return error;
}

void switch_gpu_bridge_release(switch_gpu_bridge **bridge)
{
    if (!*bridge)
        return;
    delete *bridge;
    *bridge = nullptr;
    gBridgesLive--;
}
}

switch_gpu_backing_token tegra_nvenc_token(uint32_t fence)
{
    return {fence, 1, SWITCH_GPU_ENGINE_NVENC, kSyncpt};
}

int switch_native_surface_acquire(const TegraVICSurface *, SwitchNativeSurfaceView *view, bool, bool)
{
    if (gAcquireResult)
        return gAcquireResult;
    *view = gAcquireView;
    if (gAcquireOwner)
        view->owner = gAcquireOwner;
    return 0;
}

void switch_native_surface_release(SwitchNativeSurfaceView *)
{}

// Boot 18 (T-v4b): the job's commit read the picture's backings from the use array begin had kept on its own frame,
// overwritten by then, and stored through a null access list. The commit records the read on the picture's backings
// and unlocks them, however the stack was used in between.
TEST_F(NVENCDirect, AQueuedReadCommitsOnThePicturesBackingsAfterTheStackBetweenIsReused)
{
    Picture picture;
    auto d = picture.direct();
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 99;
    ASSERT_EQ(begin(&d, 41, waits, &count), 0);
    EXPECT_EQ(count, 0u);
    runBetweenBeginAndEnd();
    void *retiredMap = nullptr;
    switch_gpu_bridge *retiredBridge = nullptr;
    end(&d, 41, true, &retiredMap, &retiredBridge);
    EXPECT_EQ(d.map, nullptr) << "the mapping transfers into the pre-allocated flight slot";
    EXPECT_EQ(retiredMap, reinterpret_cast<void *>(0x1));
    EXPECT_EQ(retiredBridge, nullptr);
    for (auto *allocation : {picture.native, picture.logical}) {
        const auto waitsFor = writerWaits(allocation);
        ASSERT_EQ(waitsFor.size(), 1u) << "a later writer waits for NVENC's read";
        EXPECT_EQ(waitsFor[0].engine, uint32_t(SWITCH_GPU_ENGINE_NVENC));
        EXPECT_EQ(waitsFor[0].value, 41u);
    }
}

TEST_F(NVENCDirect, AJobNotQueuedAbortsAndLeavesNothingBehind)
{
    Picture picture;
    auto d = picture.direct();
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 0;
    ASSERT_EQ(begin(&d, 42, waits, &count), 0);
    runBetweenBeginAndEnd();
    end(&d, 42, false, nullptr, nullptr);
    EXPECT_EQ(d.map, reinterpret_cast<void *>(0x1));
    EXPECT_TRUE(writerWaits(picture.native).empty());
    EXPECT_TRUE(writerWaits(picture.logical).empty());
}

// The picture's decode still running: the job's stream waits for it on NVDEC's syncpoint, and the commit still finds
// both backings.
TEST_F(NVENCDirect, APendingDecodeIsWaitedForAndTheReadStillCommits)
{
    Picture picture;
    const auto decode = token(162, 7, SWITCH_GPU_ENGINE_NVDEC);
    ASSERT_EQ(publish(picture.native, SWITCH_GPU_BACKING_WRITE, decode), 0);
    auto d = picture.direct();
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 0;
    ASSERT_EQ(begin(&d, 43, waits, &count), 0);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(waits[0].syncpt, 162u);
    EXPECT_EQ(waits[0].threshold, 7u);
    runBetweenBeginAndEnd();
    void *retiredMap = nullptr;
    switch_gpu_bridge *retiredBridge = nullptr;
    end(&d, 43, true, &retiredMap, &retiredBridge);
    EXPECT_EQ(retiredMap, reinterpret_cast<void *>(0x1));
    complete(decode);
    const auto waitsFor = writerWaits(picture.native);
    ASSERT_EQ(waitsFor.size(), 1u);
    EXPECT_EQ(waitsFor[0].engine, uint32_t(SWITCH_GPU_ENGINE_NVENC));
}

// A picture a GM20B job still writes (a GPU-rendered frame) is read in place behind the GPU-to-host1x bridge: prepare's
// pass submits the bridge for the writer, the job's stream waits on the bridge's syncpoint with the writer as its
// input's producer, and the bridge transfers into the flight slot with zero per-frame allocation.
TEST_F(NVENCDirect, AGpuWriterIsOrderedOnTheBridge)
{
    Picture picture;
    const auto render = token(9, 21, SWITCH_GPU_ENGINE_GM20B);
    ASSERT_EQ(publish(picture.native, SWITCH_GPU_BACKING_WRITE, render), 0);
    auto d = picture.direct();
    gBridgesWatched.clear();
    ASSERT_EQ(bridgeGpuWriters(&d), 0);
    ASSERT_NE(d.bridge, nullptr);
    EXPECT_EQ(gBridgesWatched, std::vector<const switch_gpu_bridge *>{d.bridge});
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 0;
    ASSERT_EQ(begin(&d, 44, waits, &count), 0);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(waits[0].syncpt, kBridgeSyncpt);
    EXPECT_EQ(waits[0].threshold, d.bridge->threshold);
    EXPECT_EQ(waits[0].producer.engine, uint32_t(SWITCH_GPU_ENGINE_GM20B)) << "a failed render fails the frame";
    runBetweenBeginAndEnd();
    void *retiredMap = nullptr;
    switch_gpu_bridge *retiredBridge = nullptr;
    end(&d, 44, true, &retiredMap, &retiredBridge);
    EXPECT_EQ(d.bridge, nullptr);
    EXPECT_EQ(d.map, nullptr);
    ASSERT_NE(retiredBridge, nullptr);
    EXPECT_EQ(gBridgesLive, 1) << "held in the flight slot until NVENC's job retires";
    switch_gpu_bridge_release(&retiredBridge);
    EXPECT_EQ(gBridgesLive, 0);
    complete(render);
}

// A GPU writer that came after prepare's pass is not covered: the picture goes through VIC.
TEST_F(NVENCDirect, AGpuWriterTheBridgeDoesNotCoverSendsThePictureThroughVIC)
{
    Picture picture;
    auto d = picture.direct();
    ASSERT_EQ(bridgeGpuWriters(&d), 0);
    EXPECT_EQ(d.bridge, nullptr) << "nothing to bridge";
    const auto render = token(9, 22, SWITCH_GPU_ENGINE_GM20B);
    ASSERT_EQ(publish(picture.native, SWITCH_GPU_BACKING_WRITE, render), 0);
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 0;
    EXPECT_EQ(begin(&d, 45, waits, &count), -11);
    EXPECT_TRUE(writerWaits(picture.logical).empty()) << "the transaction was given up";
    complete(render);
}

TEST_F(NVENCDirect, DirectPrepareRefusalsNameTheirReason)
{
    TegraNVENCSubmit submit = {}, patched = {};
    submit.source.surface_id = 42;
    TegraNVENCDirect direct = {};
    const char *why = nullptr;

    gLookupResult = -1;
    EXPECT_EQ(tegra_nvenc_direct_prepare(&submit, nullptr, &direct, &patched, &why), -95);
    ASSERT_NE(why, nullptr);
    EXPECT_NE(std::string(why).find("lookup"), std::string::npos) << why;

    gLookupResult = 0;
    for (int err : {-2, -16, static_cast<int>(SWITCH_GPU_BACKING_STALE), -95, -5}) {
        gAcquireResult = err;
        why = nullptr;
        EXPECT_EQ(tegra_nvenc_direct_prepare(&submit, nullptr, &direct, &patched, &why), -95) << err;
        ASSERT_NE(why, nullptr) << err;
        EXPECT_NE(why[0], '\0') << err;
    }

    gAcquireResult = 0;
    gAcquireOwner = nullptr;
    why = nullptr;
    EXPECT_EQ(tegra_nvenc_direct_prepare(&submit, nullptr, &direct, &patched, &why), -95);
    ASSERT_NE(why, nullptr);
    EXPECT_NE(std::string(why).find("owner"), std::string::npos) << why;
}

TEST_F(NVENCDirect, DirectPrepareBridgesGpuRenderedBL2AndNamesBridgeFailures)
{
    Picture picture;
    const auto render = token(9, 31, SWITCH_GPU_ENGINE_GM20B);
    ASSERT_EQ(publish(picture.native, SWITCH_GPU_BACKING_WRITE, render), 0);

    TegraNVENCSubmit submit = {}, patched = {};
    submit.source.surface_id = 42;
    submit.source.format = 0x34323076u;
    submit.source.width = 1280;
    submit.source.height = 720;
    submit.entry_count = 2;
    submit.entries[0] = {NVC5B7_SET_IN_CUR_PIC, TEGRA_NVENC_ENTRY_RELOC, 1, 0};
    submit.entries[1] = {NVC5B7_SET_IN_CUR_PIC_CHROMA_U, TEGRA_NVENC_ENTRY_RELOC, 1, 0};

    gLookupResult = 0;
    gAcquireResult = 0;
    gAcquireView = picture.direct().view;
    gAcquireView.owner = reinterpret_cast<OSObject *>(0x10);
    gAcquireView.layout.format = 0x34323076u;
    gAcquireView.layout.plane_count = 2;
    gAcquireView.layout.planes[0] = {0, 1280 * 736, 1280, 736, 1280, 1, SWITCH_GPU_BACKING_BLOCK_LINEAR, 1};
    gAcquireView.layout.planes[1] = {1280 * 736, 1280 * 368, 640, 368, 1280, 2, SWITCH_GPU_BACKING_BLOCK_LINEAR, 1};
    gAcquireView.crop = {0, 0, 1280, 720};
    gMapResult = reinterpret_cast<void *>(0x20);

    TegraNVENCDirect direct = {};
    const char *why = nullptr;
    gBridgeSubmitError = -12;
    EXPECT_EQ(tegra_nvenc_direct_prepare(&submit, nullptr, &direct, &patched, &why), -11);
    ASSERT_NE(why, nullptr);
    EXPECT_NE(std::string(why).find("bridge"), std::string::npos) << why;
    tegra_nvenc_direct_release(&direct);

    gBridgeSubmitError = 0;
    why = nullptr;
    ASSERT_EQ(tegra_nvenc_direct_prepare(&submit, nullptr, &direct, &patched, &why), 0);
    EXPECT_EQ(why, nullptr);
    ASSERT_NE(direct.bridge, nullptr);
    EXPECT_EQ(patched.source.surface_id, 0u);
    EXPECT_EQ(patched.entries[0].value, uint32_t(TEGRA_NVENC_DIRECT_HANDLE));
    EXPECT_EQ(patched.entries[1].offset, 1280u * 736u);
    tegra_nvenc_direct_release(&direct);
    complete(render);
}

TEST_F(NVENCDirect, AFailedBridgeRefusesDirectBegin)
{
    Picture picture;
    const auto render = token(9, 32, SWITCH_GPU_ENGINE_GM20B);
    ASSERT_EQ(publish(picture.native, SWITCH_GPU_BACKING_WRITE, render), 0);
    auto d = picture.direct();
    ASSERT_EQ(bridgeGpuWriters(&d), 0);
    ASSERT_NE(d.bridge, nullptr);
    gBridgeFailed = -5;
    TegraNVENCAfter waits[TEGRA_NVENC_ORDER_WAITS] = {};
    uint32_t count = 0;
    EXPECT_EQ(begin(&d, 46, waits, &count), -5);
    EXPECT_TRUE(writerWaits(picture.logical).empty());
    switch_gpu_bridge_release(&d.bridge);
    complete(render);
}
