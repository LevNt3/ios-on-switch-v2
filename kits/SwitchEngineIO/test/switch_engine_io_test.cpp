// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "switch_engine_io_stubs.h"
#include "kits/SwitchEngineIO/SwitchEngineBufferPool.h"
#include "kits/SwitchEngineIO/SwitchEngineBufferTable.h"
#include "kits/SwitchEngineIO/SwitchEngineCompletions.h"
#include "kits/SwitchEngineIO/SwitchEngineErrno.h"
#include "kits/SwitchEngineIO/SwitchEngineQueueBase.h"
#include "kits/SwitchEngineIO/SwitchEngineUserClient.h"

struct switch_gpu_backing {
    int refs = 1;
};

namespace {
struct FakeMap {
    int unmaps = 0;
    int releases = 0;

    void unmap()
    {
        ++unmaps;
    }

    void release()
    {
        ++releases;
    }
};

struct FakeBlock {
    uint64_t size = 0;
    switch_gpu_backing *backing = nullptr;
};

struct FakeBuffer {
    uint32_t handle = 0;
    FakeBlock block = {};
    FakeMap *map = nullptr;
};

TEST(SwitchEngineErrno, MapsStandardErrnosAndRespectsFallback)
{
    EXPECT_EQ(switch_errno_to_ioreturn(0), kIOReturnSuccess);
    EXPECT_EQ(switch_errno_to_ioreturn(-12), kIOReturnNoMemory);
    EXPECT_EQ(switch_errno_to_ioreturn(-22), kIOReturnBadArgument);
    EXPECT_EQ(switch_errno_to_ioreturn(-60), kIOReturnTimeout);
    EXPECT_EQ(switch_errno_to_ioreturn(-19), kIOReturnNotReady);
    EXPECT_EQ(switch_errno_to_ioreturn(-95), kIOReturnUnsupported);
    EXPECT_EQ(switch_errno_to_ioreturn(-125), kIOReturnAborted);
    EXPECT_EQ(switch_errno_to_ioreturn(-5), kIOReturnError);
    EXPECT_EQ(switch_errno_to_ioreturn(-5, kIOReturnIOError), kIOReturnIOError);
}

TEST(SwitchEngineBufferTable, AllocatesHandlesRespectsLimitSnapshotsAndDrops)
{
    SwitchEngineBufferTable<FakeBuffer, FakeBlock, 4, 4> table;
    EXPECT_TRUE(table.hasFree());
    EXPECT_EQ(table.find(0), nullptr);

    switch_gpu_backing b1, b2;
    FakeMap m1, m2;

    FakeBuffer *s1 = table.findFree();
    ASSERT_NE(s1, nullptr);
    s1->handle = table.allocateHandle();
    EXPECT_EQ(s1->handle, 1u);
    s1->block = {4096, &b1};
    s1->map = &m1;

    FakeBuffer *s2 = table.findFree();
    ASSERT_NE(s2, nullptr);
    s2->handle = table.allocateHandle();
    EXPECT_EQ(s2->handle, 2u);
    s2->block = {8192, &b2};
    s2->map = &m2;

    // HandleLimit=4 wraps after 3 and skips in-use handles 1 and 2.
    EXPECT_EQ(table.allocateHandle(), 3u);
    EXPECT_EQ(table.allocateHandle(), 3u);

    SwitchEngineSubmitSnapshot<FakeBlock, 4> snap = {};
    auto retain = [](switch_gpu_backing *b) {
        ++b->refs;
    };
    snap.addHandle(table, 1, retain);
    snap.addHandle(table, 1, retain);  // deduplicated
    snap.addHandle(table, 2, retain);
    snap.addHandle(table, 99, retain);  // unknown
    EXPECT_EQ(snap.count, 2u);
    EXPECT_EQ(b1.refs, 2);
    EXPECT_EQ(b2.refs, 2);
    EXPECT_TRUE(snap.containsBacking(&b1));

    FakeBlock resolved = {};
    ASSERT_TRUE(snap.resolve(2, &resolved));
    EXPECT_EQ(resolved.size, 8192u);
    EXPECT_FALSE(snap.resolve(0, &resolved));

    switch_gpu_backing *out[4] = {};
    EXPECT_EQ(snap.takeBackings(out), 2u);
    EXPECT_EQ(snap.count, 0u);

    int freedBlocks = 0;
    table.dropAll(true, [&](FakeBlock *blk) {
        if (blk->size)
            ++freedBlocks;
    });
    EXPECT_EQ(freedBlocks, 2);
    EXPECT_EQ(m1.unmaps, 1);
    EXPECT_EQ(m1.releases, 1);
    EXPECT_EQ(m2.unmaps, 1);
    EXPECT_EQ(m2.releases, 1);
    EXPECT_EQ(table.find(1), nullptr);
    EXPECT_EQ(table.find(2), nullptr);
}

TEST(SwitchEngineBufferTable, QuiesceFenceHandlesIdleCancelledWedgedAndHardError)
{
    int waitResult = 0;
    bool wedged = false;
    auto wait = [&](uint32_t) {
        return waitResult;
    };
    auto isWedged = [&] {
        return wedged;
    };
    EXPECT_TRUE(switch_engine_quiesce_fence(false, 10, wait, isWedged));
    waitResult = 0;
    EXPECT_TRUE(switch_engine_quiesce_fence(true, 10, wait, isWedged));
    waitResult = -5;
    EXPECT_TRUE(switch_engine_quiesce_fence(true, 10, wait, isWedged));
    waitResult = -60;
    EXPECT_FALSE(switch_engine_quiesce_fence(true, 10, wait, isWedged));
    wedged = true;
    EXPECT_TRUE(switch_engine_quiesce_fence(true, 10, wait, isWedged));
}

struct TestSet;

struct TestRecord {
    TestSet *owner;
    TestRecord *next;
    bool busy;
    uint32_t fence;
};

struct TestSet : SwitchEngineCompletionSet<TestSet, TestRecord, 2, 2> {};

TEST(SwitchEngineCompletions, WorkerAndSetDeliverUnlockedAndEnforceCapacityAndRights)
{
    gReleasedPorts.clear();
    gActiveLocks = 0;

    static std::vector<std::pair<mach_port_t, uint64_t>> sent;
    sent.clear();

    auto sendFn = [](OSAsyncReference64 ref, IOReturn, io_user_reference_t *args, UInt32 count) -> IOReturn {
        EXPECT_EQ(gActiveLocks, 0u);
        EXPECT_EQ(count, 2u);
        sent.emplace_back(mach_port_t(ref[0]), args[0]);
        return kIOReturnSuccess;
    };
    auto referFn = [](OSAsyncReference64 ref, mach_port_t port, task_t) {
        std::memset(ref, 0, sizeof(OSAsyncReference64));
        ref[0] = port;
    };

    SwitchEngineCompletionWorker<TestRecord, 4> worker;
    ASSERT_TRUE(worker.start([](TestRecord *r) {
        io_user_reference_t args[2] = {r->fence, 42};
        auto *owner = r->owner;
        owner->sendUnlocked(kIOReturnSuccess, args, [&] {
            r->busy = false;
        });
        owner->drop();
    }));

    TestSet *set = TestSet::create({sendFn, referFn});
    ASSERT_NE(set, nullptr);
    EXPECT_FALSE(set->listeningFast());

    TestRecord *rec = nullptr;
    EXPECT_EQ(set->arm(
                  [](const TestRecord &r) {
                      return !r.busy;
                  },
                  [](TestRecord &) {}, &rec),
              0);
    EXPECT_EQ(rec, nullptr);

    ASSERT_EQ(set->listen(0x100, nullptr), kIOReturnSuccess);
    EXPECT_TRUE(set->listeningFast());

    TestRecord *r1 = nullptr, *r2 = nullptr, *r3 = nullptr;
    ASSERT_EQ(set->arm(
                  [](const TestRecord &r) {
                      return !r.busy;
                  },
                  [](TestRecord &r) {
                      r.busy = true;
                  },
                  &r1),
              0);
    ASSERT_EQ(set->arm(
                  [](const TestRecord &r) {
                      return !r.busy;
                  },
                  [](TestRecord &r) {
                      r.busy = true;
                  },
                  &r2),
              0);
    EXPECT_EQ(set->arm(
                  [](const TestRecord &r) {
                      return !r.busy;
                  },
                  [](TestRecord &r) {
                      r.busy = true;
                  },
                  &r3),
              -12);
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);

