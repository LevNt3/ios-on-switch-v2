#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/splices_24B119.a64xsplice";

struct BundleFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

uint32_t refCrc32(uint32_t crc, const uint8_t *buf, size_t len)
{
    if (!buf)
        return 0;
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++) {
        c ^= buf[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

uint32_t refAdler32(uint32_t adler, const uint8_t *buf, size_t len)
{
    if (!buf)
        return 1;
    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

TEST(SpliceHelpers, PatchersAndExportTrie)
{
    uint32_t out = 0;
    // ADRP x0, page(0x100123456) from 0x100000100 -> delta = +0x123 pages
    ASSERT_TRUE(a64x_splice_patch_adrp(0x90000000u, 0x100000100ull, 0x100123456ull, &out));
    int64_t immhi = static_cast<int32_t>((out >> 5) & 0x7FFFFu);
    if (immhi & 0x40000)
        immhi |= ~0x7FFFF;
    int64_t pages = (immhi << 2) | ((out >> 29) & 3u);
    EXPECT_EQ(pages, 0x123);
    EXPECT_FALSE(a64x_splice_patch_adrp(0x90000000u, 0x100000000ull, 0x300000000ull, &out));

    // PAGEOFF12 on ADD (shift 0), LDR 64-bit (shift 3), LDR Q (shift 4)
    ASSERT_TRUE(a64x_splice_patch_pageoff12(0x91000000u, 0x123456789ull, &out));
    EXPECT_EQ((out >> 10) & 0xFFFu, 0x789u);
    ASSERT_TRUE(a64x_splice_patch_pageoff12(0xF9400000u, 0x123456788ull, &out));
    EXPECT_EQ((out >> 10) & 0xFFFu, 0x788u >> 3);
    ASSERT_TRUE(a64x_splice_patch_pageoff12(0x3DC00000u, 0x123456780ull, &out));
    EXPECT_EQ((out >> 10) & 0xFFFu, 0x780u >> 4);
    EXPECT_FALSE(a64x_splice_patch_pageoff12(0xF9400000u, 0x123456784ull, &out));  // misaligned for 8B load

    // ADR + BRANCH26
    ASSERT_TRUE(a64x_splice_patch_adr(0x10000001u, 0x200000ull, 0x1FFF00ull, &out));
    EXPECT_EQ(out & 0x1Fu, 1u);
    ASSERT_TRUE(a64x_splice_patch_branch26(0x10000000ull, 0x10000040ull, false, &out));
    EXPECT_EQ(out, 0x14000010u);
    ASSERT_TRUE(a64x_splice_patch_branch26(0x10000000ull, 0x10000040ull, true, &out));
    EXPECT_EQ(out, 0x94000010u);
    EXPECT_FALSE(a64x_splice_patch_branch26(0x10000000ull, 0x20000000ull, false, &out));

    // Minimal export trie: root -> "_foo" (offset 0x120)
    const uint8_t trie[] = {
        0x00, 0x01, '_',  'f',  'o',  'o', 0x00, 0x08,  // node 0: 1 child at byte 8
        0x03, 0x00, 0xA0, 0x02, 0x00,  // node 8: terminal size 3, flags 0, off 0x120 (0xA0,0x02), 0 children
    };
    uint64_t va = 0;
    ASSERT_TRUE(a64x_macho_find_export(trie, sizeof(trie), 0x180000000ull, "_foo", &va));
    EXPECT_EQ(va, 0x180000120ull);
    EXPECT_FALSE(a64x_macho_find_export(trie, sizeof(trie), 0x180000000ull, "_bar", &va));

    a64x_splice_bundle bad{};
    char err[128] = {};
    const uint8_t junk[16] = {};
    EXPECT_NE(a64x_splice_open(junk, sizeof(junk), &bad, err, sizeof(err)), 0);
}

TEST_F(BundleFixture, PureArmv80AndExpectedCounts)
{
    EXPECT_EQ(b.nunits, 42u);
    EXPECT_EQ(b.nentries, 665u);
    EXPECT_EQ(b.nimports, 649u);
    EXPECT_EQ(b.ninplace, 732u);
    ASSERT_EQ(verifyStrictArmv80(b), "");
}

TEST_F(BundleFixture, PlatformMemDifferentialFuzz)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "platform_mem"));

    auto fn_memmove = u.entry<void *(*)(void *, const void *, size_t)>("__platform_memmove");
    auto fn_memset = u.entry<void *(*)(void *, int, size_t)>("__platform_memset");
    auto fn_bzero = u.entry<void (*)(void *, size_t)>("__platform_bzero");
    auto fn_pat4 = u.entry<void (*)(void *, const void *, size_t)>("__platform_memset_pattern4");
    auto fn_pat8 = u.entry<void (*)(void *, const void *, size_t)>("__platform_memset_pattern8");
    auto fn_pat16 = u.entry<void (*)(void *, const void *, size_t)>("__platform_memset_pattern16");
    auto fn_memcmp = u.entry<int (*)(const void *, const void *, size_t)>("__platform_memcmp");
    auto fn_memchr = u.entry<void *(*)(const void *, int, size_t)>("__platform_memchr");
    auto fn_strlen = u.entry<size_t (*)(const char *)>("__platform_strlen");
    auto fn_strnlen = u.entry<size_t (*)(const char *, size_t)>("__platform_strnlen");
    auto fn_strcmp = u.entry<int (*)(const char *, const char *)>("__platform_strcmp");
    auto fn_strncmp = u.entry<int (*)(const char *, const char *, size_t)>("__platform_strncmp");
    auto fn_strcpy = u.entry<char *(*)(char *, const char *)>("__platform_strcpy");
    auto fn_strchr = u.entry<char *(*)(const char *, int)>("__platform_strchr");
    ASSERT_NE(fn_memmove, nullptr);
    ASSERT_NE(fn_memset, nullptr);
    ASSERT_NE(fn_bzero, nullptr);
    ASSERT_NE(fn_pat4, nullptr);
    ASSERT_NE(fn_pat8, nullptr);
    ASSERT_NE(fn_pat16, nullptr);
    ASSERT_NE(fn_memcmp, nullptr);
    ASSERT_NE(fn_memchr, nullptr);
    ASSERT_NE(fn_strlen, nullptr);
    ASSERT_NE(fn_strnlen, nullptr);
    ASSERT_NE(fn_strcmp, nullptr);
    ASSERT_NE(fn_strncmp, nullptr);
    ASSERT_NE(fn_strcpy, nullptr);
    ASSERT_NE(fn_strchr, nullptr);

    // memcpy / memmove (disjoint + forward & backward overlap)
    std::vector<uint8_t> buf_got(2048), buf_ref(2048);
    for (size_t i = 0; i < buf_got.size(); i++)
        buf_got[i] = buf_ref[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);

    const size_t sizes[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 255, 513};
    for (size_t sz : sizes) {
        for (size_t src_off : {0u, 1u, 7u, 15u, 16u, 31u}) {
            for (int delta : {-23, -1, 0, 1, 13, 600}) {
                size_t dst_off = static_cast<size_t>(static_cast<int>(src_off) + 64 + delta);
                size_t s_off = src_off + 64;
                std::vector<uint8_t> g = buf_got, r = buf_ref;
                void *ret = fn_memmove(g.data() + dst_off, g.data() + s_off, sz);
                ASSERT_EQ(ret, g.data() + dst_off);
                memmove(r.data() + dst_off, r.data() + s_off, sz);
                ASSERT_EQ(g, r) << "memmove sz=" << sz << " s=" << s_off << " d=" << dst_off;
            }
        }
    }

    // memset / bzero / memset_pattern{4,8,16}
    const uint8_t pat16[20] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xA9,
                               0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F, 0xAA, 0xBB, 0xCC, 0xDD};
    for (size_t sz : sizes) {
        for (size_t align : {0u, 1u, 3u, 7u, 15u}) {
            std::vector<uint8_t> g(sz + 64, 0xCC), r(sz + 64, 0xCC);
            ASSERT_EQ(fn_memset(g.data() + 16 + align, 0x5A, sz), g.data() + 16 + align);
            memset(r.data() + 16 + align, 0x5A, sz);
            ASSERT_EQ(g, r) << "memset sz=" << sz;

            fn_bzero(g.data() + 16 + align, sz);
            memset(r.data() + 16 + align, 0, sz);
            ASSERT_EQ(g, r) << "bzero sz=" << sz;

            for (size_t stride : {4u, 8u, 16u}) {
                std::fill(g.begin(), g.end(), 0xCC);
                std::fill(r.begin(), r.end(), 0xCC);
                const uint8_t *p = pat16 + (align & 3u);
                if (stride == 4)
                    fn_pat4(g.data() + 16 + align, p, sz);
                else if (stride == 8)
                    fn_pat8(g.data() + 16 + align, p, sz);
                else
                    fn_pat16(g.data() + 16 + align, p, sz);
                for (size_t k = 0; k < sz; k++)
                    r[16 + align + k] = p[k % stride];
                ASSERT_EQ(g, r) << "pattern" << stride << " sz=" << sz << " align=" << align;
            }
        }
    }

    // memcmp / memchr / strlen / strnlen / strcmp / strncmp / strcpy / strchr
    auto sign = [](int v) {
        return (v > 0) - (v < 0);
    };
    for (size_t len : {0u, 1u, 7u, 15u, 16u, 17u, 31u, 33u, 65u, 129u}) {
        std::vector<uint8_t> a(len + 32, 0), c(len + 32, 0);
        for (size_t i = 0; i < len; i++) {
            uint8_t ch = static_cast<uint8_t>(1u + ((i * 29u + 7u) % 250u));
            a[3 + i] = ch;
            c[5 + i] = ch;
        }
        const char *sa = reinterpret_cast<const char *>(a.data() + 3);
        const char *sc = reinterpret_cast<const char *>(c.data() + 5);
        EXPECT_EQ(fn_strlen(sa), len);
        EXPECT_EQ(fn_strnlen(sa, len + 10), len);
        EXPECT_EQ(fn_strnlen(sa, len), len);
        if (len > 0)
            EXPECT_EQ(fn_strnlen(sa, len / 2), len / 2);
        EXPECT_EQ(fn_strcmp(sa, sc), 0);
        EXPECT_EQ(fn_strncmp(sa, sc, len + 5), 0);
        EXPECT_EQ(fn_memcmp(sa, sc, len), 0);
        EXPECT_EQ(fn_strchr(sa, '\0'), sa + len);

        std::vector<char> dst(len + 32, 'Z');
        ASSERT_EQ(fn_strcpy(dst.data() + 7, sa), dst.data() + 7);
        EXPECT_EQ(memcmp(dst.data() + 7, sa, len + 1), 0);

        if (len > 0) {
            size_t pos = len / 2;
            uint8_t needle = 0xFE;
            c[5 + pos] = needle;
            EXPECT_EQ(sign(fn_strcmp(sa, sc)), sign(strcmp(sa, sc)));
            EXPECT_EQ(sign(fn_strncmp(sa, sc, pos)), 0);
            EXPECT_EQ(sign(fn_strncmp(sa, sc, pos + 1)), sign(strncmp(sa, sc, pos + 1)));
            EXPECT_EQ(sign(fn_memcmp(sa, sc, len)), sign(memcmp(sa, sc, len)));
            EXPECT_EQ(fn_memchr(sc, needle, len), sc + pos);
            EXPECT_EQ(fn_memchr(sc, needle, pos), nullptr);
            EXPECT_EQ(fn_strchr(sc, needle), sc + pos);
        }
    }
}

