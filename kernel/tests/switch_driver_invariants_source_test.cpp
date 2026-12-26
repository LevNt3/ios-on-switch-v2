// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "kernel/tests/test_text.h"

namespace {

using switch_ios::test::Body;
using switch_ios::test::ReadFile;
using switch_ios::test::SourceText;
using switch_ios::test::StripComments;
using testing::HasSubstr;
using testing::Not;

bool isTestOrExcluded(const std::filesystem::path &path)
{
    static const std::set<std::string> kExcludedDrivers = {
        "TegraGM20B",
        "TegraGM20BMetal",
        "NativeMetal",
    };
    bool underDrivers = false;
    for (const auto &part : path) {
        const std::string s = part.string();
        if (s == "test" || s == "tests")
            return true;
        if (underDrivers) {
            if (kExcludedDrivers.count(s) != 0)
                return true;
            underDrivers = false;
        }
        if (s == "drivers")
            underDrivers = true;
    }
    return false;
}

std::vector<std::filesystem::path> auditedSources()
{
    std::vector<std::filesystem::path> found;
    for (const char *root : {"drivers", "kits", "diagnostics"}) {
        if (!std::filesystem::exists(root))
            continue;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::follow_directory_symlink)) {
            if (!entry.is_regular_file() || isTestOrExcluded(entry.path()))
                continue;
            const std::string ext = entry.path().extension().string();
            if (ext == ".c" || ext == ".cpp" || ext == ".h" || ext == ".mm")
                found.push_back(entry.path());
        }
    }
    return found;
}

constexpr char kStatsMacro[] = "SWITCH_STATS_";
constexpr char kThreadCall[] = "thread_call_allocate_with_options(";

// Each audited file is read once for every case, and its comments are stripped only if it mentions what a case looks
// for. Reading and stripping all of them per case, with a regex over every line, took 32 to 56 s of a 60 s limit.
struct Audit {
    using Code = std::vector<std::pair<std::filesystem::path, std::string>>;
    size_t files = 0;
    Code stats;        // comment-stripped text of the files that mention kStatsMacro
    Code threadCalls;  // and of those that mention kThreadCall
};

const Audit &audit()
{
    static const Audit all = [] {
        Audit a;
        for (const auto &path : auditedSources()) {
            ++a.files;
            const std::string raw = ReadFile(path);
            const bool stats = raw.find(kStatsMacro) != std::string::npos;
            const bool threadCalls = raw.find(kThreadCall) != std::string::npos;
            if (!stats && !threadCalls)
                continue;
            const std::string code = StripComments(raw);
            if (stats)
                a.stats.emplace_back(path, code);
            if (threadCalls)
                a.threadCalls.emplace_back(path, code);
        }
        return a;
    }();
    return all;
}

}  // namespace

TEST(SwitchDriverInvariants, AuditedStatsMacrosRequireDevelopmentOrDebug)
{
    ASSERT_GT(audit().files, 100u);
    ASSERT_FALSE(audit().stats.empty());
    const std::regex ungated(R"(^\s*#\s*if\s+defined\(SWITCH_STATS_(IO|POWER|FRAME|DISPLAY)\))");
    for (const auto &[path, code] : audit().stats) {
        // Only a line that names a stats macro can match, so only those lines meet the regex.
        for (size_t at = code.find(kStatsMacro); at != std::string::npos; at = code.find(kStatsMacro, at)) {
            const size_t begin = code.rfind('\n', at) + 1;
            size_t end = code.find('\n', at);
            if (end == std::string::npos)
                end = code.size();
            const std::string line = code.substr(begin, end - begin);
            const auto lineno = 1 + std::count(code.begin(), code.begin() + static_cast<std::ptrdiff_t>(begin), '\n');
            EXPECT_FALSE(std::regex_search(line, ungated)) << path << ":" << lineno << ": " << line;
            at = end;
        }
    }
}

