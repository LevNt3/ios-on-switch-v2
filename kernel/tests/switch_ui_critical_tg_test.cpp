// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "bazel/testing/source_text.h"
#include "switch/ui_critical_tg.h"

namespace {

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

constexpr uint32_t kTgDefault = 0x0u;
constexpr uint32_t kTgEfficient = 0x1u;
constexpr uint32_t kTgApplication = 0x2u;
constexpr uint32_t kTgCritical = 0x4u;
constexpr uint32_t kTgBestEffort = 0x8u;
constexpr uint32_t kTgStrictTimers = 0x400u;
constexpr uint32_t kTgExclusiveMask = kTgEfficient | kTgApplication | kTgCritical | kTgBestEffort;

constexpr uint32_t kWiTypeMask = 0xF0000000u;
constexpr uint32_t kWiDefault = 0x00000000u;
constexpr uint32_t kWiCaRenderServer = 0x10000000u;
constexpr uint32_t kWiAudioClient = 0x20000000u;
constexpr uint32_t kWiFrameCompositor = 0x90000000u;

TEST(SwitchUiCriticalTg, MatchesExpectedThreadGroupNames)
{
    EXPECT_TRUE(switch_ui_critical_tg_name("backboardd"));
    EXPECT_TRUE(switch_ui_critical_tg_name("com.apple.backboardd"));
    EXPECT_TRUE(switch_ui_critical_tg_name("SpringBoard"));
    EXPECT_TRUE(switch_ui_critical_tg_name("com.apple.SpringBoard"));

    EXPECT_FALSE(switch_ui_critical_tg_name(nullptr));
    EXPECT_FALSE(switch_ui_critical_tg_name(""));
    EXPECT_FALSE(switch_ui_critical_tg_name("backboardd-helper"));
    EXPECT_FALSE(switch_ui_critical_tg_name("SpringBoardServices"));
    EXPECT_FALSE(switch_ui_critical_tg_name("mediaserverd"));
    EXPECT_FALSE(switch_ui_critical_tg_name("com.apple.WebKit.WebContent"));
}

// The shell and the render server by their paths on the sealed system volume.
TEST(SwitchUiCriticalTg, RecognisesTheShellAndTheRenderServerByTheirSystemPaths)
{
    bool byName = true;
    EXPECT_EQ(switch_ui_exec_kind("/usr/libexec/backboardd", &byName), SWITCH_UI_EXEC_RENDER_SERVER);
    EXPECT_FALSE(byName);
    byName = true;
    EXPECT_EQ(switch_ui_exec_kind("/System/Library/CoreServices/SpringBoard.app/SpringBoard", &byName),
              SWITCH_UI_EXEC_SHELL);
    EXPECT_FALSE(byName);
    EXPECT_TRUE(switch_ui_critical_exec_path("/usr/libexec/backboardd"));
    EXPECT_TRUE(switch_ui_critical_exec_path("/System/Library/CoreServices/SpringBoard.app/SpringBoard"));
    EXPECT_TRUE(switch_ui_shell_exec_path("/System/Library/CoreServices/SpringBoard.app/SpringBoard"));
    EXPECT_FALSE(switch_ui_shell_exec_path("/usr/libexec/backboardd"));
}

// A path that is not the system one and a name that matches: still the shell or the render server, as before the paths
// were asked, and said to be by name so the kernel logs the path it saw. The mark must not hang on a guessed string.
TEST(SwitchUiCriticalTg, AMatchingNameOnAnotherPathIsStillRecognisedAndSaidToBeByName)
{
    for (const char *path :
         {"SpringBoard", "/private/preboot/Cryptexes/OS/System/Library/CoreServices/SpringBoard.app/SpringBoard",
          "/private/var/containers/Bundle/Application/X/SpringBoard.app/SpringBoard"}) {
        bool byName = false;
        EXPECT_EQ(switch_ui_exec_kind(path, &byName), SWITCH_UI_EXEC_SHELL) << path;
        EXPECT_TRUE(byName) << path;
        EXPECT_TRUE(switch_ui_critical_exec_path(path)) << path;
        EXPECT_TRUE(switch_ui_shell_exec_path(path)) << path;
    }
    for (const char *path : {"backboardd", "/private/preboot/Cryptexes/OS/usr/libexec/backboardd"}) {
        bool byName = false;
        EXPECT_EQ(switch_ui_exec_kind(path, &byName), SWITCH_UI_EXEC_RENDER_SERVER) << path;
        EXPECT_TRUE(byName) << path;
        EXPECT_TRUE(switch_ui_critical_exec_path(path)) << path;
        EXPECT_FALSE(switch_ui_shell_exec_path(path)) << path;
    }
    bool byName = true;
    EXPECT_EQ(switch_ui_exec_kind("/sbin/launchd", &byName), SWITCH_UI_EXEC_NONE);
    EXPECT_FALSE(byName) << "nothing matched, so nothing to log";
}

// The kernel keeps the kinds it has noted and asks this with what it had before: one line per kind per boot.
TEST(SwitchUiCriticalTg, AMatchByNameIsLoggedOncePerKindPerBoot)
{
    uint32_t noted = 0;
    unsigned lines = 0;
    for (const enum switch_ui_exec kind : {SWITCH_UI_EXEC_SHELL, SWITCH_UI_EXEC_RENDER_SERVER, SWITCH_UI_EXEC_SHELL,
                                           SWITCH_UI_EXEC_SHELL, SWITCH_UI_EXEC_RENDER_SERVER}) {
        const uint32_t before = noted;
        noted |= SWITCH_UI_EXEC_BIT(kind);
        lines += switch_ui_exec_first_by_name(before, kind);
    }
    EXPECT_EQ(lines, 2u) << "SpringBoard once and backboardd once, however often they respawn";
    EXPECT_FALSE(switch_ui_exec_first_by_name(0, SWITCH_UI_EXEC_NONE));
}

TEST(SwitchUiCriticalTg, OtherExecutablesAreNeither)
{
    EXPECT_FALSE(switch_ui_critical_exec_path(nullptr));
    EXPECT_FALSE(switch_ui_critical_exec_path(""));
    EXPECT_FALSE(switch_ui_critical_exec_path("/usr/libexec/backboardd/"));
    EXPECT_FALSE(switch_ui_critical_exec_path("/usr/libexec/backboardd_helper"));
    EXPECT_FALSE(switch_ui_critical_exec_path("/sbin/launchd"));
    EXPECT_FALSE(switch_ui_critical_exec_path("/Applications/MobileSafari.app/MobileSafari"));
}

TEST(SwitchUiCriticalTg, MatchesRenderAndCompositorWorkIntervalTypes)
{
    EXPECT_TRUE(
        switch_ui_critical_wi_type(kWiCaRenderServer | 0x3u, kWiTypeMask, kWiCaRenderServer, kWiFrameCompositor));
    EXPECT_TRUE(
        switch_ui_critical_wi_type(kWiFrameCompositor | 0x7u, kWiTypeMask, kWiCaRenderServer, kWiFrameCompositor));
    EXPECT_FALSE(switch_ui_critical_wi_type(kWiDefault | 0x1u, kWiTypeMask, kWiCaRenderServer, kWiFrameCompositor));
    EXPECT_FALSE(switch_ui_critical_wi_type(kWiAudioClient | 0x1u, kWiTypeMask, kWiCaRenderServer, kWiFrameCompositor));
}

TEST(SwitchUiCriticalTg, PromotionPreservesExclusiveFlagInvariants)
{
    EXPECT_EQ(switch_ui_critical_promote_flags(kTgDefault, kTgExclusiveMask, kTgDefault, kTgCritical, kTgStrictTimers),
              kTgCritical | kTgStrictTimers);
    EXPECT_EQ(switch_ui_critical_promote_flags(kTgCritical, kTgExclusiveMask, kTgDefault, kTgCritical, kTgStrictTimers),
              kTgStrictTimers);
    for (const uint32_t existing : {kTgEfficient, kTgApplication, kTgBestEffort}) {
        const uint32_t added =
            switch_ui_critical_promote_flags(existing, kTgExclusiveMask, kTgDefault, kTgCritical, kTgStrictTimers);
        EXPECT_EQ(added, kTgStrictTimers);
        const uint32_t merged = existing | added;
        EXPECT_EQ(__builtin_popcount(merged & kTgExclusiveMask), 1);
        EXPECT_NE(merged & kTgStrictTimers, 0u);
    }
}

TEST(SwitchUiCriticalTg, CriticalInteractivityFloorProtectsUiBucketsOnly)
{
    constexpr int kFg = 1;
    constexpr int kIn = 2;
    constexpr int kDf = 3;
    constexpr int kUt = 4;
    constexpr int kBg = 5;
    constexpr uint8_t kPri = 8;

    for (const uint32_t flags : {kTgDefault, kTgEfficient, kTgApplication, kTgBestEffort, kTgStrictTimers}) {
        for (const int bucket : {kFg, kIn, kDf, kUt, kBg}) {
            EXPECT_EQ(switch_ui_critical_interactivity_floor(flags, kTgCritical, bucket, kFg, kIn, kDf, kPri, 0), 0u);
            EXPECT_EQ(switch_ui_critical_interactivity_floor(flags, kTgCritical, bucket, kFg, kIn, kDf, kPri, 5), 5u);
        }
    }

    const uint32_t critical = kTgCritical | kTgStrictTimers;
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kFg, kFg, kIn, kDf, kPri, 0), 16u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kIn, kFg, kIn, kDf, kPri, 4), 16u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kDf, kFg, kIn, kDf, kPri, 0), 8u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kDf, kFg, kIn, kDf, kPri, 12), 12u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kUt, kFg, kIn, kDf, kPri, 0), 0u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kBg, kFg, kIn, kDf, kPri, 0), 0u);
    EXPECT_EQ(switch_ui_critical_interactivity_floor(critical, kTgCritical, kFg, kFg, kIn, kDf, 200, 0), 255u);
}

