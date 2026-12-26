#include <gtest/gtest.h>

#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kUnitPath = "translate/arm64e/native/sqlite/sqlite.a64xsplice";

struct AppleSqliteLock {
    uint32_t unfair_lock;
    uint32_t rec_count;
    int32_t is_recursive;
};

struct AppleSqliteMutex {
    int32_t type;
    int32_t pad;
    AppleSqliteLock *lock;
};

struct HashElem {
    HashElem *next;
    HashElem *prev;
    void *data;
    const char *pKey;
    unsigned int h;
};

struct HashBucket {
    unsigned int count;
    HashElem *chain;
};

struct Hash {
    unsigned int htsize;
    unsigned int count;
    HashElem *first;
    HashBucket *ht;
};

struct MockState {
    std::atomic<int> init_slow{0};
    std::atomic<int> misuse_log{0};
    std::atomic<int> enter_slow{0};
    std::atomic<int> ourl_lock{0};
    std::atomic<int> ourl_unlock{0};
    std::atomic<int> oul_lock{0};
    std::atomic<int> oul_unlock{0};
    uint32_t last_lock_opts = 0;
    int last_misuse_line = 0;
};

MockState g_mock;

void resetMock()
{
    g_mock.init_slow = 0;
    g_mock.misuse_log = 0;
    g_mock.enter_slow = 0;
    g_mock.ourl_lock = 0;
    g_mock.ourl_unlock = 0;
    g_mock.oul_lock = 0;
    g_mock.oul_unlock = 0;
    g_mock.last_lock_opts = 0;
    g_mock.last_misuse_line = 0;
}

extern "C" int mockInitSlow()
{
    g_mock.init_slow++;
    return 0;
}

extern "C" void mockMisuseLog(int line)
{
    g_mock.misuse_log++;
    g_mock.last_misuse_line = line;
}

extern "C" void mockEnterSlow(AppleSqliteMutex *m)
{
    (void)m;
    g_mock.enter_slow++;
}

extern "C" void mockOurlLock(AppleSqliteLock *l, uint32_t opts)
{
    (void)l;
    g_mock.ourl_lock++;
    g_mock.last_lock_opts = opts;
}

extern "C" void mockOurlUnlock(AppleSqliteLock *l)
{
    g_mock.ourl_unlock++;
    l->unfair_lock = 0;
}

extern "C" void mockOulLock(AppleSqliteLock *l, uint32_t opts)
{
    (void)l;
    g_mock.oul_lock++;
    g_mock.last_lock_opts = opts;
}

extern "C" void mockOulUnlock(AppleSqliteLock *l)
{
    g_mock.oul_unlock++;
    l->unfair_lock = 0;
}

