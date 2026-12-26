// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraSMMUIdentity.h on the host: RAM at its own addresses through two directories split at 4 GiB, a page translating
// only while held, and each commit's cleans and flushes.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../TegraSMMUIdentity.h"

namespace {
struct ModelEnv {
    std::vector<std::unique_ptr<uint32_t[]>> pages;
    std::vector<std::unique_ptr<uint16_t[]>> users;
    std::vector<std::unique_ptr<TegraSMMUIdentityTable>> tables;
    std::vector<std::string> events;
    uint64_t nextPa = 0x90000000ULL;
    bool outOfMemory = false;

    TegraSMMUIdentityTable *makeTable()
    {
        if (outOfMemory)
            return nullptr;
        pages.emplace_back(new uint32_t[1024]());
        users.emplace_back(new uint16_t[1024]());
        tables.emplace_back(new TegraSMMUIdentityTable{
            pages.back().get(), nextPa, 0, users.back().get(), 0, 0, nullptr, 0, 0, 0, {}, 0, false});
        nextPa += 4096;
        events.emplace_back("table");
        return tables.back().get();
    }

    void clean(const void *, size_t bytes)
    {
        events.emplace_back("clean " + std::to_string(bytes));
    }

    void sync()
    {
        events.emplace_back("sync");
    }

    void flushAsid(uint32_t asid)
    {
        events.emplace_back("flush asid " + std::to_string(asid));
    }

    void flush(uint32_t asid, const switch_smmu_table_flush *tables, uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i) {
            char line[160];
            snprintf(line, sizeof(line), "flush asid %u table %#llx groups %#llx section %#x", asid,
                     static_cast<unsigned long long>(tables[i].pa), static_cast<unsigned long long>(tables[i].groups),
                     tables[i].iova);
            events.emplace_back(line);
        }
        events.emplace_back("read back");
    }
};

class SmmuIdentity : public testing::Test {
protected:
    ModelEnv env;
    uint32_t low[1024] = {}, high[1024] = {};
    TegraSMMUIdentityCore<ModelEnv> core;

    void SetUp() override
    {
        ASSERT_TRUE(core.init(&env, 113, low, 0x88000000ULL, 112, high, 0x88001000ULL));
    }

    std::vector<std::string> take()
    {
        std::vector<std::string> events;
        events.swap(env.events);
        return events;
    }
};

TEST_F(SmmuIdentity, AHeldPageTranslatesToItselfOnlyWhileHeld)
{
    EXPECT_EQ(core.translate(0x91234000ULL), UINT64_MAX) << "nothing is mapped until held";
    ASSERT_TRUE(core.hold(0x91234040ULL, 0x40));
    core.commit();
    EXPECT_EQ(core.translate(0x91234abcULL), 0x91234abcULL);
    EXPECT_EQ(core.translate(0x91235000ULL), UINT64_MAX) << "only the page holding the bytes";
    ASSERT_TRUE(core.release(0x91234040ULL, 0x40));
    core.commit();
    EXPECT_EQ(core.translate(0x91234abcULL), UINT64_MAX);
}

TEST_F(SmmuIdentity, RamAbove4GiBGoesThroughTheHighDirectoryLess4GiB)
{
    ASSERT_TRUE(core.hold(0x123456000ULL, 0x2000));
    core.commit();
    EXPECT_EQ(core.translate(0x123457010ULL), 0x123457010ULL);
    EXPECT_EQ(high[(0x23456000ULL >> 22) & 1023] & TegraSMMUDomain::kNext, TegraSMMUDomain::kNext);
    EXPECT_EQ(low[(0x23456000ULL >> 22) & 1023], 0u) << "the low directory's same index stays empty";
    EXPECT_EQ(core.ptb(1), (0x88001000u >> 12) | (7u << 29));
}