TEST(SwitchUiCriticalTg, ClutchAgeoutLoadCapsInteractivityDeltaUnderBootStorm)
{
    EXPECT_EQ(switch_sched_clutch_ageout_load(-3, 4), 0);
    EXPECT_EQ(switch_sched_clutch_ageout_load(0, 4), 0);
    EXPECT_EQ(switch_sched_clutch_ageout_load(1, 4), 1);
    EXPECT_EQ(switch_sched_clutch_ageout_load(8, 4), 8);
    EXPECT_EQ(switch_sched_clutch_ageout_load(95, 4), 8);
    EXPECT_EQ(switch_sched_clutch_ageout_load(95, 0), 2);

    // DF: 75 ms pending delta + 6 ms quantum; 95 boot buckets would stretch to 645 ms uncapped.
    EXPECT_EQ(switch_sched_clutch_interactivity_delta(75000, 6000, 1, 4), 81000u);
    EXPECT_EQ(switch_sched_clutch_interactivity_delta(75000, 6000, 8, 4), 123000u);
    EXPECT_EQ(switch_sched_clutch_interactivity_delta(75000, 6000, 95, 4), 123000u);
    EXPECT_LE(switch_sched_clutch_interactivity_delta(75000, 6000, 95, 4), 200000u);
}

TEST(SwitchUiCriticalTg, FgInteractiveBurstProtectsShortWakeupsAndExpiresOnHogs)
{
    constexpr int kFixpri = 0;
    constexpr int kFg = 1;
    constexpr int kIn = 2;
    constexpr int kDf = 3;
    constexpr int kUt = 4;
    constexpr int kBg = 5;
    constexpr uint64_t kFgQuantum = 192000u;  // 10 ms at 19.2 MHz

    EXPECT_TRUE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 0u, kFgQuantum));
    EXPECT_TRUE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 136320u, kFgQuantum));  // 7.1 ms frame
    EXPECT_TRUE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, kFgQuantum, kFgQuantum));
    EXPECT_TRUE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 2u * kFgQuantum - 1u, kFgQuantum));

    EXPECT_FALSE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 2u * kFgQuantum, kFgQuantum));
    EXPECT_FALSE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 10u * kFgQuantum, kFgQuantum));

    for (const int other : {kFixpri, kIn, kDf, kUt, kBg}) {
        EXPECT_FALSE(switch_sched_clutch_fg_interactive_burst(other, kFg, 0u, kFgQuantum));
    }

    EXPECT_FALSE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, 0u, 0u));
    EXPECT_TRUE(switch_sched_clutch_fg_interactive_burst(kFg, kFg, UINT64_MAX - 1u, (UINT64_MAX / 2u) + 1u));
}

