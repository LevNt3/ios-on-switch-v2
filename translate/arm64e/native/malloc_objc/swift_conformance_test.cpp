#include <gtest/gtest.h>

#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/malloc_objc/malloc_objc_24B119.a64xsplice";
constexpr const char *kLibSwift = "/usr/lib/swift/libswiftCore.dylib";

struct SwiftFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

struct SwiftMocks {
    int find_slow = 0, super_slow = 0, proto_slow = 0, proto2_slow = 0, common_slow = 0;
};

SwiftMocks g_sw;

struct ConformanceCacheKey {
    uint64_t type;
    uint64_t proto;
};

struct ConformanceCacheEntry {
    uint64_t type;
    uint64_t proto;
    uint64_t witness_table;
};

struct ConformanceResult {
    uint64_t wt;
    uint64_t alt;
    uint64_t extra;
    uint8_t retry;
    uint8_t pad[7];
};

struct FindResult {
    const ConformanceCacheEntry *entry;
    uint64_t slot;
};

uint64_t swiftHash(uint64_t type_key, uint64_t proto, uint64_t seed)
{
    uint64_t x10 = proto + 0x10ull;
    uint64_t x11 = (x10 >> 16) | (x10 << 48);
    uint64_t h = (seed ^ type_key) ^ x11;
    const uint64_t k1 = 0x9ddfea08eb382d69ull;
    const uint64_t k2 = 0x1ddfea08eb382d69ull;
    h *= k1;
    h = (x11 ^ (h >> 47)) ^ h;
    h *= k1;
    h ^= (h >> 47);
    h *= k2;
    h ^= proto;
    return h;
}

extern "C" {
FindResult mockFindSlow(const ConformanceCacheKey *k, uintptr_t idx, uint64_t n, const ConformanceCacheEntry *e)
{
    (void)k;
    (void)idx;
    (void)n;
    (void)e;
    g_sw.find_slow++;
    return {nullptr, 0xEEu};
}

ConformanceResult mockSuperSlow(const void *t, const void *p, bool inst)
{
    (void)t;
    (void)p;
    (void)inst;
    g_sw.super_slow++;
    return {0x5001ull, 0, 0, 0, {}};
}

const void *mockProtoSlow(const void *t, const void *p)
{
    (void)t;
    (void)p;
    g_sw.proto_slow++;
    return reinterpret_cast<const void *>(0x5002ull);
}

const void *mockProto2Slow(const void *t, const void *p)
{
    (void)t;
    (void)p;
    g_sw.proto2_slow++;
    return reinterpret_cast<const void *>(0x5003ull);
}

const void *mockCommonSlow(const void *t, const void *p)
{
    (void)t;
    (void)p;
    g_sw.common_slow++;
    return reinterpret_cast<const void *>(0x5004ull);
}
}  // extern "C"

