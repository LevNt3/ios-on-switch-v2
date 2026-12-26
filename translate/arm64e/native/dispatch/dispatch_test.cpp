#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kUnitPath = "translate/arm64e/native/dispatch/dispatch.a64xsplice";

struct FakeVtable {
    uint8_t pad0[0x28];
    uint8_t do_type;
    uint8_t pad1[0x2f];
    void (*do_wakeup)(void *, uint32_t, uint32_t);
    void (*do_push)(void *, void *, uint32_t);
};

static_assert(offsetof(FakeVtable, do_type) == 0x28);
static_assert(offsetof(FakeVtable, do_wakeup) == 0x58);
static_assert(offsetof(FakeVtable, do_push) == 0x60);

struct alignas(16) FakeOsObject {
    const void *do_vtable;
    int32_t do_ref_cnt;
    int32_t do_xref_cnt;
    void *do_next;
    void *do_targetq;
    void *do_ctxt;
    void *do_finalizer;
    uint64_t field30;
    uint64_t field38;
    uint64_t field40;
    uint64_t field48;
    uint32_t dq_atomic_flags;
    uint32_t dq_priority;
    uint64_t field58;
    uint64_t field60;
    void *dq_items_head;
};

static_assert(offsetof(FakeOsObject, do_ref_cnt) == 0x08);
static_assert(offsetof(FakeOsObject, do_xref_cnt) == 0x0c);
static_assert(offsetof(FakeOsObject, do_targetq) == 0x18);
static_assert(offsetof(FakeOsObject, field30) == 0x30);
static_assert(offsetof(FakeOsObject, field38) == 0x38);
static_assert(offsetof(FakeOsObject, dq_atomic_flags) == 0x50);
static_assert(offsetof(FakeOsObject, dq_priority) == 0x54);
static_assert(offsetof(FakeOsObject, dq_items_head) == 0x68);

struct alignas(16) FakeContinuation {
    uint64_t dc_flags;
    uint64_t dc_priority;
    FakeContinuation *do_next;
    void *dc_voucher;
    void *dc_func;
    void *dc_ctxt;
};

static_assert(offsetof(FakeContinuation, do_next) == 0x10);
static_assert(offsetof(FakeContinuation, dc_func) == 0x20);
static_assert(offsetof(FakeContinuation, dc_ctxt) == 0x28);

struct FakeBlock {
    void *isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void *);
};

static_assert(offsetof(FakeBlock, invoke) == 0x10);

struct MockState {
    std::atomic<int> once_wait{0};
    std::atomic<int> once_broadcast{0};
    std::atomic<int> client_callout{0};
    std::atomic<int> sema_sig_slow{0};
    std::atomic<int> sema_wait_slow{0};
    std::atomic<int> group_wake{0};
    std::atomic<int> group_underflow{0};
    std::atomic<int> group_overflow{0};
    std::atomic<int> xref_dispose{0};
    std::atomic<int> dispose{0};
    std::atomic<int> disp_dispose{0};
    std::atomic<int> objc_retain{0};
    std::atomic<int> objc_release{0};
    std::atomic<int> traps{0};
    std::atomic<int> lane_wakeup{0};
    std::atomic<int> lane_push_slow{0};
    std::atomic<int> async_slow{0};
    std::atomic<int> sync_slow{0};
    std::atomic<int> sync_conc_invoke{0};
    std::atomic<int> sync_recurse{0};
    std::atomic<int> sync_complete_slow{0};
    std::atomic<int> sync_special{0};
    uint64_t last_wake_state = 0;
    uint32_t last_wakeup_flags = 0;
    uint32_t last_wakeup_qos = 0;
    void *last_pushed_dc = nullptr;
};

MockState g_mock;

