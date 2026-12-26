// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

extern "C" {
#include "translate/arm64e/opt/a64opt_clonemap.h"
}

namespace {

using namespace switch_test;

constexpr const char *kUnwindSplicePath = "translate/arm64e/native/unwind/unwind.a64xsplice";

struct FakeCursor {
    uint8_t pad0[0x110];
    uint64_t pc;
    uint8_t pad1[0x271 - 0x118];
    uint8_t is_signal_frame;
    uint8_t pad2[15];
};

static_assert(offsetof(FakeCursor, pc) == 0x110, "cursor->__pc offset mismatch");
static_assert(offsetof(FakeCursor, is_signal_frame) == 0x271, "cursor->_isSignalFrame offset mismatch");

struct MockRecord {
    uint64_t seen_pc = 0;
    uint64_t effective_pc = 0;
    bool seen_is_ret = false;
    void *seen_cursor = nullptr;
    char *seen_buf = nullptr;
    size_t seen_len = 0;
    uint64_t *seen_off = nullptr;
    int calls = 0;
};

MockRecord g_mock;

extern "C" void mock_set_info_body(FakeCursor *cursor, bool is_ret)
{
    g_mock.calls++;
    g_mock.seen_cursor = cursor;
    g_mock.seen_is_ret = is_ret;
    g_mock.seen_pc = cursor->pc;
    uint64_t eff = cursor->pc;
    if (eff) {
        if (is_ret)
            eff -= 1;
        if (cursor->is_signal_frame == 1)
            eff += 1;
    }
    g_mock.effective_pc = eff;
}

extern "C" bool mock_get_func_name_body(FakeCursor *cursor, char *buf, size_t len, uint64_t *off)
{
    g_mock.calls++;
    g_mock.seen_cursor = cursor;
    g_mock.seen_pc = cursor->pc;
    g_mock.seen_buf = buf;
    g_mock.seen_len = len;
    g_mock.seen_off = off;
    if (buf && len > 0) {
        buf[0] = 'O';
        if (len > 1)
            buf[1] = '\0';
    }
    if (off)
        *off = 0x18;
    return true;
}

struct LoadedUnwindUnit : LoadedUnit {
    size_t anchor_off = SIZE_MAX;

    bool load(const a64x_splice_bundle &b)
    {
        const std::map<uint64_t, const void *> mocks = {
            {0x2c96df7e0ull, reinterpret_cast<const void *>(&mock_set_info_body)},
            {0x2c96e2a50ull, reinterpret_cast<const void *>(&mock_get_func_name_body)},
        };
        if (!LoadedUnit::load(b, nullptr, mocks, 32768u))
            return false;
        const a64x_splice_unit &u = b.units[0];
        for (uint32_t o = u.text_size; o + 16 <= u.total_size; o += 8) {
            if (readU64(mem + o) == A64OPT_CLONEMAP_ANCHOR_MAGIC && readU64(mem + o + 8) == 0) {
                anchor_off = o + 8;
                break;
            }
        }
        return anchor_off != SIZE_MAX;
    }

    void installTable(uint64_t dsc_base, int64_t slide, const std::vector<a64opt_clonemap_entry> &entries, bool enable)
    {
        pthread_jit_write_protect_np(0);
        const uint64_t hdr_runtime_va = reinterpret_cast<uint64_t>(mem + tail_off);
        const uint64_t anchor_runtime_va = reinterpret_cast<uint64_t>(mem + anchor_off);
        a64opt_clonemap_hdr hdr = {
            .magic = A64OPT_CLONEMAP_MAGIC,
            .count = static_cast<uint32_t>(entries.size()),
            .dsc_base = dsc_base,
            .hdr_unslid_va = static_cast<uint64_t>(static_cast<int64_t>(hdr_runtime_va) - slide),
        };
        memcpy(mem + tail_off, &hdr, sizeof(hdr));
        if (!entries.empty()) {
            memcpy(mem + tail_off + sizeof(hdr), entries.data(), entries.size() * sizeof(entries[0]));
        }
        const int64_t rel = enable ? static_cast<int64_t>(hdr_runtime_va - anchor_runtime_va) : 0;
        writeU64(mem + anchor_off, static_cast<uint64_t>(rel));
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
    }
};

struct UnwindSpliceTest : SpliceBundleFixture {
    LoadedUnwindUnit unit;

