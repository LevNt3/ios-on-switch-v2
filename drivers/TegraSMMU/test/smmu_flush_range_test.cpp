// switch_smmu_publish (TegraSMMUPublish.h) with the real TegraSMMU.cpp on a model of the MC's registers. A change to
// page entries cleans its table bytes and then flushes only their PTE groups from the PTC and only their IOVAs' 4 MiB
// sections from the ASID's TLB (Tegra X1 TRM 18.6.3.3; PTC_FLUSH 18.11.1.11, PTC_FLUSH_1 18.11.1.122, TLB_FLUSH
// 18.11.1.10), so other ASIDs keep their cached translations. A directory change flushes everything, as before; no
// change flushes nothing. Under the MC lock nothing locks, sleeps, waits or allocates, and every MC access holds it.
#include "smmu_flush_stubs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <ostream>
#include <string>
#include <vector>

void switch_test_dcache(const char *op, uintptr_t line);
void switch_test_barrier();
#define SWITCH_DCACHE_OP(op, address) switch_test_dcache(op, address)
#define SWITCH_DCACHE_BARRIER()       switch_test_barrier()
#include "drivers/TegraSMMU/SwitchSmmuRegisters.h"
#include "drivers/TegraSMMU/TegraSMMUPublish.h"

namespace {
constexpr uintptr_t kMc = 0x70019000;
constexpr uint32_t kPtbAsid = 0x1c, kTlbFlush = 0x30, kPtcFlush = 0x34, kPtcFlushHi = 0x9b8;
constexpr uint32_t kPtcNoWaitIdle = 1u << 3, kPtcAddress = kPtcNoWaitIdle | 1u;
constexpr uint32_t kAsid = TEGRA_SMMU_ASID_VIC, kAsidMatch = (1u << 31) | (kAsid << 24), kSectionMatch = 2;
constexpr uint64_t kTablesPa = 0xe1000000, kWindow = 0x10000000, kWindowBytes = 128ULL << 20, kSection = 4ULL << 20;
constexpr uint32_t kTables = 1 + 32 + 2;  // the directory, the window's 32 tables (pages 1..32), two more

struct Event {
    std::string kind;  // "write"/"read" (MC offset), "cvac"/"civac" (cache line), "dsb"
    uint64_t at;
    uint32_t value;

    bool operator==(const Event &) const = default;
};

void PrintTo(const Event &e, std::ostream *os)
{
    *os << e.kind << " " << std::hex << e.at << " " << e.value;
}

std::vector<Event> gEvents;
std::map<uint64_t, uint32_t> gRegisters;  // by MC offset
unsigned gUnlocked;                       // MC accesses made without the MC lock
alignas(4096) uint32_t gTables[kTables * 1024];

std::vector<Event> mcAccesses()
{
    std::vector<Event> out;
    std::copy_if(gEvents.begin(), gEvents.end(), std::back_inserter(out), [](const Event &e) {
        return e.kind == "write" || e.kind == "read";
    });
    return out;
}

Event mcWrite(uint32_t offset, uint32_t value)
{
    return {"write", offset, value};
}

Event mcRead(uint32_t offset)
{
    return {"read", offset, 0};
}

uint32_t section(uint64_t iova)
{
    return kAsidMatch | static_cast<uint32_t>(iova >> 12) | kSectionMatch;
}

class SmmuFlushRange : public testing::Test {
protected:
    TegraSMMUDomain domain;

    // Set up as an engine does: tables installed, cleaned and attached (the attach flushes all).
    void SetUp() override
    {
        ASSERT_TRUE(domain.init(gTables, kTablesPa, kTables));
        ASSERT_TRUE(domain.reserve(kWindow, kWindowBytes));
        uintptr_t low = 0;
        uintptr_t high = 0;
        domain.takeDirty(&low, &high);
        gEvents.clear();
        gRegisters.clear();
        gRegisters[kPtcFlushHi] = 3;  // whatever wrote it last
        gUnlocked = 0;
        switch_test_spinlock_ops = 0;
        switch_test_max_spinlock_ops = 0;
        switch_test_spinlock_acquires = 0;
        switch_test_under_spinlock.clear();
    }