    int cleanupTotal = 0;
    worker.enqueueCleanup(
        [](void *a, void *b) {
            *static_cast<int *>(a) += static_cast<int>(reinterpret_cast<uintptr_t>(b));
        },
        &cleanupTotal, reinterpret_cast<void *>(uintptr_t(9)));

    r1->fence = 11;
    worker.submit(r1);
    set->disarm([&] {
        r2->busy = false;
    });

    runPendingWorker();
    EXPECT_EQ(cleanupTotal, 9);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].first, mach_port_t(0x100));
    EXPECT_EQ(sent[0].second, 11u);

    ASSERT_EQ(set->listen(0x200, nullptr), kIOReturnSuccess);
    EXPECT_EQ(gReleasedPorts, (std::vector<mach_port_t>{0x100}));

    set->release();
    EXPECT_EQ(gReleasedPorts, (std::vector<mach_port_t>{0x100, 0x200}));
    worker.stop();
}

class FakeUserClient : public IOUserClient {
public:
    static inline bool nextInitOk = true;
    static inline bool nextAttachOk = true;
    static inline bool nextStartOk = true;
    static inline volatile uint32_t *counter = nullptr;
    bool counted = false;

    bool initWithTask(task_t, void *, UInt32, OSDictionary *)
    {
        attachOk = nextAttachOk;
        startOk = nextStartOk;
        return nextInitOk;
    }