// Reference SQLite 32-bit SLOT_2_0 / SLOT_4_2_0 varint decoder for differential checking.
uint8_t refGetVarint(const unsigned char *p, uint64_t *v)
{
    constexpr uint32_t SLOT_2_0 = 0x001fc07fu;
    constexpr uint32_t SLOT_4_2_0 = 0xf01fc07fu;
    if (static_cast<signed char>(p[0]) >= 0) {
        *v = p[0];
        return 1;
    }
    if (static_cast<signed char>(p[1]) >= 0) {
        *v = (static_cast<uint32_t>(p[0] & 0x7fu) << 7) | p[1];
        return 2;
    }
    uint32_t a = static_cast<uint32_t>(p[0]) << 14;
    uint32_t b = p[1];
    p += 2;
    a |= *p;
    if (!(a & 0x80u)) {
        a &= SLOT_2_0;
        b = (b & 0x7fu) << 7;
        *v = a | b;
        return 3;
    }
    a &= SLOT_2_0;
    p++;
    b = (b << 14) | *p;
    if (!(b & 0x80u)) {
        b &= SLOT_2_0;
        *v = (a << 7) | b;
        return 4;
    }
    b &= SLOT_2_0;
    uint32_t s = a;
    p++;
    a = (a << 14) | *p;
    if (!(a & 0x80u)) {
        *v = (static_cast<uint64_t>(s >> 18) << 32) | (a | (b << 7));
        return 5;
    }
    s = (s << 7) | b;
    p++;
    b = (b << 14) | *p;
    if (!(b & 0x80u)) {
        a = (a & SLOT_2_0) << 7;
        *v = (static_cast<uint64_t>(s >> 18) << 32) | (a | b);
        return 6;
    }
    p++;
    a = (a << 14) | *p;
    if (!(a & 0x80u)) {
        a &= SLOT_4_2_0;
        b = (b & SLOT_2_0) << 7;
        *v = (static_cast<uint64_t>(s >> 11) << 32) | (a | b);
        return 7;
    }
    a &= SLOT_2_0;
    p++;
    b = (b << 14) | *p;
    if (!(b & 0x80u)) {
        b &= SLOT_4_2_0;
        *v = (static_cast<uint64_t>(s >> 4) << 32) | ((a << 7) | b);
        return 8;
    }
    p++;
    a = (a << 15) | *p;
    b = (b & SLOT_2_0) << 8;
    a |= b;
    s = (s << 4) | ((p[-4] & 0x7fu) >> 3);
    *v = (static_cast<uint64_t>(s) << 32) | a;
    return 9;
}

void refWalChecksum(int native_cksum, const uint8_t *a, int nByte, const uint32_t *aIn, uint32_t *aOut)
{
    uint32_t s1 = aIn ? aIn[0] : 0;
    uint32_t s2 = aIn ? aIn[1] : 0;
    for (int i = 0; i < nByte; i += 8) {
        uint32_t w0, w1;
        memcpy(&w0, a + i, 4);
        memcpy(&w1, a + i + 4, 4);
        if (!native_cksum) {
            w0 = __builtin_bswap32(w0);
            w1 = __builtin_bswap32(w1);
        }
        s1 += w0 + s2;
        s2 += w1 + s1;
    }
    aOut[0] = s1;
    aOut[1] = s2;
}

unsigned int sqliteStrHash(const char *z)
{
    unsigned int h = 0;
    for (const auto *p = reinterpret_cast<const unsigned char *>(z); *p; p++)
        h = (h + (*p & 0xdfu)) * 0x9e3779b1u;
    return h;
}

struct SqliteFixture : SpliceBundleFixture {
    LoadedUnit u;
    int32_t *is_init = nullptr;

    void SetUp() override
    {
        resetMock();
        openBundleFile(kUnitPath);
        ASSERT_TRUE(u.allocDataArena(4096));
        is_init = reinterpret_cast<int32_t *>(u.data_mem);
        *is_init = 0;

        ASSERT_TRUE(u.load(b, "sqlite",
                           {
                               {"_sqlite3_initialize+4", reinterpret_cast<const void *>(mockInitSlow)},
                               {"0x1ede19894", is_init},
                               {"0x19e89ee40", reinterpret_cast<const void *>(mockMisuseLog)},
                               {"0x19e8cad6c", reinterpret_cast<const void *>(mockEnterSlow)},
                               {"0x1a00e4e20", reinterpret_cast<const void *>(mockOurlLock)},
                               {"0x1a00e4e30", reinterpret_cast<const void *>(mockOurlUnlock)},
                               {"0x1a00e8220", reinterpret_cast<const void *>(mockOulLock)},
                               {"0x1a00dc760", reinterpret_cast<const void *>(mockOulUnlock)},
                           }));
    }
};

TEST_F(SqliteFixture, PureArmv80AndExpectedCounts)
{
    ASSERT_EQ(b.nunits, 1u);
    EXPECT_EQ(b.nentries, 15u);
    EXPECT_EQ(b.ninplace, 3u);
    ASSERT_EQ(verifyStrictArmv80(b), "");
}

