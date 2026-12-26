#include <gtest/gtest.h>

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "switch/apfs_fletcher64.h"

namespace {

// Exact copy of boot/installer/apfs.c:117 switch_apfs_checksum for direct equivalence checks.
uint64_t installer_apfs_checksum(const uint8_t *block, uint32_t bytes)
{
    const uint64_t mod = 0xFFFFFFFFu;
    uint64_t lo = 0;
    uint64_t hi = 0;
    const uint32_t end = bytes & ~3u;
    for (uint32_t at = 8; at < end; at += 4) {
        const uint32_t w = static_cast<uint32_t>(block[at]) | (static_cast<uint32_t>(block[at + 1]) << 8) |
                           (static_cast<uint32_t>(block[at + 2]) << 16) | (static_cast<uint32_t>(block[at + 3]) << 24);
        lo = (lo + w) % mod;
        hi = (hi + lo) % mod;
    }
    const uint64_t c1 = mod - (lo + hi) % mod;
    const uint64_t c2 = mod - (lo + c1) % mod;
    return (c2 << 32) | c1;
}

uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void fill_random(uint8_t *buf, size_t n, uint64_t *rng)
{
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const uint64_t v = splitmix64(rng);
        std::memcpy(buf + i, &v, 8);
    }
    if (i < n) {
        const uint64_t v = splitmix64(rng);
        std::memcpy(buf + i, &v, n - i);
    }
}

void check_all_variants(const uint8_t *buf, size_t len, uint64_t init)
{
    EXPECT_EQ(switch_apfs_fletcher64_raw(buf, len, init), switch_apfs_fletcher64_raw_scalar(buf, len, init))
        << "len=" << len << " align=" << (reinterpret_cast<uintptr_t>(buf) & 31u) << " init=" << std::hex << init;
    EXPECT_EQ(switch_apfs_fletcher64(buf, len, init), switch_apfs_fletcher64_scalar(buf, len, init))
        << "len=" << len << " align=" << (reinterpret_cast<uintptr_t>(buf) & 31u) << " init=" << std::hex << init;
    if (init == 0) {
        EXPECT_EQ(switch_apfs_fletcher64_0(buf, len), switch_apfs_fletcher64_scalar(buf, len, 0))
            << "len=" << len << " align=" << (reinterpret_cast<uintptr_t>(buf) & 31u);
        EXPECT_EQ(switch_apfs_obj_checksum(buf, len), switch_apfs_obj_checksum_scalar(buf, len))
            << "len=" << len << " align=" << (reinterpret_cast<uintptr_t>(buf) & 31u);
        EXPECT_EQ(switch_apfs_obj_checksum(buf, len), installer_apfs_checksum(buf, static_cast<uint32_t>(len)))
            << "len=" << len;
    }
}

TEST(SwitchApfsFletcher64, ExhaustiveSmallLengthsAndAlignments)
{
    uint64_t rng = 0x123456789ABCDEF0ULL;
    alignas(64) uint8_t buf[640];
    fill_random(buf, sizeof(buf), &rng);

    const size_t alignments[] = {0, 1, 2, 3, 4, 8, 12, 16, 24, 28, 31};
    for (size_t len = 0; len <= 512; ++len) {
        for (size_t align : alignments) {
            check_all_variants(buf + align, len, 0);
        }
    }
}

TEST(SwitchApfsFletcher64, ApfsBlockSizesAndMultiChunkBoundaries)
{
    uint64_t rng = 0xCAFEBABE1337C0DEULL;
    const size_t sizes[] = {
        0,     1,     2,     3,     4,     7,     8,     12,    16,    24,     28,     32,     36,     60,
        64,    68,    128,   256,   512,   1024,  2048,  4088,  4092,  4096,   4100,   8184,   8192,   16376,
        16384, 32760, 32768, 65528, 65532, 65536, 65540, 65568, 65600, 131064, 131072, 131080, 262144,
    };
    const size_t alignments[] = {0, 4, 8, 16, 24, 29};
    std::vector<uint8_t> backing(262144 + 64);
    fill_random(backing.data(), backing.size(), &rng);

    for (size_t len : sizes) {
        for (size_t align : alignments) {
            check_all_variants(backing.data() + align, len, 0);
            check_all_variants(backing.data() + align, len, splitmix64(&rng));
        }
    }
}

