#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "translate/arm64e/native/malloc_objc/objc_test_fixture.h"

namespace {

using namespace switch_objc_test;

struct FakeDscClassTable {
    std::vector<uint8_t> buf;
    size_t tbl_off = 0;
    uint32_t capacity = 64;
    uint32_t mask = 63;
    uint32_t shift = 58;
    uint64_t salt = 0x123456789abcdef0ull;

    FakeDscClassTable(uint32_t cap = 64, uint32_t sh = 58) : capacity(cap), mask(cap - 1), shift(sh)
    {
        tbl_off = 1024;
        const size_t body = 0x420 + (mask + 1) + capacity + capacity * 4 + capacity * 8;
        buf.assign(tbl_off + body + 2048, 0);
        uint8_t *h = buf.data() + tbl_off;
        writeU32(h + 0x00, 0);
        writeU32(h + 0x04, capacity);
        writeU32(h + 0x08, 0);
        writeU32(h + 0x0c, shift);
        writeU32(h + 0x10, mask);
        writeU32(h + 0x14, 0);
        writeU64(h + 0x18, salt);
        writeU32(h + 0x20, 0);
    }

    uint8_t *header()
    {
        return buf.data() + tbl_off;
    }

    uint8_t *tab()
    {
        return header() + 0x420;
    }

    uint8_t *checkbytes()
    {
        return tab() + (mask + 1);
    }

    uint8_t *offsets()
    {
        return checkbytes() + capacity;
    }

    uint8_t *objs()
    {
        return offsets() + capacity * 4;
    }

    uint32_t slotFor(const char *name)
    {
        const uint64_t h = refLookup8(reinterpret_cast<const uint8_t *>(name), strlen(name), salt);
        const uint32_t hi = (shift == 64) ? 0u : static_cast<uint32_t>(h >> shift);
        const uint8_t t = tab()[h & mask];
        return hi ^ readU32(header() + 0x20 + t * 4);
    }