TEST_F(SmmuIdentity, APageTwoHoldersShareStaysMappedUntilTheLastLetsGo)
{
    ASSERT_TRUE(core.hold(0xa0000000ULL, 0x1000));
    ASSERT_TRUE(core.hold(0xa0000800ULL, 0x40));
    core.commit();
    EXPECT_EQ(core.holders(0xa0000000ULL), 2u);
    ASSERT_TRUE(core.release(0xa0000000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(core.translate(0xa0000800ULL), 0xa0000800ULL);
    ASSERT_TRUE(core.release(0xa0000800ULL, 0x40));
    core.commit();
    EXPECT_EQ(core.translate(0xa0000800ULL), UINT64_MAX);
}

TEST_F(SmmuIdentity, AHoldReachingPastRamHoldsNothing)
{
    EXPECT_FALSE(core.hold(0x17ffff000ULL, 0x2000));
    EXPECT_FALSE(core.hold(0x7ffff000ULL, 0x2000));
    EXPECT_FALSE(core.hold(0x90000000ULL, 0));
    EXPECT_EQ(core.holders(0x17ffff000ULL), 0u);
    core.commit();
    for (const std::string &event : take())
        EXPECT_EQ(event.rfind("flush", 0), std::string::npos) << event;
}

TEST_F(SmmuIdentity, NoTableMeansNoHold)
{
    env.outOfMemory = true;
    EXPECT_FALSE(core.hold(0x90000000ULL, 0x1000));
    env.outOfMemory = false;
    EXPECT_EQ(core.holders(0x90000000ULL), 0u);
}

TEST_F(SmmuIdentity, AReleaseWithoutAHoldChangesNothing)
{
    ASSERT_TRUE(core.hold(0x90000000ULL, 0x1000));
    EXPECT_FALSE(core.release(0x90000000ULL, 0x2000)) << "the second page has no holder";
    EXPECT_EQ(core.holders(0x90000000ULL), 1u);
}

TEST_F(SmmuIdentity, APageAtItsHolderLimitTakesNoMore)
{
    for (uint32_t i = 0; i < UINT16_MAX; ++i)
        ASSERT_TRUE(core.hold(0x90000000ULL, 0x1000));
    EXPECT_FALSE(core.hold(0x8ffff000ULL, 0x2000)) << "all or nothing: the first page is not held either";
    EXPECT_EQ(core.holders(0x8ffff000ULL), 0u);
}

TEST_F(SmmuIdentity, ANewTableFlushesOnlyItsDirectoryGroupAndAPageChangeOnlyItsEntriesAndSection)
{
    ASSERT_TRUE(core.hold(0x91000000ULL, 0x3000));
    core.commit();
    EXPECT_EQ(take(), (std::vector<std::string>{
                          "table", "clean 64", "clean 12", "sync",
                          "flush asid 113 table 0x88000000 groups 0x1000000000 section 0xffffffff", "read back"}))
        << "the directory gained a table: clean only its 64-byte PDE group and entries, then targeted PDE PTC + ASID "
           "TLB";
    ASSERT_TRUE(core.hold(0x91010000ULL, 0x1000));
    ASSERT_TRUE(core.release(0x91001000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(),
              (std::vector<std::string>{"clean 64", "sync",
                                        "flush asid 113 table 0x90000000 groups 0x1 section 0x91000000", "read back"}))
        << "the release's group, its atom and its section; the hold in an untouched group needs none";
    ASSERT_TRUE(core.hold(0x91000000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(), std::vector<std::string>{"sync"}) << "a second holder writes nothing, flushes nothing";
}

TEST_F(SmmuIdentity, TheHighHalfFlushesItsOwnAsidAndIovas)
{
    ASSERT_TRUE(core.hold(0x100400000ULL, 0x1000));
    core.commit();
    take();
    ASSERT_TRUE(core.release(0x100400000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(),
              (std::vector<std::string>{"clean 4", "sync",
                                        "flush asid 112 table 0x90000000 groups 0x1 section 0x400000", "read back"}));
}

// The SD card's view: every table made at setup, so a hold on the I/O path never allocates.
TEST_F(SmmuIdentity, MadeTablesLetEveryHoldInRamGoWithoutAnAllocation)
{
    ASSERT_TRUE(core.makeTables());
    core.commit();
    take();
    env.outOfMemory = true;
    EXPECT_TRUE(core.hold(0x80000000ULL, 0x1000));
    EXPECT_TRUE(core.hold(0x17ffff000ULL, 0x1000));
    core.commit();
    for (const std::string &event : take())
        EXPECT_NE(event, "table");
    EXPECT_EQ(env.tables.size(), 1024u) << "4 GiB of RAM in 4 MiB tables";
}

TEST_F(SmmuIdentity, TablesMadeBelow4GiBLeaveTheHighHalfToBeMadeOnDemand)
{
    ASSERT_TRUE(core.makeTables(1ULL << 32));
    EXPECT_EQ(env.tables.size(), 512u) << "0x8000_0000-0xffff_ffff in 4 MiB tables";
    env.outOfMemory = true;
    EXPECT_TRUE(core.hold(0xfffff000ULL, 0x1000));
    EXPECT_FALSE(core.hold(0x100000000ULL, 0x1000)) << "above 4 GiB a table is still made on demand";
}

// A page held in a group with no held page at the last commit is in neither the PTC nor the TLB: its commit is a cache
// clean alone. A hold next to a held page, which the SMMU may have fetched with its group, flushes that group.
TEST_F(SmmuIdentity, AHoldInAnUntouchedGroupFlushesNothingAndOneNextToAHeldPageFlushesItsGroup)
{
    ASSERT_TRUE(core.makeTables());
    core.commit();
    take();
    ASSERT_TRUE(core.hold(0x90000000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(), (std::vector<std::string>{"clean 4", "sync"}));
    ASSERT_TRUE(core.hold(0x9000f000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(),
              (std::vector<std::string>{"clean 4", "sync",
                                        "flush asid 113 table 0x90040000 groups 0x1 section 0x90000000", "read back"}))
        << "the same 16-page group";
    ASSERT_TRUE(core.hold(0x90010000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(), (std::vector<std::string>{"clean 4", "sync"})) << "the next group is untouched";
    ASSERT_TRUE(core.release(0x90010000ULL, 0x1000));
    core.commit();
    take();
    ASSERT_TRUE(core.hold(0x90010000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(), (std::vector<std::string>{"clean 4", "sync"})) << "flushed empty by the release: untouched again";
}

TEST_F(SmmuIdentity, APageHeldAndLetGoBetweenCommitsWasNeverPublishedAndFlushesNothing)
{
    ASSERT_TRUE(core.hold(0x90000000ULL, 0x1000));
    core.commit();
    take();
    ASSERT_TRUE(core.hold(0x90010000ULL, 0x1000));
    ASSERT_TRUE(core.release(0x90010000ULL, 0x1000));
    env.outOfMemory = true;
    EXPECT_FALSE(core.hold(0x903ff000ULL, 0x2000)) << "the next 4 MiB has no table: the first page is given back";
    EXPECT_EQ(core.holders(0x903ff000ULL), 0u);
    core.commit();
    for (const std::string &event : take())
        EXPECT_EQ(event.rfind("flush", 0), std::string::npos) << event;
}

TEST_F(SmmuIdentity, ReleasesInTwoGroupsOfATableFlushBothWithOneSectionWrite)
{
    ASSERT_TRUE(core.makeTables());
    ASSERT_TRUE(core.hold(0x90000000ULL, 0x1000));
    ASSERT_TRUE(core.hold(0x90030000ULL, 0x1000));
    core.commit();
    take();
    ASSERT_TRUE(core.release(0x90000000ULL, 0x1000));
    ASSERT_TRUE(core.release(0x90030000ULL, 0x1000));
    core.commit();
    EXPECT_EQ(take(),
              (std::vector<std::string>{"clean 196", "sync",
                                        "flush asid 113 table 0x90040000 groups 0x9 section 0x90000000", "read back"}));
}

TEST_F(SmmuIdentity, OneCommitsReleasesAcrossTablesShareOneReadBack)
{
    ASSERT_TRUE(core.makeTables());
    for (uint64_t pa : {0x90000000ULL, 0xa0000000ULL, 0xb0000000ULL})
        ASSERT_TRUE(core.hold(pa, 0x1000));
    core.commit();
    take();
    for (uint64_t pa : {0x90000000ULL, 0xa0000000ULL, 0xb0000000ULL})
        ASSERT_TRUE(core.release(pa, 0x1000));
    core.commit();
    const auto events = take();
    EXPECT_EQ(std::count(events.begin(), events.end(), std::string("read back")), 1);
    EXPECT_EQ(std::count_if(events.begin(), events.end(),
                            [](const std::string &e) {
                                return e.rfind("flush asid 113 table", 0) == 0;
                            }),
              3);
}

TEST_F(SmmuIdentity, FullFourMiBSpanPromotesToSectionAndDemotesOnPartialRelease)
{
    for (const uint64_t base : {0x90000000ULL, 0x100400000ULL}) {
        const bool isHigh = (base >> 32) != 0;
        const uint32_t asid = isHigh ? 112u : 113u;
        const uint64_t dirPa = isHigh ? 0x88001000ULL : 0x88000000ULL;
        const uint32_t pdeIdx = static_cast<uint32_t>((base >> 22) & 1023u);
        const uint64_t dirGroupMask = 1ULL << (pdeIdx / 16u);
        char dirFlush[160];
        snprintf(dirFlush, sizeof(dirFlush), "flush asid %u table %#llx groups %#llx section 0xffffffff", asid,
                 static_cast<unsigned long long>(dirPa), static_cast<unsigned long long>(dirGroupMask));
        const std::string globalFlush = "flush asid " + std::to_string(asid);

        take();
        ASSERT_TRUE(core.hold(base, 4ULL << 20));
        core.commit();
        const auto promoteEvents = take();
        EXPECT_EQ(std::count(promoteEvents.begin(), promoteEvents.end(), globalFlush), 0);
        EXPECT_EQ(std::count(promoteEvents.begin(), promoteEvents.end(), std::string("clean 64")), 1);
        EXPECT_EQ(std::count(promoteEvents.begin(), promoteEvents.end(), std::string(dirFlush)), 1);

        const uint32_t *dir = isHigh ? high : low;
        const uint32_t pde = dir[pdeIdx];
        EXPECT_EQ(pde & TegraSMMUDomain::kNext, 0u) << "full 4 MiB span promoted to section";
        EXPECT_EQ(pde, static_cast<uint32_t>(base >> 12) | TegraSMMUDomain::kRead | TegraSMMUDomain::kWrite |
                           TegraSMMUDomain::kNonSecure);
        EXPECT_EQ(core.translate(base), base);
        EXPECT_EQ(core.translate(base + 0x123456ULL), base + 0x123456ULL);
        EXPECT_EQ(core.translate(base + (4ULL << 20) - 4), base + (4ULL << 20) - 4);

        env.outOfMemory = true;
        ASSERT_TRUE(core.release(base + 0x1000ULL, 0x1000ULL));
        core.commit();
        env.outOfMemory = false;
        const auto demoteEvents = take();
        EXPECT_EQ(std::count(demoteEvents.begin(), demoteEvents.end(), globalFlush), 0);
        EXPECT_EQ(std::count(demoteEvents.begin(), demoteEvents.end(), std::string("clean 64")), 1);
        EXPECT_EQ(std::count(demoteEvents.begin(), demoteEvents.end(), std::string(dirFlush)), 1);
        EXPECT_EQ(std::count(demoteEvents.begin(), demoteEvents.end(), std::string("read back")), 1);

        EXPECT_EQ(dir[pdeIdx] & TegraSMMUDomain::kNext, TegraSMMUDomain::kNext)
            << "partial release demotes section back to L2 table without allocation";
        EXPECT_EQ(core.translate(base + 0x1000ULL), UINT64_MAX);
        EXPECT_EQ(core.translate(base), base);
        EXPECT_EQ(core.translate(base + 0x2000ULL), base + 0x2000ULL);

        ASSERT_TRUE(core.hold(base + 0x1000ULL, 0x1000ULL));
        core.commit();
        const auto repromoteEvents = take();
        EXPECT_EQ(std::count(repromoteEvents.begin(), repromoteEvents.end(), globalFlush), 0);
        EXPECT_EQ(std::count(repromoteEvents.begin(), repromoteEvents.end(), std::string("clean 64")), 1);
        EXPECT_EQ(std::count(repromoteEvents.begin(), repromoteEvents.end(), std::string(dirFlush)), 1);
        EXPECT_EQ(dir[pdeIdx] & TegraSMMUDomain::kNext, 0u) << "re-holding completes 4 MiB section again";
        EXPECT_EQ(core.translate(base + 0x1000ULL), base + 0x1000ULL);
    }
}

TEST_F(SmmuIdentity, ManyStaleGroupsStayTargetedUpTo16MiBAndCollapseAbove)
{
    ASSERT_TRUE(core.makeTables(1ULL << 32));
    core.commit();
    const auto reserveEvents = take();
    EXPECT_EQ(std::count(reserveEvents.begin(), reserveEvents.end(), std::string("flush asid 113")), 0);
    EXPECT_EQ(std::count(reserveEvents.begin(), reserveEvents.end(), std::string("clean 2048")), 1);

    for (uint32_t t = 0; t < 32; ++t) {
        const uint64_t base = 0x90000000ULL + static_cast<uint64_t>(t) * (4ULL << 20);
        for (uint32_t g = 0; g < 8; ++g)
            ASSERT_TRUE(core.hold(base + static_cast<uint64_t>(g) * (64ULL << 10), 0x1000));
    }
    core.commit();
    take();
    for (uint32_t t = 0; t < 32; ++t) {
        const uint64_t base = 0x90000000ULL + static_cast<uint64_t>(t) * (4ULL << 20);
        for (uint32_t g = 0; g < 8; ++g)
            ASSERT_TRUE(core.release(base + static_cast<uint64_t>(g) * (64ULL << 10), 0x1000));
    }
    core.commit();
    const auto targetedEvents = take();
    EXPECT_EQ(std::count(targetedEvents.begin(), targetedEvents.end(), std::string("flush asid 113")), 0);
    EXPECT_EQ(std::count(targetedEvents.begin(), targetedEvents.end(), std::string("read back")), 4);

    for (uint32_t t = 0; t < 33; ++t) {
        const uint64_t base = 0x90000000ULL + static_cast<uint64_t>(t) * (4ULL << 20);
        for (uint32_t g = 0; g < 8; ++g)
            ASSERT_TRUE(core.hold(base + static_cast<uint64_t>(g) * (64ULL << 10), 0x1000));
    }
    core.commit();
    take();
    for (uint32_t t = 0; t < 33; ++t) {
        const uint64_t base = 0x90000000ULL + static_cast<uint64_t>(t) * (4ULL << 20);
        for (uint32_t g = 0; g < 8; ++g)
            ASSERT_TRUE(core.release(base + static_cast<uint64_t>(g) * (64ULL << 10), 0x1000));
    }
    core.commit();
    const auto collapsedEvents = take();
    EXPECT_EQ(std::count(collapsedEvents.begin(), collapsedEvents.end(), std::string("flush asid 113")), 1);
    EXPECT_EQ(std::count(collapsedEvents.begin(), collapsedEvents.end(), std::string("read back")), 0)
        << "must collapse to one ASID flush above the 256-group threshold";
}

TEST_F(SmmuIdentity, RejectsTablePhysicalAddressPast4GiBOrUnaligned)
{
    env.nextPa = 0x1'0000'0000ULL;
    EXPECT_FALSE(core.hold(0x90000000ULL, 0x1000));
    EXPECT_EQ(core.translate(0x90000000ULL), UINT64_MAX);

    env.nextPa = 0x90000800ULL;
    EXPECT_FALSE(core.hold(0x90000000ULL, 0x1000));
    EXPECT_EQ(core.translate(0x90000000ULL), UINT64_MAX);
}
}  // namespace
