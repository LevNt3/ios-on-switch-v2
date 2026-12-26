// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <thread>
#include <vector>
#include "../SwitchBusQueue.h"
#include "../SwitchLazyLock.h"
#include "../SwitchRetainedService.h"
#include "../SwitchWorkSignal.h"

namespace {

struct FakeService : public OSObject {};

TEST(SwitchLazyLock, ConcurrentInitProducesSingleLiveLock)
{
    IOLock *slot = nullptr;
    const int beforeAllocs = gTestIOLockAllocs.load();
    const int beforeFrees = gTestIOLockFrees.load();

    std::vector<IOLock *> seen(8, nullptr);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < seen.size(); ++i) {
        threads.emplace_back([&, i]() {
            seen[i] = switch_lazy_lock(slot);
        });
    }
    for (auto &t : threads)
        t.join();

    ASSERT_NE(slot, nullptr);
    for (auto *p : seen)
        EXPECT_EQ(p, slot);

    {
        SwitchLockGuard guard(slot);
        EXPECT_EQ(slot->lockCount, 1);
    }

    switch_lazy_lock_free(slot);
    EXPECT_EQ(slot, nullptr);
    EXPECT_EQ(gTestIOLockAllocs.load() - beforeAllocs, gTestIOLockFrees.load() - beforeFrees);
}

TEST(SwitchRetainedService, PublishRetainClearLifecycle)
{
    SwitchRetainedService<FakeService> holder;
    EXPECT_EQ(holder.retain(), nullptr);

    auto *svc = new FakeService();
    ASSERT_TRUE(holder.publish(svc));
    EXPECT_EQ(svc->refCount(), 2);

    auto *r = holder.retain();
    ASSERT_EQ(r, svc);
    EXPECT_EQ(svc->refCount(), 3);
    r->release();

    holder.clear(svc);
    EXPECT_EQ(holder.retain(), nullptr);
    EXPECT_EQ(svc->refCount(), 1);
    svc->release();
    switch_lazy_simple_lock_free(holder.lock);
}

TEST(SwitchWorkSignal, CoalescesBitsAndDispatches)
{
    uint32_t delivered = 0;
    auto handler = [](void *ctx, uint32_t bits) {
        *static_cast<uint32_t *>(ctx) |= bits;
    };

    SwitchWorkSignal *sig = SwitchWorkSignal::withHandler(nullptr, handler, &delivered);
    ASSERT_NE(sig, nullptr);

    sig->trigger(0);
    EXPECT_EQ(sig->signals(), 0);

    sig->trigger(0x1u);
    sig->trigger(0x1u);
    EXPECT_EQ(sig->signals(), 1);

    sig->trigger(0x2u);
    EXPECT_EQ(sig->signals(), 2);

    EXPECT_FALSE(static_cast<IOEventSource *>(sig)->checkForWork());
    EXPECT_EQ(delivered, 0x3u);
    sig->release();
}

struct FakeBusReq {
    FakeBusReq *next = nullptr;
    void (*complete)(void *, int) = nullptr;
    void *ctx = nullptr;
    int status = 0;
    uint8_t internal_flags = 0;
    uint8_t internal_done = 0;
};

struct FakeBus {
    bool locked = false;
    bool idleWaiters = false;
    bool timeoutGrace = false;
    SwitchBusPhase phase = kSwitchBusIdle;
    uint32_t xferGen = 0;
    uint32_t wireGen = 0;
    uint64_t wireDeadline = 0;
    uint64_t graceDeadline = 0;
    void *timeoutCall = nullptr;
    FakeBusReq *active = nullptr;
    FakeBusReq *head = nullptr;
    FakeBusReq *tail = nullptr;
    FakeBusReq *doneHead = nullptr;
    FakeBusReq *doneTail = nullptr;
};

TEST(SwitchBusQueue, FifoDrainUnlocksBeforeCallbackAndTracksGrace)
{
    FakeBus bus{};
    auto lockBus = [](FakeBus &b) {
        EXPECT_FALSE(b.locked);
        b.locked = true;
        return 1;
    };
    auto unlockBus = [](FakeBus &b, int) {
        EXPECT_TRUE(b.locked);
        b.locked = false;
    };

    std::vector<int> seen;
    auto cb = [](void *ctx, int status) {
        auto *pair = static_cast<std::pair<FakeBus *, std::vector<int> *> *>(ctx);
        EXPECT_FALSE(pair->first->locked);
        pair->second->push_back(status);
    };
    std::pair<FakeBus *, std::vector<int> *> cbCtx{&bus, &seen};

    FakeBusReq r1{};
    r1.complete = cb;
    r1.ctx = &cbCtx;
    FakeBusReq r2{};
    r2.internal_flags = kSwitchBusReqSync;

    switch_bus_fifo_push(bus.head, bus.tail, &r1);
    switch_bus_fifo_push(bus.head, bus.tail, &r2);

    switch_bus_pop_next_locked(bus);
    EXPECT_EQ(bus.active, &r1);
    EXPECT_EQ(bus.phase, kSwitchBusStarting);

    switch_bus_arm_wire_locked(bus, 1234);
    EXPECT_EQ(bus.phase, kSwitchBusWire);
    EXPECT_EQ(bus.wireGen, 1u);

    uint64_t armedGrace = 0;
    auto delayCall = [&](void *, uint64_t at) {
        armedGrace = at;
    };
    EXPECT_FALSE(switch_bus_timeout_grace_or_lost(bus, 1u, false, 50, lockBus, unlockBus, delayCall));
    EXPECT_TRUE(bus.timeoutGrace);
    EXPECT_EQ(armedGrace, 50u * kMillisecondScale);
    EXPECT_TRUE(switch_bus_timeout_grace_or_lost(bus, 1u, true, 50, lockBus, unlockBus, delayCall));

    EXPECT_TRUE(switch_bus_complete_locked(bus, &r1, 0));
    switch_bus_drain_done(bus, lockBus, unlockBus);
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0], 0);

    switch_bus_pop_next_locked(bus);
    EXPECT_EQ(bus.active, &r2);
    gTestLastWakeup = nullptr;
    EXPECT_FALSE(switch_bus_complete_locked(bus, &r2, -5));
    EXPECT_EQ(r2.internal_done, 1);
    EXPECT_EQ(gTestLastWakeup, &r2.internal_done);
    EXPECT_EQ(switch_bus_wait_sync(bus, r2, lockBus, unlockBus, [](void *) {}), -5);

    bus.idleWaiters = true;
    gTestLastWakeup = nullptr;
    switch_bus_set_idle_locked(bus);
    EXPECT_EQ(bus.phase, kSwitchBusIdle);
    EXPECT_EQ(gTestLastWakeup, &bus.phase);
}

}  // namespace