void resetMock()
{
    g_mock.once_wait = 0;
    g_mock.once_broadcast = 0;
    g_mock.client_callout = 0;
    g_mock.sema_sig_slow = 0;
    g_mock.sema_wait_slow = 0;
    g_mock.group_wake = 0;
    g_mock.group_underflow = 0;
    g_mock.group_overflow = 0;
    g_mock.xref_dispose = 0;
    g_mock.dispose = 0;
    g_mock.disp_dispose = 0;
    g_mock.objc_retain = 0;
    g_mock.objc_release = 0;
    g_mock.traps = 0;
    g_mock.lane_wakeup = 0;
    g_mock.lane_push_slow = 0;
    g_mock.async_slow = 0;
    g_mock.sync_slow = 0;
    g_mock.sync_conc_invoke = 0;
    g_mock.sync_recurse = 0;
    g_mock.sync_complete_slow = 0;
    g_mock.sync_special = 0;
    g_mock.last_wake_state = 0;
    g_mock.last_wakeup_flags = 0;
    g_mock.last_wakeup_qos = 0;
    g_mock.last_pushed_dc = nullptr;
}

extern "C" void mockClientCallout(void *ctxt, void (*func)(void *))
{
    g_mock.client_callout++;
    if (func)
        func(ctxt);
}

extern "C" void mockOnceWait(void *pred, void *ctxt, void *func)
{
    (void)pred;
    (void)ctxt;
    (void)func;
    g_mock.once_wait++;
}

extern "C" void mockOnceBroadcast(void *pred, uint64_t old)
{
    (void)pred;
    (void)old;
    g_mock.once_broadcast++;
}

extern "C" intptr_t mockSemaSigSlow(void *dsema)
{
    (void)dsema;
    g_mock.sema_sig_slow++;
    return 1;
}

extern "C" intptr_t mockSemaWaitSlow(void *dsema, uint64_t timeout)
{
    (void)dsema;
    (void)timeout;
    g_mock.sema_wait_slow++;
    return 1;
}

extern "C" void mockGroupWake(void *dg, uint64_t state, uint32_t needs_rel)
{
    (void)dg;
    (void)needs_rel;
    g_mock.group_wake++;
    g_mock.last_wake_state = state;
}

extern "C" void mockGroupUnderflow(uint64_t v)
{
    (void)v;
    g_mock.group_underflow++;
}

extern "C" void mockGroupOverflow(uint32_t v)
{
    (void)v;
    g_mock.group_overflow++;
}

extern "C" void mockXrefDispose(void *obj)
{
    (void)obj;
    g_mock.xref_dispose++;
}

extern "C" void mockDispose(void *obj)
{
    (void)obj;
    g_mock.dispose++;
}

extern "C" void mockDispDispose(void *obj)
{
    (void)obj;
    g_mock.disp_dispose++;
}

extern "C" void *mockObjcRetain(void *obj)
{
    g_mock.objc_retain++;
    return obj;
}

extern "C" void mockObjcRelease(void *obj)
{
    (void)obj;
    g_mock.objc_release++;
}

extern "C" void mockTrap()
{
    g_mock.traps++;
}

extern "C" void mockLaneWakeup(void *dq, uint32_t qos, uint32_t flags)
{
    (void)dq;
    g_mock.lane_wakeup++;
    g_mock.last_wakeup_qos = qos;
    g_mock.last_wakeup_flags = flags;
}

extern "C" void mockLanePushSlow(void *dq, void *dou, uint32_t qos)
{
    (void)dq;
    (void)dou;
    (void)qos;
    g_mock.lane_push_slow++;
}

extern "C" void mockLaneDoPush(void *dq, void *dou, uint32_t qos)
{
    (void)dq;
    (void)qos;
    g_mock.last_pushed_dc = dou;
}

extern "C" void mockAsyncSlow(void *dq, void *ctxt, void *func, uint64_t a3, uint32_t a4)
{
    (void)dq;
    (void)ctxt;
    (void)func;
    (void)a3;
    (void)a4;
    g_mock.async_slow++;
}

extern "C" void mockSyncSlow(void *dq, void *ctxt, void *func, uint32_t flags, void *dq2, uint64_t full_flags)
{
    (void)dq;
    (void)ctxt;
    (void)func;
    (void)flags;
    (void)dq2;
    (void)full_flags;
    g_mock.sync_slow++;
}