TEST_F(BundleFixture, LibmDifferentialFuzz)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "libm"));

    struct Stret {
        float s, c;
    };

    auto f_sinf = u.entry<float (*)(float)>("_sinf");
    auto f_cosf = u.entry<float (*)(float)>("_cosf");
    auto f_sincosf = u.entry<void (*)(float, float *, float *)>("___sincosf");
    auto f_stret = u.entry<Stret (*)(float)>("___sincosf_stret");
    auto f_expf = u.entry<float (*)(float)>("_expf");
    auto f_exp2f = u.entry<float (*)(float)>("_exp2f");
    auto f_logf = u.entry<float (*)(float)>("_logf");
    auto f_log2f = u.entry<float (*)(float)>("_log2f");
    auto f_log10f = u.entry<float (*)(float)>("_log10f");
    auto f_powf = u.entry<float (*)(float, float)>("_powf");
    auto f_erff = u.entry<float (*)(float)>("_erff");
    auto f_exp = u.entry<double (*)(double)>("_exp");
    auto f_exp2 = u.entry<double (*)(double)>("_exp2");
    auto f_exp10 = u.entry<double (*)(double)>("___exp10");
    auto f_log = u.entry<double (*)(double)>("_log");
    auto f_log2 = u.entry<double (*)(double)>("_log2");
    auto f_pow = u.entry<double (*)(double, double)>("_pow");
    auto f_erf = u.entry<double (*)(double)>("_erf");
    ASSERT_NE(f_sinf, nullptr);
    ASSERT_NE(f_stret, nullptr);
    ASSERT_NE(f_exp10, nullptr);
    ASSERT_NE(f_pow, nullptr);

    const float fvals[] = {0.0f,  -0.0f,  1e-30f, 1e-6f,  0.1f,   0.5f,    1.0f,     1.5707963f, 3.14159265f, -2.71828f,
                           10.0f, -25.0f, 88.0f,  -88.0f, 100.0f, -100.0f, INFINITY, -INFINITY,  NAN};
    for (float x : fvals) {
        EXPECT_LE(ulpDiffF(f_sinf(x), sinf(x)), 2) << "sinf(" << x << ")";
        EXPECT_LE(ulpDiffF(f_cosf(x), cosf(x)), 2) << "cosf(" << x << ")";
        float s = 0, c = 0;
        f_sincosf(x, &s, &c);
        EXPECT_LE(ulpDiffF(s, sinf(x)), 2) << "sincosf.s(" << x << ")";
        EXPECT_LE(ulpDiffF(c, cosf(x)), 2) << "sincosf.c(" << x << ")";
        Stret st = f_stret(x);
        EXPECT_LE(ulpDiffF(st.s, sinf(x)), 2) << "stret.s(" << x << ")";
        EXPECT_LE(ulpDiffF(st.c, cosf(x)), 2) << "stret.c(" << x << ")";
        EXPECT_LE(ulpDiffF(f_expf(x), expf(x)), 2) << "expf(" << x << ")";
        EXPECT_LE(ulpDiffF(f_exp2f(x), exp2f(x)), 2) << "exp2f(" << x << ")";
        EXPECT_LE(ulpDiffF(f_logf(x), logf(x)), 2) << "logf(" << x << ")";
        EXPECT_LE(ulpDiffF(f_log2f(x), log2f(x)), 2) << "log2f(" << x << ")";
        EXPECT_LE(ulpDiffF(f_log10f(x), log10f(x)), 2) << "log10f(" << x << ")";
        EXPECT_LE(ulpDiffF(f_erff(x), erff(x)), 2) << "erff(" << x << ")";
    }

    const double dvals[] = {0.0,   -0.0,  1e-200, 1e-8,  0.25,   1.0,      2.5,       -3.5, 50.0,
                            -50.0, 709.0, -709.0, 800.0, -800.0, INFINITY, -INFINITY, NAN};
    for (double x : dvals) {
        EXPECT_LE(ulpDiffD(f_exp(x), exp(x)), 2) << "exp(" << x << ")";
        EXPECT_LE(ulpDiffD(f_exp2(x), exp2(x)), 2) << "exp2(" << x << ")";
        EXPECT_LE(ulpDiffD(f_exp10(x), __exp10(x)), 2) << "exp10(" << x << ")";
        EXPECT_LE(ulpDiffD(f_log(x), log(x)), 2) << "log(" << x << ")";
        EXPECT_LE(ulpDiffD(f_log2(x), log2(x)), 2) << "log2(" << x << ")";
        EXPECT_LE(ulpDiffD(f_erf(x), erf(x)), 2) << "erf(" << x << ")";
    }

    const double dinf = static_cast<double>(INFINITY), dnan = static_cast<double>(NAN);
    for (double base : {0.0, -0.0, 0.5, 1.0, 2.0, 3.7, -2.0, dinf, dnan}) {
        for (double p : {0.0, -0.0, 0.5, 1.0, 2.0, -3.0, 3.5, dinf, -dinf, dnan}) {
            EXPECT_LE(ulpDiffD(f_pow(base, p), pow(base, p)), 2) << "pow(" << base << "," << p << ")";
            EXPECT_LE(ulpDiffF(f_powf(static_cast<float>(base), static_cast<float>(p)),
                               powf(static_cast<float>(base), static_cast<float>(p))),
                      2)
                << "powf(" << base << "," << p << ")";
        }
    }
}