TEST_F(SqliteFixture, InitializeAndMutexConcurrency)
{
    auto fn_init = u.entry<int (*)()>("_sqlite3_initialize");
    auto fn_enter = u.entryByVa<void (*)(AppleSqliteMutex *)>(0x19e8cad68);
    auto fn_try = u.entryByVa<int (*)(AppleSqliteMutex *)>(0x19e8cae0c);
    auto fn_leave = u.entryByVa<void (*)(AppleSqliteMutex *)>(0x19e8cae48);

    *is_init = 0;
    EXPECT_EQ(fn_init(), 0);
    EXPECT_EQ(g_mock.init_slow, 1);
    *is_init = 1;
    EXPECT_EQ(fn_init(), 0);
    EXPECT_EQ(g_mock.init_slow, 1);

    AppleSqliteLock nr_lock{0, 0, 0};
    AppleSqliteMutex nr_mtx{0, 0, &nr_lock};
    fn_enter(&nr_mtx);
    EXPECT_NE(nr_lock.unfair_lock, 0u);
    EXPECT_EQ(fn_try(&nr_mtx), 5);  // SQLITE_BUSY
    fn_leave(&nr_mtx);
    EXPECT_EQ(nr_lock.unfair_lock, 0u);
    EXPECT_EQ(fn_try(&nr_mtx), 0);  // SQLITE_OK
    nr_lock.unfair_lock &= ~1u;
    fn_leave(&nr_mtx);
    EXPECT_EQ(g_mock.oul_unlock, 1);

    nr_lock.unfair_lock = 0x123403u;
    fn_enter(&nr_mtx);
    EXPECT_EQ(g_mock.oul_lock, 1);
    EXPECT_EQ(g_mock.last_lock_opts, 0x10000u);
    nr_mtx.type = -1;
    fn_enter(&nr_mtx);
    EXPECT_EQ(g_mock.enter_slow, 1);
    nr_mtx.type = 0;
    nr_lock.unfair_lock = 0;

    AppleSqliteLock r_lock{0, 0, 1};
    AppleSqliteMutex r_mtx{0, 0, &r_lock};
    fn_enter(&r_mtx);
    EXPECT_EQ(r_lock.rec_count, 0u);
    fn_enter(&r_mtx);
    EXPECT_EQ(r_lock.rec_count, 1u);
    EXPECT_EQ(fn_try(&r_mtx), 0);  // recursive re-entry succeeds
    EXPECT_EQ(r_lock.rec_count, 2u);

    int other_try = -1;
    std::thread other([&]() {
        other_try = fn_try(&r_mtx);
        fn_enter(&r_mtx);
    });
    other.join();
    EXPECT_EQ(other_try, 5);
    EXPECT_EQ(g_mock.ourl_lock, 1);
    EXPECT_EQ(g_mock.last_lock_opts, 0u);

    fn_leave(&r_mtx);
    fn_leave(&r_mtx);
    EXPECT_EQ(r_lock.rec_count, 0u);
    EXPECT_NE(r_lock.unfair_lock, 0u);
    fn_leave(&r_mtx);
    EXPECT_EQ(r_lock.unfair_lock, 0u);

    uint64_t shared_counter = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 10000; i++) {
                while (fn_try(&r_mtx) != 0) {
                }
                fn_enter(&r_mtx);
                shared_counter++;
                fn_leave(&r_mtx);
                fn_leave(&r_mtx);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(shared_counter, 80000ull);
}

