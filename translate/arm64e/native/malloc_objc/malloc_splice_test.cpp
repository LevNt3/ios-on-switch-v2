#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/malloc_objc/malloc_objc_24B119.a64xsplice";

struct MallocFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

struct MallocMocks {
    int mtm_slow = 0, mtc_slow = 0, free_slow = 0, zm_slow = 0, zm_enomem = 0, mzf_slow = 0;
    int nv_m_slow = 0, nv_mt_slow = 0, nv_c_slow = 0, nv_ct_slow = 0;
    int nv_fds_slow = 0, nv_fi_slow = 0, nv_madvise = 0, nv_corrupt = 0;
    int zone_malloc_calls = 0, zone_calloc_calls = 0, zone_free_calls = 0;
    void *last_ptr = nullptr;
    size_t last_size = 0;
};

MallocMocks g_m;

extern "C" {
void *mockMtmSlow(size_t sz, uint64_t tid, int f)
{
    (void)tid;
    (void)f;
    g_m.mtm_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x1001ull);
}

void *mockMtcSlow(size_t n, size_t sz, uint64_t tid, int f)
{
    (void)n;
    (void)tid;
    (void)f;
    g_m.mtc_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x1002ull);
}

void mockFreeSlow(void *p)
{
    g_m.free_slow++;
    g_m.last_ptr = p;
}

void *mockZmSlow(void *z, size_t sz)
{
    (void)z;
    g_m.zm_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x1003ull);
}

void *mockZmEnomem()
{
    g_m.zm_enomem++;
    return nullptr;
}

void mockMzfSlow(void *z, void *p)
{
    (void)z;
    g_m.mzf_slow++;
    g_m.last_ptr = p;
}

void *mockNvMSlow(void *z, size_t sz)
{
    (void)z;
    g_m.nv_m_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x2001ull);
}

void *mockNvMtSlow(void *z, size_t sz, uint64_t t)
{
    (void)z;
    (void)t;
    g_m.nv_mt_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x2002ull);
}

void *mockNvCSlow(void *z, size_t n, size_t sz)
{
    (void)z;
    (void)n;
    g_m.nv_c_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x2003ull);
}

void *mockNvCtSlow(void *z, size_t n, size_t sz, uint64_t t)
{
    (void)z;
    (void)n;
    (void)t;
    g_m.nv_ct_slow++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x2004ull);
}

void mockNvFdsSlow(void *z, void *p, size_t sz)
{
    (void)z;
    (void)sz;
    g_m.nv_fds_slow++;
    g_m.last_ptr = p;
}

void mockNvFiSlow(void *z, void *p)
{
    (void)z;
    g_m.nv_fi_slow++;
    g_m.last_ptr = p;
}

void mockNvMadvise(void *z, void *meta)
{
    (void)z;
    g_m.nv_madvise++;
    g_m.last_ptr = meta;
}

void mockNvCorrupt(void *p)
{
    g_m.nv_corrupt++;
    g_m.last_ptr = p;
}

void *mockZoneMalloc(void *z, size_t sz)
{
    (void)z;
    g_m.zone_malloc_calls++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x3001ull);
}

void *mockZoneMallocType(void *z, size_t sz, uint64_t tid)
{
    (void)z;
    (void)tid;
    g_m.zone_malloc_calls++;
    g_m.last_size = sz;
    return reinterpret_cast<void *>(0x3002ull);
}

void *mockZoneCallocType(void *z, size_t n, size_t sz, uint64_t tid)
{
    (void)z;
    (void)tid;
    g_m.zone_calloc_calls++;
    g_m.last_size = n * sz;
    return reinterpret_cast<void *>(0x3003ull);
}

void mockZoneFree(void *z, void *p)
{
    (void)z;
    g_m.zone_free_calls++;
    g_m.last_ptr = p;
}
}  // extern "C"

struct FakeMallocZone {
    uint64_t pad0[3];
    void *fn_malloc;
    void *fn_calloc;
    uint64_t pad1;
    void *fn_free;
    uint64_t pad2[6];
    uint32_t version;
    uint32_t pad3;
    uint64_t pad4[4];
    void *fn_try_free_default;
    uint64_t pad5;
    void *fn_malloc_type;
    void *fn_calloc_type;
};

