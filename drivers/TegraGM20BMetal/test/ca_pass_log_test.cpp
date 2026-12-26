// SPDX-License-Identifier: MIT
// ca_pass_log.h: Core Animation's per-pass log options, and the options of its compute paths, found by name in a
// QuartzCore's table, wherever that build put them, and switched together or not at all.
#include <cstring>
#include <utility>
#include <vector>
#include <gtest/gtest.h>
#include "drivers/TegraGM20BMetal/ca_pass_log.h"

namespace {
using namespace gm20b;

// A QuartzCore's debug option table and the calls made on it
struct Table {
    std::vector<const char *> names;
    std::vector<std::pair<unsigned, bool>> sets;
    unsigned asked = 0;
};

Table *gTable;

const char *nameOf(unsigned index)
{
    ++gTable->asked;
    return index < gTable->names.size() ? gTable->names[index] : nullptr;
}

void setOption(unsigned index, bool on)
{
    gTable->sets.emplace_back(index, on);
}

const CADebugOptions kCalls = {nameOf, setOption};

// 24B119's order around the two options (31 and 138 there), shortened
const std::vector<const char *> k24B119 = {
    "CA_COLOR_FLUSH",
    "CA_PRINT_SHADERS",
    "CA_PRINT_OFFSCREENS",
    "CA_PRINT_DETACHING",
    "CA_DISABLE_50HZ",
    "CA_PRINT_MEMORYLESS_OFFSCREENS",
    "CA_EXPORT_COMPATIBLE_CONTENTS",
};

struct CAPassLog : testing::Test {
    Table table;

    void SetUp() override
    {
        gTable = &table;
    }
};

TEST_F(CAPassLog, AnOptionIsFoundByItsNameAtWhateverIndexTheBuildGaveIt)
{
    table.names = k24B119;
    EXPECT_EQ(caDebugOption(kCalls, "CA_PRINT_OFFSCREENS"), 2u);
    EXPECT_EQ(caDebugOption(kCalls, "CA_PRINT_MEMORYLESS_OFFSCREENS"), 5u);
    table.names.insert(table.names.begin(), "CA_AN_OLDER_BUILD_HAS_ONE_MORE");
    EXPECT_EQ(caDebugOption(kCalls, "CA_PRINT_OFFSCREENS"), 3u);
    EXPECT_EQ(caDebugOption(kCalls, "CA_PRINT_OFFSCREENS_NOT"), kNoCADebugOption);
}

TEST_F(CAPassLog, OnSetsTheMemorylessOptionBeforeTheLogItWidensAndOffClearsThemInReverse)
{
    table.names = k24B119;
    ASSERT_TRUE(caPassLog(kCalls, true));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{5, true}, {2, true}}));
    table.sets.clear();
    ASSERT_TRUE(caPassLog(kCalls, false));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{2, false}, {5, false}}));
}

// 24B119 has the backdrop log (option 27): it is switched inside the pass log's two, and a build without it loses
// only those lines
TEST_F(CAPassLog, TheBackdropLogIsSwitchedWithThePassLogWhereTheBuildHasIt)
{
    table.names = k24B119;
    table.names.insert(table.names.begin() + 1, "CA_PRINT_BACKDROPS");
    ASSERT_TRUE(caPassLog(kCalls, true));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{6, true}, {1, true}, {3, true}}));
    table.sets.clear();
    ASSERT_TRUE(caPassLog(kCalls, false));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{3, false}, {1, false}, {6, false}}));
    table.sets.clear();
    table.names = {"CA_PRINT_BACKDROPS", "CA_PRINT_OFFSCREENS"};
    EXPECT_FALSE(caPassLog(kCalls, true));
    EXPECT_TRUE(table.sets.empty());
}

TEST_F(CAPassLog, ATableLackingEitherOptionSetsNothing)
{
    table.names = {"CA_COLOR_FLUSH", "CA_PRINT_OFFSCREENS"};
    EXPECT_FALSE(caPassLog(kCalls, true));
    table.names = {"CA_PRINT_MEMORYLESS_OFFSCREENS"};
    EXPECT_FALSE(caPassLog(kCalls, true));
    EXPECT_TRUE(table.sets.empty());
}

