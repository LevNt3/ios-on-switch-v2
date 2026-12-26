// PMC NO_IOPOWER (0x44), PWR_DET (0x48) and PWR_DET_VAL (0xe4) hold one bit per I/O rail for rails different drivers
// own (SDMMC1, audio, UART, GPIO), with no set/clear form (TRM 12.6.18, 12.6.19, 12.6.58). The kit's switch_pmc_rmw is
// their one writer: two drivers changing their rails at once keep both changes.
#include "kits/SwitchCAR/SwitchPMC.h"
#include "switch_car_owner_model.h"
#include "switch_car_owner_stubs.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"

namespace {
using namespace switch_car_owner_model;

constexpr uint32_t kNoIoPower = 0x44, kPwrDetVal = 0xe4;
constexpr uint32_t kSdmmc1 = 1u << 12, kAudioHv = 1u << 18, kUart = 1u << 2, kGpio = 1u << 21;

class PadsOwner : public testing::Test {
protected:
    void SetUp() override
    {
        reset();
    }
};

TEST_F(PadsOwner, AJoyConRailPoweredDuringAnSdPowerOffKeepsItsPower)
{
    reg(kPmc + kNoIoPower) = kUart;
    landsAtTheNextRead(kPmc + kNoIoPower, [] {
        switch_pmc_rmw(kNoIoPower, kUart, 0);
    });
    switch_pmc_rmw(kNoIoPower, 0, kSdmmc1);
    EXPECT_TRUE(secondRan());
    EXPECT_EQ(reg(kPmc + kNoIoPower), kSdmmc1) << "the UART pads must stay powered";
}

TEST_F(PadsOwner, AnSdVoltageChangeKeepsTheGpioRailsSetting)
{
    reg(kPmc + kPwrDetVal) = kSdmmc1 | kGpio | kAudioHv;
    landsAtTheNextRead(kPmc + kPwrDetVal, [] {
        switch_pmc_rmw(kPwrDetVal, kGpio, 0);
    });
    switch_pmc_rmw(kPwrDetVal, kSdmmc1, 0);
    EXPECT_TRUE(secondRan());
    EXPECT_EQ(reg(kPmc + kPwrDetVal), kAudioHv);
}

// Every driver names these registers only to read them or to hand a change to switch_pmc_rmw.
TEST(PadsOwnerSource, OnlyTheKitWritesTheRailWords)
{
    const auto writers =
        findWriters({switch_ios::test::PackagePath("../../../drivers/"), switch_ios::test::PackagePath("../../")},
                    {"IOPOWER", "PWR_DET", "IoPower", "PwrDet"},
                    R"((write32\w*|rmw32|\bw32|\.modify|pmcWrite|switch_pmc_write)\s*\()",
                    R"(NO_IOPOWER|PWR_DET|NoIoPower|PwrDet)", "kits/SwitchCAR/SwitchCAR.cpp");
    EXPECT_THAT(writers, testing::IsEmpty());
}
}  // namespace