TEST_F(BundleFixture, ZlibNgCrc32AndAdler32BitExact)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "zlib_ng"));

    auto f_crc32 = u.entry<unsigned long (*)(unsigned long, const uint8_t *, unsigned int)>("_crc32");
    auto f_crc32_z = u.entry<unsigned long (*)(unsigned long, const uint8_t *, size_t)>("_crc32_z");
    auto f_adler32 = u.entry<unsigned long (*)(unsigned long, const uint8_t *, unsigned int)>("_adler32");
    auto f_adler32_z = u.entry<unsigned long (*)(unsigned long, const uint8_t *, size_t)>("_adler32_z");
    ASSERT_NE(f_crc32, nullptr);
    ASSERT_NE(f_crc32_z, nullptr);
    ASSERT_NE(f_adler32, nullptr);
    ASSERT_NE(f_adler32_z, nullptr);

    EXPECT_EQ(f_crc32(12345, nullptr, 99), 0ul);
    EXPECT_EQ(f_crc32_z(12345, nullptr, 99), 0ul);
    EXPECT_EQ(f_adler32(12345, nullptr, 99), 1ul);
    EXPECT_EQ(f_adler32_z(12345, nullptr, 99), 1ul);

    std::vector<uint8_t> data(16400);
    for (size_t i = 0; i < data.size(); i++)
        data[i] = static_cast<uint8_t>((i * 131u + 17u) ^ (i >> 5));

    const size_t sizes[] = {0,  1,  2,  3,   7,   8,   15,  16,   17,   31,   32,   33,
                            63, 64, 65, 127, 128, 255, 513, 4096, 5552, 5553, 16384};
    for (size_t sz : sizes) {
        for (size_t off : {0u, 1u, 3u, 7u, 15u}) {
            uint32_t want_crc = refCrc32(0x12345678u, data.data() + off, sz);
            EXPECT_EQ(f_crc32(0x12345678u, data.data() + off, static_cast<unsigned int>(sz)), want_crc) << sz;
            EXPECT_EQ(f_crc32_z(0x12345678u, data.data() + off, sz), want_crc) << sz;

            uint32_t want_adl = refAdler32(0x01230456u, data.data() + off, sz);
            EXPECT_EQ(f_adler32(0x01230456u, data.data() + off, static_cast<unsigned int>(sz)), want_adl) << sz;
            EXPECT_EQ(f_adler32_z(0x01230456u, data.data() + off, sz), want_adl) << sz;
        }
    }

    // Chained multi-chunk consistency
    unsigned long c = f_crc32_z(0, nullptr, 0);
    unsigned long a = f_adler32_z(0, nullptr, 0);
    for (size_t pos = 0; pos < 12000; pos += 333) {
        size_t n = std::min<size_t>(333, 12000 - pos);
        c = f_crc32_z(c, data.data() + pos, n);
        a = f_adler32_z(a, data.data() + pos, n);
    }
    EXPECT_EQ(c, refCrc32(0, data.data(), 12000));
    EXPECT_EQ(a, refAdler32(1, data.data(), 12000));
}