TEST(SwitchDriverInvariants, ThreadCallAllocateWithOptionsUsesOnce)
{
    ASSERT_GT(audit().files, 100u);
    ASSERT_FALSE(audit().threadCalls.empty());
    const std::string needle = kThreadCall;
    for (const auto &[path, code] : audit().threadCalls) {
        size_t pos = 0;
        while ((pos = code.find(needle, pos)) != std::string::npos) {
            size_t depth = 1;
            size_t i = pos + needle.size();
            while (i < code.size() && depth > 0) {
                if (code[i] == '(')
                    ++depth;
                else if (code[i] == ')')
                    --depth;
                ++i;
            }
            const std::string call = code.substr(pos, i - pos);
            EXPECT_THAT(call, HasSubstr("THREAD_CALL_OPTIONS_ONCE")) << path << ": " << call;
            pos = i;
        }
    }
}

TEST(SwitchDriverInvariants, SdhciNeverClearsAllStatusWith16BitWrite)
{
    const std::string sd = StripComments(SourceText("../../drivers/NativeSwitchBlock/NativeSwitchBlock.cpp"));
    EXPECT_THAT(sd, Not(HasSubstr("w16(STATUS, 0xffff)")));
    EXPECT_THAT(sd, Not(HasSubstr("w16(STATUS, 0xFFFF)")));
}

TEST(SwitchDriverInvariants, LegacyUncompiledDriverPrototypesStayRemoved)
{
    for (const char *removed : {
             "boot/storage/NativeSwitchBlock.cpp",
             "boot/storage/SwitchCryptex.cpp",
             "boot/storage/sdmmc_dma.c",
             "boot/storage/sdmmc_read.c",
             "boot/storage/fat32.c",
             "drivers/NativeMobileDisplay/NativeMobileDisplay.cpp",
         }) {
        EXPECT_FALSE(std::filesystem::exists(removed)) << removed;
    }
}

TEST(SwitchDriverInvariants, AsyncBusAndSc7CrossDriverContractsHold)
{
    EXPECT_THAT(SourceText("../../drivers/TegraI2C/TegraI2C.h"), HasSubstr("tegra_i2c_submit_async("));
    EXPECT_THAT(SourceText("../../drivers/TegraSPI/TegraSPI.h"), HasSubstr("tegra_spi_submit_async("));
    EXPECT_THAT(SourceText("../../kits/SwitchEngineGate/SwitchEngineGate.h"), HasSubstr("drainAndSuspend("));
    EXPECT_THAT(SourceText("../../drivers/SwitchPower/SwitchPower.h"), HasSubstr("switch_sensors_suspend("));
    EXPECT_THAT(SourceText("../../drivers/SwitchButtons/SwitchButtons.h"), HasSubstr("switch_buttons_suspend("));
    EXPECT_THAT(SourceText("../../drivers/SwitchButtons/SwitchButtons.h"), HasSubstr("switch_buttons_resume("));

    const std::string sleepDevices = StripComments(SourceText("../../drivers/SwitchSuspend/SwitchSleepDevices.cpp"));
    const std::string sleepFn = Body(sleepDevices, "SwitchSleepWakeFlags switch_sleep_devices()");
    const std::string wakeFn = Body(sleepDevices, "void switch_wake_devices(bool darkWake)");
    EXPECT_THAT(sleepFn, HasSubstr("switch_sensors_suspend"));
    EXPECT_THAT(sleepFn, HasSubstr("switch_buttons_suspend"));
    EXPECT_THAT(wakeFn, HasSubstr("switch_buttons_resume"));
    const size_t sensorsWake = wakeFn.find("switch_sensors_resume");
    const size_t thermalWake = wakeFn.find("switch_thermal_resume");
    ASSERT_NE(sensorsWake, std::string::npos);
    ASSERT_NE(thermalWake, std::string::npos);
    EXPECT_LT(sensorsWake, thermalWake);
}

