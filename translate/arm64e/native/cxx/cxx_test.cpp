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

constexpr const char *kLibcxxPath = "translate/arm64e/native/cxx/libcxx.a64xsplice";
constexpr const char *kLibcxxabiPath = "translate/arm64e/native/cxx/libcxxabi.a64xsplice";

struct FakeSharedWeakVtable {
    void *dtor0;
    void *dtor1;
    void (*on_zero_shared)(void *);
    void *get_deleter;
    void (*on_zero_shared_weak)(void *);
};

static_assert(offsetof(FakeSharedWeakVtable, on_zero_shared) == 0x10);
static_assert(offsetof(FakeSharedWeakVtable, on_zero_shared_weak) == 0x20);

struct FakeSharedWeakCount {
    const FakeSharedWeakVtable *vtable;
    int64_t shared_owners;
    int64_t weak_owners;
};

static_assert(offsetof(FakeSharedWeakCount, shared_owners) == 0x08);
static_assert(offsetof(FakeSharedWeakCount, weak_owners) == 0x10);

struct FakeString {
    union {
        struct {
            char data[23];
            int8_t size;
        } s;

        struct {
            char *data;
            uint64_t size;
            uint64_t cap;
        } l;
    };
};

static_assert(sizeof(FakeString) == 24);

struct MockState {
    std::atomic<int> on_zero_shared{0};
    std::atomic<int> on_zero_weak{0};
    std::atomic<int> mutex_lock_slow{0};
    std::atomic<int> mutex_trylock_slow{0};
    std::atomic<int> pm_lock{0};
    std::atomic<int> pm_unlock{0};
    std::atomic<int> pm_trylock{0};
    std::atomic<int> throw_err{0};
    std::atomic<int> push_back_grow{0};
    std::atomic<int> guard_acq_slow{0};
    std::atomic<int> guard_broadcast{0};
    std::atomic<int> exc_dtor{0};
    std::atomic<int> exc_free{0};
    void *last_freed_exc = nullptr;
    int pm_trylock_ret = 0;
};

MockState g_mock;
pthread_mutex_t *g_real_abi_mtx = nullptr;

void resetMock()
{
    g_mock.on_zero_shared = 0;
    g_mock.on_zero_weak = 0;
    g_mock.mutex_lock_slow = 0;
    g_mock.mutex_trylock_slow = 0;
    g_mock.pm_lock = 0;
    g_mock.pm_unlock = 0;
    g_mock.pm_trylock = 0;
    g_mock.throw_err = 0;
    g_mock.push_back_grow = 0;
    g_mock.guard_acq_slow = 0;
    g_mock.guard_broadcast = 0;
    g_mock.exc_dtor = 0;
    g_mock.exc_free = 0;
    g_mock.last_freed_exc = nullptr;
    g_mock.pm_trylock_ret = 0;
}

extern "C" void mockOnZeroShared(void *self)
{
    (void)self;
    g_mock.on_zero_shared++;
}

extern "C" void mockOnZeroWeak(void *self)
{
    (void)self;
    g_mock.on_zero_weak++;
}