    void countConnection()
    {
        counted = true;
    }

    void release() override
    {
        IOUserClient::release();
        if (counted && counter)
            __atomic_sub_fetch(counter, 1, __ATOMIC_SEQ_CST);
        delete this;
    }
};

TEST(SwitchEngineUserClient, ParsesTunnelAndManagesClientLifecycleAndPublish)
{
    uint32_t payload[3] = {0x4e44544eu, 0xffffffffu, 0};
    IOExternalMethodArguments args = {};
    args.structureInput = payload;
    args.structureInputSize = sizeof(payload);

    bool isProbe = false;
    SwitchEngineTunnelCall call = {};
    EXPECT_EQ(switch_engine_parse_tunnel(&args, 0x4e44544eu, 0xffffffffu, &isProbe, &call), kIOReturnSuccess);
    EXPECT_TRUE(isProbe);

    payload[1] = 4;
    payload[2] = 0x1234;
    EXPECT_EQ(switch_engine_parse_tunnel(&args, 0x4e44544eu, 0xffffffffu, &isProbe, &call), kIOReturnSuccess);
    EXPECT_FALSE(isProbe);
    EXPECT_EQ(call.method, 4u);
    EXPECT_EQ(call.inSize, 4u);
    EXPECT_EQ(*static_cast<const uint32_t *>(call.in), 0x1234u);

    payload[0] = 0;
    EXPECT_EQ(switch_engine_parse_tunnel(&args, 0x4e44544eu, 0xffffffffu, &isProbe, &call), kIOReturnBadArgument);

    volatile uint32_t connections = 0;
    FakeUserClient::counter = &connections;
    FakeUserClient::nextInitOk = true;
    FakeUserClient::nextAttachOk = true;
    FakeUserClient::nextStartOk = true;

    IOService service;
    IOUserClient *c1 = nullptr;
    ASSERT_EQ(switch_engine_new_user_client<FakeUserClient>(&service, &connections, 1, nullptr, nullptr, 0, nullptr,
                                                            &c1,
                                                            [](FakeUserClient *c) {
                                                                c->countConnection();
                                                                return true;
                                                            }),
              kIOReturnSuccess);
    EXPECT_EQ(connections, 1u);

    IOUserClient *c2 = nullptr;
    EXPECT_EQ(switch_engine_new_user_client<FakeUserClient>(&service, &connections, 1, nullptr, nullptr, 0, nullptr,
                                                            &c2,
                                                            [](FakeUserClient *c) {
                                                                c->countConnection();
                                                                return true;
                                                            }),
              kIOReturnNoResources);
    EXPECT_EQ(connections, 1u);
    c1->release();
    EXPECT_EQ(connections, 0u);

    // Failed setup unwinds connection count cleanly.
    EXPECT_EQ(switch_engine_new_user_client<FakeUserClient>(&service, &connections, 1, nullptr, nullptr, 0, nullptr,
                                                            &c2,
                                                            [](FakeUserClient *c) {
                                                                c->countConnection();
                                                                return false;
                                                            }),
              kIOReturnNoMemory);
    EXPECT_EQ(connections, 0u);

    IOService published, resources;
    EXPECT_TRUE(switch_engine_publish_service(&published, &resources, "Test", "T1"));
    EXPECT_EQ(published.attaches, 1);
    EXPECT_EQ(published.starts, 1);
    EXPECT_EQ(published.registers, 1);

    IOService badStart;
    badStart.startOk = false;
    EXPECT_FALSE(switch_engine_publish_service(&badStart, &resources, "Test", "T1"));
    EXPECT_EQ(badStart.detaches, 1);
    EXPECT_EQ(badStart.releases, 1);
}