TEST(SwitchDriverInvariants, SwitchBluetoothWave5ContractsHold)
{
    const std::string bt = StripComments(SourceText("../../drivers/SwitchBluetooth/SwitchBluetooth.cpp"));
    EXPECT_THAT(bt, HasSubstr("SwitchWorkSignal"));
    EXPECT_THAT(bt, HasSubstr("TEGRA_GPIO_EDGE_BOTH"));
    EXPECT_THAT(bt, HasSubstr("tegra_apbdma_generation("));
    EXPECT_THAT(bt, HasSubstr("switch_dcache_invalidate_aligned_lines("));
    EXPECT_THAT(bt, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
    EXPECT_THAT(bt, Not(HasSubstr("IODelay(")));
    EXPECT_THAT(bt, Not(HasSubstr("signalInterrupt(")));
    EXPECT_THAT(Body(bt, "void SwitchBluetooth::stop(IOService *provider)"), HasSubstr("IOService::stop(provider);"));
    EXPECT_THAT(Body(bt, "void SwitchBluetooth::free()"), HasSubstr("IOService::free();"));
}

TEST(SwitchDriverInvariants, SwitchWlanWave5ContractsHold)
{
    const std::string wlan = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLAN.cpp"));
    EXPECT_THAT(wlan, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
    EXPECT_THAT(Body(wlan, "void SwitchWLAN::stop(IOService *provider)"), HasSubstr("IOService::stop(provider);"));
    EXPECT_THAT(Body(wlan, "void SwitchWLAN::free()"), HasSubstr("IOService::free();"));
    EXPECT_THAT(Body(wlan, "void SwitchWLAN::finishBootSuccess()"), Not(HasSubstr("switch_wlan_net_start(")));
    EXPECT_THAT(Body(wlan, "void SwitchWLAN::serviceInterrupt(bool fromMsi)"), HasSubstr("SleepPhase::kParked"));

    const std::string offloads = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANOffloads.cpp"));
    const std::string resume = Body(offloads, "void SwitchWLAN::stepResumeFromWowPcie()");
    const size_t inv = resume.find("chip_.invalidateWindow();");
    const size_t en = resume.find("mb_.enableInterrupts();");
    ASSERT_NE(inv, std::string::npos);
    ASSERT_NE(en, std::string::npos);
    EXPECT_LT(inv, en);
    EXPECT_THAT(Body(offloads, "bool SwitchWLAN::systemSleep()"), HasSubstr("collect_keepalives("));

    const std::string uc = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANUserClient.cpp"));
    EXPECT_THAT(Body(uc, "void SwitchIO80211UserClient::stop(IOService *provider)"),
                HasSubstr("IOUserClient::stop(provider);"));
    EXPECT_THAT(Body(uc, "IOReturn SwitchIO80211UserClient::externalMethod("), HasSubstr("isInactive()"));
    EXPECT_THAT(Body(uc, "int en0PassthroughGet("), Not(HasSubstr("runAction(")));
    EXPECT_THAT(Body(uc, "int en0PassthroughSet("), Not(HasSubstr("runAction(")));

    const std::string net = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANNet.cpp"));
    EXPECT_THAT(Body(net, "void on_tx_ready()"), HasSubstr("ifnet_start(ifp);"));

    const std::string a80211 = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANApple80211.cpp"));
    EXPECT_THAT(a80211, Not(HasSubstr("gScratch")));

    const std::string awdl = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANAwdl.cpp"));
    EXPECT_THAT(awdl, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
    EXPECT_THAT(Body(awdl, "bool hostDeliverLoan("), Not(HasSubstr("ifnet_input(")));
    EXPECT_THAT(Body(awdl, "void onAwdlTxReady("), HasSubstr("ifnet_start(gIf);"));
    EXPECT_THAT(Body(awdl, "void awdlNetWork("), Not(HasSubstr("radioLocked(")));

    const std::string addrMon = StripComments(SourceText("../../drivers/SwitchWLAN/SwitchWLANAddrMonitor.c"));
    EXPECT_THAT(addrMon, Not(HasSubstr("printf(")));
}