TEST_F(SqliteFixture, VarintDifferentialFuzz)
{
    auto fn_get1 = u.entryByVa<uint8_t (*)(const unsigned char *, uint64_t *)>(0x19e98d1a4);
    auto fn_get2 = u.entryByVa<uint8_t (*)(const unsigned char *, uint64_t *)>(0x19e86394c);
    auto fn_put = u.entryByVa<int (*)(unsigned char *, uint64_t)>(0x19e8e0c5c);
    auto fn_put64 = u.entryByVa<int (*)(unsigned char *, uint64_t)>(0x19e8e5d74);

    std::vector<uint64_t> cases = {
        0,
        1,
        0x7f,
        0x80,
        0x3fff,
        0x4000,
        (1ull << 21) - 1,
        1ull << 21,
        (1ull << 28) - 1,
        1ull << 28,
        (1ull << 35) - 1,
        1ull << 35,
        (1ull << 42) - 1,
        1ull << 42,
        (1ull << 49) - 1,
        1ull << 49,
        (1ull << 56) - 1,
        1ull << 56,
        0x7fffffffffffffffull,
        0x8000000000000000ull,
        0xffffffffffffffffull,
    };
    uint64_t rng = 0x9e3779b97f4a7c15ull;
    for (int i = 0; i < 4000; i++) {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        uint64_t v = rng * 0x2545f4914f6cdd1dull;
        int shift = i % 64;
        cases.push_back(v >> shift);
    }

    for (uint64_t v : cases) {
        unsigned char buf1[16] = {}, buf2[16] = {};
        int n1 = fn_put(buf1, v);
        int n2 = fn_put64(buf2, v);
        ASSERT_EQ(n1, n2) << "v=" << v;
        ASSERT_EQ(memcmp(buf1, buf2, static_cast<size_t>(n1)), 0) << "v=" << v;

        uint64_t out1 = 0, out2 = 0, out_ref = 0;
        uint8_t r1 = fn_get1(buf1, &out1);
        uint8_t r2 = fn_get2(buf1, &out2);
        uint8_t rr = refGetVarint(buf1, &out_ref);
        ASSERT_EQ(r1, rr) << "v=" << v;
        ASSERT_EQ(r2, rr) << "v=" << v;
        ASSERT_EQ(r1, static_cast<uint8_t>(n1)) << "v=" << v;
        ASSERT_EQ(out1, v);
        ASSERT_EQ(out2, v);
        ASSERT_EQ(out_ref, v);
    }
}