    uintptr_t entryVa(uint64_t iova)
    {
        return reinterpret_cast<uintptr_t>(domain.pte(iova, false));
    }
};

// 64 entries (256 KiB = 4 granules = 8 32-byte PTC lines) across a 4 MiB section boundary: stays below the collapse
// threshold and flushes only its 8 PTC lines and 2 TLB sections.
TEST_F(SmmuFlushRange, ASmallMapAcrossSectionsFlushesOnlyItsPteGroupsAndSections)
{
    std::vector<uint64_t> pages(64);
    for (uint32_t i = 0; i < pages.size(); ++i)
        pages[i] = 0x90000000ULL + i * 4096ULL;
    const uint64_t iova = kWindow + kSection - 32 * 4096ULL;
    ASSERT_TRUE(domain.map(iova, pages.data(), 64, true));
    const uintptr_t low = entryVa(iova), high = entryVa(iova + 63 * 4096ULL) + 4;
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);

    const uint64_t first = kTablesPa + 4096 + (1024 - 32) * 4, end = kTablesPa + 2 * 4096 + 32 * 4;
    ASSERT_EQ(end - first, 64u * 4);
    std::vector<Event> expected = {mcWrite(kPtcFlushHi, 0)};
    for (uint64_t at = first; at < end; at += 32)
        expected.push_back(mcWrite(kPtcFlush, static_cast<uint32_t>(at) | kPtcAddress));
    expected.push_back(mcWrite(kTlbFlush, section(kWindow)));
    expected.push_back(mcWrite(kTlbFlush, section(kWindow + kSection)));
    expected.push_back(mcRead(kPtbAsid));
    EXPECT_EQ(mcAccesses(), expected);
    EXPECT_EQ(expected.size(), 1u + 8u + 2u + 1u);
    for (const Event &e : gEvents)
        EXPECT_FALSE(e.kind == "write" && e.at == kPtcFlush && !(e.value & 1)) << "a PTC flush of TYPE ALL";

    std::vector<Event> cleaned;
    for (uintptr_t line = low & ~uintptr_t{63}; line < high; line += 64)
        cleaned.push_back({"cvac", line, 0});
    cleaned.push_back({"dsb", 0, 0});
    ASSERT_GE(gEvents.size(), cleaned.size());
    EXPECT_EQ(std::vector<Event>(gEvents.begin(), gEvents.begin() + static_cast<long>(cleaned.size())), cleaned)
        << "the table bytes reach memory before the first flush";
}