extern "C" uint64_t mockCityHash64(void *unused, const void *ptr, size_t len)
{
    (void)unused;
    uint64_t h = 0x14650fb0739d0383ull ^ len;
    const auto *p = static_cast<const uint8_t *>(ptr);
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

extern "C" void mockMutexLockSlow(void *m)
{
    (void)m;
    g_mock.mutex_lock_slow++;
}

extern "C" bool mockMutexTryLockSlow(void *m)
{
    (void)m;
    g_mock.mutex_trylock_slow++;
    return false;
}

extern "C" int mockPmLock(pthread_mutex_t *m)
{
    g_mock.pm_lock++;
    return pthread_mutex_lock(m);
}

extern "C" int mockPmUnlock(pthread_mutex_t *m)
{
    g_mock.pm_unlock++;
    if (m == g_real_abi_mtx)
        return pthread_mutex_unlock(m);
    return 0;
}

extern "C" int mockPmTryLock(pthread_mutex_t *m)
{
    (void)m;
    g_mock.pm_trylock++;
    return g_mock.pm_trylock_ret;
}

extern "C" void mockThrowSystemError(int err, const char *msg)
{
    (void)err;
    (void)msg;
    g_mock.throw_err++;
}

extern "C" void mockPushBackGrow(FakeString *s, char c)
{
    (void)s;
    (void)c;
    g_mock.push_back_grow++;
}

extern "C" int mockGuardAcqSlow(uint64_t *guard)
{
    (void)guard;
    g_mock.guard_acq_slow++;
    return 1;
}

extern "C" int mockGuardBroadcast(pthread_cond_t *cv)
{
    g_mock.guard_broadcast++;
    return pthread_cond_broadcast(cv);
}

extern "C" void mockExcDtor(void *exc)
{
    (void)exc;
    g_mock.exc_dtor++;
}

extern "C" void mockExcFree(void *header)
{
    g_mock.exc_free++;
    g_mock.last_freed_exc = header;
}

struct AbiGlobals {
    pthread_cond_t cv;
    pthread_mutex_t mtx;
};

struct CxxFixture : ::testing::Test {
    BundleData cxx_bundle, abi_bundle;
    a64x_splice_bundle &b_cxx = cxx_bundle.b, &b_abi = abi_bundle.b;
    LoadedUnit u_cxx, u_abi;
    AbiGlobals *abi_g = nullptr;

    void SetUp() override
    {
        resetMock();
        std::string err;
        ASSERT_TRUE(cxx_bundle.open(kLibcxxPath, &err)) << err;
        ASSERT_TRUE(abi_bundle.open(kLibcxxabiPath, &err)) << err;

        ASSERT_TRUE(u_cxx.allocDataArena(4096));
        ASSERT_TRUE(u_abi.allocDataArena(4096));
        abi_g = reinterpret_cast<AbiGlobals *>(u_abi.data_mem);
        ASSERT_EQ(pthread_mutex_init(&abi_g->mtx, nullptr), 0);
        ASSERT_EQ(pthread_cond_init(&abi_g->cv, nullptr), 0);
        g_real_abi_mtx = &abi_g->mtx;

        ASSERT_TRUE(
            u_cxx.load(b_cxx, "libcxx",
                       {
                           {"0x197bba4e4", reinterpret_cast<const void *>(mockCityHash64)},
                           {"0x197bc3f94", reinterpret_cast<const void *>(mockThrowSystemError)},
                           {"0x197c21f21", u_cxx.data_mem},
                           {"0x198111f80", reinterpret_cast<const void *>(mockPmLock)},
                           {"0x198111f90", reinterpret_cast<const void *>(mockPmUnlock)},
                           {"0x1981357b0", reinterpret_cast<const void *>(mockPmTryLock)},
                           {"__ZNSt3__15mutex4lockEv+4", reinterpret_cast<const void *>(mockMutexLockSlow)},
                           {"__ZNSt3__15mutex8try_lockEv+4", reinterpret_cast<const void *>(mockMutexTryLockSlow)},
                           {"__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc+4",
                            reinterpret_cast<const void *>(mockPushBackGrow)},
                       }));

        ASSERT_TRUE(u_abi.load(b_abi, "libcxxabi",
                               {
                                   {"___cxa_guard_acquire+4", reinterpret_cast<const void *>(mockGuardAcqSlow)},
                                   {"0x2c80cd5d0", reinterpret_cast<const void *>(mockPmLock)},
                                   {"0x2c80cd5e0", reinterpret_cast<const void *>(mockPmUnlock)},
                                   {"0x2c80e0db0", reinterpret_cast<const void *>(mockGuardBroadcast)},
                                   {"0x2c770ca24", reinterpret_cast<const void *>(mockExcFree)},
                                   {"0x2daeac040", &abi_g->cv},
                                   {"0x2daeac070", &abi_g->mtx},
                               }));
    }

    void TearDown() override
    {
        if (abi_g) {
            pthread_cond_destroy(&abi_g->cv);
            pthread_mutex_destroy(&abi_g->mtx);
        }
    }
};

TEST_F(CxxFixture, PureArmv80AndExpectedCounts)
{
    ASSERT_EQ(b_cxx.nunits, 1u);
    EXPECT_EQ(b_cxx.nentries, 13u);
    ASSERT_EQ(verifyStrictArmv80(b_cxx, false), "");

    ASSERT_EQ(b_abi.nunits, 1u);
    EXPECT_EQ(b_abi.nentries, 5u);
    ASSERT_EQ(verifyStrictArmv80(b_abi, false), "");
}

TEST_F(CxxFixture, SharedWeakCountAndConcurrency)
{
    auto add_s = u_cxx.entry<void (*)(void *)>("__ZNSt3__119__shared_weak_count12__add_sharedEv");
    auto add_w = u_cxx.entry<void (*)(void *)>("__ZNSt3__119__shared_weak_count10__add_weakEv");
    auto rel_s = u_cxx.entry<void (*)(void *)>("__ZNSt3__119__shared_weak_count16__release_sharedEv");
    auto rel_w = u_cxx.entry<void (*)(void *)>("__ZNSt3__119__shared_weak_count14__release_weakEv");
    auto wlock = u_cxx.entry<void *(*)(void *)>("__ZNSt3__119__shared_weak_count4lockEv");

    static const FakeSharedWeakVtable vt{nullptr, nullptr, mockOnZeroShared, nullptr, mockOnZeroWeak};
    FakeSharedWeakCount ctl{&vt, 0, 0};  // 1 shared owner, 0 extra weak owners

    add_s(&ctl);
    EXPECT_EQ(ctl.shared_owners, 1);
    EXPECT_EQ(wlock(&ctl), &ctl);
    EXPECT_EQ(ctl.shared_owners, 2);
    add_w(&ctl);
    EXPECT_EQ(ctl.weak_owners, 1);

    rel_s(&ctl);
    rel_s(&ctl);
    EXPECT_EQ(ctl.shared_owners, 0);
    EXPECT_EQ(g_mock.on_zero_shared, 0);

    rel_s(&ctl);
    EXPECT_EQ(ctl.shared_owners, -1);
    EXPECT_EQ(g_mock.on_zero_shared, 1);
    EXPECT_EQ(g_mock.on_zero_weak, 0);
    EXPECT_EQ(ctl.weak_owners, 0);
    EXPECT_EQ(wlock(&ctl), nullptr);
    EXPECT_EQ(ctl.shared_owners, -1);

    rel_w(&ctl);
    EXPECT_EQ(g_mock.on_zero_weak, 1);

    ctl.shared_owners = 10;
    ctl.weak_owners = 10;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 40000; i++) {
                add_s(&ctl);
                add_w(&ctl);
                void *p = wlock(&ctl);
                EXPECT_EQ(p, &ctl);
                rel_s(&ctl);
                rel_s(&ctl);
                rel_w(&ctl);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(ctl.shared_owners, 10);
    EXPECT_EQ(ctl.weak_owners, 10);
}

TEST_F(CxxFixture, MutexRecursiveMutexHashAndStringPushBack)
{
    auto m_lock = u_cxx.entry<void (*)(void *)>("__ZNSt3__15mutex4lockEv");
    auto m_unlock = u_cxx.entry<void (*)(void *)>("__ZNSt3__15mutex6unlockEv");
    auto m_try = u_cxx.entry<bool (*)(void *)>("__ZNSt3__15mutex8try_lockEv");
    auto rm_try = u_cxx.entry<bool (*)(void *)>("__ZNSt3__115recursive_mutex8try_lockEv");
    auto hash_mem = u_cxx.entry<uint64_t (*)(const void *, size_t)>("__ZNSt3__113__hash_memoryEPKvm");
    auto str_pb = u_cxx.entry<void (*)(FakeString *, char)>(
        "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc");

    alignas(16) uint8_t mtx[64] = {};
    uint64_t sig = 0x4D55545Aull;
    memcpy(mtx, &sig, 8);
    m_lock(mtx);
    EXPECT_EQ(g_mock.mutex_lock_slow, 0);
    EXPECT_FALSE(m_try(mtx));
    m_unlock(mtx);
    EXPECT_EQ(g_mock.pm_unlock, 0);
    EXPECT_TRUE(m_try(mtx));
    m_unlock(mtx);

    uint64_t waiter_seq = 0x0000010000000002ull;
    memcpy(mtx + 0x20, &waiter_seq, 8);
    m_unlock(mtx);
    EXPECT_EQ(g_mock.pm_unlock, 1);

    g_mock.pm_trylock_ret = 0;
    EXPECT_TRUE(rm_try(mtx));
    g_mock.pm_trylock_ret = 16;
    EXPECT_FALSE(rm_try(mtx));

    const char *msg = "cortex-a57";
    EXPECT_EQ(hash_mem(msg, strlen(msg)), mockCityHash64(nullptr, msg, strlen(msg)));

    FakeString s{};
    for (int i = 0; i < 22; i++) {
        str_pb(&s, static_cast<char>('a' + i));
        EXPECT_EQ(s.s.size, i + 1);
        EXPECT_EQ(s.s.data[i], static_cast<char>('a' + i));
        EXPECT_EQ(s.s.data[i + 1], '\0');
    }
    EXPECT_EQ(g_mock.push_back_grow, 0);
    str_pb(&s, 'z');
    EXPECT_EQ(g_mock.push_back_grow, 1);

    char heap_buf[16] = {};
    FakeString ls{};
    ls.l.data = heap_buf;
    ls.l.size = 0;
    ls.l.cap = 16ull | (1ull << 63);
    for (int i = 0; i < 15; i++) {
        str_pb(&ls, static_cast<char>('A' + i));
        EXPECT_EQ(ls.l.size, static_cast<uint64_t>(i + 1));
        EXPECT_EQ(heap_buf[i], static_cast<char>('A' + i));
        EXPECT_EQ(heap_buf[i + 1], '\0');
    }
    EXPECT_EQ(g_mock.push_back_grow, 1);
    str_pb(&ls, 'Z');
    EXPECT_EQ(g_mock.push_back_grow, 2);
}

TEST_F(CxxFixture, CxaGuardAndExceptionRefcount)
{
    auto g_acq = u_abi.entry<int (*)(uint64_t *)>("___cxa_guard_acquire");
    auto g_rel = u_abi.entry<void (*)(uint64_t *)>("___cxa_guard_release");
    auto g_abt = u_abi.entry<void (*)(uint64_t *)>("___cxa_guard_abort");
    auto exc_inc = u_abi.entry<void (*)(void *)>("___cxa_increment_exception_refcount");
    auto exc_dec = u_abi.entry<void (*)(void *)>("___cxa_decrement_exception_refcount");

    uint64_t guard = 1;
    EXPECT_EQ(g_acq(&guard), 0);
    EXPECT_EQ(g_mock.guard_acq_slow, 0);

    guard = 0;
    EXPECT_EQ(g_acq(&guard), 1);
    EXPECT_EQ(g_mock.guard_acq_slow, 1);

    guard = 0x0000123400000200ull;  // pending=0x02, tid=0x1234
    g_rel(&guard);
    EXPECT_EQ(guard & 0xFFu, 1u);
    EXPECT_EQ((guard >> 8) & 0xFFu, 1u);
    EXPECT_EQ(g_mock.guard_broadcast, 0);

    guard = 0x0000123400000600ull;  // pending|waiters
    g_rel(&guard);
    EXPECT_EQ(guard & 0xFFu, 1u);
    EXPECT_EQ((guard >> 8) & 0xFFu, 1u);
    EXPECT_EQ(g_mock.guard_broadcast, 1);

    guard = 0x0000567800000600ull;
    g_abt(&guard);
    EXPECT_EQ(guard & 0xFFu, 0u);
    EXPECT_EQ((guard >> 8) & 0xFFu, 0u);
    EXPECT_EQ((guard >> 32) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(g_mock.guard_broadcast, 2);

    // Exception refcount layout: header at exc - 0x80, refcount at exc - 0x78, dtor at exc - 0x68
    alignas(16) uint8_t exc_buf[0x100] = {};
    uint8_t *exc = exc_buf + 0x80;
    auto *refcnt = reinterpret_cast<uint64_t *>(exc - 0x78);
    auto *dtor_slot = reinterpret_cast<void (**)(void *)>(exc - 0x68);
    *refcnt = 1;
    *dtor_slot = mockExcDtor;

    exc_inc(nullptr);
    exc_dec(nullptr);
    exc_inc(exc);
    EXPECT_EQ(*refcnt, 2u);
    exc_dec(exc);
    EXPECT_EQ(*refcnt, 1u);
    EXPECT_EQ(g_mock.exc_dtor, 0);

    *refcnt = 50;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 40000; i++) {
                exc_inc(exc);
                exc_dec(exc);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(*refcnt, 50u);

    // Decrement 1 -> 0 calls destructor and frees header at exc - 0x80
    *refcnt = 1;
    exc_dec(exc);
    EXPECT_EQ(g_mock.exc_dtor, 1);
    EXPECT_EQ(g_mock.exc_free, 1);
    EXPECT_EQ(g_mock.last_freed_exc, exc_buf);
}

}  // namespace