extern "C" void mockSyncConcInvoke(void *dq, void *ctxt, void (*func)(void *))
{
    (void)dq;
    g_mock.sync_conc_invoke++;
    if (func)
        func(ctxt);
}

extern "C" void mockSyncRecurse(void *dq, void *ctxt, void *func, uint64_t flags)
{
    (void)dq;
    (void)ctxt;
    (void)func;
    (void)flags;
    g_mock.sync_recurse++;
}

extern "C" void mockSyncCompleteSlow(void *dq, uint32_t a1, uint32_t a2)
{
    (void)dq;
    (void)a1;
    (void)a2;
    g_mock.sync_complete_slow++;
}

extern "C" void mockSyncSpecial(void *dq, void *block, uint32_t flags)
{
    (void)dq;
    (void)block;
    (void)flags;
    g_mock.sync_special++;
}

struct MockGlobals {
    const void *class_lo;
    const void *class_hi;
    void *special_block_invoke;
};

FakeVtable g_in_range_vtable{};
FakeVtable g_out_range_vtable{};

struct DispatchFixture : SpliceBundleFixture {
    LoadedUnit u;
    MockGlobals *g = nullptr;

    void SetUp() override
    {
        resetMock();
        g_in_range_vtable = {};
        g_in_range_vtable.do_type = 0x11;
        g_in_range_vtable.do_wakeup = mockLaneWakeup;
        g_in_range_vtable.do_push = mockLaneDoPush;

        openBundleFile(kUnitPath);
        ASSERT_TRUE(u.allocDataArena(4096));
        g = reinterpret_cast<MockGlobals *>(u.data_mem);
        g->class_lo = &g_in_range_vtable;
        g->class_hi = &g_in_range_vtable + 1;
        g->special_block_invoke = reinterpret_cast<void *>(mockSyncSpecial);

        ASSERT_TRUE(u.load(b, "dispatch",
                           {
                               {"0x1e1171958", &g->class_lo},
                               {"0x1e1171990", &g->class_hi},
                               {"0x1e53ccbd8", &g->special_block_invoke},
                               {"0x1af3cdbfc", reinterpret_cast<const void *>(mockOnceWait)},
                               {"0x1af3cdc64", reinterpret_cast<const void *>(mockOnceBroadcast)},
                               {"0x1af3e5fa4", reinterpret_cast<const void *>(mockClientCallout)},
                               {"0x1af3cde34", reinterpret_cast<const void *>(mockSemaSigSlow)},
                               {"0x1af3cdeb4", reinterpret_cast<const void *>(mockSemaWaitSlow)},
                               {"0x1af3ce168", reinterpret_cast<const void *>(mockGroupWake)},
                               {"0x1af4034e0", reinterpret_cast<const void *>(mockGroupUnderflow)},
                               {"0x1af403508", reinterpret_cast<const void *>(mockGroupOverflow)},
                               {"0x1af3ccc88", reinterpret_cast<const void *>(mockXrefDispose)},
                               {"0x1af3ccc94", reinterpret_cast<const void *>(mockDispose)},
                               {"0x1af3cc3f4", reinterpret_cast<const void *>(mockDispDispose)},
                               {"0x1af3ccd08", reinterpret_cast<const void *>(mockObjcRetain)},
                               {"0x1af3ccd0c", reinterpret_cast<const void *>(mockObjcRelease)},
                               {"0x1af3cc148", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3cc1fc", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3cc01c", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3cc0b0", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af402834", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3d1938", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3d1e08", reinterpret_cast<const void *>(mockTrap)},
                               {"0x1af3d7c94", reinterpret_cast<const void *>(mockLanePushSlow)},
                               {"0x1af3d1558", reinterpret_cast<const void *>(mockAsyncSlow)},
                               {"0x1af3dbf3c", reinterpret_cast<const void *>(mockSyncSlow)},
                               {"0x1af3dc7c8", reinterpret_cast<const void *>(mockSyncConcInvoke)},
                               {"0x1af3dc040", reinterpret_cast<const void *>(mockSyncRecurse)},
                               {"0x1af3d7a48", reinterpret_cast<const void *>(mockSyncCompleteSlow)},
                               {"0x1af3d1f04", reinterpret_cast<const void *>(mockSyncSpecial)},
                           }));
    }
};