TEST_F(SqliteFixture, Utf8StringAtoiHashAndWalChecksum)
{
    auto fn_utf8 = u.entryByVa<unsigned int (*)(const unsigned char **)>(0x19e8f8a4c);
    auto fn_stricmp = u.entry<int (*)(const char *, const char *)>("_sqlite3_stricmp");
    auto fn_strnicmp = u.entry<int (*)(const char *, const char *, int)>("_sqlite3_strnicmp");
    auto fn_nocase = u.entryByVa<int (*)(void *, int, const void *, int, const void *)>(0x19e883794);
    auto fn_atoi64 = u.entryByVa<int (*)(const char *, int64_t *, int, uint8_t)>(0x19e8df210);
    auto fn_hash = u.entryByVa<void *(*)(const Hash *, const char *)>(0x19e8ebc3c);
    auto fn_wal = u.entryByVa<void (*)(int, uint8_t *, int, const uint32_t *, uint32_t *)>(0x19e8d9dc0);

    const unsigned char utf8_seq[] = {
        'A',  0xc3, 0xa9,        // U+00E9
        0xe2, 0x82, 0xac,        // U+20AC
        0xf0, 0x9f, 0x98, 0x80,  // U+1F600
        0xc0, 0x80,              // overlong -> 0xfffd
        0xed, 0xa0, 0x80,        // surrogate U+D800 -> 0xfffd
        0xef, 0xbf, 0xbe,        // U+FFFE -> 0xfffd
        0xef, 0xbf, 0xbf,        // U+FFFF -> 0xfffd
        0,
    };
    const unsigned char *p = utf8_seq;
    EXPECT_EQ(fn_utf8(&p), 0x41u);
    EXPECT_EQ(fn_utf8(&p), 0x00e9u);
    EXPECT_EQ(fn_utf8(&p), 0x20acu);
    EXPECT_EQ(fn_utf8(&p), 0x1f600u);
    EXPECT_EQ(fn_utf8(&p), 0xfffdu);
    EXPECT_EQ(fn_utf8(&p), 0xfffdu);
    EXPECT_EQ(fn_utf8(&p), 0xfffdu);
    EXPECT_EQ(fn_utf8(&p), 0xfffdu);
    EXPECT_EQ(fn_utf8(&p), 0u);

    EXPECT_EQ(fn_stricmp(nullptr, nullptr), 0);
    EXPECT_LT(fn_stricmp(nullptr, "a"), 0);
    EXPECT_GT(fn_stricmp("a", nullptr), 0);
    EXPECT_EQ(fn_stricmp("SQLite_3.54", "sqlite_3.54"), 0);
    EXPECT_LT(fn_stricmp("alpha", "BETA"), 0);
    EXPECT_EQ(fn_strnicmp("AbCdEf", "aBcXYZ", 3), 0);
    EXPECT_NE(fn_strnicmp("AbCdEf", "aBcXYZ", 4), 0);
    EXPECT_EQ(fn_strnicmp("a", "b", -1), 0);
    EXPECT_EQ(g_mock.misuse_log, 1);
    EXPECT_EQ(g_mock.last_misuse_line, 0x979a);
    EXPECT_EQ(fn_nocase(nullptr, 5, "Hello", 5, "HELLO"), 0);
    EXPECT_LT(fn_nocase(nullptr, 4, "Hell", 5, "HELLO"), 0);

    int64_t val = 0;
    EXPECT_EQ(fn_atoi64("  -42  ", &val, 7, 1), 0);
    EXPECT_EQ(val, -42);
    EXPECT_EQ(fn_atoi64("+0009223372036854775807", &val, 23, 1), 0);
    EXPECT_EQ(val, INT64_MAX);
    EXPECT_EQ(fn_atoi64("-9223372036854775808", &val, 20, 1), 0);
    EXPECT_EQ(val, INT64_MIN);
    EXPECT_EQ(fn_atoi64("9223372036854775808", &val, 19, 1), 3);
    EXPECT_EQ(val, INT64_MAX);
    EXPECT_EQ(fn_atoi64("9223372036854775809", &val, 19, 1), 2);
    EXPECT_EQ(fn_atoi64("123abc", &val, 6, 1), 1);
    EXPECT_EQ(val, 123);
    EXPECT_EQ(fn_atoi64("   ", &val, 3, 1), -1);

    const char u16le[] = {'1', 0, '2', 0, '3', 0, '4', 0};
    EXPECT_EQ(fn_atoi64(u16le, &val, sizeof(u16le), 2), 0);
    EXPECT_EQ(val, 1234);
    const char u16be[] = {0, '-', 0, '5', 0, '6', 0, '7'};
    EXPECT_EQ(fn_atoi64(u16be, &val, sizeof(u16be), 3), 0);
    EXPECT_EQ(val, -567);

    int d1 = 101, d2 = 202;
    HashElem e1{nullptr, nullptr, &d1, "Pragma_Table", sqliteStrHash("Pragma_Table")};
    HashElem e2{&e1, nullptr, &d2, "Main_Schema", sqliteStrHash("Main_Schema")};
    Hash h_lin{0, 2, &e2, nullptr};
    EXPECT_EQ(fn_hash(&h_lin, "pragma_table"), &d1);
    EXPECT_EQ(fn_hash(&h_lin, "MAIN_SCHEMA"), &d2);
    EXPECT_EQ(fn_hash(&h_lin, "missing"), nullptr);

    HashBucket buckets[7] = {};
    e1.next = nullptr;
    e2.next = nullptr;
    buckets[e1.h % 7] = {1, &e1};
    if (e2.h % 7 == e1.h % 7) {
        e2.next = &e1;
        buckets[e2.h % 7] = {2, &e2};
    } else {
        buckets[e2.h % 7] = {1, &e2};
    }
    Hash h_tab{7, 2, &e2, buckets};
    EXPECT_EQ(fn_hash(&h_tab, "PRAGMA_TABLE"), &d1);
    EXPECT_EQ(fn_hash(&h_tab, "main_schema"), &d2);
    EXPECT_EQ(fn_hash(&h_tab, "nope"), nullptr);

    std::vector<uint8_t> page(4096);
    for (size_t i = 0; i < page.size(); i++)
        page[i] = static_cast<uint8_t>((i * 73u + 11u) ^ (i >> 4));
    for (int native_cksum : {0, 1}) {
        for (int nByte : {8, 16, 24, 56, 64, 128, 512, 4096}) {
            uint32_t seed[2] = {0x12345678u, 0x9abcdef0u};
            uint32_t got[2] = {}, want[2] = {};
            fn_wal(native_cksum, page.data(), nByte, nullptr, got);
            refWalChecksum(native_cksum, page.data(), nByte, nullptr, want);
            EXPECT_EQ(got[0], want[0]);
            EXPECT_EQ(got[1], want[1]);

            fn_wal(native_cksum, page.data(), nByte, seed, got);
            refWalChecksum(native_cksum, page.data(), nByte, seed, want);
            EXPECT_EQ(got[0], want[0]);
            EXPECT_EQ(got[1], want[1]);
        }
    }
}