TEST(SwitchEngineBufferPool, AllocatesMapsTracksWiredCapAndReleasesOnBackingDrop)
{
    struct FakePages {
        uint64_t *pages = nullptr;
        uint32_t count = 0;
        uint8_t *va = nullptr;
    };

    struct FakeSpace {
        void *lock = nullptr;
        uint64_t nextIova = 0x40000000ULL;
        bool failMap = false;
        int unmaps = 0;

        uint64_t map(const uint64_t *, uint32_t count, bool)
        {
            if (failMap)
                return 0;
            const uint64_t out = nextIova;
            nextIova += static_cast<uint64_t>(count) << 12;
            return out;
        }

        void unmap(uint64_t, uint32_t)
        {
            ++unmaps;
        }
    };

    struct FakePoolBlock {
        uint64_t iova = 0, size = 0;
        uint8_t *va = nullptr;
        FakePages pages = {};
        switch_gpu_backing *backing = nullptr;
    };

    static int frees = 0;
    static void (*lastRelease)(void *) = nullptr;
    static void *lastCtx = nullptr;
    static switch_gpu_backing fakeBacking = {};
    frees = 0;
    lastRelease = nullptr;
    lastCtx = nullptr;

    auto round64k = [](uint64_t n) -> uint64_t {
        return (n + 65535ULL) & ~65535ULL;
    };
    auto freePages = [](FakePages *p) {
        ++frees;
        *p = {};
    };
    bool failAlloc = false;
    bool failBacking = false;
    static uint64_t dummyPages[16] = {};
    static uint8_t dummyVa[16] = {};
    auto allocPages = [&](FakePages *out, size_t bytes) -> bool {
        if (failAlloc)
            return false;
        *out = {dummyPages, static_cast<uint32_t>(bytes >> 12), dummyVa};
        return true;
    };
    auto registerBacking = [&](const uint64_t *, uint32_t, uint64_t, void *ctx,
                               void (*rel)(void *)) -> switch_gpu_backing * {
        if (failBacking)
            return nullptr;
        lastCtx = ctx;
        lastRelease = rel;
        return &fakeBacking;
    };
    auto releaseBacking = [](switch_gpu_backing *) {
        if (lastRelease) {
            auto fn = lastRelease;
            void *ctx = lastCtx;
            lastRelease = nullptr;
            lastCtx = nullptr;
            fn(ctx);
        }
    };

    int lockDummy = 0;
    FakeSpace space{&lockDummy};
    SwitchEngineBufferPool<FakeSpace, FakePages> pool{&space, 128ULL << 10, 0};

    FakePoolBlock b1 = {};
    ASSERT_EQ(pool.alloc(4096, &b1, round64k, allocPages, freePages, registerBacking), 0);
    EXPECT_EQ(b1.size, 65536u);
    EXPECT_EQ(b1.iova, 0x40000000ULL);
    EXPECT_EQ(b1.va, dummyVa);

    uint64_t limit = 0, freeBytes = 0;
    pool.usage(&limit, &freeBytes);
    EXPECT_EQ(limit, 128ULL << 10);
    EXPECT_EQ(freeBytes, 64ULL << 10);

    // Exceeding wired cap fails cleanly without leaking wired bytes.
    FakePoolBlock b2 = {};
    EXPECT_EQ(pool.alloc(128ULL << 10, &b2, round64k, allocPages, freePages, registerBacking), -12);
    pool.usage(&limit, &freeBytes);
    EXPECT_EQ(freeBytes, 64ULL << 10);

    // Map failure and backing-register failure both roll back cleanly.
    space.failMap = true;
    EXPECT_EQ(pool.alloc(4096, &b2, round64k, allocPages, freePages, registerBacking), -12);
    EXPECT_EQ(frees, 1);
    space.failMap = false;

    failBacking = true;
    EXPECT_EQ(pool.alloc(4096, &b2, round64k, allocPages, freePages, registerBacking), -12);
    EXPECT_EQ(space.unmaps, 1);
    EXPECT_EQ(frees, 2);
    failBacking = false;

    pool.free(&b1, releaseBacking);
    EXPECT_EQ(b1.iova, 0u);
    EXPECT_EQ(space.unmaps, 2);
    EXPECT_EQ(frees, 3);
    pool.usage(&limit, &freeBytes);
    EXPECT_EQ(freeBytes, 128ULL << 10);
}

TEST(SwitchEngineQueueBase, TracksWrapRebaseLegacySequenceAndReset)
{
    struct DummyJob {
        uint64_t id = 0;
    };

    SwitchEngineQueueBase<DummyJob, 4> q;
    EXPECT_FALSE(q.full());
    EXPECT_EQ(q.tail(), 0u);
    EXPECT_TRUE(q.reached(10, 10));
    EXPECT_TRUE(q.reached(0, UINT32_MAX));
    EXPECT_FALSE(q.reached(UINT32_MAX, 0));

    EXPECT_TRUE(q.rebase(0x100u));
    EXPECT_EQ(q.submitted, 0x100u);
    EXPECT_EQ(q.completed, 0x100u);

    uint64_t seq = 0;
    EXPECT_TRUE(q.legacySequence(0xfeu, &seq));
    EXPECT_EQ(seq, 0xfeu);
    EXPECT_FALSE(q.legacySequence(0x101u, &seq));

    q.count = 1;
    EXPECT_FALSE(q.rebase(0x101u));
    EXPECT_FALSE(q.reset(0));
    q.count = 0;
    EXPECT_TRUE(q.reset(42));
    EXPECT_EQ(q.submitted, 42u);
    EXPECT_EQ(q.completed, 42u);
}
}  // namespace