struct MockCalls {
    int copy_slow = 0;
    int release_slow = 0;
    int lock_slow = 0;
    int unlock_slow = 0;
    void *last_x0 = nullptr;
    uint32_t last_w1 = 0, last_w2 = 0, last_w3 = 0;
};

MockCalls g_mocks;

extern "C" void *mockBlockCopySlow(void *blk)
{
    g_mocks.copy_slow++;
    g_mocks.last_x0 = blk;
    return reinterpret_cast<void *>(0xCAFEBABEull);
}

extern "C" void mockBlockReleaseSlow(void *blk)
{
    g_mocks.release_slow++;
    g_mocks.last_x0 = blk;
}

extern "C" void mockLockSlow(void *lock, uint32_t opts, uint64_t r2, uint32_t tid)
{
    (void)r2;
    g_mocks.lock_slow++;
    g_mocks.last_x0 = lock;
    g_mocks.last_w1 = opts;
    g_mocks.last_w3 = tid;
}

extern "C" void mockUnlockSlow(void *lock, uint32_t expected, uint32_t old)
{
    g_mocks.unlock_slow++;
    g_mocks.last_x0 = lock;
    g_mocks.last_w1 = expected;
    g_mocks.last_w2 = old;
}

TEST_F(BundleFixture, BlocksAndLocksFastPaths)
{
    g_mocks = {};
    LoadedUnit ub;
    ASSERT_TRUE(ub.load(b, "blocks",
                        {
                            {"__Block_copy+4", reinterpret_cast<const void *>(mockBlockCopySlow)},
                            {"__Block_release+4", reinterpret_cast<const void *>(mockBlockReleaseSlow)},
                        }));
    auto f_copy = ub.entry<void *(*)(void *)>("__Block_copy");
    auto f_rel = ub.entry<void (*)(void *)>("__Block_release");
    ASSERT_NE(f_copy, nullptr);
    ASSERT_NE(f_rel, nullptr);

    struct FakeBlock {
        void *isa;
        int32_t flags;
        int32_t reserved;
    };

    EXPECT_EQ(f_copy(nullptr), nullptr);
    f_rel(nullptr);
    EXPECT_EQ(g_mocks.copy_slow, 0);
    EXPECT_EQ(g_mocks.release_slow, 0);

    FakeBlock global{nullptr, 1 << 28, 0};
    EXPECT_EQ(f_copy(&global), &global);
    f_rel(&global);
    EXPECT_EQ(g_mocks.copy_slow, 0);
    EXPECT_EQ(g_mocks.release_slow, 0);

    FakeBlock stack{nullptr, 0, 0};
    EXPECT_EQ(f_copy(&stack), reinterpret_cast<void *>(0xCAFEBABEull));
    EXPECT_EQ(g_mocks.copy_slow, 1);
    EXPECT_EQ(g_mocks.last_x0, &stack);
    f_rel(&stack);
    EXPECT_EQ(g_mocks.release_slow, 0);

    FakeBlock heap{nullptr, (1 << 24) | 2, 0};
    EXPECT_EQ(f_copy(&heap), &heap);
    EXPECT_EQ(heap.flags, (1 << 24) | 4);
    f_rel(&heap);
    EXPECT_EQ(heap.flags, (1 << 24) | 2);
    EXPECT_EQ(g_mocks.release_slow, 0);
    f_rel(&heap);
    EXPECT_EQ(g_mocks.release_slow, 1);
    EXPECT_EQ(g_mocks.last_x0, &heap);

    FakeBlock saturated{nullptr, (1 << 24) | 0xFFFE, 0};
    EXPECT_EQ(f_copy(&saturated), &saturated);
    f_rel(&saturated);
    EXPECT_EQ(saturated.flags, (1 << 24) | 0xFFFE);
    EXPECT_EQ(g_mocks.release_slow, 1);

    LoadedUnit ul;
    ASSERT_TRUE(ul.load(b, "platform_locks",
                        {
                            {"0x18c81df98", reinterpret_cast<const void *>(mockLockSlow)},
                            {"0x18c81e0fc", reinterpret_cast<const void *>(mockUnlockSlow)},
                        }));
    auto f_lock = ul.entry<void (*)(uint32_t *, uint32_t, uint32_t)>("_os_unfair_lock_lock_no_tsd");
    auto f_unlock = ul.entry<void (*)(uint32_t *, uint32_t)>("_os_unfair_lock_unlock_no_tsd");
    ASSERT_NE(f_lock, nullptr);
    ASSERT_NE(f_unlock, nullptr);

    uint32_t lock = 0;
    f_lock(&lock, 0x10u, 0x103u);
    EXPECT_EQ(lock, 0x103u);
    EXPECT_EQ(g_mocks.lock_slow, 0);

    f_lock(&lock, 0x20u, 0x203u);
    EXPECT_EQ(g_mocks.lock_slow, 1);
    EXPECT_EQ(g_mocks.last_x0, &lock);
    EXPECT_EQ(g_mocks.last_w1, 0x20u);
    EXPECT_EQ(g_mocks.last_w3, 0x203u);

    f_unlock(&lock, 0x103u);
    EXPECT_EQ(lock, 0u);
    EXPECT_EQ(g_mocks.unlock_slow, 0);

    lock = 0x103u ^ 1u;  // waiter bit cleared -> differs from expected 0x103u
    f_unlock(&lock, 0x103u);
    EXPECT_EQ(lock, 0u);
    EXPECT_EQ(g_mocks.unlock_slow, 1);
    EXPECT_EQ(g_mocks.last_x0, &lock);
    EXPECT_EQ(g_mocks.last_w1, 0x103u);
    EXPECT_EQ(g_mocks.last_w2, 0x102u);

    // pthread_locks: normal non-recursive firstfit mutex lock -> trylock (EBUSY=16) -> unlock -> badsig -> waiters
    LoadedUnit up;
    ASSERT_TRUE(up.load(b, "pthread_locks",
                        {
                            {"_pthread_mutex_lock+4", reinterpret_cast<const void *>(mockLockSlow)},
                            {"0x18053ba94", reinterpret_cast<const void *>(mockLockSlow)},
                            {"0x180544514", reinterpret_cast<const void *>(mockLockSlow)},
                            {"_pthread_mutex_unlock+4", reinterpret_cast<const void *>(mockUnlockSlow)},
                            {"0x18053c010", reinterpret_cast<const void *>(mockUnlockSlow)},
                        }));
    auto f_plock = up.entry<int (*)(void *)>("_pthread_mutex_lock");
    auto f_ptry = up.entry<int (*)(void *)>("_pthread_mutex_trylock");
    auto f_punlock = up.entry<int (*)(void *)>("_pthread_mutex_unlock");
    ASSERT_NE(f_plock, nullptr);
    ASSERT_NE(f_ptry, nullptr);
    ASSERT_NE(f_punlock, nullptr);

    alignas(16) uint8_t mtx[64] = {};
    uint64_t sig = 0x4D55545Aull;
    memcpy(mtx, &sig, 8);
    EXPECT_EQ(f_plock(mtx), 0);
    uint64_t seq = 0;
    memcpy(&seq, mtx + 0x20, 8);
    EXPECT_EQ(seq & 2u, 2u);
    EXPECT_EQ(f_ptry(mtx), 16);  // EBUSY while held
    EXPECT_EQ(f_punlock(mtx), 0);
    memcpy(&seq, mtx + 0x20, 8);
    EXPECT_EQ(seq & 2u, 0u);
    EXPECT_EQ(f_ptry(mtx), 0);
    // Simulate waiters (upper 32 bits != lower 32 bits in bits 8..31) -> routes to unlock_slow
    uint64_t waiter_seq = 0x0000010000000002ull;
    memcpy(mtx + 0x20, &waiter_seq, 8);
    int prev_unlock = g_mocks.unlock_slow;
    f_punlock(mtx);
    EXPECT_EQ(g_mocks.unlock_slow, prev_unlock + 1);
    EXPECT_EQ(g_mocks.last_x0, mtx);
}