TEST_F(SwiftFixture, SwiftConformanceCacheFindAndLookupFastPaths)
{
    g_sw = {};
    LoadedUnit u;
    ASSERT_TRUE(u.reserve(b, "swift_conformance"));

    struct ConformanceCacheGlobal {
        uint32_t reader_count;
        uint32_t num_elements;
        uint64_t storage;
        uint64_t indices;
    };

    uint64_t *hash_seed = u.allocNear<uint64_t>();
    uint8_t *hash_seed_init = u.allocNear<uint8_t>();
    uint64_t *hook_proto = u.allocNear<uint64_t>();
    uint64_t *hook_proto2 = u.allocNear<uint64_t>();
    uint64_t *hook_common = u.allocNear<uint64_t>();
    auto *cache = u.allocNear<ConformanceCacheGlobal>();
    uint64_t *sections_to_scan = u.allocNear<uint64_t>();
    int64_t *init_pred = u.allocNear<int64_t>();

    *hash_seed = 0xCAFEBABE13572468ull;
    *hash_seed_init = 1;
    *hook_proto = 1;
    *hook_proto2 = 1;
    *hook_common = 1;
    *sections_to_scan = 0;
    *init_pred = -1;

    ASSERT_TRUE(
        u.load(b, "swift_conformance",
               {
                   {"0x181c87450", {reinterpret_cast<const void *>(mockFindSlow), true}},
                   {"0x181c82b04", {reinterpret_cast<const void *>(mockSuperSlow), true}},
                   {"_swift_conformsToProtocol+4", {reinterpret_cast<const void *>(mockProtoSlow), true}},
                   {"_swift_conformsToProtocol2+4", {reinterpret_cast<const void *>(mockProto2Slow), true}},
                   {"_swift_conformsToProtocolCommon+4", {reinterpret_cast<const void *>(mockCommonSlow), true}},
                   {"0x1edd6f8c0", {hash_seed, false}},
                   {"0x1edd6f918", {hash_seed_init, false}},
                   {"0x1edd72d00", {hook_proto, false}},
                   {"0x1edd753f0", {hook_proto2, false}},
                   {"0x1edd76998", {hook_common, false}},
                   {"0x1edd772d8", {cache, false}},
                   {"0x1edd77338", {sections_to_scan, false}},
                   {"0x1edd77378", {init_pred, false}},
               }));

    auto f_find =
        u.entryVa<FindResult (*)(const ConformanceCacheKey *, uintptr_t, uint64_t, const ConformanceCacheEntry *)>(
            0x181c8744c);
    auto f_super = u.entryVa<ConformanceResult (*)(const void *, const void *, bool)>(0x181c82b00);
    auto f_proto = u.entry<const void *(*)(const void *, const void *)>("_swift_conformsToProtocol");
    auto f_proto2 = u.entry<const void *(*)(const void *, const void *)>("_swift_conformsToProtocol2");
    auto f_common = u.entry<const void *(*)(const void *, const void *)>("_swift_conformsToProtocolCommon");

    struct Storage {
        uint64_t header;
        ConformanceCacheEntry elems[8];
    };

    Storage st{};
    uint64_t indirect_box[3] = {0x22220000ull, 0xAAAA1111ull, 0xBBBB2222ull};

    const uint64_t t1 = 0x10001000ull, p1 = 0x20001000ull, wt1 = 0x30001000ull;
    const uint64_t t2 = 0x10002000ull, p2 = 0x22220000ull, wt2 = 0x30002000ull;
    const uint64_t t3 = 0x10003000ull, p3 = 0x20003000ull;
    const uint64_t desc4 = 0x10004000ull, p4 = 0x20004000ull;

    st.elems[0] = {t1, p1, wt1};
    st.elems[1] = {t2, reinterpret_cast<uint64_t>(indirect_box) | 1ull, wt2};
    st.elems[2] = {t3, p3, 0ull};
    st.elems[3] = {desc4 | 1ull, p4, 0x30004000ull};

    auto insertSlot = [&](auto *arr, uint8_t shift, uint64_t tk, uint64_t pr, uint32_t elem_1based) {
        using ElemT = std::remove_reference_t<decltype(arr[0])>;
        uint64_t mask = (1ull << shift) - 1ull;
        uint64_t slot = swiftHash(tk, pr, *hash_seed) & mask;
        if (slot <= 1)
            slot = 1;
        while (arr[slot] != 0) {
            slot = (slot + 1) & mask;
            if (slot <= 1)
                slot = 1;
        }
        arr[slot] = static_cast<ElemT>(elem_1based);
    };

    alignas(16) uint8_t idx8[64] = {};
    idx8[0] = 6;
    insertSlot(idx8, 6, t1, p1, 1);
    insertSlot(idx8, 6, t2, p2, 2);
    insertSlot(idx8, 6, t3, p3, 3);
    insertSlot(idx8, 6, desc4 | 2ull, p4, 4);

    alignas(16) uint16_t idx16[64] = {};
    idx16[0] = 6;
    insertSlot(idx16, 6, t1, p1, 1);
    insertSlot(idx16, 6, t2, p2, 2);
    insertSlot(idx16, 6, t3, p3, 3);
    insertSlot(idx16, 6, desc4 | 2ull, p4, 4);

    alignas(16) uint32_t idx32[64] = {};
    idx32[0] = 6;
    insertSlot(idx32, 6, t1, p1, 1);
    insertSlot(idx32, 6, t2, p2, 2);

    uint64_t idx4 = 0;
    {
        uint64_t s = swiftHash(t1, p1, *hash_seed) & 0xFu;
        if (s <= 1)
            s = 1;
        idx4 |= (1ull << (s * 4));
    }

    ConformanceCacheKey k1{t1, p1}, k2{t2, p2}, k4{desc4 | 2ull, p4}, kmiss{0x99990000ull, p1};
    for (uintptr_t tagged : {reinterpret_cast<uintptr_t>(idx8) | 1u, reinterpret_cast<uintptr_t>(idx16) | 2u,
                             reinterpret_cast<uintptr_t>(idx32) | 3u}) {
        FindResult r1 = f_find(&k1, tagged, 4, st.elems);
        EXPECT_EQ(r1.entry, &st.elems[0]);
        EXPECT_EQ(r1.slot, 0u);
        FindResult r2 = f_find(&k2, tagged, 4, st.elems);
        EXPECT_EQ(r2.entry, &st.elems[1]);
        EXPECT_EQ(r2.slot, 0u);
        FindResult rm = f_find(&kmiss, tagged, 4, st.elems);
        EXPECT_EQ(rm.entry, nullptr);
        EXPECT_GE(rm.slot, 1u);
    }
    EXPECT_EQ(f_find(&k1, idx4, 4, st.elems).entry, &st.elems[0]);
    EXPECT_EQ(f_find(&k4, reinterpret_cast<uintptr_t>(idx16) | 2u, 4, st.elems).entry, &st.elems[3]);

    cache->reader_count = 0;
    cache->num_elements = 4;
    cache->storage = reinterpret_cast<uint64_t>(&st);
    cache->indices = reinterpret_cast<uintptr_t>(idx16) | 2u;

    EXPECT_EQ(f_proto(reinterpret_cast<void *>(t1), reinterpret_cast<void *>(p1)), reinterpret_cast<void *>(wt1));
    EXPECT_EQ(f_proto2(reinterpret_cast<void *>(t2), reinterpret_cast<void *>(p2)), reinterpret_cast<void *>(wt2));
    EXPECT_EQ(f_common(reinterpret_cast<void *>(t3), reinterpret_cast<void *>(p3)), nullptr);
    EXPECT_EQ(g_sw.common_slow, 0);

    ConformanceResult cr = f_super(reinterpret_cast<void *>(t2), reinterpret_cast<void *>(p2), false);
    EXPECT_EQ(cr.wt, wt2);
    EXPECT_EQ(cr.alt, indirect_box[1]);
    EXPECT_EQ(cr.extra, indirect_box[2]);
    EXPECT_EQ(cr.retry, 0u);

    EXPECT_EQ(f_proto2(reinterpret_cast<void *>(0x99990000ull), reinterpret_cast<void *>(p1)),
              reinterpret_cast<void *>(0x5003ull));
    EXPECT_EQ(g_sw.proto2_slow, 1);
    EXPECT_EQ(cache->reader_count, 0u);

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 20000; i++) {
                EXPECT_EQ(f_proto2(reinterpret_cast<void *>(t1), reinterpret_cast<void *>(p1)),
                          reinterpret_cast<void *>(wt1));
            }
        });
    }
    for (auto &th : threads)
        th.join();
    EXPECT_EQ(cache->reader_count, 0u);

    {
        auto *ip = findInplace(b, kLibSwift, "", 0x181e56bb4, 0);
        ASSERT_NE(ip, nullptr);
        JitSnippet jit;
        ASSERT_TRUE(jit.emit(inplacePatchWords(b, ip)));
        auto getProto = jit.fn<uint64_t (*)(const ConformanceCacheEntry *)>();
        EXPECT_EQ(getProto(&st.elems[0]), p1);
        EXPECT_EQ(getProto(&st.elems[1]), p2);
        ConformanceCacheEntry zero_e{0, 0, 0}, ind_null{0, 1, 0};
        EXPECT_EQ(getProto(&zero_e), 0u);
        EXPECT_EQ(getProto(&ind_null), 0u);
    }
    {
        auto *ip = findInplace(b, kLibSwift, "_swift_getWitnessTable", 0, 0);
        ASSERT_NE(ip, nullptr);
        auto words = inplacePatchWords(b, ip);
        words.push_back(0xD297DDE0u);
        words.push_back(0xD65F03C0u);
        JitSnippet jit;
        ASSERT_TRUE(jit.emit(words));
        auto getWT = jit.fn<uint64_t (*)(const void *)>();

        struct FakeConformanceDesc {
            uint32_t proto_rel;
            uint32_t type_rel;
            int32_t pattern_rel;
            uint32_t flags;
        };

        FakeConformanceDesc d{0, 0, 0x40, 0u};
        EXPECT_EQ(getWT(&d), reinterpret_cast<uintptr_t>(&d.pattern_rel) + 0x40);
        d.pattern_rel = 0;
        EXPECT_EQ(getWT(&d), 0u);
        d.flags = 1u << 17;
        EXPECT_EQ(getWT(&d), 0xBEEFu);
        d.flags = 1u << 7;
        EXPECT_EQ(getWT(&d), 0xBEEFu);
        EXPECT_EQ(getWT(nullptr), 0xBEEFu);
    }
    {
        auto *ip = findInplace(b, kLibSwift, "_swift_getAssociatedConformanceWitness", 0, 0xC);
        ASSERT_NE(ip, nullptr);
        std::vector<uint32_t> words = {0xCB030088u, 0x927D7D08u, 0x8B080011u};
        auto pw = inplacePatchWords(b, ip);
        words.insert(words.end(), pw.begin(), pw.end());
        words.push_back(0xD2999980u);
        words.push_back(0xD65F03C0u);
        JitSnippet jit;
        ASSERT_TRUE(jit.emit(words));
        auto getAssoc = jit.fn<uint64_t (*)(const uint64_t *, uint64_t, uint64_t, uintptr_t, uintptr_t)>();
        uint64_t table[4] = {0, 0x77770000ull, 0x77770001ull, 0};
        EXPECT_EQ(getAssoc(table, 0, 0, 0x1000, 0x1008), 0x77770000ull);
        EXPECT_EQ(getAssoc(table, 0, 0, 0x1000, 0x1010), 0xCCCCu);
    }
}

}  // namespace