// 900 entries (~3.68 MiB 720p framebuffer = 113 PTC lines <= 128): stays targeted and never triggers global PTC_FLUSH_ALL.
TEST_F(SmmuFlushRange, AThreePointEightMiBFramebufferStaysTargetedWithoutGlobalPtcFlushAll)
{
    std::vector<uint64_t> pages(900);
    for (uint32_t i = 0; i < pages.size(); ++i)
        pages[i] = 0x90000000ULL + i * 4096ULL;
    const uint64_t iova = kWindow + (2ULL << 20);
    ASSERT_TRUE(domain.map(iova, pages.data(), 900, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);

    unsigned ptcAll = 0, ptcAddr = 0, tlbSection = 0;
    for (const Event &e : mcAccesses()) {
        if (e.kind == "write" && e.at == kPtcFlush) {
            if (e.value & 1u)
                ++ptcAddr;
            else
                ++ptcAll;
        }
        if (e.kind == "write" && e.at == kTlbFlush && (e.value & 3u) == kSectionMatch)
            ++tlbSection;
    }
    EXPECT_EQ(ptcAll, 0u) << "a 720p framebuffer must never trigger global PTC_FLUSH_ALL";
    EXPECT_EQ(ptcAddr, 113u);
    EXPECT_EQ(tlbSection, 2u);
    EXPECT_LE(switch_test_max_spinlock_ops, 20u)
        << "targeted 720p flush must chunk PTC writes to bound MC spinlock hold time";
    EXPECT_GT(switch_test_spinlock_acquires, 1u);
}

TEST_F(SmmuFlushRange, FlushTablesChunksSpinlockHoldsToBoundedMmioWrites)
{
    const switch_smmu_table_flush fullTable = {0x90001000ULL, ~0ULL, 0x10000000u};
    switch_smmu_flush_tables(kAsid, &fullTable, 1);

    unsigned ptcAll = 0, ptcAddr = 0, tlbSection = 0;
    for (const Event &e : mcAccesses()) {
        if (e.kind == "write" && e.at == kPtcFlush) {
            if (e.value & 1u)
                ++ptcAddr;
            else
                ++ptcAll;
        }
        if (e.kind == "write" && e.at == kTlbFlush && (e.value & 3u) == kSectionMatch)
            ++tlbSection;
    }
    EXPECT_EQ(ptcAll, 0u);
    EXPECT_EQ(ptcAddr, 128u);
    EXPECT_EQ(tlbSection, 1u);
    EXPECT_EQ(gUnlocked, 0u);
    EXPECT_LE(switch_test_max_spinlock_ops, 20u);
    EXPECT_GE(switch_test_spinlock_acquires, 8u);
}

TEST_F(SmmuFlushRange, EightAndSixteenMiBUnmapsStayTargetedAndAboveSixteenMiBCollapses)
{
    for (const uint32_t pagesCount : {2048u, 4096u}) {
        std::vector<uint64_t> pages(pagesCount);
        for (uint32_t i = 0; i < pagesCount; ++i)
            pages[i] = 0x90001000ULL + static_cast<uint64_t>(i) * 4096ULL;
        ASSERT_TRUE(domain.map(kWindow, pages.data(), pagesCount, true));
        switch_smmu_publish_fresh(domain, kAsid, SWITCH_DCACHE_CLEAN);
        gEvents.clear();
        switch_test_max_spinlock_ops = 0;
        switch_test_spinlock_acquires = 0;

        domain.unmap(kWindow, pagesCount);
        switch_smmu_publish_granules(domain, kAsid, SWITCH_DCACHE_CLEAN);

        unsigned ptcAll = 0;
        unsigned ptcAddr = 0;
        unsigned tlbSection = 0;
        for (const Event &e : mcAccesses()) {
            if (e.kind == "write" && e.at == kPtcFlush) {
                if (e.value & 1u) {
                    ++ptcAddr;
                } else {
                    ++ptcAll;
                }
            }
            if (e.kind == "write" && e.at == kTlbFlush && (e.value & 3u) == kSectionMatch &&
                (e.value & 0xff000000u) == kAsidMatch) {
                ++tlbSection;
            }
        }
        EXPECT_EQ(ptcAll, 0u) << pagesCount << " pages must never trigger global PTC_FLUSH_ALL";
        EXPECT_EQ(ptcAddr, pagesCount / 8u);
        EXPECT_EQ(tlbSection, pagesCount / 1024u);
        EXPECT_LE(switch_test_max_spinlock_ops, 20u);
        EXPECT_GE(switch_test_spinlock_acquires, pagesCount / 128u);
    }

    std::vector<uint64_t> overPages(4112);
    for (uint32_t i = 0; i < overPages.size(); ++i)
        overPages[i] = 0x90001000ULL + static_cast<uint64_t>(i) * 4096ULL;
    const uint64_t iova = kWindow;
    ASSERT_TRUE(domain.map(iova, overPages.data(), 4112, true));
    const uintptr_t low = entryVa(iova);
    const uintptr_t high = entryVa(iova + 4111 * 4096ULL) + 4;
    gEvents.clear();
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);

    const std::vector<Event> expected = {mcWrite(kPtcFlush, kPtcNoWaitIdle), mcRead(kPtbAsid),
                                         mcWrite(kTlbFlush, kAsidMatch), mcRead(kPtbAsid)};
    EXPECT_EQ(mcAccesses(), expected);

    std::vector<Event> cleaned;
    for (uintptr_t line = low & ~uintptr_t{63}; line < high; line += 64)
        cleaned.push_back({"cvac", line, 0});
    cleaned.push_back({"dsb", 0, 0});
    ASSERT_GE(gEvents.size(), cleaned.size());
    EXPECT_EQ(std::vector<Event>(gEvents.begin(), gEvents.begin() + static_cast<long>(cleaned.size())), cleaned)
        << "the table bytes reach memory before the first flush";
}

