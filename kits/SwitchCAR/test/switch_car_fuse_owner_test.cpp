// The fuse cache answers only with the FUSE clock on (CLK_OUT_ENB_H bit 7) and MISC_CLK_ENB's CFG_ALL_VISIBLE (bit 28)
// set. MISC_CLK_ENB has no set/clear form (TRM 5.2.13): the kit is its one writer (switch_car_fuse_readable), and
// nobody turns either back off.
#include "kits/SwitchCAR/SwitchCAR.h"
#include "switch_car_owner_model.h"
#include "switch_car_owner_stubs.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"

namespace {
using namespace switch_car_owner_model;

constexpr uint32_t kMiscClkEnb = 0x048, kClkOutEnbH = 0x014, kClkEnbHSet = 0x328, kClkEnbHClr = 0x32c;
constexpr uint32_t kFuseClock = 1u << 7, kVisible = 1u << 28, kDev1OscDiv = 1u << 22;

class FuseOwner : public testing::Test {
protected:
    void SetUp() override
    {
        reset();
    }
};

TEST_F(FuseOwner, TheFuseClockGoesOnThroughItsSetRegisterAlone)
{
    switch_car_fuse_readable();
    for (const auto &[address, value] : writes()) {
        EXPECT_NE(address, kCar + kClkOutEnbH);
        EXPECT_NE(address, kCar + kClkEnbHClr);
    }
    EXPECT_THAT(writes(), testing::Contains(std::make_pair(kCar + kClkEnbHSet, kFuseClock)));
}

TEST_F(FuseOwner, AnotherKitWriterOfMiscClkEnbAndTheVisibleBitBothStay)
{
    reg(kCar + kMiscClkEnb) = 1u;
    landsAtTheNextRead(kCar + kMiscClkEnb, [] {
        switch_car_rmw(kMiscClkEnb, 0, kDev1OscDiv);
    });
    switch_car_fuse_readable();
    EXPECT_TRUE(secondRan());
    EXPECT_EQ(reg(kCar + kMiscClkEnb), 1u | kDev1OscDiv | kVisible);
}

TEST_F(FuseOwner, NoWriteEverClearsTheVisibleBit)
{
    switch_car_fuse_readable();
    switch_car_rmw(kMiscClkEnb, kDev1OscDiv, 0);
    switch_car_fuse_readable();
    for (const auto &[address, value] : writes()) {
        if (address == kCar + kMiscClkEnb)
            EXPECT_TRUE(value & kVisible) << std::hex << value;
    }
}

TEST(FuseOwnerSource, OnlyTheKitWritesMiscClkEnb)
{
    const auto writers =
        findWriters({switch_ios::test::PackagePath("../../../drivers/"), switch_ios::test::PackagePath("../../")},
                    {"MISC_CLK_ENB", "MiscClkEnb"}, R"((write32\w*|rmw32|\bw32|\.modify|nvkm_wr32|nvkm_mask)\s*\()",
                    R"(MISC_CLK_ENB|MiscClkEnb)", "kits/SwitchCAR/SwitchCAR.cpp");
    EXPECT_THAT(writers, testing::IsEmpty());
}

TEST(FuseOwnerSource, NobodyTurnsTheFuseClockOff)
{
    const auto clearers =
        findWriters({switch_ios::test::PackagePath("../../../drivers/"), switch_ios::test::PackagePath("../../")},
                    {"CLK_ENB_H_CLR", "ClkEnbHClr", "switch_car_clock_disable"},
                    R"((write32\w*|\bw32|switch_car_clock_disable)\s*\()",
                    R"((CLK_ENB_H_CLR|ClkEnbHClr)[^;]*(FUSE|Fuse)|switch_car_clock_disable\s*\(\s*(kFuseClock|39)\b)");
    EXPECT_THAT(clearers, testing::IsEmpty());
}
}  // namespace