TEST_F(DispatchFixture, PureArmv80AndExpectedCounts)
{
    ASSERT_EQ(b.nunits, 1u);
    EXPECT_EQ(b.nentries, 24u);
    ASSERT_EQ(verifyStrictArmv80(b, false), "");
}

TEST_F(DispatchFixture, DispatchOnceFastAndContended)
{
    auto fn_once = u.entry<void (*)(intptr_t *, void *)>("_dispatch_once");
    auto fn_once_f = u.entry<void (*)(intptr_t *, void *, void (*)(void *))>("_dispatch_once_f");
    ASSERT_NE(fn_once, nullptr);
    ASSERT_NE(fn_once_f, nullptr);

    int calls = 0;
    auto cb = [](void *c) {
        (*static_cast<int *>(c))++;
    };

    intptr_t pred = 0;
    fn_once_f(&pred, &calls, cb);
    EXPECT_EQ(calls, 1);
    EXPECT_NE(pred, 0);
    fn_once_f(&pred, &calls, cb);
    EXPECT_EQ(calls, 1);

    pred = -1;
    fn_once_f(&pred, &calls, cb);
    EXPECT_EQ(calls, 1);

    pred = 0x1234;
    fn_once_f(&pred, &calls, cb);
    EXPECT_EQ(g_mock.once_wait, 1);

    static int block_calls = 0;
    block_calls = 0;
    FakeBlock blk{nullptr, 0, 0, [](void *) {
                      block_calls++;
                  }};
    pred = 0;
    fn_once(&pred, &blk);
    EXPECT_EQ(block_calls, 1);
    fn_once(&pred, &blk);
    EXPECT_EQ(block_calls, 1);
}

TEST_F(DispatchFixture, SemaphoreAndGroupConcurrency)
{
    auto fn_sig = u.entry<intptr_t (*)(void *)>("_dispatch_semaphore_signal");
    auto fn_wait = u.entry<intptr_t (*)(void *, uint64_t)>("_dispatch_semaphore_wait");
    auto fn_enter = u.entry<void (*)(void *)>("_dispatch_group_enter");
    auto fn_leave = u.entry<void (*)(void *)>("_dispatch_group_leave");

    FakeOsObject sem{};
    sem.field30 = 2;
    EXPECT_EQ(fn_wait(&sem, 0), 0);
    EXPECT_EQ(fn_wait(&sem, 0), 0);
    EXPECT_EQ(static_cast<int64_t>(sem.field30), 0);
    EXPECT_EQ(g_mock.sema_wait_slow, 0);
    EXPECT_EQ(fn_wait(&sem, 0), 1);
    EXPECT_EQ(g_mock.sema_wait_slow, 1);
    EXPECT_EQ(static_cast<int64_t>(sem.field30), -1);
    EXPECT_EQ(fn_sig(&sem), 1);
    EXPECT_EQ(g_mock.sema_sig_slow, 1);
    EXPECT_EQ(fn_sig(&sem), 0);
    EXPECT_EQ(sem.field30, 1u);

    FakeOsObject grp{};
    grp.do_ref_cnt = 1;
    grp.field30 = 0;
    fn_enter(&grp);
    EXPECT_EQ(grp.do_ref_cnt, 2);
    EXPECT_EQ(static_cast<int32_t>(grp.field30 & 0xFFFFFFFFu), -4);
    fn_enter(&grp);
    EXPECT_EQ(grp.do_ref_cnt, 2);
    EXPECT_EQ(static_cast<int32_t>(grp.field30 & 0xFFFFFFFFu), -8);
    fn_leave(&grp);
    EXPECT_EQ(g_mock.group_wake, 0);
    grp.field30 |= 3u;
    fn_leave(&grp);
    EXPECT_EQ(g_mock.group_wake, 1);
    EXPECT_EQ(g_mock.last_wake_state & 3u, 3u);
    EXPECT_EQ(grp.field30 & 3u, 0u);

    sem.field30 = 1000;
    grp.do_ref_cnt = 1;
    grp.field30 = static_cast<uint32_t>(-400);  // 100 active enters so count never hits 0
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 40000; i++) {
                fn_wait(&sem, 0);
                fn_sig(&sem);
                fn_enter(&grp);
                fn_leave(&grp);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(sem.field30, 1000u);
    EXPECT_EQ(static_cast<int32_t>(grp.field30 & 0xFFFFFFFFu), -400);
}

