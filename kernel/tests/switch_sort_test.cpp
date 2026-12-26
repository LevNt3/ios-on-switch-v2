// <switch/sort.h>: worst-case O(n log n) in-place heapsort and source guards against Berkeley qsort.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include <switch/sort.h>
#include "bazel/testing/source_text.h"

using switch_ios::test::SourceText;

namespace {

uint64_t gCmpCount = 0;

int cmpU64Counted(const void *a, const void *b)
{
    ++gCmpCount;
    const uint64_t x = *static_cast<const uint64_t *>(a);
    const uint64_t y = *static_cast<const uint64_t *>(b);
    return x < y ? -1 : (x > y ? 1 : 0);
}

struct WideRecord {
    uint64_t key;
    uint32_t seq;
    uint8_t payload[84];  // 96 bytes total (> 64-byte swap buffer chunk)
};

int cmpWide(const void *a, const void *b)
{
    const auto *x = static_cast<const WideRecord *>(a);
    const auto *y = static_cast<const WideRecord *>(b);
    if (x->key != y->key) {
        return x->key < y->key ? -1 : 1;
    }
    return x->seq < y->seq ? -1 : (x->seq > y->seq ? 1 : 0);
}

struct OddRecord {
    uint8_t bytes[17];
};

int cmpOdd(const void *a, const void *b)
{
    const auto *x = static_cast<const OddRecord *>(a);
    const auto *y = static_cast<const OddRecord *>(b);
    return memcmp(x->bytes, y->bytes, sizeof(x->bytes));
}

void VerifyWorstCaseBound(std::vector<uint64_t> data)
{
    std::vector<uint64_t> expected = data;
    std::sort(expected.begin(), expected.end());

    gCmpCount = 0;
    switch_heapsort(data.data(), data.size(), sizeof(uint64_t), cmpU64Counted);
    EXPECT_EQ(data, expected);

    if (data.size() >= 2) {
        const double n = static_cast<double>(data.size());
        const uint64_t limit = static_cast<uint64_t>(2.5 * n * std::ceil(std::log2(n)) + 4.0 * n);
        EXPECT_LE(gCmpCount, limit);
    }
}

TEST(SwitchSort, EdgeCases)
{
    std::vector<uint64_t> empty;
    switch_heapsort(empty.data(), 0, sizeof(uint64_t), cmpU64Counted);
    EXPECT_TRUE(empty.empty());

    std::vector<uint64_t> one = {42};
    switch_heapsort(one.data(), one.size(), sizeof(uint64_t), cmpU64Counted);
    EXPECT_EQ(one, std::vector<uint64_t>({42}));

    std::vector<uint64_t> two = {9, 3};
    switch_heapsort(two.data(), two.size(), sizeof(uint64_t), cmpU64Counted);
    EXPECT_EQ(two, std::vector<uint64_t>({3, 9}));

    // Zero element size is a safe no-op.
    switch_heapsort(two.data(), two.size(), 0, cmpU64Counted);
    EXPECT_EQ(two, std::vector<uint64_t>({3, 9}));
}

TEST(SwitchSort, AdversarialInputsStayO_NLogN)
{
    constexpr size_t kN = 8192;

    // Pre-sorted (nearly sorted thread IDs in diag/stall.c).
    std::vector<uint64_t> sorted(kN);
    std::iota(sorted.begin(), sorted.end(), 100u);
    VerifyWorstCaseBound(sorted);

    // Reverse sorted.
    std::vector<uint64_t> reversed(sorted.rbegin(), sorted.rend());
    VerifyWorstCaseBound(reversed);

    // All equal.
    VerifyWorstCaseBound(std::vector<uint64_t>(kN, 7u));

    // Organ pipe (classic Berkeley qsort killer).
    std::vector<uint64_t> pipe(kN);
    for (size_t i = 0; i < kN / 2; ++i) {
        pipe[i] = i;
        pipe[kN - 1 - i] = i;
    }
    VerifyWorstCaseBound(pipe);

    // Pre-grouped with few distinct keys and ascending sub-runs (SwitchBootPrefetch log pattern).
    std::vector<uint64_t> grouped(kN);
    for (size_t i = 0; i < kN; ++i) {
        const uint64_t group = (i / 128u) & 7u;
        grouped[i] = (group << 32) | (i & 0xFFu);
    }
    VerifyWorstCaseBound(grouped);

    // Deterministic PRNG input.
    std::vector<uint64_t> random(kN);
    uint64_t s = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < kN; ++i) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        random[i] = s * 0x2545F4914F6CDD1DULL;
    }
    VerifyWorstCaseBound(random);
}

TEST(SwitchSort, LargeAndOddSizedElements)
{
    std::vector<WideRecord> wide(257);
    for (size_t i = 0; i < wide.size(); ++i) {
        wide[i].key = (i * 73u + 19u) % 41u;
        wide[i].seq = static_cast<uint32_t>(wide.size() - i);
        for (size_t b = 0; b < sizeof(wide[i].payload); ++b) {
            wide[i].payload[b] = static_cast<uint8_t>((wide[i].key + wide[i].seq + b) & 0xFFu);
        }
    }
    switch_heapsort(wide.data(), wide.size(), sizeof(WideRecord), cmpWide);
    for (size_t i = 1; i < wide.size(); ++i) {
        EXPECT_LE(cmpWide(&wide[i - 1], &wide[i]), 0);
        for (size_t b = 0; b < sizeof(wide[i].payload); ++b) {
            EXPECT_EQ(wide[i].payload[b], static_cast<uint8_t>((wide[i].key + wide[i].seq + b) & 0xFFu));
        }
    }

    std::vector<OddRecord> odd(129);
    for (size_t i = 0; i < odd.size(); ++i) {
        for (size_t b = 0; b < sizeof(odd[i].bytes); ++b) {
            odd[i].bytes[b] = static_cast<uint8_t>((i * 37u + b * 13u) & 0xFFu);
        }
    }
    switch_heapsort(odd.data(), odd.size(), sizeof(OddRecord), cmpOdd);
    for (size_t i = 1; i < odd.size(); ++i) {
        EXPECT_LE(cmpOdd(&odd[i - 1], &odd[i]), 0);
    }
}

TEST(SwitchSortSource, PrefetchSaveAndStallUseHeapsortNotQsort)
{
    const std::string prefetchSave = SourceText("../switch/vm/prefetch_save.c");
    const std::string stall = SourceText("../switch/diag/stall.c");

    EXPECT_NE(prefetchSave.find("#include <switch/sort.h>"), std::string::npos);
    EXPECT_NE(prefetchSave.find("switch_heapsort("), std::string::npos);
    EXPECT_EQ(prefetchSave.find("qsort("), std::string::npos);

    EXPECT_NE(stall.find("#include <switch/sort.h>"), std::string::npos);
    EXPECT_NE(stall.find("switch_heapsort("), std::string::npos);
    EXPECT_EQ(stall.find("qsort("), std::string::npos);
}

}  // namespace