    void SetUp() override
    {
        openBundleFile(kUnwindSplicePath);
        ASSERT_TRUE(unit.load(b));
    }
};

#if defined(__aarch64__)
TEST_F(UnwindSpliceTest, DisabledAnchorAndEmptyTablePassThrough)
{
    using SetInfoFn = void (*)(FakeCursor *, bool);
    auto set_info = unit.entryByVa<SetInfoFn>(0x2c96df7dcull);
    ASSERT_NE(set_info, nullptr);

    FakeCursor cur{};
    cur.pc = 0x2cf05a100ull;

    // Anchor == 0 (disabled by default in packed unit).
    g_mock = {};
    set_info(&cur, true);
    EXPECT_EQ(g_mock.calls, 1);
    EXPECT_EQ(g_mock.seen_pc, 0x2cf05a100ull);
    EXPECT_EQ(cur.pc, 0x2cf05a100ull);

    // Enabled anchor with 0 entries.
    unit.installTable(0x180000000ull, 0x10000000ll, {}, true);
    g_mock = {};
    set_info(&cur, false);
    EXPECT_EQ(g_mock.calls, 1);
    EXPECT_EQ(g_mock.seen_pc, 0x2cf05a100ull);
    EXPECT_EQ(cur.pc, 0x2cf05a100ull);
}

TEST_F(UnwindSpliceTest, BinarySearchRemapsAcrossMultiGigabyteDscAndAslrSlide)
{
    using SetInfoFn = void (*)(FakeCursor *, bool);
    using GetNameFn = bool (*)(FakeCursor *, char *, size_t, uint64_t *);
    auto set_info = unit.entryByVa<SetInfoFn>(0x2c96df7dcull);
    auto get_name = unit.entryByVa<GetNameFn>(0x2c96e2a4cull);
    ASSERT_NE(set_info, nullptr);
    ASSERT_NE(get_name, nullptr);

    constexpr uint64_t kDscBase = 0x180000000ull;
    // Test with both positive ASLR slide and large >5 GiB unslid DSC offsets (like 24B119 .75).
    constexpr int64_t kSlide = 0x0f840000ll;

    auto mk = [&](uint64_t clone_va, uint32_t clone_nw, uint64_t orig_va, uint32_t orig_nw) {
        return a64opt_clonemap_entry{
            .clone_off = static_cast<uint32_t>((clone_va - kDscBase) >> A64OPT_CLONEMAP_SHIFT),
            .clone_len = clone_nw,
            .orig_off = static_cast<uint32_t>((orig_va - kDscBase) >> A64OPT_CLONEMAP_SHIFT),
            .orig_len = orig_nw,
        };
    };

    const std::vector<a64opt_clonemap_entry> entries = {
        mk(0x187fc1000ull, 16, 0x181200400ull, 12),  // clone longer than orig (tests clamping)
        mk(0x21ff00100ull, 8, 0x21a000800ull, 20),   // clone shorter than orig
        mk(0x2cf05a000ull, 10, 0x2c9100040ull, 10),  // >5.2 GiB from dsc_base!
    };
    unit.installTable(kDscBase, kSlide, entries, true);

    auto slid = [&](uint64_t va) {
        return static_cast<uint64_t>(static_cast<int64_t>(va) + kSlide);
    };

    // Non-clone PCs: below first, gap between entries, above last, zero, underflow.
    for (uint64_t raw_pc : {0ull, slid(kDscBase - 0x1000), slid(0x187fc0ffcull), slid(0x187fc1040ull),
                            slid(0x21ff000fcull), slid(0x2cf05a028ull), slid(0x2d0000000ull)}) {
        FakeCursor cur{};
        cur.pc = raw_pc;
        g_mock = {};
        set_info(&cur, false);
        EXPECT_EQ(g_mock.calls, 1);
        EXPECT_EQ(g_mock.seen_pc, raw_pc) << std::hex << raw_pc;
        EXPECT_EQ(cur.pc, raw_pc);
    }

    // Exact start (isReturnAddress = false).
    {
        FakeCursor cur{};
        cur.pc = slid(0x187fc1000ull);
        g_mock = {};
        set_info(&cur, false);
        EXPECT_EQ(g_mock.effective_pc, slid(0x181200400ull));
        EXPECT_EQ(cur.pc, slid(0x187fc1000ull));
    }

    // Interior clamping when clone_len (16 words) > orig_len (12 words): offset 14 words clamps to 11 words (+0x2c).
    {
        FakeCursor cur{};
        cur.pc = slid(0x187fc1000ull + 14 * 4);
        g_mock = {};
        set_info(&cur, false);
        EXPECT_EQ(g_mock.effective_pc, slid(0x181200400ull + 11 * 4));
        EXPECT_EQ(cur.pc, slid(0x187fc1000ull + 14 * 4));
    }

    // Return address right at clone_end (noreturn BL as last instruction) with isReturnAddress = true!
    {
        FakeCursor cur{};
        cur.pc = slid(0x2cf05a000ull + 10 * 4);
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.effective_pc, slid(0x2c9100040ull + 9 * 4));
        EXPECT_EQ(cur.pc, slid(0x2cf05a000ull + 10 * 4));
    }