TEST(SwitchApfsFletcher64, AllZerosAndAllOnesOverflowEdges)
{
    const size_t sizes[] = {0, 4, 8, 12, 28, 32, 36, 60, 64, 4088, 4096, 8192, 65536, 65544, 131072, 196608};
    const size_t alignments[] = {0, 8, 12, 17};
    std::vector<uint8_t> zeros(196608 + 64, 0x00);
    std::vector<uint8_t> ones(196608 + 64, 0xFF);
    std::vector<uint8_t> near_max(196608 + 64);
    for (size_t i = 0; i < near_max.size(); i += 4) {
        const uint32_t w = (i & 4) ? 0xFFFFFFFFu : 0xFFFFFFFEu;
        std::memcpy(near_max.data() + i, &w, 4);
    }

    const uint64_t inits[] = {
        0ULL,
        1ULL,
        0xFFFFFFFFULL,
        0xFFFFFFFEULL,
        0xFFFFFFFF00000000ULL,
        0xFFFFFFFEFFFFFFFEULL,
        0xFFFFFFFFFFFFFFFFULL,
        0x00000001FFFFFFFEULL,
        0xFFFFFFFE00000001ULL,
    };

    for (size_t len : sizes) {
        for (uint64_t init : inits) {
            for (size_t align : alignments) {
                check_all_variants(zeros.data() + align, len, init);
                check_all_variants(ones.data() + align, len, init);
                check_all_variants(near_max.data() + align, len, init);
            }
        }
    }

    // All-zero and all-0xFF blocks yield 0xFFFFFFFFFFFFFFFF for APFS check bytes.
    EXPECT_EQ(switch_apfs_obj_checksum(zeros.data(), 4096), 0xFFFFFFFFFFFFFFFFULL);
    EXPECT_EQ(switch_apfs_obj_checksum(ones.data(), 4096), 0xFFFFFFFFFFFFFFFFULL);
    EXPECT_EQ(switch_apfs_fletcher64(ones.data(), 131072, 0), 0xFFFFFFFFFFFFFFFFULL);
    EXPECT_EQ(switch_apfs_fletcher64_raw(ones.data(), 131072, 0), 0ULL);
    EXPECT_EQ(switch_apfs_fletcher64_raw(zeros.data(), 4096, 0xFFFFFFFFFFFFFFFFULL), 0ULL);
}

TEST(SwitchApfsFletcher64, CheckBytesSelfVerificationProperty)
{
    uint64_t rng = 0xA5A55A5A01234567ULL;
    const size_t word_counts[] = {0, 1, 2, 6, 7, 8, 9, 15, 16, 1022, 2046, 16384};
    for (size_t body_words : word_counts) {
        std::vector<uint8_t> block((body_words + 2) * 4);
        fill_random(block.data(), body_words * 4, &rng);

        const uint64_t cksum = switch_apfs_fletcher64(block.data(), body_words * 4, 0);
        const uint32_t c1 = static_cast<uint32_t>(cksum & 0xFFFFFFFFULL);
        const uint32_t c2 = static_cast<uint32_t>(cksum >> 32);
        EXPECT_NE(c1, 0u);
        EXPECT_NE(c2, 0u);

        // Appending [c1, c2] makes the running Fletcher-64 raw sums (0, 0).
        std::memcpy(block.data() + body_words * 4, &cksum, 8);
        EXPECT_EQ(switch_apfs_fletcher64_raw(block.data(), block.size(), 0), 0ULL);
    }
}

