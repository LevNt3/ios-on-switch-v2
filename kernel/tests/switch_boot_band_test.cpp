#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::Configured;
using switch_ios::test::SourceText;
using testing::Contains;
using testing::Not;

namespace {
constexpr const char *kBootBandPath = "../switch/sched/boot_band.c";

std::map<std::string, std::string> BandRules(bool xnu_12377)
{
    const std::string source = Configured(SourceText(kBootBandPath), "XNU_12377_121_6", xnu_12377);
    const std::string block = Between(source, "static const struct band_rule band_names[] = {", "};");
    std::map<std::string, std::string> rules;
    size_t pos = 0;
    while ((pos = block.find('{', pos)) != std::string::npos) {
        const size_t q1 = block.find('"', pos);
        const size_t q2 = q1 == std::string::npos ? std::string::npos : block.find('"', q1 + 1);
        const size_t comma = q2 == std::string::npos ? std::string::npos : block.find(',', q2 + 1);
        const size_t close = comma == std::string::npos ? std::string::npos : block.find('}', comma + 1);
        if (close == std::string::npos) {
            ADD_FAILURE() << "malformed entry in band_names of " << kBootBandPath;
            break;
        }
        const std::string name = block.substr(q1 + 1, q2 - q1 - 1);
        std::string wave = block.substr(comma + 1, close - comma - 1);
        wave.erase(0, wave.find_first_not_of(" \t\r\n"));
        wave.erase(wave.find_last_not_of(" \t\r\n") + 1);
        EXPECT_TRUE(rules.emplace(name, wave).second)
            << "duplicate band_names entry " << name << " in " << kBootBandPath;
        pos = close + 1;
    }
    return rules;
}

std::vector<std::string> BandNames(bool xnu_12377)
{
    std::vector<std::string> names;
    for (const auto &[name, wave] : BandRules(xnu_12377)) {
        (void)wave;
        names.push_back(name);
    }
    return names;
}
}  // namespace

// SpringBoard's main thread blocks synchronously on CHSChronoServicesConnection during boot; clamping chronod to
// background CPU priority starves priority inheritance until watchdogd kills SpringBoard at 60 s.
TEST(SwitchBootBand, NeverThrottlesSpringBoardBootDependencies)
{
    for (const bool xnu_12377 : {false, true}) {
        SCOPED_TRACE(xnu_12377 ? "xnu-12377" : "xnu-10063");
        const std::vector<std::string> names = BandNames(xnu_12377);
        ASSERT_FALSE(names.empty());
        EXPECT_THAT(names, Not(Contains("chronod")));
        EXPECT_THAT(names, Not(Contains("SpringBoard")));
        EXPECT_THAT(names, Not(Contains("backboardd")));
        EXPECT_THAT(names, Not(Contains("SwitchShaderCompiler")));
        EXPECT_THAT(names, Not(Contains("installd")));
        EXPECT_THAT(names, Contains("mobileassetd"));
        EXPECT_THAT(names, Contains("analyticsd"));
    }
}

TEST(SwitchBootBand, KeepsAsyncBootstrapTasksInWave0OnXnu12377AndNeverClampsWidgets)
{
    const auto rules_27 = BandRules(true);
    ASSERT_TRUE(rules_27.contains("switch-bootstrap"));
    ASSERT_TRUE(rules_27.contains("dpkg"));
    EXPECT_EQ(rules_27.at("switch-bootstrap"), "BAND_WAVE0");
    EXPECT_EQ(rules_27.at("dpkg"), "BAND_WAVE0");

    const auto rules_17 = BandRules(false);
    EXPECT_FALSE(rules_17.contains("switch-bootstrap"));
    EXPECT_FALSE(rules_17.contains("dpkg"));

    const CodeText classify = Block(SourceText(kBootBandPath), "int switch_boot_band_classify(const char *path)");
    EXPECT_FALSE(classify.has(".appex/"));
    EXPECT_FALSE(classify.has("BAND_WIDGET"));
}

