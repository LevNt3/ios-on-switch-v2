#include "vm/switch_timebase_24B119.h"
#include "switch/ui_scale_sites.h"
#include "xnu_timebase_test_common.h"

TEST(XnuTimebase24B119, MappingRequiresThePinnedFileRangeAndAnAvailablePagerSlot)
{
    EXPECT_TRUE(switch_tb_mapping(0x180400000, 0x7d34000, 0, 0));
    EXPECT_TRUE(
        switch_tb_mapping(SWITCH_TB_PAGE_VMADDR, SWITCH_TB_PAGE_SIZE, SWITCH_TB_PAGE_FILEOFF, SWITCH_TB_PAGE_FILEOFF));
    EXPECT_FALSE(switch_tb_mapping(0x180400000, 0x7d34000, 1, 0));
    EXPECT_FALSE(switch_tb_mapping(SWITCH_TB_PAGE_VMADDR + 1, SWITCH_TB_PAGE_SIZE, SWITCH_TB_PAGE_FILEOFF, 0));
    EXPECT_FALSE(switch_tb_mapping(SWITCH_TB_PAGE_VMADDR, SWITCH_TB_PAGE_SIZE - 1, SWITCH_TB_PAGE_FILEOFF, 0));
    EXPECT_FALSE(switch_tb_mapping(0x180400000, 0x7d34000, 0, SWITCH_TB_PAGE_FILEOFF + 1));
    EXPECT_FALSE(switch_tb_mapping(0, UINT64_MAX, UINT64_MAX, 0));
    EXPECT_EQ(switch_us_site_for_slot(&switch_us_cache_24B119, SWITCH_TB_PAGER_SLOT, 0x180400000, 0x7d34000, 0),
              nullptr);
    for (size_t i = 0; i < switch_us_cache_24B119.count; ++i) {
        EXPECT_NE(switch_us_cache_24B119.sites[i].page_vmaddr, SWITCH_TB_PAGE_VMADDR);
    }
}

TEST(XnuTimebase24B119, ExactCacheIdentityIsRequired)
{
    VerifyExactCacheIdentity();
}

TEST(XnuTimebase24B119, OnlyTheActualX1ClockRatioIsEligible)
{
    EXPECT_TRUE(switch_tb_eligible(625, 12));
    EXPECT_TRUE(switch_tb_eligible(1'000'000'000, 19'200'000));
    EXPECT_FALSE(switch_tb_eligible(125, 3));
    EXPECT_FALSE(switch_tb_eligible(1, 1));
    EXPECT_FALSE(switch_tb_eligible(0, 0));
    EXPECT_FALSE(switch_tb_eligible(625, 0));
    EXPECT_FALSE(switch_tb_eligible(0, 12));
}

TEST(XnuTimebase24B119, OnlyTheConversionChangesAndAnyGuardMismatchLeavesTheWholeChunkUntouched)
{
    VerifyOnlyConversionChanges();
}

TEST(XnuTimebase24B119, ActualReplacementInstructionsMatchWideArithmeticAtBoundariesAndRandomUptimes)
{
    constexpr size_t pageSize = 0x4000;
    auto *code = static_cast<uint32_t *>(
        mmap(nullptr, pageSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0));
    ASSERT_NE(code, MAP_FAILED);
    pthread_jit_write_protect_np(0);
    std::memset(code, 0, pageSize);
    // Preserve x21, put the argument in x8, then enter the exact patched block.
    code[0x100 / 4] = 0xa9bf7bf5;  // stp x21,x30,[sp,#-16]!
    code[0x104 / 4] = 0xaa0003e8;  // mov x8,x0
    code[0x108 / 4] = 0x140002e5;  // b +0xb94
    std::memcpy(code + SWITCH_TB_INSN_OFFSET / 4, switch_tb_native, sizeof(switch_tb_native));
    // The production branch must reach its original clock-domain continuation.
    code[0xba8 / 4] = 0xaa1503e0;  // mov x0,x21
    code[0xbac / 4] = 0xa8c17bf5;  // ldp x21,x30,[sp],#16
    code[0xbb0 / 4] = 0xd65f03c0;  // ret
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, pageSize);
    const auto convert = reinterpret_cast<uint64_t (*)(uint64_t)>(code + 0x100 / 4);
    VerifyTimebaseDomain([&](uint64_t nanoseconds) {
        const auto expected = static_cast<uint64_t>(static_cast<__uint128_t>(nanoseconds) * 12 / 625);
        EXPECT_EQ(convert(nanoseconds), expected) << "nanoseconds=" << nanoseconds;
    });
    EXPECT_EQ(convert(60'050'000'000), 1'152'960'000u);
    // Stock 24 MHz arithmetic would arm this 50 ms deadline 15.0125 seconds late on X1 at 60 s uptime.
    EXPECT_EQ(60'050'000'000ULL * 3 / 125 - convert(60'050'000'000), 288'240'000u);
    EXPECT_EQ(munmap(code, pageSize), 0);
}