TEST_F(SqliteFixture, InplaceBarrierFsyncAndWalAutocheckpoint)
{
    const a64x_splice_inplace *wal_ckpt = nullptr;
    const a64x_splice_inplace *unix_sync = nullptr;
    const a64x_splice_inplace *wal_sync = nullptr;
    for (uint32_t i = 0; i < b.ninplace; i++) {
        const a64x_splice_inplace &ip = b.inplace[i];
        EXPECT_STREQ(a64x_splice_str(&b, ip.dylib_off), "/usr/lib/libsqlite3.dylib");
        EXPECT_STREQ(a64x_splice_str(&b, ip.sym_off), "");
        EXPECT_EQ(ip.offset, 0u);
        ASSERT_EQ(ip.nwords, 1u);
        if (ip.target_va == 0x19e82a73cull)
            wal_ckpt = &ip;
        else if (ip.target_va == 0x19e87a38cull)
            unix_sync = &ip;
        else if (ip.target_va == 0x19e8d0890ull)
            wal_sync = &ip;
    }
    ASSERT_NE(wal_ckpt, nullptr);
    ASSERT_NE(unix_sync, nullptr);
    ASSERT_NE(wal_sync, nullptr);

    EXPECT_EQ(readU32(b.code + wal_ckpt->stock_off), 0x52807d01u);   // mov w1, #1000
    EXPECT_EQ(readU32(b.code + wal_ckpt->patch_off), 0x5281f401u);   // mov w1, #4000
    EXPECT_EQ(readU32(b.code + unix_sync->stock_off), 0x52800669u);  // mov w9, #51 (F_FULLFSYNC)
    EXPECT_EQ(readU32(b.code + unix_sync->patch_off), 0x52800aa9u);  // mov w9, #85 (F_BARRIERFSYNC)
    EXPECT_EQ(readU32(b.code + wal_sync->stock_off), 0x52800669u);   // mov w9, #51 (F_FULLFSYNC)
    EXPECT_EQ(readU32(b.code + wal_sync->patch_off), 0x52800aa9u);   // mov w9, #85 (F_BARRIERFSYNC)

    void *p = mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    ASSERT_NE(p, MAP_FAILED);
    pthread_jit_write_protect_np(0);
    auto *code = static_cast<uint32_t *>(p);

    // Slot 0: unixSync command-selection sequence (0x19e87a374..0x19e87a390) with patched word at +0x18.
    uint32_t *fn_unix_sync = code;
    fn_unix_sync[0] = 0x12000c28u;  // and w8, w1, #0xf
    fn_unix_sync[1] = 0x71000d1fu;  // cmp w8, #3
    fn_unix_sync[2] = 0x52800aa8u;  // mov w8, #85
    fn_unix_sync[3] = 0x1a9f0108u;  // csel w8, w8, wzr, eq
    fn_unix_sync[4] = 0x39420009u;  // ldrb w9, [x0, #128]
    fn_unix_sync[5] = 0x721f013fu;  // tst w9, #0x2
    fn_unix_sync[6] = readU32(b.code + unix_sync->patch_off);
    fn_unix_sync[7] = 0x1a890101u;  // csel w1, w8, w9, eq
    fn_unix_sync[8] = 0x2a0103e0u;  // mov w0, w1
    fn_unix_sync[9] = 0xd65f03c0u;  // ret

    // Slot 16: WAL/persist sync helper command-selection sequence (0x19e8d0888..0x19e8d089c) with patched word.
    uint32_t *fn_wal_sync = code + 16;
    fn_wal_sync[0] = 0x39420009u;  // ldrb w9, [x0, #128]
    fn_wal_sync[1] = 0x721f013fu;  // tst w9, #0x2
    fn_wal_sync[2] = readU32(b.code + wal_sync->patch_off);
    fn_wal_sync[3] = 0x52800aaau;  // mov w10, #85
    fn_wal_sync[4] = 0x1a890140u;  // csel w0, w10, w9, eq
    fn_wal_sync[5] = 0xd65f03c0u;  // ret

    // Slot 32: openDatabase default WAL auto-checkpoint immediate (0x19e82a73c).
    uint32_t *fn_wal_ckpt = code + 32;
    fn_wal_ckpt[0] = readU32(b.code + wal_ckpt->patch_off);
    fn_wal_ckpt[1] = 0x2a0103e0u;  // mov w0, w1
    fn_wal_ckpt[2] = 0xd65f03c0u;  // ret

    sys_icache_invalidate(p, 16384);
    pthread_jit_write_protect_np(1);

    auto run_unix_sync = reinterpret_cast<uint32_t (*)(const uint8_t *, uint32_t)>(fn_unix_sync);
    auto run_wal_sync = reinterpret_cast<uint32_t (*)(const uint8_t *)>(fn_wal_sync);
    auto run_wal_ckpt = reinterpret_cast<uint32_t (*)()>(fn_wal_ckpt);

    uint8_t fake_file[144] = {};
    fake_file[128] = 0x00u;                           // UNIXFILE_FULLFSYNC off
    EXPECT_EQ(run_unix_sync(fake_file, 0x02u), 0u);   // SQLITE_SYNC_NORMAL -> fsync(fd)
    EXPECT_EQ(run_unix_sync(fake_file, 0x03u), 85u);  // SQLITE_SYNC_FULL -> F_BARRIERFSYNC
    EXPECT_EQ(run_wal_sync(fake_file), 85u);          // F_BARRIERFSYNC

    fake_file[128] = 0x02u;                           // UNIXFILE_FULLFSYNC on
    EXPECT_EQ(run_unix_sync(fake_file, 0x02u), 85u);  // downgraded from F_FULLFSYNC (51)
    EXPECT_EQ(run_unix_sync(fake_file, 0x03u), 85u);  // downgraded from F_FULLFSYNC (51)
    EXPECT_EQ(run_unix_sync(fake_file, 0x13u), 85u);  // SQLITE_SYNC_FULL | DATAONLY -> F_BARRIERFSYNC
    EXPECT_EQ(run_wal_sync(fake_file), 85u);          // downgraded from F_FULLFSYNC (51)

    EXPECT_EQ(run_wal_ckpt(), 4000u);

    munmap(p, 16384);
}

}  // namespace