TEST_F(DispatchFixture, OsObjectAndDispatchRefcount)
{
    auto fn_ret = u.entry<void *(*)(void *)>("__os_object_retain");
    auto fn_rel = u.entry<void (*)(void *)>("__os_object_release");
    auto fn_reti = u.entry<void (*)(void *)>("__os_object_retain_internal");
    auto fn_reli = u.entry<void (*)(void *)>("__os_object_release_internal");
    auto fn_retin = u.entry<void (*)(void *, int32_t)>("__os_object_retain_internal_n");
    auto fn_relin = u.entry<void (*)(void *, int32_t)>("__os_object_release_internal_n");
    auto fn_dret = u.entry<void (*)(void *)>("_dispatch_retain");
    auto fn_drel = u.entry<void (*)(void *)>("_dispatch_release");

    FakeOsObject obj{};
    obj.do_vtable = &g_in_range_vtable;
    obj.do_ref_cnt = 1;
    obj.do_xref_cnt = 1;

    EXPECT_EQ(fn_ret(&obj), &obj);
    EXPECT_EQ(obj.do_xref_cnt, 2);
    fn_dret(&obj);
    EXPECT_EQ(obj.do_xref_cnt, 3);
    fn_drel(&obj);
    EXPECT_EQ(obj.do_xref_cnt, 2);
    fn_rel(&obj);
    EXPECT_EQ(obj.do_xref_cnt, 1);
    fn_rel(&obj);
    EXPECT_EQ(obj.do_xref_cnt, 0);
    EXPECT_EQ(g_mock.xref_dispose, 1);

    obj.do_xref_cnt = 1;
    fn_drel(&obj);
    EXPECT_EQ(g_mock.disp_dispose, 1);

    FakeOsObject objc_obj{};
    objc_obj.do_vtable = &g_out_range_vtable;
    fn_dret(&objc_obj);
    fn_drel(&objc_obj);
    EXPECT_EQ(g_mock.objc_retain, 1);
    EXPECT_EQ(g_mock.objc_release, 1);

    fn_reti(&obj);
    fn_retin(&obj, 5);
    EXPECT_EQ(obj.do_ref_cnt, 7);
    fn_relin(&obj, 6);
    EXPECT_EQ(obj.do_ref_cnt, 1);
    EXPECT_EQ(g_mock.dispose, 0);
    fn_reli(&obj);
    EXPECT_EQ(g_mock.dispose, 1);

    obj.do_ref_cnt = INT32_MAX;
    obj.do_xref_cnt = INT32_MAX;
    fn_ret(&obj);
    fn_rel(&obj);
    fn_reti(&obj);
    fn_reli(&obj);
    fn_dret(&obj);
    fn_drel(&obj);
    EXPECT_EQ(obj.do_ref_cnt, INT32_MAX);
    EXPECT_EQ(obj.do_xref_cnt, INT32_MAX);

    obj.do_ref_cnt = 100;
    obj.do_xref_cnt = 100;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 40000; i++) {
                fn_dret(&obj);
                fn_reti(&obj);
                fn_drel(&obj);
                fn_reli(&obj);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(obj.do_ref_cnt, 100);
    EXPECT_EQ(obj.do_xref_cnt, 100);
}