TEST(SwitchUiCriticalTg, BothXnuTreesWireThreadGroupWorkIntervalAndExecHooks)
{
    for (const char *tree : {"../xnu-10063.141.1", "../xnu-12377.121.6"}) {
        SCOPED_TRACE(tree);
        const std::string tg = SourceText(std::string(tree) + "/osfmk/kern/thread_group.c");
        const CodeText mark(Block(tg, "thread_group_mark_ui_critical("));
        EXPECT_TRUE(mark.has("switch_ui_critical_promote_flags("));
        EXPECT_TRUE(mark.has("THREAD_GROUP_FLAGS_CRITICAL"));
        EXPECT_TRUE(mark.has("THREAD_GROUP_FLAGS_STRICT_TIMERS"));
        EXPECT_TRUE(mark.has("machine_thread_group_flags_update(tg, tg->tg_flags)"));

        const CodeText setName(Block(tg, "thread_group_set_name("));
        EXPECT_TRUE(setName.has("switch_ui_critical_tg_name(name)"));
        EXPECT_TRUE(setName.has("thread_group_mark_ui_critical(tg)"));

        const std::string wi = SourceText(std::string(tree) + "/osfmk/kern/work_interval.c");
        const CodeText wiCreate(Block(wi, "kern_work_interval_create("));
        EXPECT_TRUE(wiCreate.has("switch_ui_critical_wi_type("));
        EXPECT_TRUE(wiCreate.has("THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS"));
        EXPECT_TRUE(wiCreate.has("thread_group_get_home_group(thread)"));

        const std::string exec = SourceText(std::string(tree) + "/bsd/kern/kern_exec.c");
        EXPECT_TRUE(CodeText(exec).has("switch_ui_critical_exec_path("));
        EXPECT_TRUE(CodeText(exec).has("switch_task_mark_ui_critical("));
        // The boot's wait window opens on this hint when backboardd or SpringBoard execs: without it the window never
        // opens, silently.
        EXPECT_TRUE(CodeText(exec).has("if (switch_ui_critical_exec_path(path)) {"));
        EXPECT_TRUE(CodeText(exec).has("switch_perf_hint(6);"));
        // Every exec hands its path to the note, which logs a match by name once per kind and nothing else.
        EXPECT_TRUE(CodeText(exec).has("switch_ui_exec_note(imgp->ip_strings + strlen(EXECUTABLE_KEY));"));
        const CodeText note(Block(tg, "switch_ui_exec_note(const char *path)"));
        EXPECT_TRUE(note.has("switch_ui_exec_kind(path, &by_name)"));
        EXPECT_TRUE(note.has(
            "switch_ui_exec_first_by_name(os_atomic_or_orig(&noted, SWITCH_UI_EXEC_BIT(kind), relaxed), kind)"));
        EXPECT_TRUE(note.has("os_log_error("));

        const std::string clutch = SourceText(std::string(tree) + "/osfmk/kern/sched_clutch.c");
        EXPECT_TRUE(CodeText(clutch).has("#include <switch/ui_critical_tg.h>"));
        EXPECT_NE(clutch.find("switch_sched_clutch_interactivity_delta("), std::string::npos);
        EXPECT_NE(clutch.find("switch_ui_critical_interactivity_floor("), std::string::npos);
        EXPECT_NE(clutch.find("switch_sched_clutch_fg_interactive_burst("), std::string::npos);
        const CodeText dispatch(Block(clutch, "const struct sched_dispatch_table sched_clutch_dispatch ="));
        EXPECT_TRUE(dispatch.has("sched_clutch_compute_timeshare_priority"));
        EXPECT_TRUE(dispatch.has("sched_clutch_can_update_priority"));
        EXPECT_TRUE(dispatch.has("sched_clutch_update_priority"));
        const size_t first_ageout = clutch.find("switch_sched_clutch_interactivity_delta(");
        EXPECT_NE(clutch.find("switch_sched_clutch_interactivity_delta(", first_ageout + 1), std::string::npos);
    }

    const std::string gov = SourceText("../../drivers/SwitchPower/SwitchPerfGovernor.cpp");
    EXPECT_TRUE(CodeText(gov).has("SCHED_PERFCONTROL_CALLBACKS_VERSION_6"));
    EXPECT_TRUE(CodeText(gov).has(".thread_group_flags_update = threadGroupFlagsUpdate"));
}

}  // namespace
