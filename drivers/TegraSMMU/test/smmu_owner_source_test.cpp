// The MC SMMU's PTB_ASID/PTB_DATA/TLB_FLUSH/PTC_FLUSH registers are global to every swgroup: only TegraSMMU.cpp
// programs them (under its lock). This reads every driver's C++ (the tree's sources, in the test's data) for their
// names; and TegraVIC attaches through TegraSMMU with a TegraSMMUDomain.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Body;
using switch_ios::test::PackagePath;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(TegraSMMUSource, OneOwnerOfTheGlobalRegisters)
{
    std::string root = PackagePath("../../");  // the drivers/ directory of the tree, as the test's data holds it
    if (!root.empty() && root.back() == '/')
        root.pop_back();
    const std::filesystem::path drivers = root;
    unsigned units = 0;
    bool sawOwner = false;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(drivers)) {
        const std::filesystem::path &path = entry.path();
        if (path.extension() != ".cpp" || !std::filesystem::is_regular_file(path))
            continue;
        const std::string name = path.lexically_relative(drivers).generic_string();
        if (name == "TegraSMMU/TegraSMMU.cpp") {
            sawOwner = true;
            continue;
        }
        ++units;
        std::ifstream const file(path, std::ios::binary);
        std::ostringstream text;
        text << file.rdbuf();
        for (const char *global : {"MC_SMMU_PTB_ASID", "MC_SMMU_PTB_DATA", "MC_SMMU_TLB_FLUSH", "MC_SMMU_PTC_FLUSH"})
            EXPECT_EQ(text.str().find(global), std::string::npos) << name << " touches " << global;
    }
    EXPECT_TRUE(sawOwner) << "TegraSMMU/TegraSMMU.cpp is not in the test's data";
    EXPECT_GT(units, 50u) << "the drivers' sources are not in the test's data";
}

TEST(TegraSMMUSource, VicAttachesThroughTheSharedDomain)
{
    const std::string vic = SourceText("../../TegraVIC/TegraVIC.cpp");
    EXPECT_THAT(vic, HasSubstr("tegra_smmu_attach("));
    EXPECT_THAT(vic, HasSubstr("TegraSMMUDomain"));
}

// The MC error interrupt starts at once (its own thread waits for the GIC) ahead of every DMA client the board thread
// starts, USB first among them, so an error they raise is not latched unreported behind a 10 s GIC wait.
TEST(TegraSMMUSource, TheMcErrorInterruptStartsAheadOfItsClients)
{
    const std::string boot = SourceText("../../../diagnostics/switch/SwitchRootBoot.c");
    const size_t mc = boot.find("if (tegra_mc_errors_start())");
    ASSERT_NE(mc, std::string::npos);
    for (const char *client :
         {"if (switch_usb_start())", "if (tegra_gm20b_probe())", "if (tegra_nvdec_probe())", "if (tegra_nvenc_probe())",
          "if (tegra_vic_probe())", "if (tegra_nvjpg_probe())", "if (switch_wlan_publish())"}) {
        const size_t at = boot.find(client);
        ASSERT_NE(at, std::string::npos) << client;
        EXPECT_LT(mc, at) << client;
    }
}

TEST(TegraSMMUSource, McLockDisablesInterruptsAndNeverFormatsInsideLock)
{
    const std::string smmu = SourceText("../TegraSMMU.cpp");
    EXPECT_THAT(smmu, HasSubstr("IOSimpleLockLockDisableInterrupt(gLock)"));
    EXPECT_THAT(smmu, HasSubstr("IOSimpleLockUnlockEnableInterrupt(gLock"));
    const std::string attachFn = Body(smmu, "int attach(");
    const size_t lockAttach = attachFn.find("lockMc()");
    const size_t unlockAttach = attachFn.find("unlockMc(");
    ASSERT_NE(lockAttach, std::string::npos);
    ASSERT_NE(unlockAttach, std::string::npos);
    ASSERT_LT(lockAttach, unlockAttach);
    EXPECT_THAT(attachFn.substr(lockAttach, unlockAttach - lockAttach), Not(HasSubstr("snprintf")));
    const std::string readyFn = Body(smmu, "bool ready()");
    EXPECT_THAT(readyFn, HasSubstr("gMapState"));
}