TEST(SwitchBootBand, ClassifiesDaemonsIntoStaggeredReleaseWaves)
{
    const std::vector<std::string> wave1 = {
        "geod",
        "com.apple.MapKit.SnapshotService",
        "homed",
        "healthd",
        "remindd",
        "routined",
        "appstored",
        "amsaccountsd",
        "amsengagementd",
        "itunesstored",
        "storekitd",
        "itunescloudd",
        "SafariBookmarksSyncAgent",
        "webbookmarksd",
        "gamed",
        "tipsd",
        "linkd",
        "locationd",
        "cameracaptured",
        "callservicesd",
        "CommCenter",
        "mediaremoted",
        "assetsd",
        "akd",
    };
    const std::vector<std::string> wave2 = {
        "mobileassetd",
        "axassetsd",
        "languageassetd",
        "biomed",
        "cloudd",
        "searchd",
        "spotlightknowledged",
        "modelcatalogd",
        "generativeexperiencesd",
        "duetexpertd",
        "contextstored",
        "siriknowledged",
        "siriinferenced",
        "siriactionsd",
        "suggestd",
        "knowledgeconstructiond",
        "mlhostd",
        "triald",
        "analyticsd",
        "PerfPowerServices",
        "parsecd",
        "searchpartyd",
        "managedappdistributiond",
        "remotemanagementd",
        "AppPredictionIntentsHelperService",
        "ReportCrash",
        "OTAUpdate",
        "dasd",
        "coreduetd",
        "sportsd",
        "symptomsd",
        "wirelessinsightsd",
        "wifianalyticsd",
        "ScreenTimeAgent",
        "privacyaccountingd",
        "UsageTrackingAgent",
        "TrialArchivingService",
        "mmaintenanced",
        "bookdatastored",
        "syncdefaultsd",
        "sociallayerd",
        "watchlistd",
        "avatarsd",
        "ospredictiond",
        "asd",
        "managedassetsd",
        "symptomsd-diag",
        "transparencyd",
        "appleaccounttransparencyd",
        "coreidvd",
        "icloudmailagent",
        "mediasetupd",
        "momentslited",
        "FamilyControlsAgent",
        "ndoagent",
        "parsec-fbf",
    };

    for (const bool xnu_12377 : {false, true}) {
        SCOPED_TRACE(xnu_12377 ? "xnu-12377" : "xnu-10063");
        const auto rules = BandRules(xnu_12377);
        for (const std::string &name : wave1) {
            ASSERT_TRUE(rules.contains(name)) << name;
            EXPECT_EQ(rules.at(name), "BAND_WAVE1") << name;
        }
        for (const std::string &name : wave2) {
            ASSERT_TRUE(rules.contains(name)) << name;
            EXPECT_EQ(rules.at(name), "BAND_WAVE2") << name;
        }
    }
}

TEST(SwitchBootBand, StaggersWaveReleaseAfterClosingBandImmediately)
{
    const std::string source = SourceText(kBootBandPath);
    const CodeText code(source);
    EXPECT_TRUE(code.has("#define BAND_WAVE1_NS 15000000000ull"));
    EXPECT_TRUE(code.has("#define BAND_WAVE2_NS 28000000000ull"));

    const CodeText lift = Block(source, "void switch_boot_band_lift(const char *why)");
    EXPECT_TRUE(lift.before("os_atomic_store(&band_closed, true, relaxed);", "band_release_waves(0, 0)"));
    EXPECT_TRUE(lift.before("band_release_waves(0, 0)", "next = band_next_wave(1);"));
    EXPECT_TRUE(lift.before("next = band_next_wave(1);", "band_schedule_wave(next);"));
    EXPECT_TRUE(lift.has("band_release_waves(next, BAND_WAVES - 1);"));

    const CodeText fire = Block(source, "static void band_wave_fire(");
    EXPECT_TRUE(fire.has("band_release_waves(wave, wave)"));
    EXPECT_TRUE(fire.has("band_next_wave((uint8_t)(wave + 1))"));
    EXPECT_TRUE(fire.has("band_schedule_wave(next)"));

    const CodeText wave_map = Block(source, "band_wave_for(int band_class)");
    EXPECT_TRUE(wave_map.has("case BAND_WAVE0:"));
    EXPECT_TRUE(wave_map.has("case BAND_WAVE1:"));
}