    // Return address right at clone_start with isReturnAddress = true -> query is clone_start - 1 (NOT in clone!).
    {
        FakeCursor cur{};
        cur.pc = slid(0x2cf05a000ull);
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.seen_pc, slid(0x2cf05a000ull));
        EXPECT_EQ(cur.pc, slid(0x2cf05a000ull));
    }

    // Signal frame at clone_start with isReturnAddress = true -> query is clone_start (IN clone!).
    {
        FakeCursor cur{};
        cur.pc = slid(0x21ff00100ull);
        cur.is_signal_frame = 1;
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.effective_pc, slid(0x21a000800ull));
        EXPECT_EQ(cur.pc, slid(0x21ff00100ull));
    }

    // Middle entry interior with isReturnAddress = true (BL at +12, return PC at +16 -> query at +15 -> word +3).
    {
        FakeCursor cur{};
        cur.pc = slid(0x21ff00100ull + 16);
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.effective_pc, slid(0x21a000800ull + 12));
        EXPECT_EQ(cur.pc, slid(0x21ff00100ull + 16));
    }

    // getFunctionName remaps cloned PC and preserves buf/len/off + return value + restores cursor->pc.
    {
        FakeCursor cur{};
        cur.pc = slid(0x2cf05a000ull + 12);
        char buf[32] = {};
        uint64_t off = 0;
        g_mock = {};
        bool ok = get_name(&cur, buf, sizeof(buf), &off);
        EXPECT_TRUE(ok);
        EXPECT_EQ(g_mock.calls, 1);
        EXPECT_EQ(g_mock.seen_pc, slid(0x2c9100040ull + 12));
        EXPECT_EQ(g_mock.seen_buf, buf);
        EXPECT_EQ(g_mock.seen_len, sizeof(buf));
        EXPECT_EQ(g_mock.seen_off, &off);
        EXPECT_STREQ(buf, "O");
        EXPECT_EQ(off, 0x18u);
        EXPECT_EQ(cur.pc, slid(0x2cf05a000ull + 12));
    }
}

TEST_F(UnwindSpliceTest, LargeTableNegativeSlideAndSignalFrameEdgeCases)
{
    using SetInfoFn = void (*)(FakeCursor *, bool);
    auto set_info = unit.entryByVa<SetInfoFn>(0x2c96df7dcull);
    ASSERT_NE(set_info, nullptr);

    constexpr uint64_t kDscBase = 0x180000000ull;
    constexpr int64_t kNegSlide = -0x04000000ll;
    constexpr size_t kN = 1024;
    std::vector<a64opt_clonemap_entry> entries;
    entries.reserve(kN);
    for (size_t i = 0; i < kN; i++) {
        uint64_t clone_va = 0x190000000ull + i * 0x100ull;
        uint64_t orig_va = 0x182000000ull + i * 0x80ull;
        entries.push_back(a64opt_clonemap_entry{
            .clone_off = static_cast<uint32_t>((clone_va - kDscBase) >> A64OPT_CLONEMAP_SHIFT),
            .clone_len = 24,
            .orig_off = static_cast<uint32_t>((orig_va - kDscBase) >> A64OPT_CLONEMAP_SHIFT),
            .orig_len = 20,
        });
    }
    unit.installTable(kDscBase, kNegSlide, entries, true);
    auto slid = [&](uint64_t va) {
        return static_cast<uint64_t>(static_cast<int64_t>(va) + kNegSlide);
    };

    for (size_t i : {size_t{0}, size_t{1}, size_t{511}, size_t{512}, kN - 1}) {
        uint64_t clone_va = 0x190000000ull + i * 0x100ull;
        uint64_t orig_va = 0x182000000ull + i * 0x80ull;
        FakeCursor cur{};
        cur.pc = slid(clone_va + 8 * 4);
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.effective_pc, slid(orig_va + 7 * 4));
        EXPECT_EQ(cur.pc, slid(clone_va + 8 * 4));

        // Gap right after entry misses cleanly.
        cur.pc = slid(clone_va + 24 * 4);
        g_mock = {};
        set_info(&cur, false);
        EXPECT_EQ(g_mock.seen_pc, slid(clone_va + 24 * 4));
    }

    // isSignalFrame = 1, isReturnAddress = 0 -> delta_adj = -1, query = pc + 1.
    {
        uint64_t clone_va = 0x190000000ull + 17 * 0x100ull;
        uint64_t orig_va = 0x182000000ull + 17 * 0x80ull;
        FakeCursor cur{};
        cur.pc = slid(clone_va + 4 * 4);
        cur.is_signal_frame = 1;
        g_mock = {};
        set_info(&cur, false);
        EXPECT_EQ(g_mock.effective_pc, slid(orig_va + 4 * 4));
        EXPECT_EQ(cur.pc, slid(clone_va + 4 * 4));
    }

    // PC below runtime_dsc_base (e.g. main binary at 0x100004000) exits fast without remapping.
    {
        FakeCursor cur{};
        cur.pc = 0x100004000ull;
        g_mock = {};
        set_info(&cur, true);
        EXPECT_EQ(g_mock.seen_pc, 0x100004000ull);
        EXPECT_EQ(cur.pc, 0x100004000ull);
    }
}
#endif

}  // namespace