// Two distant 64 KiB mappings before one publish clean and flush only their own PTE groups and sections, never the gap.
TEST_F(SmmuFlushRange, TwoDistantMappingsFlushOnlyTheirOwnRanges)
{
    const uint64_t page = 0x90000000;
    const uint64_t a = kWindow, b = kWindow + (64ULL << 20);
    ASSERT_TRUE(domain.map(a, &page, 1, true));
    ASSERT_TRUE(domain.map(b, &page, 1, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    const std::vector<Event> expected = {
        {"cvac", entryVa(a) & ~uintptr_t{63}, 0},
        {"cvac", entryVa(b) & ~uintptr_t{63}, 0},
        {"dsb", 0, 0},
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, static_cast<uint32_t>(kTablesPa + 4096) | kPtcAddress),
        mcWrite(kTlbFlush, section(a)),
        mcRead(kPtbAsid),
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, static_cast<uint32_t>(kTablesPa + 17 * 4096) | kPtcAddress),
        mcWrite(kTlbFlush, section(b)),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(gEvents, expected);
}

// Fresh 64 KiB-granule publish cleans cache lines without touching MC; granule unmap flushes both 32-byte PTC atoms.
TEST_F(SmmuFlushRange, FreshPublishSkipsMcAndGranuleUnmapFlushesBothAtoms)
{
    const uint64_t page = 0x90000000, iova = kWindow + (5ULL << 20);
    ASSERT_TRUE(domain.map(iova, &page, 1, true));
    switch_smmu_publish_fresh(domain, kAsid, SWITCH_DCACHE_CLEAN);
    const std::vector<Event> mapExpected = {
        {"cvac", entryVa(iova) & ~uintptr_t{63}, 0},
        {"dsb", 0, 0},
    };
    EXPECT_EQ(gEvents, mapExpected);

    gEvents.clear();
    domain.unmap(iova, 1);
    switch_smmu_publish_granules(domain, kAsid, SWITCH_DCACHE_CLEAN);
    const uint32_t ptePa = static_cast<uint32_t>(kTablesPa + 2 * 4096 + 256 * 4);
    const std::vector<Event> unmapExpected = {
        {"cvac", entryVa(iova) & ~uintptr_t{63}, 0},
        {"dsb", 0, 0},
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, ptePa | kPtcAddress),
        mcWrite(kPtcFlush, (ptePa + 32) | kPtcAddress),
        mcWrite(kTlbFlush, section(kWindow + kSection)),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(gEvents, unmapExpected);
}

// The USB host's and the display's choice: clean and invalidate; one entry is one PTE group and one section.
TEST_F(SmmuFlushRange, AnUnmapCleansAndInvalidatesAndFlushesItsOneGroup)
{
    const uint64_t page = 0x90000000, iova = kWindow + (5ULL << 20);
    ASSERT_TRUE(domain.map(iova, &page, 1, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    gEvents.clear();
    domain.unmap(iova, 1);
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN_INVALIDATE);
    const std::vector<Event> expected = {
        {"civac", entryVa(iova) & ~uintptr_t{63}, 0},
        {"dsb", 0, 0},
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, static_cast<uint32_t>(kTablesPa + 2 * 4096 + 256 * 4) | kPtcAddress),
        mcWrite(kTlbFlush, section(kWindow + kSection)),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(gEvents, expected);
}

TEST_F(SmmuFlushRange, DirectoryInstallFlushesTargetedPdeWithoutGlobalPtcFlushAllOrUntouchedClean)
{
    const uint64_t page = 0x90000000;
    const uint32_t pdi = 0x40000000u >> 22;
    const uint64_t pdeGroupPa = kTablesPa + static_cast<uint64_t>(pdi / 16u) * 64ULL;
    const uintptr_t pdeLine = reinterpret_cast<uintptr_t>(&gTables[pdi]) & ~uintptr_t{63};
    const uintptr_t gapLow = reinterpret_cast<uintptr_t>(&gTables[1024]);
    const uintptr_t gapHigh = reinterpret_cast<uintptr_t>(&gTables[size_t{33} * 1024]);

    ASSERT_TRUE(domain.map(0x40000000, &page, 1, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);

    unsigned ptcAll = 0;
    unsigned ptcAddr = 0;
    unsigned pdeHits = 0;
    unsigned tlbAsid = 0;
    unsigned gapCleans = 0;
    unsigned pdeCleans = 0;
    unsigned tableCleans = 0;
    for (const Event &e : gEvents) {
        if (e.kind == "cvac") {
            if (e.at == pdeLine) {
                ++pdeCleans;
            } else if (e.at >= gapLow && e.at < gapHigh) {
                ++gapCleans;
            } else if (e.at >= gapHigh && e.at < gapHigh + 4096) {
                ++tableCleans;
            }
        } else if (e.kind == "write" && e.at == kPtcFlush) {
            if (e.value & 1u) {
                ++ptcAddr;
                if (e.value == (static_cast<uint32_t>(pdeGroupPa) | kPtcAddress) ||
                    e.value == (static_cast<uint32_t>(pdeGroupPa + 32) | kPtcAddress)) {
                    ++pdeHits;
                }
            } else {
                ++ptcAll;
            }
        } else if (e.kind == "write" && e.at == kTlbFlush && e.value == kAsidMatch) {
            ++tlbAsid;
        }
    }
    EXPECT_EQ(ptcAll, 0u);
    EXPECT_EQ(ptcAddr, 128u + 2u);
    EXPECT_EQ(pdeHits, 2u);
    EXPECT_EQ(tlbAsid, 1u);
    EXPECT_EQ(pdeCleans, 1u);
    EXPECT_EQ(tableCleans, 64u);
    EXPECT_EQ(gapCleans, 0u) << "cleanChanges must not sweep untouched pages 1..32 between directory and table 33";

    gEvents.clear();
    const uint32_t pdi2 = 0x40400000u >> 22;
    const uint64_t pdeGroupPa2 = kTablesPa + static_cast<uint64_t>(pdi2 / 16u) * 64ULL;
    ASSERT_TRUE(domain.map(0x40400000, &page, 1, true));
    switch_smmu_publish_fresh(domain, kAsid, SWITCH_DCACHE_CLEAN);
    const std::vector<Event> expectedFreshMc = {
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, static_cast<uint32_t>(pdeGroupPa2) | kPtcAddress),
        mcWrite(kPtcFlush, static_cast<uint32_t>(pdeGroupPa2 + 32) | kPtcAddress),
        mcWrite(kTlbFlush, kAsidMatch),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(mcAccesses(), expectedFreshMc);
    for (const Event &e : gEvents) {
        if (e.kind == "cvac")
            EXPECT_FALSE(e.at >= gapLow && e.at < gapHigh + 4096) << "must not clean untouched pages 1..33";
    }
}

TEST_F(SmmuFlushRange, NothingChangedFlushesNothing)
{
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN_INVALIDATE);
    domain.unmap(kWindow, 16);
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN_INVALIDATE);
    EXPECT_TRUE(gEvents.empty()) << gEvents.size() << " cache or register accesses";

    const uint64_t page = 0x90000000;
    ASSERT_TRUE(domain.map(kWindow, &page, 1, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    gEvents.clear();
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    EXPECT_TRUE(gEvents.empty()) << "a change published twice";
}

TEST_F(SmmuFlushRange, UnderTheMcLockNothingLocksSleepsWaitsOrAllocates)
{
    std::vector<uint64_t> pages(4352);
    for (uint32_t i = 0; i < pages.size(); ++i)
        pages[i] = 0x90001000ULL + i * 4096ULL;
    ASSERT_TRUE(domain.map(kWindow + (3ULL << 20), pages.data(), 1280, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    domain.unmap(kWindow + (3ULL << 20), 1280);
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN_INVALIDATE);
    ASSERT_TRUE(domain.map(0x40000000, pages.data(), 1, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);
    ASSERT_TRUE(domain.map(kWindow, pages.data(), 4352, true));
    switch_smmu_publish(domain, kAsid, SWITCH_DCACHE_CLEAN);

    std::string calls;
    for (const std::string &call : switch_test_under_spinlock)
        calls += call + " ";
    EXPECT_TRUE(switch_test_under_spinlock.empty()) << "under the MC lock: " << calls;
    EXPECT_EQ(gUnlocked, 0u) << "MC accesses without the MC lock";
    EXPECT_EQ(switch_test_spinlocks_held, 0u);
    EXPECT_LE(switch_test_max_spinlock_ops, 20u);
}

// The stand-ins catch what they are for: each call that can block, made under a simple lock, is named.
TEST(SmmuFlushStubs, ABlockingCallUnderASpinlockIsNamed)
{
    switch_test_under_spinlock.clear();
    IOSimpleLock spin{};
    IOLock lock{};
    IOSimpleLockLock(&spin);
    IOFree(IOMalloc(16), 16);
    IOLockLock(&lock);
    IOLockUnlock(&lock);
    IOSleep(1);
    IODelay(1);
    IOSimpleLockLock(&spin);
    IOSimpleLockUnlock(&spin);
    IOSimpleLockUnlock(&spin);
    const std::vector<std::string> expected = {"IOMalloc", "IOFree",  "IOLockLock",      "IOLockUnlock",
                                               "IOSleep",  "IODelay", "IOSimpleLockLock"};
    EXPECT_EQ(switch_test_under_spinlock, expected);
    EXPECT_EQ(switch_test_spinlocks_held, 0u);
    switch_test_under_spinlock.clear();
}

// The fields on their own: PTC_FLUSH_1 holds PA[33:32] and PTC_FLUSH_ADR PA[31:4] of each 32-byte group the range
// touches; the TLB's section match carries VA[31:22] in VA_GROUP's bits 19:10, up to the last section below 4 GiB.
TEST(SmmuFlushRangeFields, HighPhysicalBitsAndTheLastSection)
{
    struct Recorder {
        std::vector<Event> events;

        uint32_t read(uint32_t offset)
        {
            events.push_back({"read", offset, 0});
            return 0;
        }

        void write(uint32_t offset, uint32_t value)
        {
            events.push_back({"write", offset, value});
        }
    } io;

    switch_smmu::flushRange(io, 122, 0x240000010ULL, 40, 0xffc00000ULL, kSection);
    const std::vector<Event> expected = {
        mcWrite(kPtcFlushHi, 2),
        mcWrite(kPtcFlush, 0x40000000u | kPtcAddress),
        mcWrite(kPtcFlush, 0x40000020u | kPtcAddress),
        mcWrite(kTlbFlush, (1u << 31) | (122u << 24) | 0xffc00u | kSectionMatch),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(io.events, expected);
}

// An entry in the upper half of a 64-byte group: the group's own address is flushed too, in case a PTE group is the
// 16 entries 18.6.3.3 names rather than the 32-byte atom.
TEST(SmmuFlushRangeFields, AnEntryInAGroupsUpperHalfFlushesTheGroupsBase)
{
    struct Recorder {
        std::vector<Event> events;

        uint32_t read(uint32_t offset)
        {
            events.push_back({"read", offset, 0});
            return 0;
        }

        void write(uint32_t offset, uint32_t value)
        {
            events.push_back({"write", offset, value});
        }
    } io;

    switch_smmu::flushRange(io, 127, 0x80001024ULL, 4, 0x10000000ULL, 4096);
    const std::vector<Event> expected = {
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, 0x80001000u | kPtcAddress),
        mcWrite(kPtcFlush, 0x80001020u | kPtcAddress),
        mcWrite(kTlbFlush, (1u << 31) | (127u << 24) | 0x10000u | kSectionMatch),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(io.events, expected);
}

TEST(SmmuFlushRangeFields, FlushTablesStaysTargetedThrough512LinesAndCollapsesAbove)
{
    struct Recorder {
        std::vector<Event> events;

        uint32_t read(uint32_t offset)
        {
            events.push_back({"read", offset, 0});
            return 0;
        }

        void write(uint32_t offset, uint32_t value)
        {
            events.push_back({"write", offset, value});
        }
    } io;

    const switch_smmu_table_flush fourFullTables[4] = {
        {0x90001000ULL, ~0ULL, 0x10000000u},
        {0x90002000ULL, ~0ULL, 0x10400000u},
        {0x90003000ULL, ~0ULL, 0x10800000u},
        {0x90004000ULL, ~0ULL, 0x10c00000u},
    };
    switch_smmu::flushTables(io, 120, fourFullTables, 4);
    EXPECT_EQ(io.events.size(), 1u + 512u + 4u + 1u);

    io.events.clear();
    const switch_smmu_table_flush overLimit[5] = {
        {0x90001000ULL, ~0ULL, 0x10000000u}, {0x90002000ULL, ~0ULL, 0x10400000u},  {0x90003000ULL, ~0ULL, 0x10800000u},
        {0x90004000ULL, ~0ULL, 0x10c00000u}, {0x90005000ULL, 0x1ULL, 0x11000000u},
    };
    switch_smmu::flushTables(io, 120, overLimit, 5);
    const std::vector<Event> collapsed = {mcWrite(kPtcFlush, kPtcNoWaitIdle), mcRead(kPtbAsid),
                                          mcWrite(kTlbFlush, (1u << 31) | (120u << 24)), mcRead(kPtbAsid)};
    EXPECT_EQ(io.events, collapsed);

    io.events.clear();
    const switch_smmu_table_flush dirEntry = {0x88000000ULL, 1ULL << 5, SWITCH_SMMU_FLUSH_ASID_TLB};
    switch_smmu::flushTables(io, 120, &dirEntry, 1);
    const std::vector<Event> expectedDir = {
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, (0x88000000u + 5u * 64u) | kPtcAddress),
        mcWrite(kPtcFlush, (0x88000000u + 5u * 64u + 32u) | kPtcAddress),
        mcWrite(kTlbFlush, (1u << 31) | (120u << 24)),
        mcRead(kPtbAsid),
    };
    EXPECT_EQ(io.events, expectedDir);

    io.events.clear();
    switch_smmu_table_flush manySections[9];
    for (uint32_t i = 0; i < 9; ++i)
        manySections[i] = {0x90001000ULL + i * 4096ULL, 0x1ULL, 0x10000000u + (i << 22)};
    switch_smmu::flushTables(io, 120, manySections, 9);
    EXPECT_EQ(io.events.size(), 1u + 18u + 1u + 1u);
    EXPECT_EQ(io.events[io.events.size() - 2], mcWrite(kTlbFlush, (1u << 31) | (120u << 24)));
}

TEST_F(SmmuFlushRange, ReservedSectionPromotionUnmapAndSplitCleanBeforePtcTlbFlush)
{
    std::vector<uint64_t> pages(1024);
    for (uint32_t i = 0; i < 1024; ++i)
        pages[i] = 0x1'0040'0000ULL + static_cast<uint64_t>(i) * 4096ULL;

    const uint64_t highIova = kWindow + 31ULL * kSection;
    const uint32_t pdi = static_cast<uint32_t>(highIova >> 22);
    const uint64_t pdeGroupPa = kTablesPa + static_cast<uint64_t>(pdi / 16u) * 64ULL;
    const uintptr_t pdeLine = reinterpret_cast<uintptr_t>(&gTables[pdi]) & ~uintptr_t{63};
    const uintptr_t untouchedLow = reinterpret_cast<uintptr_t>(&gTables[1024]);
    const uintptr_t untouchedHigh = reinterpret_cast<uintptr_t>(&gTables[size_t{32} * 1024]);
    const std::vector<Event> targetedPdeFlush = {
        mcWrite(kPtcFlushHi, 0),
        mcWrite(kPtcFlush, static_cast<uint32_t>(pdeGroupPa) | kPtcAddress),
        mcWrite(kPtcFlush, static_cast<uint32_t>(pdeGroupPa + 32) | kPtcAddress),
        mcWrite(kTlbFlush, kAsidMatch),
        mcRead(kPtbAsid),
    };

    ASSERT_TRUE(domain.map(highIova, pages.data(), 1024, true));
    ASSERT_EQ(gTables[pdi] & TegraSMMUDomain::kNext, 0u);
    switch_smmu_publish_fresh(domain, kAsid, SWITCH_DCACHE_CLEAN);

    EXPECT_EQ(mcAccesses(), targetedPdeFlush) << "table -> section transition must flush exact PDE PA + ASID TLB";
    ASSERT_GE(gEvents.size(), 2u);
    EXPECT_EQ(gEvents[0], (Event{"cvac", pdeLine, 0}));
    EXPECT_EQ(gEvents[1], (Event{"dsb", 0, 0}));

    gEvents.clear();
    domain.unmap(highIova + 4096, 1);
    ASSERT_EQ(gTables[pdi] & TegraSMMUDomain::kNext, TegraSMMUDomain::kNext);
    switch_smmu_publish_granules(domain, kAsid, SWITCH_DCACHE_CLEAN);

    unsigned ptcAll = 0;
    unsigned ptcAddr = 0;
    unsigned pdeHits = 0;
    unsigned tlbAsid = 0;
    unsigned untouchedCleans = 0;
    unsigned splitTableCleans = 0;
    for (const Event &e : gEvents) {
        if (e.kind == "cvac") {
            if (e.at >= untouchedLow && e.at < untouchedHigh) {
                ++untouchedCleans;
            } else if (e.at >= untouchedHigh && e.at < untouchedHigh + 4096) {
                ++splitTableCleans;
            }
        } else if (e.kind == "write" && e.at == kPtcFlush) {
            if (e.value & 1u) {
                ++ptcAddr;
                if (e.value == (static_cast<uint32_t>(pdeGroupPa) | kPtcAddress) ||
                    e.value == (static_cast<uint32_t>(pdeGroupPa + 32) | kPtcAddress)) {
                    ++pdeHits;
                }
            } else {
                ++ptcAll;
            }
        } else if (e.kind == "write" && e.at == kTlbFlush && e.value == kAsidMatch) {
            ++tlbAsid;
        }
    }
    EXPECT_EQ(ptcAll, 0u) << "section -> split table transition must never emit global PTC_FLUSH_ALL";
    EXPECT_EQ(ptcAddr, 128u + 2u);
    EXPECT_EQ(pdeHits, 2u);
    EXPECT_EQ(tlbAsid, 1u);
    EXPECT_EQ(splitTableCleans, 64u);
    EXPECT_EQ(untouchedCleans, 0u) << "split must not sweep untouched tables 1..31 between page 0 and table 32";
    EXPECT_TRUE(switch_test_under_spinlock.empty());
    EXPECT_EQ(gUnlocked, 0u);

    domain.unmap(highIova, 1024);
    switch_smmu_publish_granules(domain, kAsid, SWITCH_DCACHE_CLEAN);
    gEvents.clear();
    ASSERT_TRUE(domain.map(highIova, pages.data(), 1024, true));
    ASSERT_EQ(gTables[pdi] & TegraSMMUDomain::kNext, 0u);
    switch_smmu_publish_fresh(domain, kAsid, SWITCH_DCACHE_CLEAN);
    EXPECT_EQ(mcAccesses(), targetedPdeFlush);

    gEvents.clear();
    domain.unmap(highIova, 1024);
    ASSERT_EQ(gTables[pdi] & TegraSMMUDomain::kNext, TegraSMMUDomain::kNext);
    switch_smmu_publish_granules(domain, kAsid, SWITCH_DCACHE_CLEAN);
    EXPECT_EQ(mcAccesses(), targetedPdeFlush) << "section -> empty table transition must flush exact PDE PA + ASID TLB";
    EXPECT_TRUE(switch_test_under_spinlock.empty());
    EXPECT_EQ(gUnlocked, 0u);
}
}  // namespace

void switch_test_dcache(const char *op, uintptr_t line)
{
    gEvents.push_back({op, line, 0});
}

void switch_test_barrier()
{
    gEvents.push_back({"dsb", 0, 0});
}

extern "C" {
uint32_t switch_mmio_model_read32(uintptr_t address)
{
    if (!switch_test_spinlocks_held)
        ++gUnlocked;
    else
        ++switch_test_spinlock_ops;
    const uint64_t offset = address - kMc;
    gEvents.push_back(mcRead(static_cast<uint32_t>(offset)));
    return gRegisters[offset];
}

void switch_mmio_model_write32(uintptr_t address, uint32_t value)
{
    if (!switch_test_spinlocks_held)
        ++gUnlocked;
    else
        ++switch_test_spinlock_ops;
    const uint64_t offset = address - kMc;
    gEvents.push_back(mcWrite(static_cast<uint32_t>(offset), value));
    gRegisters[offset] = value;
}

uintptr_t ml_io_map(uintptr_t phys_addr, uintptr_t)
{
    return phys_addr;
}

void switch_mc_errors_resume()
{}

void switch_mc_errors_detached(uint32_t)
{}
}