TEST_F(DispatchFixture, LanePushAndSerialSyncRoundtrip)
{
    auto fn_push = u.entryByVa<void (*)(void *, void *, uint32_t)>(0x1af3d7bd8);
    auto fn_sync_f = u.entry<void (*)(void *, void *, void (*)(void *))>("_dispatch_sync_f");
    auto fn_bsync_f = u.entry<void (*)(void *, void *, void (*)(void *))>("_dispatch_barrier_sync_f");
    ASSERT_NE(fn_push, nullptr);
    ASSERT_NE(fn_sync_f, nullptr);
    ASSERT_NE(fn_bsync_f, nullptr);

    FakeOsObject rootq{};
    rootq.do_targetq = nullptr;

    // Serial queue (width = 1, idle dq_state = (1<<53) - (1<<41) = 0x001ffe0000000000)
    FakeOsObject dq{};
    dq.do_vtable = &g_in_range_vtable;
    dq.do_ref_cnt = 1;
    dq.do_targetq = &rootq;
    dq.field30 = 0;
    dq.field38 = 0x001ffe0000000000ull;
    dq.dq_atomic_flags = 1;  // width = 1

    FakeContinuation c1{}, c2{}, c3{};
    c1.dc_flags = 0x104;
    c2.dc_flags = 0x104;
    c3.dc_flags = 0x104;
    fn_push(&dq, &c1, 0);
    EXPECT_EQ(dq.dq_items_head, &c1);
    EXPECT_EQ(dq.field30, reinterpret_cast<uint64_t>(&c1));
    EXPECT_EQ(dq.do_ref_cnt, 3);
    EXPECT_EQ(g_mock.lane_wakeup, 1);
    EXPECT_EQ(g_mock.last_wakeup_flags, 3u);

    dq.field38 |= (4ull << 32);  // active queue with max_qos = 4
    fn_push(&dq, &c2, 2);
    EXPECT_EQ(c1.do_next, &c2);
    EXPECT_EQ(dq.field30, reinterpret_cast<uint64_t>(&c2));
    EXPECT_EQ(g_mock.lane_wakeup, 1);

    fn_push(&dq, &c3, 6);  // qos=6 > max_qos=4 -> override wakeup
    EXPECT_EQ(c2.do_next, &c3);
    EXPECT_EQ(dq.do_ref_cnt, 5);
    EXPECT_EQ(g_mock.lane_wakeup, 2);
    EXPECT_EQ(g_mock.last_wakeup_qos, 6u);
    EXPECT_EQ(g_mock.last_wakeup_flags, 1u);

    dq.field30 = 0;
    dq.field38 = 0x001ffe0000000000ull;
    dq.dq_items_head = nullptr;
    int ran = 0;
    auto work = [](void *c) {
        (*static_cast<int *>(c))++;
    };
    fn_sync_f(&dq, &ran, work);
    EXPECT_EQ(ran, 1);
    EXPECT_EQ(dq.field38, 0x001ffe0000000000ull);
    EXPECT_EQ(g_mock.sync_slow, 0);
    EXPECT_EQ(g_mock.sync_complete_slow, 0);

    fn_bsync_f(&dq, &ran, work);
    EXPECT_EQ(ran, 2);
    EXPECT_EQ(dq.field38, 0x001ffe0000000000ull);

    FakeOsObject cq{};
    cq.do_vtable = &g_in_range_vtable;
    cq.do_targetq = &rootq;
    cq.field30 = 0;
    cq.field38 = (1ull << 53) - (0xfffull << 41);
    cq.dq_atomic_flags = 0xfff;
    fn_sync_f(&cq, &ran, work);
    EXPECT_EQ(ran, 3);
    EXPECT_EQ(g_mock.sync_conc_invoke, 1);
    EXPECT_EQ(cq.field38, ((1ull << 53) - (0xfffull << 41)) + (1ull << 41));
}

}  // namespace