TEST_F(CAPassLog, TheComputeBlurChainIsSwitchedByApplesOwnOptionAndNoOtherPathIs)
{
    table.names = {"CA_COLOR_FLUSH", "CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR", "CA_DISABLE_BACKDROP_COMPUTE",
                   "CA_DISABLE_COMPUTE_BLUR"};
    ASSERT_TRUE(caComputeBlur(kCalls, true));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{3, false}}));
    table.sets.clear();
    ASSERT_TRUE(caComputeBlur(kCalls, false));
    EXPECT_EQ(table.sets, (std::vector<std::pair<unsigned, bool>>{{3, true}}));
    table.sets.clear();
    table.names = {"CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR", "CA_DISABLE_BACKDROP_COMPUTE"};
    EXPECT_FALSE(caComputeBlur(kCalls, true));
    EXPECT_TRUE(table.sets.empty());
}

TEST(CAPassLine, APassLineOpensWithItsRenderNumberAndItsKind)
{
    EXPECT_TRUE(caPassLine("[7][RENDER] s:framebuffer\n"));
    EXPECT_TRUE(caPassLine("[1204][COMPUTE COALESCED] (0xc27d17c00) blur s:[64 x 64 (0.02 MB)]"));
    EXPECT_FALSE(caPassLine("[7] displays changed"));
    EXPECT_FALSE(caPassLine("[RENDER] no number"));
    EXPECT_FALSE(caPassLine("[7][SOMETHING]"));
    EXPECT_FALSE(caPassLine("SwitchMetal: ca-pass 0 12 [7][RENDER] s:framebuffer"));
    for (const char *cut : {"", "[", "[7", "[7]", "[7][", "[7][REN"})
        EXPECT_FALSE(caPassLine(cut)) << cut;
}

// capture_backdrop's lines as 24B119's format strings give them (tools/devicerun/ca_passes.py BACKDROP, ROUTE)
TEST(CAPassLine, ABackdropsCaptureAndWhatBecameOfItByComputeAreKept)
{
    EXPECT_TRUE(caBackdropLine("backdrop 0xc27d17c00; update 1; group 0xc2a004000 \"glass\" size 1; [0 40; 1280 x "
                               "496]:\n  copying to surface [0 10; 320 x 124] scale 0.25:\n"));
    EXPECT_TRUE(caBackdropLine("  -> compute capture succeeded\n"));
    EXPECT_TRUE(caBackdropLine("  -> compute capture failed, using render path\n"));
    EXPECT_FALSE(caBackdropLine("backdrop 0xc27d17c00 rect [0 40; 1280 x 496]\n"));
    EXPECT_FALSE(caBackdropLine("backdrop 0xc27d17c00 complete\n"));
    EXPECT_FALSE(caBackdropLine("  applying 2 merged group filters (lst 0xc27d17c00)\n"));
    EXPECT_FALSE(caBackdropLine("[7][RENDER] s:framebuffer\n"));
    EXPECT_FALSE(caBackdropLine(""));
}

const char *endless(unsigned)
{
    ++gTable->asked;
    return "CA_SOMETHING_ELSE";
}

TEST_F(CAPassLog, ATableThatNeverEndsIsReadNoFurtherThanTheLimit)
{
    const CADebugOptions calls = {endless, setOption};
    EXPECT_EQ(caDebugOption(calls, "CA_PRINT_OFFSCREENS"), kNoCADebugOption);
    EXPECT_EQ(table.asked, kCADebugOptionLimit);
}

// The driver's own lines in a capture, as tools/devicerun/ca_passes.py reads them (FACT_TEXTURE, FACT_DISPATCH)
TEST_F(CAPassLog, TheDriversFactsAreTheLinesTheReportReads)
{
    char line[256];
    caPassTextureFact(line, sizeof line, 115, 4, 320, 180, 0x10005);
    EXPECT_STREQ(line, "[switch] texture format 115 levels 4 size 320x180 usage 0x10005");
    caPassDispatchFact(line, sizeof line, "variable_blur_copy_base_mip_compute", 550, 1, 115, 4);
    EXPECT_STREQ(line, "[switch] dispatch variable_blur_copy_base_mip_compute source format 550 levels 1 into format "
                       "115 levels 4");
    EXPECT_FALSE(caPassLine(line)) << "not one of QuartzCore's pass lines";
    caPassFreshFact(line, sizeof line, 12, 3);
    EXPECT_STREQ(line, "[switch] fresh waiting 12 named 3");
    EXPECT_FALSE(caPassLine(line));
}

}  // namespace
