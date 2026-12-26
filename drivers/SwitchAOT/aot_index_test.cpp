// SPDX-License-Identifier: GPL-2.0-only
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "aot_index.h"
#include "translate/arm64e/macho/macho.h"
#include "translate/arm64e/macho/pretranslate.h"

namespace {

std::array<uint8_t, SWITCH_AOT_CDHASH_LEN> MakeHash(uint8_t seed)
{
    std::array<uint8_t, SWITCH_AOT_CDHASH_LEN> h = {};
    for (size_t i = 0; i < h.size(); i++) {
        h[i] = static_cast<uint8_t>(seed + i * 7);
    }
    return h;
}

TEST(SwitchAotIndex, HexRoundTrip)
{
    auto h = MakeHash(0x3A);
    char hex[SWITCH_AOT_HEX_LEN + 1] = {};
    switch_aot_cdhash_hex(h.data(), hex);
    EXPECT_EQ(strlen(hex), SWITCH_AOT_HEX_LEN);

    uint8_t parsed[SWITCH_AOT_CDHASH_LEN] = {};
    EXPECT_TRUE(switch_aot_parse_cdhash_hex(hex, parsed));
    EXPECT_EQ(memcmp(h.data(), parsed, SWITCH_AOT_CDHASH_LEN), 0);

    EXPECT_FALSE(switch_aot_parse_cdhash_hex("short", parsed));
    hex[0] = 'z';
    EXPECT_FALSE(switch_aot_parse_cdhash_hex(hex, parsed));
}

TEST(SwitchAotIndex, PersistenceAndLruEviction)
{
    struct switch_aot_index idx;
    switch_aot_index_init(&idx);

    auto h1 = MakeHash(1);
    auto h2 = MakeHash(2);
    auto h3 = MakeHash(3);

    EXPECT_TRUE(switch_aot_index_upsert(&idx, h1.data(), 101, 4096, 10));
    EXPECT_TRUE(switch_aot_index_upsert(&idx, h2.data(), 102, 8192, 5));
    EXPECT_TRUE(switch_aot_index_upsert(&idx, h3.data(), 103, 4096, 20));
    EXPECT_EQ(idx.count, 3u);
    EXPECT_EQ(idx.total_bytes, 16384u);

    // Updating an existing entry adjusts total_bytes without duplicating.
    EXPECT_TRUE(switch_aot_index_upsert(&idx, h1.data(), 201, 2048, 30));
    EXPECT_EQ(idx.count, 3u);
    EXPECT_EQ(idx.total_bytes, 14336u);

    const std::string path = std::string(testing::TempDir()) + "/aot_index_test.idx";
    ASSERT_EQ(switch_aot_index_save(&idx, path.c_str()), 0);

    struct switch_aot_index loaded;
    ASSERT_EQ(switch_aot_index_load(&loaded, path.c_str()), 0);
    EXPECT_EQ(loaded.count, 3u);
    EXPECT_EQ(loaded.total_bytes, 14336u);

    // LRU eviction should drop h2 (last_used = 5) first, bringing total to 6144 <= 8192.
    struct switch_aot_item evicted[4] = {};
    size_t nev = switch_aot_index_evict_lru(&loaded, 8192, evicted, 4);
    EXPECT_EQ(nev, 1u);
    EXPECT_EQ(memcmp(evicted[0].orig_cdhash, h2.data(), SWITCH_AOT_CDHASH_LEN), 0);
    EXPECT_EQ(loaded.count, 2u);
    EXPECT_EQ(loaded.total_bytes, 6144u);
}

TEST(SwitchAotPretranslate, TranslatesAndVerifiesWithoutAdHocSignature)
{
    // Minimal thin arm64e Mach-O with one __TEXT/__text section (no LC_CODE_SIGNATURE) containing PAC + LSE.
    constexpr size_t kSliceSize = 8192;
    std::vector<uint8_t> img(kSliceSize, 0);

    auto wr32 = [&](size_t off, uint32_t v) {
        memcpy(img.data() + off, &v, 4);
    };
    auto wr64 = [&](size_t off, uint64_t v) {
        memcpy(img.data() + off, &v, 8);
    };

    // mach_header_64
    wr32(0, A64X_MH_MAGIC_64);
    wr32(4, A64X_CPU_TYPE_ARM64);
    wr32(8, A64X_CPU_SUBTYPE_ARM64E | A64X_CPU_SUBTYPE_PTRAUTH_ABI);
    wr32(12, 2);    // MH_EXECUTE
    wr32(16, 1);    // ncmds
    wr32(20, 152);  // sizeofcmds (72 + 80)

    // LC_SEGMENT_64 __TEXT with 1 section (__text)
    size_t lc = 32;
    wr32(lc + 0, A64X_LC_SEGMENT_64);
    wr32(lc + 4, 152);
    memcpy(img.data() + lc + 8, "__TEXT", 6);
    wr64(lc + 24, 0x100000000ull);  // vmaddr
    wr64(lc + 32, kSliceSize);      // vmsize
    wr64(lc + 40, 0);               // fileoff
    wr64(lc + 48, kSliceSize);      // filesize
    wr32(lc + 56, 5);               // maxprot (R|X)
    wr32(lc + 60, 5);               // initprot (R|X)
    wr32(lc + 64, 1);               // nsects

    size_t sec = lc + 72;
    memcpy(img.data() + sec + 0, "__text", 6);
    memcpy(img.data() + sec + 16, "__TEXT", 6);
    wr64(sec + 32, 0x100001000ull);  // addr
    wr64(sec + 40, 16);              // size (4 insns)
    wr32(sec + 48, 0x1000);          // offset
    wr32(sec + 64, A64X_S_ATTR_PURE_INSTRUCTIONS | A64X_S_ATTR_SOME_INSTRUCTIONS);

    // Code at 0x1000: pacibsp; ldaddal x1, x0, [x2]; autibsp; retab
    wr32(0x1000, 0xD503237Fu);
    wr32(0x1004, 0xF8E10040u);
    wr32(0x1008, 0xD50323FFu);
    wr32(0x100C, 0xD65F0FFFu);

    struct a64x_macho m;
    char err[256] = {};
    ASSERT_EQ(a64x_macho_parse(img.data(), img.size(), &m, err, sizeof(err)), 0) << err;

    // Standard offline pretranslate rejects unsigned/CMS binaries, while AOT translates & verifies cleanly.
    std::vector<uint8_t> out_offline(kSliceSize, 0);
    struct a64x_pt_result r_offline;
    ASSERT_EQ(a64x_pretranslate(&m, out_offline.data(), &r_offline, err, sizeof(err)), 0);
    EXPECT_EQ(r_offline.status, A64X_PT_FALLBACK);

    std::vector<uint8_t> out_aot(kSliceSize, 0);
    struct a64x_pt_result r_aot;
    ASSERT_EQ(a64x_pretranslate_aot(&m, out_aot.data(), &r_aot, err, sizeof(err)), 0) << err;
    EXPECT_EQ(r_aot.status, A64X_PT_TRANSLATED) << r_aot.why;

    struct a64x_pt_check chk;
    EXPECT_GE(a64x_pt_verify_aot(&m, out_aot.data(), &chk, err, sizeof(err)), 1) << err;
    EXPECT_EQ(chk.left_baseline, 0u);
    EXPECT_EQ(chk.entered_stub_words, 0u);
}

TEST(SwitchAotPretranslate, AotOptimizesLeafFunctionsByDefault)
{
    constexpr size_t kSliceSize = 8192;
    std::vector<uint8_t> img(kSliceSize, 0);

    auto wr32 = [&](size_t off, uint32_t v) {
        memcpy(img.data() + off, &v, 4);
    };
    auto wr64 = [&](size_t off, uint64_t v) {
        memcpy(img.data() + off, &v, 8);
    };

    wr32(0, A64X_MH_MAGIC_64);
    wr32(4, A64X_CPU_TYPE_ARM64);
    wr32(8, A64X_CPU_SUBTYPE_ARM64E | A64X_CPU_SUBTYPE_PTRAUTH_ABI);
    wr32(12, 2);
    wr32(16, 3);
    wr32(20, 152 + 72 + 16);

    size_t lc = 32;
    wr32(lc + 0, A64X_LC_SEGMENT_64);
    wr32(lc + 4, 152);
    memcpy(img.data() + lc + 8, "__TEXT", 6);
    wr64(lc + 24, 0x100000000ull);
    wr64(lc + 32, 0x1800);
    wr64(lc + 40, 0);
    wr64(lc + 48, 0x1800);
    wr32(lc + 56, 5);
    wr32(lc + 60, 5);
    wr32(lc + 64, 1);

    size_t sec = lc + 72;
    memcpy(img.data() + sec + 0, "__text", 6);
    memcpy(img.data() + sec + 16, "__TEXT", 6);
    wr64(sec + 32, 0x100001000ull);
    wr64(sec + 40, 9 * 4);
    wr32(sec + 48, 0x1000);
    wr32(sec + 64, A64X_S_ATTR_PURE_INSTRUCTIONS | A64X_S_ATTR_SOME_INSTRUCTIONS);

    lc += 152;
    wr32(lc + 0, A64X_LC_SEGMENT_64);
    wr32(lc + 4, 72);
    memcpy(img.data() + lc + 8, "__LINKEDIT", 10);
    wr64(lc + 24, 0x100001800ull);
    wr64(lc + 32, 0x800);
    wr64(lc + 40, 0x1800);
    wr64(lc + 48, 0x800);
    wr32(lc + 56, 1);
    wr32(lc + 60, 1);

    // LC_FUNCTION_STARTS at 0x1800: f0 at 0x1000 (ULEB128 0x80 0x20), f1 at +24 bytes (0x18).
    img[0x1800] = 0x80;
    img[0x1801] = 0x20;
    img[0x1802] = 0x18;
    img[0x1803] = 0x00;
    lc += 72;
    wr32(lc + 0, A64X_LC_FUNCTION_STARTS);
    wr32(lc + 4, 16);
    wr32(lc + 8, 0x1800);
    wr32(lc + 12, 4);

    // f0 (0..5): leaf with PAC NOPs -> in-place a64opt
    wr32(0x1000, 0xD503237Fu);  // pacibsp
    wr32(0x1004, 0xDAC10820u);  // pacda
    wr32(0x1008, 0xDAC11820u);  // autda
    wr32(0x100C, 0x8B020020u);  // add x0, x1, x2
    wr32(0x1010, 0xD50323FFu);  // autibsp
    wr32(0x1014, 0xD65F0FFFu);  // retab
    // f1 (6..8): short LSE leaf -> cloned to tail
    wr32(0x1018, 0xF8E20003u);  // ldaddal x2, x3, [x0]
    wr32(0x101C, 0x8B020020u);  // add x0, x1, x2
    wr32(0x1020, 0xD65F03C0u);  // ret

    struct a64x_macho m;
    char err[256] = {};
    ASSERT_EQ(a64x_macho_parse(img.data(), img.size(), &m, err, sizeof(err)), 0) << err;

    std::vector<uint8_t> out_aot(kSliceSize, 0);
    struct a64x_pt_result r_aot;
    ASSERT_EQ(a64x_pretranslate_aot(&m, out_aot.data(), &r_aot, err, sizeof(err)), 0) << err;
    ASSERT_EQ(r_aot.status, A64X_PT_TRANSLATED) << r_aot.why;
    EXPECT_EQ(r_aot.opt_fns, 2u);
    EXPECT_EQ(r_aot.opt_inplace_fns, 1u);
    EXPECT_EQ(r_aot.opt_clone_fns, 1u);
    EXPECT_EQ(r_aot.opt_inlined_sites, 1u);

    struct a64x_pt_check chk;
    ASSERT_EQ(a64x_pt_verify_aot(&m, out_aot.data(), &chk, err, sizeof(err)), 1) << err;
    EXPECT_EQ(chk.opt_fns, 2u);
    EXPECT_EQ(chk.left_baseline, 0u);
    EXPECT_EQ(chk.entered_stub_words, 0u);
}

}  // namespace