TEST_F(MallocFixture, MallocDispatchAndNanov2AllocFree)
{
    g_m = {};
    LoadedUnit u;
    ASSERT_TRUE(u.reserve(b, "malloc_fast"));

    uint8_t *single_cpu = u.allocNear<uint8_t>();
    uint64_t *default_zone_ptr = u.allocNear<uint64_t>();
    uint32_t *malloc_debug = u.allocNear<uint32_t>();
    uint64_t *malloc_logger = u.allocNear<uint64_t>();
    uint8_t *malloc_interpose = u.allocNear<uint8_t>();
    uint64_t *default_zone_override = u.allocNear<uint64_t>();
    uint32_t *malloc_tracing = u.allocNear<uint32_t>();
    uint64_t *malloc_free_hook = u.allocNear<uint64_t>();
    uint32_t *zof_disabled = u.allocNear<uint32_t>();
    uint64_t *malloc_zones_ptr = u.allocNear<uint64_t>();
    uint32_t *madvise_policy = u.allocNear<uint32_t>();
    uint32_t *band_sc = u.allocNear<uint32_t>(64);
    uint64_t *max_size = u.allocNear<uint64_t>();
    uint32_t *slots_per_block = u.allocNear<uint32_t>(16);

    *single_cpu = 1;
    *max_size = 0x100000000ull;
    *zof_disabled = 0;
    *madvise_policy = 0;
    for (uint32_t sc = 0; sc < 16; sc++)
        slots_per_block[sc] = 16384u / ((sc + 1u) * 16u);
    for (uint32_t i = 0; i < 64; i++)
        band_sc[i] = 1u;

    FakeMallocZone *zone = u.allocNear<FakeMallocZone>();
    zone->version = 16;
    zone->fn_malloc = reinterpret_cast<void *>(mockZoneMalloc);
    zone->fn_free = reinterpret_cast<void *>(mockZoneFree);
    zone->fn_try_free_default = reinterpret_cast<void *>(mockZoneFree);
    zone->fn_malloc_type = reinterpret_cast<void *>(mockZoneMallocType);
    zone->fn_calloc_type = reinterpret_cast<void *>(mockZoneCallocType);
    uint64_t *zones_arr = u.allocNear<uint64_t>(4);
    zones_arr[0] = reinterpret_cast<uint64_t>(zone);
    *malloc_zones_ptr = reinterpret_cast<uint64_t>(zones_arr);
    *default_zone_ptr = reinterpret_cast<uint64_t>(zone);

    ASSERT_TRUE(u.load(b, "malloc_fast",
                       {
                           {"0x18056bc78", {reinterpret_cast<const void *>(mockMtmSlow), true}},
                           {"0x18056a564", {reinterpret_cast<const void *>(mockMtcSlow), true}},
                           {"0x180551a38", {reinterpret_cast<const void *>(mockFreeSlow), true}},
                           {"0x18056b6ac", {reinterpret_cast<const void *>(mockZmSlow), true}},
                           {"0x18058aaac", {reinterpret_cast<const void *>(mockZmEnomem), true}},
                           {"_malloc_zone_free+4", {reinterpret_cast<const void *>(mockMzfSlow), true}},
                           {"0x18057987c", {reinterpret_cast<const void *>(mockNvMSlow), true}},
                           {"0x180579ac0", {reinterpret_cast<const void *>(mockNvMtSlow), true}},
                           {"0x18057a318", {reinterpret_cast<const void *>(mockNvCSlow), true}},
                           {"0x18057a5e0", {reinterpret_cast<const void *>(mockNvCtSlow), true}},
                           {"0x180579d0c", {reinterpret_cast<const void *>(mockNvFdsSlow), true}},
                           {"0x18057a024", {reinterpret_cast<const void *>(mockNvFiSlow), true}},
                           {"0x180579f38", {reinterpret_cast<const void *>(mockNvMadvise), true}},
                           {"0x18057cab0", {reinterpret_cast<const void *>(mockNvCorrupt), true}},
                           {"0x1eaf84020", {single_cpu, false}},
                           {"0x1eaf84028", {default_zone_ptr, false}},
                           {"0x1eaf86320", {malloc_debug, false}},
                           {"0x1eaf86348", {malloc_logger, false}},
                           {"0x1eaf86350", {malloc_interpose, false}},
                           {"0x1eaf86358", {default_zone_override, false}},
                           {"0x1eaf86394", {malloc_tracing, false}},
                           {"0x1eaf863a0", {malloc_free_hook, false}},
                           {"0x1eaf863ac", {zof_disabled, false}},
                           {"0x1edd50ca0", {malloc_zones_ptr, false}},
                           {"0x1edd50d68", {madvise_policy, false}},
                           {"0x1edd50d70", {band_sc, false}},
                           {"0x1edd50f70", {max_size, false}},
                           {"0x18058c2e0", {slots_per_block, false}},
                       }));

    auto f_mtm = u.entry<void *(*)(size_t, uint64_t)>("_malloc_type_malloc");
    auto f_mtc = u.entry<void *(*)(size_t, size_t, uint64_t)>("_malloc_type_calloc");
    auto f_free = u.entry<void (*)(void *)>("_free");
    auto f_zm = u.entryVa<void *(*)(void *, size_t)>(0x18055194c);
    auto f_mzf = u.entry<void (*)(void *, void *)>("_malloc_zone_free");
    auto f_nv_afb = u.entryVa<void *(*)(void *, uint32_t *, uint32_t)>(0x18057bdc0);
    auto f_nv_m = u.entryVa<void *(*)(void *, size_t)>(0x180579878);
    auto f_nv_c = u.entryVa<void *(*)(void *, size_t, size_t)>(0x18057a314);
    auto f_nv_fds = u.entryVa<void (*)(void *, void *, size_t)>(0x180579d08);
    auto f_nv_fi = u.entryVa<void (*)(void *, void *)>(0x18057a020);

    EXPECT_EQ(f_mtm(64, 0xABCD), reinterpret_cast<void *>(0x3002ull));
    EXPECT_EQ(f_mtc(4, 32, 0xABCD), reinterpret_cast<void *>(0x3003ull));
    EXPECT_EQ(f_zm(zone, 48), reinterpret_cast<void *>(0x3002ull));
    zone->version = 14;
    EXPECT_EQ(f_zm(zone, 48), reinterpret_cast<void *>(0x3001ull));
    zone->version = 16;
    f_free(nullptr);
    EXPECT_EQ(g_m.zone_free_calls, 0);
    f_free(reinterpret_cast<void *>(0x4444ull));
    EXPECT_EQ(g_m.zone_free_calls, 1);
    f_mzf(zone, reinterpret_cast<void *>(0x5555ull));
    EXPECT_EQ(g_m.zone_free_calls, 2);

    *malloc_logger = 1;
    EXPECT_EQ(f_mtm(64, 0), reinterpret_cast<void *>(0x1001ull));
    EXPECT_EQ(g_m.mtm_slow, 1);
    *malloc_logger = 0;

    const size_t map_len = 128u * 1024u * 1024u;
    void *raw_reg =
        mmap(reinterpret_cast<void *>(0x7000000000ull), map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT_NE(raw_reg, MAP_FAILED);
    const uintptr_t reg_base = (reinterpret_cast<uintptr_t>(raw_reg) + 0x3FFFFFFull) & ~0x3FFFFFFull;
    auto *meta = reinterpret_cast<uint32_t *>(reg_base + 0x104);
    auto *block_base = reinterpret_cast<uint8_t *>(reg_base + 0x104000);

    std::vector<uint8_t> nz_mem(0x8000, 0);
    uint8_t *nz = nz_mem.data();
    const uint64_t guard = 0x123456789ABCDEF0ull;
    const uint32_t sc = 1;
    const uint32_t nslots = slots_per_block[sc];
    auto *cpu_slots = reinterpret_cast<uint64_t *>(nz + 0x4000 + (static_cast<size_t>(sc) << 9));
    for (int cpu = 0; cpu < 64; cpu++)
        cpu_slots[cpu] = reinterpret_cast<uint64_t>(meta);
    *reinterpret_cast<uint32_t *>(nz + 0x7008) = 0u;
    *reinterpret_cast<uint64_t *>(nz + 0x7010) = reg_base ^ (reg_base & 0x7000000000ull);
    *reinterpret_cast<uint64_t *>(nz + 0x7018) = guard;
    *reinterpret_cast<uint64_t *>(nz + 0x7030) = reg_base;
    *reinterpret_cast<uint64_t *>(nz + 0x7038) = reg_base + 0x3FFFFFFull;

    *meta = 0x80000000u | ((nslots - 1u) << 11) | 0x7FBu;
    memset(block_base, 0xAA, 16384);

    void *p0 = f_nv_m(nz, 24);
    EXPECT_EQ(p0, block_base + 0 * 32);
    *zof_disabled = 1;
    void *p1 = f_nv_c(nz, 1, 24);
    EXPECT_EQ(p1, block_base + 1 * 32);
    for (int b_i = 0; b_i < 32; b_i++)
        EXPECT_EQ(static_cast<uint8_t *>(p1)[b_i], 0u);
    *zof_disabled = 0;

    EXPECT_EQ(f_nv_m(nz, 512), reinterpret_cast<void *>(0x2001ull));
    EXPECT_EQ(g_m.nv_m_slow, 1);

    std::vector<void *> th_ptrs[4];
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t]() {
            th_ptrs[t].reserve(100);
            for (int i = 0; i < 100; i++)
                th_ptrs[t].push_back(f_nv_afb(nz, meta, sc));
        });
    }
    for (auto &th : threads)
        th.join();
    std::set<void *> uniq{p0, p1};
    for (int t = 0; t < 4; t++) {
        for (void *q : th_ptrs[t]) {
            ASSERT_NE(q, nullptr);
            EXPECT_TRUE(uniq.insert(q).second);
        }
    }
    EXPECT_EQ(uniq.size(), 402u);

    if ((reg_base >> 29) == 0x380u) {
        memset(p0, 0xCC, 32);
        f_nv_fds(nz, p0, 24);
        EXPECT_EQ(*reinterpret_cast<uint64_t *>(p0), reinterpret_cast<uint64_t>(p0) ^ guard);
        for (int b_i = 16; b_i < 32; b_i++)
            EXPECT_EQ(static_cast<uint8_t *>(p0)[b_i], 0u);
        EXPECT_EQ(f_nv_m(nz, 24), p0);

        f_nv_fi(nz, p1);
        EXPECT_EQ(g_m.nv_fi_slow, 0);
        f_nv_fi(nz, p1);
        EXPECT_EQ(g_m.nv_fi_slow, 1);
        EXPECT_EQ(f_nv_m(nz, 24), p1);
    }

    munmap(raw_reg, map_len);
}

}  // namespace