TEST(SwitchApfsFletcher64, IncrementalChainingMatchesOneShot)
{
    uint64_t rng = 0xDEADBEEFCAFE0001ULL;
    std::vector<uint8_t> data(8192);
    fill_random(data.data(), data.size(), &rng);

    const uint64_t full = switch_apfs_fletcher64(data.data(), data.size(), 0);
    const size_t splits[] = {0, 4, 8, 24, 32, 36, 100, 4088, 4096, 8188, 8192};
    for (size_t split : splits) {
        const uint64_t mid = switch_apfs_fletcher64_raw(data.data(), split, 0);
        const uint64_t chained = switch_apfs_fletcher64(data.data() + split, data.size() - split, mid);
        EXPECT_EQ(chained, full) << "split=" << split;
    }
}

TEST(SwitchApfsFletcher64, RandomFuzz1000Cases)
{
    uint64_t rng = 0x9988776655443322ULL;
    std::vector<uint8_t> backing(16384 + 64);

    for (int trial = 0; trial < 1000; ++trial) {
        const size_t len = static_cast<size_t>(splitmix64(&rng) % 16385ULL);
        const size_t align = static_cast<size_t>(splitmix64(&rng) % 32ULL);
        const uint64_t init = (trial & 1) ? splitmix64(&rng) : 0ULL;
        fill_random(backing.data() + align, len, &rng);
        check_all_variants(backing.data() + align, len, init);
    }
}

TEST(SwitchApfsFletcher64, NoOverReadPastGuardPage)
{
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    uint8_t *region =
        static_cast<uint8_t *>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    ASSERT_NE(region, MAP_FAILED);
    ASSERT_EQ(mprotect(region + page, page, PROT_NONE), 0);

    uint64_t rng = 0x3141592653589793ULL;
    fill_random(region, page, &rng);

    for (size_t len = 0; len <= 160; ++len) {
        const uint8_t *p = region + page - len;
        check_all_variants(p, len, 0);
    }
    const size_t block_sizes[] = {4088, 4096};
    for (size_t len : block_sizes) {
        if (len <= page) {
            check_all_variants(region + page - len, len, 0);
        }
    }

    EXPECT_EQ(munmap(region, 2 * page), 0);
}

#if defined(__aarch64__) && defined(__APPLE__)
TEST(SwitchApfsFletcher64, CalleeSavedNeonRegistersPreserved)
{
    uint64_t rng = 0xFEDCBA9876543210ULL;
    alignas(64) uint8_t block[4096];
    fill_random(block, sizeof(block), &rng);

    uint64_t before[8];
    uint64_t after[8];
    for (int i = 0; i < 8; ++i) {
        before[i] = 0xA0B1C2D3E4F50000ULL | static_cast<uint64_t>(i + 8);
    }

    uint64_t got = 0;
    asm volatile("ldp d8,  d9,  [%[in], #0]\n"
                 "ldp d10, d11, [%[in], #16]\n"
                 "ldp d12, d13, [%[in], #32]\n"
                 "ldp d14, d15, [%[in], #48]\n"
                 "mov x0, %[buf]\n"
                 "mov x1, #4096\n"
                 "bl  _switch_apfs_obj_checksum\n"
                 "mov %[res], x0\n"
                 "stp d8,  d9,  [%[out], #0]\n"
                 "stp d10, d11, [%[out], #16]\n"
                 "stp d12, d13, [%[out], #32]\n"
                 "stp d14, d15, [%[out], #48]\n"
                 : [res] "=&r"(got)
                 : [buf] "r"(block), [in] "r"(before), [out] "r"(after)
                 : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                   "x16", "x17", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12",
                   "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26",
                   "v27", "v28", "v29", "v30", "v31", "cc", "memory");

    EXPECT_EQ(got, switch_apfs_obj_checksum_scalar(block, sizeof(block)));
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(after[i], before[i]) << "callee-saved d" << (i + 8) << " clobbered";
    }
}
#endif

}  // namespace