TEST_F(BundleFixture, ObjcFastInplaceAndJscFeatures)
{
    // Verify all 26 _objc_retain_xN and 26 _objc_release_xN pairs exist (104 entries) + 2 JSC entries = 106.
    int retain_rows = 0, release_rows = 0;
    const a64x_splice_inplace *ret_x0_a = nullptr, *ret_x0_b = nullptr;
    const a64x_splice_inplace *rel_x0_a = nullptr, *rel_x0_b = nullptr;
    const a64x_splice_inplace *fpac = nullptr;
    for (uint32_t i = 0; i < b.ninplace; i++) {
        const char *sym = a64x_splice_str(&b, b.inplace[i].sym_off);
        if (strncmp(sym, "_objc_retain_x", 14) == 0) {
            retain_rows++;
            if (strcmp(sym, "_objc_retain_x0") == 0)
                (b.inplace[i].offset == 0x8 ? ret_x0_a : ret_x0_b) = &b.inplace[i];
        } else if (strncmp(sym, "_objc_release_x", 15) == 0) {
            release_rows++;
            if (strcmp(sym, "_objc_release_x0") == 0)
                (b.inplace[i].offset == 0x8 ? rel_x0_a : rel_x0_b) = &b.inplace[i];
        } else if (strcmp(sym, "__ZN3JSC13isARM64E_FPACEv") == 0) {
            fpac = &b.inplace[i];
        }
    }
    EXPECT_EQ(retain_rows, 52);
    EXPECT_EQ(release_rows, 52);
    ASSERT_NE(ret_x0_a, nullptr);
    ASSERT_NE(ret_x0_b, nullptr);
    ASSERT_NE(rel_x0_a, nullptr);
    ASSERT_NE(rel_x0_b, nullptr);
    ASSERT_NE(fpac, nullptr);
    ASSERT_EQ(fpac->nwords, 2u);

    // Execute the exact patched LL/SC sequence of _objc_retain_x0 (+0x08..+0x40) and _objc_release_x0 (+0x08..+0x50).
    void *p = mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    ASSERT_NE(p, MAP_FAILED);
    pthread_jit_write_protect_np(0);
    auto *code = static_cast<uint32_t *>(p);
    // Slot 0: JSC::isARM64E_FPAC
    memcpy(code, b.code + fpac->patch_off, fpac->nwords * 4u);
    // Slot 64 (byte +0x100): minimal _objc_retain_x0 body with exact patched words at +0x08 and +0x30..+0x40
    uint32_t *ret_fn = code + 64;
    for (int i = 0; i < 17; i++)
        ret_fn[i] = 0xD503201Fu;                                               // nop
    ret_fn[2] = readU32(b.code + ret_x0_a->patch_off);                         // +0x08: ldxr x16, [x0]
    ret_fn[3] = 0xD2E01011u;                                                   // movz x17, #0x0080, lsl #48 (= 1<<55)
    ret_fn[4] = 0x8B110211u;                                                   // add x17, x16, x17
    memcpy(ret_fn + 12, b.code + ret_x0_b->patch_off, ret_x0_b->nwords * 4u);  // +0x30..+0x40
    // Slot 128 (byte +0x200): minimal _objc_release_x0 body with exact patched words at +0x08 and +0x34..+0x4c
    uint32_t *rel_fn = code + 128;
    for (int i = 0; i < 23; i++)
        rel_fn[i] = 0xD503201Fu;
    rel_fn[2] = readU32(b.code + rel_x0_a->patch_off);                         // +0x08: ldxr x16, [x0]
    rel_fn[3] = 0xD2E01011u;                                                   // movz x17, #0x0080, lsl #48 (= 1<<55)
    rel_fn[4] = 0xCB110211u;                                                   // sub x17, x16, x17
    memcpy(rel_fn + 13, b.code + rel_x0_b->patch_off, rel_x0_b->nwords * 4u);  // +0x34..+0x4c
    rel_fn[20] = 0xD2800031u;                                                  // +0x50: mov x17, #1
    rel_fn[21] = 0xF9000411u;                                                  // str x17, [x0, #8]
    rel_fn[22] = 0xD65F03C0u;                                                  // ret
    sys_icache_invalidate(p, 16384);
    pthread_jit_write_protect_np(1);

    EXPECT_EQ(reinterpret_cast<uint32_t (*)()>(code)(), 0u);
    uint64_t fake_obj[2] = {1ull | (5ull << 55), 0};
    reinterpret_cast<void (*)(uint64_t *)>(ret_fn)(fake_obj);
    EXPECT_EQ(fake_obj[0] >> 55, 6ull);
    reinterpret_cast<void (*)(uint64_t *)>(rel_fn)(fake_obj);
    EXPECT_EQ(fake_obj[0] >> 55, 5ull);
    EXPECT_EQ(fake_obj[1], 0ull);
    // Decrement from 1 -> 0 hits +0x50 (cbz x17, +0x10)
    fake_obj[0] = 1ull | (1ull << 55);
    reinterpret_cast<void (*)(uint64_t *)>(rel_fn)(fake_obj);
    EXPECT_EQ(fake_obj[0] >> 55, 0ull);
    EXPECT_EQ(fake_obj[1], 1ull);
    munmap(p, 16384);
}

}  // namespace