    bool insert(const char *name, uint64_t obj_off, uint16_t img_idx, bool is_dup, bool negative_off,
                size_t &neg_cursor, size_t &pos_cursor)
    {
        const size_t len = strlen(name);
        const uint64_t h = refLookup8(reinterpret_cast<const uint8_t *>(name), len, salt);
        const uint32_t base_idx = (shift == 64) ? 0u : static_cast<uint32_t>(h >> shift);
        uint8_t *hdr = header();
        uint32_t idx = base_idx;
        if (readU32(offsets() + idx * 4) != 0) {
            bool placed = false;
            for (uint32_t s = 1; s < 256; s++) {
                uint32_t cand = base_idx ^ s;
                if (cand < capacity && readU32(offsets() + cand * 4) == 0 && tab()[h & mask] == 0) {
                    writeU32(hdr + 0x20 + s * 4, s);
                    tab()[h & mask] = static_cast<uint8_t>(s);
                    idx = cand;
                    placed = true;
                    break;
                }
            }
            if (!placed)
                return false;
        }
        checkbytes()[idx] = static_cast<uint8_t>((static_cast<uint8_t>(name[0]) << 5) | (len & 0x1fu));

        int32_t name_off = 0;
        if (negative_off) {
            memcpy(buf.data() + neg_cursor, name, len + 1);
            name_off = static_cast<int32_t>(neg_cursor) - static_cast<int32_t>(tbl_off);
            neg_cursor += len + 1;
        } else {
            memcpy(buf.data() + pos_cursor, name, len + 1);
            name_off = static_cast<int32_t>(pos_cursor) - static_cast<int32_t>(tbl_off);
            pos_cursor += len + 1;
        }
        writeU32(offsets() + idx * 4, static_cast<uint32_t>(name_off));
        uint64_t val =
            (static_cast<uint64_t>(img_idx) << 48) | ((obj_off & ((1ull << 47) - 1)) << 1) | (is_dup ? 1ull : 0ull);
        writeU64(objs() + idx * 8, val);
        return true;
    }
};

using ObjcClassLookupTest = ObjcRuntimeFixture;

TEST_F(ObjcClassLookupTest, NamedClassTableHashDifferentialAndPageGuard)
{
    auto f_hash = u.entryVa<uint32_t (*)(const char *)>(0x18040e528);
    ASSERT_NE(f_hash, nullptr);

    EXPECT_EQ(f_hash(nullptr), 0u);

    char buf[128];
    for (size_t align = 0; align < 8; align++) {
        for (size_t len = 0; len <= 96; len++) {
            for (size_t i = 0; i < len; i++)
                buf[align + i] = static_cast<char>('A' + ((i * 7 + align) % 52));
            buf[align + len] = '\0';
            EXPECT_EQ(f_hash(buf + align), refNamedClassHash(buf + align)) << "align=" << align << " len=" << len;
        }
    }

    // String ends at the last mapped byte before a PROT_NONE guard page.
    const size_t pgsz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    uint8_t *pages =
        static_cast<uint8_t *>(mmap(nullptr, pgsz * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    ASSERT_NE(pages, MAP_FAILED);
    ASSERT_EQ(mprotect(pages + pgsz, pgsz, PROT_NONE), 0);

    for (size_t len = 0; len <= 32; len++) {
        char *s = reinterpret_cast<char *>(pages + pgsz - len - 1);
        for (size_t i = 0; i < len; i++)
            s[i] = static_cast<char>('a' + (i % 26));
        s[len] = '\0';
        EXPECT_EQ(f_hash(s), refNamedClassHash(s)) << "guard len=" << len;
    }

    munmap(pages, pgsz * 2);
}

TEST_F(ObjcClassLookupTest, GetClassFromNamedClassTablePaths)
{
    auto f_gcnct = u.entryVa<void *(*)(const char *)>(0x18040e49c);
    ASSERT_NE(f_gcnct, nullptr);

    EXPECT_EQ(f_gcnct(nullptr), g_st.gcnct_slow_ret);
    EXPECT_EQ(g_st.gcnct_slow.load(), 1);

    *realized_classes = nullptr;
    EXPECT_EQ(f_gcnct("UIView"), nullptr);
    EXPECT_EQ(g_st.gcnct_slow.load(), 1);

    FakeNXMapPair buckets[8];
    auto reset_buckets = [&]() {
        for (auto &p : buckets) {
            p.key = reinterpret_cast<const char *>(~uintptr_t{0});
            p.value = nullptr;
        }
    };
    FakeNXMapTable tbl{nullptr, 0, 7, buckets};
    *realized_classes = &tbl;

    reset_buckets();
    EXPECT_EQ(f_gcnct("UIView"), nullptr);

    const char *kA = "SBIconView";
    const char *kB = "SBIconListView";
    uint32_t hA = refNamedClassHash(kA) & 7u;
    void *vA = reinterpret_cast<void *>(0x11110000ull);
    void *vB = reinterpret_cast<void *>(0x22220000ull);
    void *vC = reinterpret_cast<void *>(0x33330000ull);

    buckets[hA] = {"Collider1", reinterpret_cast<void *>(0x99990000ull)};
    buckets[(hA + 1) & 7u] = {"SBIconOther", reinterpret_cast<void *>(0x88880000ull)};
    buckets[(hA + 2) & 7u] = {kA, vA};
    buckets[(hA + 3) & 7u] = {"NullVal", nullptr};

    EXPECT_EQ(f_gcnct(kA), vA);
    char copyA[32];
    strcpy(copyA, kA);
    EXPECT_EQ(f_gcnct(copyA), vA);
    EXPECT_EQ(f_gcnct("NullVal"), nullptr);
    EXPECT_EQ(f_gcnct("Missing"), nullptr);

    // Full table with zero -1 sentinels must terminate cleanly on miss.
    for (int i = 0; i < 8; i++)
        buckets[i] = {"OtherKey", vC};
    buckets[refNamedClassHash(kB) & 7u] = {kB, vB};
    EXPECT_EQ(f_gcnct(kB), vB);
    EXPECT_EQ(f_gcnct("NotInFullTable"), nullptr);

    reset_buckets();
    buckets[refNamedClassHash("") & 7u] = {nullptr, vC};
    EXPECT_EQ(f_gcnct(""), vC);
    EXPECT_EQ(f_gcnct("A"), nullptr);
    EXPECT_EQ(g_st.gcnct_slow.load(), 1);
}

TEST_F(ObjcClassLookupTest, LookUpClassAndPreoptimizedDscTable)
{
    auto f_luc = u.entryVa<void *(*)(const char *)>(0x18040e058);
    auto f_lookup = u.entry<void *(*)(const char *)>("_objc_lookUpClass");
    auto f_getcls = u.entry<void *(*)(const char *)>("_objc_getClass");
    auto f_gpc = u.entryVa<void *(*)(const char *)>(0x18040e354);
    ASSERT_NE(f_luc, nullptr);
    ASSERT_EQ(f_luc, f_lookup);
    ASSERT_EQ(f_luc, f_getcls);
    ASSERT_NE(f_gpc, nullptr);

    EXPECT_EQ(f_luc(nullptr), nullptr);
    EXPECT_EQ(f_gpc(nullptr), nullptr);

    FakeObjcClass meta{};
    FakeObjcClass dsc_classes[24]{};
    const uint64_t dsc_base = reinterpret_cast<uint64_t>(&dsc_classes[0]);
    for (int i = 0; i < 24; i++) {
        dsc_classes[i].isa = reinterpret_cast<uint64_t>(&meta);
        dsc_classes[i].bits = (1ull << 63) | 0x1000ull;
    }

    const char *names[] = {
        "",
        "X",
        "View",
        "UIView",
        "CALayer",
        "NSObject",
        "UIControl",
        "UIResponder1234",
        "UIViewController",
        "SBHomeScreenView1",
        "TwentyTwoCharClassName",
        "TwentyThreeCharClassNam",
        "TwentyFourCharClassName!",
        "TwentyFiveCharClassName!!",
        "ThirtyOneCharClassName012345678",
        "ThirtyTwoCharClassName0123456789",
        "FortySevenCharClassName012345678901234567890123",
        "FortyEightCharClassName0123456789012345678901234",
        "FiftyFiveCharClassName012345678901234567890123456789012",
    };

    FakeDscClassTable dsc_tbl(128, 57);
    size_t neg_cur = 0;
    size_t pos_cur =
        dsc_tbl.tbl_off + 0x420 + (dsc_tbl.mask + 1) + dsc_tbl.capacity + dsc_tbl.capacity * 4 + dsc_tbl.capacity * 8;
    for (size_t i = 0; i < std::size(names); i++) {
        uint64_t off = reinterpret_cast<uint64_t>(&dsc_classes[i]) - dsc_base;
        ASSERT_TRUE(dsc_tbl.insert(names[i], off, 5, false, (i % 2) == 0, neg_cur, pos_cur)) << names[i];
    }

    dsc_classes[22].bits = 0x1000ull;
    dsc_classes[23].isa = 3;
    ASSERT_TRUE(dsc_tbl.insert("UnloadedCls", reinterpret_cast<uint64_t>(&dsc_classes[19]) - dsc_base, 6, false, true,
                               neg_cur, pos_cur));
    ASSERT_TRUE(dsc_tbl.insert("OobImgCls", reinterpret_cast<uint64_t>(&dsc_classes[20]) - dsc_base, 60, false, false,
                               neg_cur, pos_cur));
    ASSERT_TRUE(dsc_tbl.insert("DupDscCls", reinterpret_cast<uint64_t>(&dsc_classes[21]) - dsc_base, 5, true, true,
                               neg_cur, pos_cur));
    ASSERT_TRUE(dsc_tbl.insert("UnrealizedBitsCls", reinterpret_cast<uint64_t>(&dsc_classes[22]) - dsc_base, 5, false,
                               false, neg_cur, pos_cur));
    ASSERT_TRUE(dsc_tbl.insert("UnrealizedIsaCls", reinterpret_cast<uint64_t>(&dsc_classes[23]) - dsc_base, 5, false,
                               true, neg_cur, pos_cur));

    FakeHeaderInfoRw hdr_rw{};
    hdr_rw.count = 32;
    hdr_rw.entsize = 8;
    hdr_rw.headers[5] = 1;
    hdr_rw.headers[6] = 0;

    FakeDyldConfig cfg{};
    cfg.log_apis = 0;
    cfg.dsc_base = dsc_base;
    cfg.hdr_rw = &hdr_rw;
    cfg.cls_ht = dsc_tbl.header();

    FakeDyldApis apis{};
    apis.config = &cfg;
    *disable_preopt = 0;
    *preopt_enabled = 1;
    *dyld_apis = &apis;

    FakeObjcClass dyn_cls{reinterpret_cast<uint64_t>(&meta), 0, 0, 0, 0, 0, (1ull << 63) | 0x2000ull};
    FakeObjcClass shadow_uiview{reinterpret_cast<uint64_t>(&meta), 0, 0, 0, 0, 0, (1ull << 63) | 0x3000ull};
    FakeObjcClass unreal_dyn{reinterpret_cast<uint64_t>(&meta), 0, 0, 0, 0, 0, 0x2000ull};

    FakeNXMapPair buckets[16];
    for (auto &p : buckets) {
        p.key = reinterpret_cast<const char *>(~uintptr_t{0});
        p.value = nullptr;
    }
    auto map_put = [&](const char *k, void *v) {
        uint32_t idx = refNamedClassHash(k) & 15u;
        while (buckets[idx].key != reinterpret_cast<const char *>(~uintptr_t{0}))
            idx = (idx + 1) & 15u;
        buckets[idx] = {k, v};
    };
    map_put("DynamicAppClass", &dyn_cls);
    map_put("UIView", &shadow_uiview);
    map_put("UnrealizedDyn", &unreal_dyn);
    FakeNXMapTable tbl{nullptr, 3, 15, buckets};
    *realized_classes = &tbl;

    EXPECT_EQ(f_luc("DynamicAppClass"), &dyn_cls);
    EXPECT_EQ(f_luc("UIView"), &shadow_uiview);
    EXPECT_EQ(f_gpc("UIView"), &dsc_classes[3]);
    EXPECT_EQ(g_st.luc_slow.load(), 0);
    EXPECT_EQ(g_st.gpc_slow.load(), 0);

    for (size_t i = 0; i < std::size(names); i++) {
        if (strcmp(names[i], "UIView") == 0)
            continue;
        EXPECT_EQ(f_gpc(names[i]), &dsc_classes[i]) << "gpc " << names[i];
        EXPECT_EQ(f_luc(names[i]), &dsc_classes[i]) << "luc " << names[i];
    }
    EXPECT_EQ(g_st.luc_slow.load(), 0);
    EXPECT_EQ(g_st.gpc_slow.load(), 0);

    // Explicit checkbyte collision with strcmp mismatch AND checkbyte match with offsets[idx] == 0.
    {
        auto find_empty_probe = [&](const char *prefix, char out[32]) -> uint32_t {
            for (int n = 0; n < 256; n++) {
                snprintf(out, 32, "%s%d", prefix, n);
                uint32_t s = dsc_tbl.slotFor(out);
                if (readU32(dsc_tbl.offsets() + s * 4) == 0)
                    return s;
            }
            return UINT32_MAX;
        };
        char zero_off_probe[32];
        uint32_t s_zero = find_empty_probe("ZeroOffProbe", zero_off_probe);
        ASSERT_NE(s_zero, UINT32_MAX);
        dsc_tbl.checkbytes()[s_zero] =
            static_cast<uint8_t>((static_cast<uint8_t>(zero_off_probe[0]) << 5) | (strlen(zero_off_probe) & 0x1fu));
        EXPECT_EQ(f_gpc(zero_off_probe), nullptr);
        dsc_tbl.checkbytes()[s_zero] = 0;

        char cb_coll[32];
        uint32_t s_coll = find_empty_probe("CbCollideName", cb_coll);
        ASSERT_NE(s_coll, UINT32_MAX);
        dsc_tbl.checkbytes()[s_coll] =
            static_cast<uint8_t>((static_cast<uint8_t>(cb_coll[0]) << 5) | (strlen(cb_coll) & 0x1fu));
        memcpy(dsc_tbl.buf.data() + pos_cur, "CbCollideXXXX", 14);
        writeU32(dsc_tbl.offsets() + s_coll * 4, static_cast<uint32_t>(pos_cur - dsc_tbl.tbl_off));
        pos_cur += 14;
        EXPECT_EQ(f_gpc(cb_coll), nullptr);
        writeU32(dsc_tbl.offsets() + s_coll * 4, 0);
        dsc_tbl.checkbytes()[s_coll] = 0;
    }

    EXPECT_EQ(f_gpc("UnloadedCls"), nullptr);
    EXPECT_EQ(f_gpc("OobImgCls"), nullptr);
    EXPECT_EQ(f_gpc("CompletelyMissingClass"), nullptr);
    EXPECT_EQ(g_st.gpc_slow.load(), 0);

    int luc_cnt = 0;
    EXPECT_NE(f_luc("UnloadedCls"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    EXPECT_NE(f_luc("OobImgCls"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    EXPECT_NE(f_luc("CompletelyMissingClass"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);

    EXPECT_EQ(f_gpc("DupDscCls"), g_st.gpc_slow_ret);
    EXPECT_EQ(g_st.gpc_slow.load(), 1);
    EXPECT_NE(f_luc("DupDscCls"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);

    EXPECT_EQ(f_gpc("UnrealizedBitsCls"), &dsc_classes[22]);
    EXPECT_EQ(f_gpc("UnrealizedIsaCls"), &dsc_classes[23]);
    EXPECT_EQ(g_st.gpc_slow.load(), 1);
    EXPECT_NE(f_luc("UnrealizedBitsCls"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    EXPECT_NE(f_luc("UnrealizedIsaCls"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    EXPECT_NE(f_luc("UnrealizedDyn"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);

    apis.app_map_present = reinterpret_cast<void *>(0x1);
    apis.app_map_count = 0;
    EXPECT_EQ(f_luc("CALayer"), &dsc_classes[4]);
    EXPECT_EQ(g_st.luc_slow.load(), luc_cnt);
    apis.app_map_count = 3;
    EXPECT_EQ(f_gpc("CALayer"), g_st.gpc_slow_ret);
    EXPECT_EQ(g_st.gpc_slow.load(), 2);
    EXPECT_NE(f_luc("CALayer"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    apis.app_map_count = 0;

    cfg.log_apis = 1;
    EXPECT_EQ(f_gpc("CALayer"), g_st.gpc_slow_ret);
    EXPECT_EQ(g_st.gpc_slow.load(), 3);
    EXPECT_NE(f_luc("CALayer"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    cfg.log_apis = 0;

    *disable_preopt = 1;
    EXPECT_EQ(f_gpc("CALayer"), nullptr);
    EXPECT_EQ(g_st.gpc_slow.load(), 3);
    EXPECT_EQ(f_luc("DynamicAppClass"), &dyn_cls);
    EXPECT_EQ(g_st.luc_slow.load(), luc_cnt);
    EXPECT_NE(f_luc("CALayer"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    *disable_preopt = 0;

    *preopt_enabled = 0;
    EXPECT_EQ(f_gpc("CALayer"), nullptr);
    EXPECT_EQ(g_st.gpc_slow.load(), 3);
    *preopt_enabled = 1;

    *runtime_lock = 0x5555u;
    EXPECT_NE(f_luc("CALayer"), nullptr);
    EXPECT_EQ(g_st.luc_slow.load(), ++luc_cnt);
    EXPECT_EQ(*runtime_lock, 0x5555u);
    *runtime_lock = 0;

    // shift == 64 single-bucket DSC table.
    FakeDscClassTable tiny_tbl(1, 64);
    size_t tneg = 0, tpos = tiny_tbl.tbl_off + 0x420 + 1 + 1 + 4 + 8;
    ASSERT_TRUE(tiny_tbl.insert("OnlyClass", 0, 5, false, false, tneg, tpos));
    cfg.cls_ht = tiny_tbl.header();
    EXPECT_EQ(f_gpc("OnlyClass"), &dsc_classes[0]);
    EXPECT_EQ(f_luc("OnlyClass"), &dsc_classes[0]);
    EXPECT_EQ(f_gpc("OtherClass"), nullptr);
    cfg.cls_ht = dsc_tbl.header();

    // Multi-threaded stress: 4 threads hammering realized table + DSC table concurrently.
    static FakeObjcClass *s_dyn = &dyn_cls;
    static FakeObjcClass *s_ca = &dsc_classes[4];
    static FakeObjcClass *s_ns = &dsc_classes[5];
    g_st.luc_slow_hook = [](const char *n) -> void * {
        if (strcmp(n, "DynamicAppClass") == 0)
            return s_dyn;
        if (strcmp(n, "CALayer") == 0)
            return s_ca;
        if (strcmp(n, "NSObject") == 0)
            return s_ns;
        return nullptr;
    };

    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 10000; i++) {
                if (f_luc("DynamicAppClass") != &dyn_cls)
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                if (f_luc("CALayer") != &dsc_classes[4])
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                if (f_luc("NSObject") != &dsc_classes[5])
                    mismatches.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    g_st.luc_slow_hook = nullptr;

    EXPECT_EQ(mismatches.load(), 0);
    EXPECT_EQ(*runtime_lock, 0u);
}

}  // namespace
