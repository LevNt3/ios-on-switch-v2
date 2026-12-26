// SPDX-License-Identifier: MIT
// gm20b::Device over the kernel model while the pool's grower or the compressed-memory thread is held inside its
// resource set registration (its ResourceSetCreate), as a preempted thread would be: the render thread's own
// allocation, whose chunk joins the set, and a command buffer after it complete with that thread still held.
#include "device_private_comp.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <pthread.h>

namespace {

constexpr uint32_t kBgra8 = 80;
constexpr auto kBound = std::chrono::seconds(10);
constexpr auto kHeldAtMost = std::chrono::seconds(10);  // the hold's own end, should the render thread wait for it

struct Hold {
    std::mutex lock;
    std::condition_variable changed;
    const char *thread = nullptr;
    bool held = false, released = false, expired = false;
};

Hold &hold()
{
    static Hold *h = new Hold;
    return *h;
}

int holdTheThreadsRegistration(uint32_t method, const void *)
{
    if (method != TegraGM20BMethodResourceSetCreate)
        return KERN_SUCCESS;
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    Hold &h = hold();
    std::unique_lock<std::mutex> l(h.lock);
    if (!h.thread || !strstr(name, h.thread) || h.held)
        return KERN_SUCCESS;
    h.held = true;
    h.changed.notify_all();
    h.expired = !h.changed.wait_for(l, kHeldAtMost, [&] {
        return h.released;
    });
    return KERN_SUCCESS;
}

void arm(const char *thread)
{
    Hold &h = hold();
    {
        std::lock_guard<std::mutex> l(h.lock);
        h.thread = thread;
        h.held = h.released = h.expired = false;
    }
    kernel_model::arriving.store(holdTheThreadsRegistration, std::memory_order_release);
}

bool heldNow()
{
    Hold &h = hold();
    std::unique_lock<std::mutex> l(h.lock);
    return h.changed.wait_for(l, kBound, [&] {
        return h.held;
    });
}

// What the render thread does with the holder still held: true when the hold was still on as it ended
template <class Work> bool beforeTheRelease(Work work)
{
    work();
    Hold &h = hold();
    std::lock_guard<std::mutex> l(h.lock);
    const bool stillHeld = !h.released && !h.expired;
    h.released = true;
    h.changed.notify_all();
    return stillHeld;
}

void commitEmpty(gm20b::Device &dev)
{
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    uint32_t seqno = 0;
    ASSERT_TRUE(cb->commit(seqno));
}

double millisecondsOf(const std::chrono::steady_clock::time_point &t0)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

TEST(DeviceSetRegistration, TheRenderThreadDoesNotWaitForTheGrowersRegistration)
{
    kernel_model::model = {};
    gm20b::Device dev;
    std::string err;
    ASSERT_TRUE(dev.open(harness::emptyPack().c_str(), 0, err, gm20b::Device::Role::Client)) << err;
    dev.footprintProbe = [](uint64_t &footprint, uint64_t &available) {
        footprint = 10ull << 20;
        available = 990ull << 20;
        return true;
    };
    std::vector<gm20b::Buffer> buffers;
    gm20b::Device::Held h;
    do {
        buffers.emplace_back();
        ASSERT_TRUE(dev.createBuffer(64 << 10, buffers.back()));
        ASSERT_TRUE(dev.held(h, true));
    } while (h.chunkCount < 2 && buffers.size() < 4096);
    ASSERT_TRUE(dev.growerRunning());
    ASSERT_TRUE(gm20b::DeviceHarness::grown(dev, kBound));
    arm("gm20b.pool");
    for (int made = 0; made < 4096 && !gm20b::DeviceHarness::growAsked(dev); made++) {
        buffers.emplace_back();
        ASSERT_TRUE(dev.createBuffer(64 << 10, buffers.back()));
    }
    ASSERT_TRUE(heldNow()) << "the grower made no chunk";
    gm20b::Texture target;
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(beforeTheRelease([&] {
        ASSERT_TRUE(dev.createTexture(2048, 1024, kBgra8, target, false, true));
        commitEmpty(dev);
    })) << "the render thread waited "
        << millisecondsOf(t0) << " ms for the grower's registration";
    ASSERT_TRUE(gm20b::DeviceHarness::grown(dev, kBound));
    kernel_model::arriving.store(nullptr, std::memory_order_release);
    dev.destroyTexture(target);
    for (gm20b::Buffer &b : buffers)
        dev.destroyBuffer(b);
}

namespace {

class DeviceSetRegistrationComp : public private_comp::DevicePrivateComp {};

}  // namespace

TEST_F(DeviceSetRegistrationComp, TheRenderThreadDoesNotWaitForTheCompressedMemorysRegistration)
{
    // its plain memory's chunk made first, so the compressed-memory thread's registration is the only one
    gm20b::Texture warm;
    ASSERT_TRUE(dev.createMipTexture(128, 128, private_comp::kBGRA8, 3, warm, nullptr, 0));
    settle();
    arm("gm20b.comp");
    gm20b::Texture asking;
    ASSERT_TRUE(dev.createMipTexture(128, 128, private_comp::kBGRA8, 3, asking, nullptr, gm20b::kCompKindC32));
    ASSERT_TRUE(heldNow()) << "the compressed-memory thread made nothing";
    gm20b::Texture target;
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(beforeTheRelease([&] {
        ASSERT_TRUE(dev.createTexture(2048, 1024, kBgra8, target, false, true));
        commitEmpty();
    })) << "the render thread waited "
        << millisecondsOf(t0) << " ms for the compressed memory's registration";
    settle();
    kernel_model::arriving.store(nullptr, std::memory_order_release);
    dev.destroyTexture(target);
    dev.destroyTexture(asking);
    dev.destroyTexture(warm);
}
