// SPDX-License-Identifier: BSD-2-Clause-Patent
// <switch/sfi_overlay.h> on the host: who is waited on in a wait window, which class each thread lands in, what share
// each held class keeps, and that both kernels classify through it.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"
#include "switch/sfi_overlay.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

constexpr uint32_t kMaxClass = SWITCH_SFI_CLASS_RUNAWAY_MITIGATION + 1;
constexpr uint64_t kMinWindow = 500;
constexpr int kQos[] = {SWITCH_SFI_QOS_UNSPECIFIED,     SWITCH_SFI_QOS_MAINTENANCE, SWITCH_SFI_QOS_BACKGROUND,
                        SWITCH_SFI_QOS_UTILITY,         SWITCH_SFI_QOS_LEGACY,      SWITCH_SFI_QOS_USER_INITIATED,
                        SWITCH_SFI_QOS_USER_INTERACTIVE};
constexpr int kRoles[] = {SWITCH_SFI_ROLE_UNSPECIFIED, SWITCH_SFI_ROLE_FOREGROUND,      SWITCH_SFI_ROLE_BACKGROUND,
                          SWITCH_SFI_ROLE_CONTROL,     SWITCH_SFI_ROLE_GRAPHICS_SERVER, SWITCH_SFI_ROLE_THROTTLE,
                          SWITCH_SFI_ROLE_NONUI,       SWITCH_SFI_ROLE_DEFAULT,         SWITCH_SFI_ROLE_DARWINBG};
constexpr uint32_t kWindows[] = {SWITCH_WAIT_BOOT, SWITCH_WAIT_LAUNCH, SWITCH_WAIT_TOUCH, SWITCH_WAIT_ALL};

// sfi_thread_classify as Apple wrote it (xnu-12377 osfmk/kern/sfi.c), restated from the source and not from the header.
uint32_t applesClass(const switch_sfi_thread &t)
{
    bool focal = false;
    if (t.qos == SWITCH_SFI_QOS_MAINTENANCE)
        return t.runaway ? SWITCH_SFI_CLASS_RUNAWAY_MITIGATION : SWITCH_SFI_CLASS_MAINTENANCE;
    if (t.darwinbg || t.qos == SWITCH_SFI_QOS_BACKGROUND)
        return t.runaway ? SWITCH_SFI_CLASS_RUNAWAY_MITIGATION : SWITCH_SFI_CLASS_DARWIN_BG;
    if (t.latency_qos != 0 && t.latency_qos - 1 >= 4 && t.latency_qos - 1 <= 5)
        return SWITCH_SFI_CLASS_APP_NAP;
    if (t.fixed || t.role == SWITCH_SFI_ROLE_GRAPHICS_SERVER)
        return SWITCH_SFI_CLASS_OPTED_OUT;
    if (t.role == SWITCH_SFI_ROLE_CONTROL || t.role == SWITCH_SFI_ROLE_FOREGROUND)
        focal = true;
    else if (t.role == SWITCH_SFI_ROLE_BACKGROUND || t.role == SWITCH_SFI_ROLE_DEFAULT ||
             t.role == SWITCH_SFI_ROLE_UNSPECIFIED)
        focal = t.coalition_focal;
    if (t.managed && (t.qos == SWITCH_SFI_QOS_UNSPECIFIED || t.qos == SWITCH_SFI_QOS_LEGACY ||
                      t.qos == SWITCH_SFI_QOS_USER_INITIATED))
        return focal ? SWITCH_SFI_CLASS_MANAGED_FOCAL : SWITCH_SFI_CLASS_MANAGED_NONFOCAL;
    if (t.qos == SWITCH_SFI_QOS_UTILITY)
        return SWITCH_SFI_CLASS_UTILITY;
    if (t.qos == SWITCH_SFI_QOS_USER_INTERACTIVE)
        return focal ? SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL : SWITCH_SFI_CLASS_USER_INTERACTIVE_NONFOCAL;
    if (t.qos == SWITCH_SFI_QOS_USER_INITIATED)
        return focal ? SWITCH_SFI_CLASS_USER_INITIATED_FOCAL : SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL;
    if (t.qos == SWITCH_SFI_QOS_LEGACY)
        return focal ? SWITCH_SFI_CLASS_LEGACY_FOCAL : SWITCH_SFI_CLASS_LEGACY_NONFOCAL;
    return focal ? SWITCH_SFI_CLASS_DEFAULT_FOCAL : SWITCH_SFI_CLASS_DEFAULT_NONFOCAL;
}

// Every thread the inputs can describe, the marks of a wait window included.
std::vector<switch_sfi_thread> everyThread()
{
    std::vector<switch_sfi_thread> out;
    for (const int role : kRoles)
        for (const int qos : kQos)
            for (const int latency : {0, 1, 5, 6})
                for (unsigned bits = 0; bits < 1024; ++bits)
                    out.push_back({role, qos, latency, (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0,
                                   (bits & 8) != 0, (bits & 16) != 0, (bits & 32) != 0, (bits & 64) != 0,
                                   (bits & 128) != 0, (bits & 256) != 0, (bits & 512) != 0});
    return out;
}

bool held(uint32_t classId)
{
    return switch_sfi_wait_offtime(classId) != 0;
}

switch_sfi_thread daemon(int qos)
{
    switch_sfi_thread t = {};
    t.role = SWITCH_SFI_ROLE_UNSPECIFIED;
    t.qos = qos;
    return t;
}

uint64_t offtimeOf(const switch_sfi_thread &t, uint32_t windows)
{
    return switch_sfi_wait_offtime(switch_sfi_class(&t, windows));
}

TEST(SwitchSfiOverlay, WithNoWindowOpenEveryThreadGetsApplesClass)
{
    for (const switch_sfi_thread &t : everyThread())
        ASSERT_EQ(switch_sfi_class(&t, 0), applesClass(t))
            << "role " << t.role << " qos " << t.qos << " latency " << t.latency_qos;
}

// In a window a thread that is not waited on keeps Apple's class, with one change: default work that was asked for
// leaves the two default classes, the only ones of Apple's it could be in, for the user-initiated one.
TEST(SwitchSfiOverlay, AThreadThatIsNotWaitedOnKeepsApplesClassInAWindowUnlessItsDefaultWorkWasAskedFor)
{
    unsigned moved = 0;
    for (const uint32_t windows : kWindows) {
        for (const switch_sfi_thread &t : everyThread()) {
            if (switch_sfi_waited(&t, windows))
                continue;
            const uint32_t apples = applesClass(t);
            const bool defaults =
                apples == SWITCH_SFI_CLASS_DEFAULT_NONFOCAL || apples == SWITCH_SFI_CLASS_LEGACY_NONFOCAL;
            if (defaults && switch_sfi_default_asked(&t)) {
                ++moved;
                ASSERT_EQ(switch_sfi_class(&t, windows), unsigned{SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL})
                    << "role " << t.role << " qos " << t.qos;
            } else {
                ASSERT_EQ(switch_sfi_class(&t, windows), apples) << "role " << t.role << " qos " << t.qos;
            }
        }
    }
    EXPECT_GT(moved, 0u);
}

TEST(SwitchSfiOverlay, AProcessRunningBoardHoldsUpKeepsItsDefaultThreadsAndLosesItsUtilityOnes)
{
    // A speech extension checking in: not an app type, so the kernel refused its role and it has none.
    switch_sfi_thread extension = daemon(SWITCH_SFI_QOS_LEGACY);
    extension.supervised = true;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_BOOT), 0u);
    EXPECT_EQ(switch_sfi_class(&extension, 0), unsigned{SWITCH_SFI_CLASS_LEGACY_NONFOCAL})
        << "Apple's outside a window";
    extension.qos = SWITCH_SFI_QOS_UNSPECIFIED;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_TOUCH), 0u);
    // A widget extension off screen: RunningBoard's role caps it at default QoS.
    extension.role = SWITCH_SFI_ROLE_NONUI;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_TOUCH), 0u);
    extension.qos = SWITCH_SFI_QOS_UTILITY;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_TOUCH), SWITCH_SFI_OFFTIME_UTILITY_USECS);
    extension.qos = SWITCH_SFI_QOS_BACKGROUND;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_TOUCH), SWITCH_SFI_OFFTIME_BG_USECS);
    // Once RunningBoard puts it in the background it is held like anything else there.
    extension.qos = SWITCH_SFI_QOS_LEGACY;
    extension.task_darwinbg = true;
    extension.darwinbg = true;
    EXPECT_EQ(offtimeOf(extension, SWITCH_WAIT_TOUCH), SWITCH_SFI_OFFTIME_BG_USECS);
}

// backboardd's attention server has no QoS class at priority 47. On the build that held every non-focal default thread
// it fell 27 s behind the touch stream.
TEST(SwitchSfiOverlay, AThreadItsOwnerPutAboveDefaultPriorityIsNotDefaultWork)
{
    switch_sfi_thread t = daemon(SWITCH_SFI_QOS_UNSPECIFIED);
    t.above_default = true;
    for (const uint32_t windows : kWindows)
        EXPECT_EQ(offtimeOf(t, windows), 0u);
    EXPECT_EQ(switch_sfi_class(&t, 0), unsigned{SWITCH_SFI_CLASS_DEFAULT_NONFOCAL}) << "Apple's outside a window";
    // The priority of a thread with a QoS class is its class's: nothing to read from it.
    t.qos = SWITCH_SFI_QOS_LEGACY;
    EXPECT_EQ(offtimeOf(t, SWITCH_WAIT_TOUCH), SWITCH_SFI_OFFTIME_DEFAULT_USECS);
    t.qos = SWITCH_SFI_QOS_UTILITY;
    EXPECT_EQ(offtimeOf(t, SWITCH_WAIT_TOUCH), SWITCH_SFI_OFFTIME_UTILITY_USECS);
}

TEST(SwitchSfiOverlay, AWaitedThreadIsNeverHeldWhateverItsQos)
{
    unsigned waited = 0;
    for (const uint32_t windows : kWindows) {
        for (const switch_sfi_thread &t : everyThread()) {
            if (!switch_sfi_waited(&t, windows))
                continue;
            ++waited;
            const uint32_t classId = switch_sfi_class(&t, windows);
            ASSERT_FALSE(held(classId)) << "class " << classId << " role " << t.role << " qos " << t.qos;
            ASSERT_FALSE(switch_sfi_demotes_io(windows, classId)) << "class " << classId;
        }
    }
    EXPECT_GT(waited, 0u);
}

// The cases the captures showed starved at SpringBoard's start: its default, utility and background threads.
TEST(SwitchSfiOverlay, TheShellsLowQosThreadsAreClassedAsFocalDefault)
{
    for (const int qos :
         {SWITCH_SFI_QOS_UNSPECIFIED, SWITCH_SFI_QOS_UTILITY, SWITCH_SFI_QOS_BACKGROUND, SWITCH_SFI_QOS_MAINTENANCE}) {
        switch_sfi_thread t = daemon(qos);
        // Before RunningBoard gives SpringBoard a role its task has none: the mark alone must carry it.
        t.shell = true;
        EXPECT_EQ(switch_sfi_class(&t, SWITCH_WAIT_BOOT), unsigned{SWITCH_SFI_CLASS_DEFAULT_FOCAL}) << qos;
        // A thread that made itself DARWIN_BG in a task that is not.
        t.darwinbg = true;
        EXPECT_EQ(switch_sfi_class(&t, SWITCH_WAIT_BOOT), unsigned{SWITCH_SFI_CLASS_DEFAULT_FOCAL}) << qos;
    }
    switch_sfi_thread app = daemon(SWITCH_SFI_QOS_UTILITY);
    app.role = SWITCH_SFI_ROLE_FOREGROUND;
    EXPECT_EQ(switch_sfi_class(&app, 0), unsigned{SWITCH_SFI_CLASS_UTILITY}) << "Apple's class outside a window";
    EXPECT_EQ(switch_sfi_class(&app, SWITCH_WAIT_TOUCH), unsigned{SWITCH_SFI_CLASS_DEFAULT_FOCAL});
}

TEST(SwitchSfiOverlay, WhoIsWaitedOn)
{
    switch_sfi_thread t = daemon(SWITCH_SFI_QOS_LEGACY);
    EXPECT_FALSE(switch_sfi_waited(&t, SWITCH_WAIT_ALL)) << "a daemon's own default work";
    t.shell = true;
    EXPECT_TRUE(switch_sfi_waited(&t, SWITCH_WAIT_BOOT));
    EXPECT_FALSE(switch_sfi_waited(&t, 0)) << "no one is waited on outside the windows";

    t = daemon(SWITCH_SFI_QOS_UTILITY);
    t.adopted = true;
    EXPECT_TRUE(switch_sfi_waited(&t, SWITCH_WAIT_LAUNCH)) << "a daemon thread on the focal app's thread group";

    // The shell's group is its whole coalition. The wallpaper extension shares SpringBoard's and is darwinbg in most
    // captures; an accessory service shares backboardd's. A member RunningBoard has put aside is not the shell.
    for (const int role : kRoles) {
        t = daemon(SWITCH_SFI_QOS_LEGACY);
        t.role = role;
        t.shell = true;
        const bool aside =
            role == SWITCH_SFI_ROLE_THROTTLE || role == SWITCH_SFI_ROLE_NONUI || role == SWITCH_SFI_ROLE_DARWINBG;
        EXPECT_EQ(switch_sfi_waited(&t, SWITCH_WAIT_BOOT), !aside) << role;
        t.task_darwinbg = true;
        t.darwinbg = true;
        EXPECT_EQ(switch_sfi_waited(&t, SWITCH_WAIT_BOOT), role == SWITCH_SFI_ROLE_FOREGROUND ||
                                                               role == SWITCH_SFI_ROLE_CONTROL ||
                                                               role == SWITCH_SFI_ROLE_GRAPHICS_SERVER)
            << role;
    }
    t = daemon(SWITCH_SFI_QOS_BACKGROUND);
    t.shell = true;
    t.task_darwinbg = true;
    t.darwinbg = true;
    EXPECT_EQ(switch_sfi_class(&t, SWITCH_WAIT_BOOT), unsigned{SWITCH_SFI_CLASS_DARWIN_BG});

    for (const int role : {SWITCH_SFI_ROLE_FOREGROUND, SWITCH_SFI_ROLE_CONTROL, SWITCH_SFI_ROLE_GRAPHICS_SERVER}) {
        t = daemon(SWITCH_SFI_QOS_BACKGROUND);
        t.role = role;
        EXPECT_TRUE(switch_sfi_waited(&t, SWITCH_WAIT_TOUCH)) << role;
    }
    // An extension or service in the focal app's coalition, unless RunningBoard says it is off screen or throttled.
    for (const int role : kRoles) {
        t = daemon(SWITCH_SFI_QOS_LEGACY);
        t.role = role;
        t.coalition_focal = true;
        const bool apples =
            role != SWITCH_SFI_ROLE_THROTTLE && role != SWITCH_SFI_ROLE_NONUI && role != SWITCH_SFI_ROLE_DARWINBG;
        EXPECT_EQ(switch_sfi_waited(&t, SWITCH_WAIT_TOUCH), apples) << role;
    }
}

TEST(SwitchSfiOverlay, OtherTasksDefaultAndBelowIsHeldAndWorkAskedForAtHigherQosIsNot)
{
    for (const uint32_t windows : kWindows) {
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_UNSPECIFIED), windows), SWITCH_SFI_OFFTIME_DEFAULT_USECS);
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_LEGACY), windows), SWITCH_SFI_OFFTIME_DEFAULT_USECS);
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_UTILITY), windows), SWITCH_SFI_OFFTIME_UTILITY_USECS);
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_BACKGROUND), windows), SWITCH_SFI_OFFTIME_BG_USECS);
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_MAINTENANCE), windows), SWITCH_SFI_OFFTIME_BG_USECS);
        // A request from a user-facing thread arrives at its QoS: the daemon thread serving it is left alone.
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_USER_INITIATED), windows), 0u);
        EXPECT_EQ(offtimeOf(daemon(SWITCH_SFI_QOS_USER_INTERACTIVE), windows), 0u);
    }
    // A fixed-priority or realtime thread is never held, in any task.
    switch_sfi_thread audio = daemon(SWITCH_SFI_QOS_UNSPECIFIED);
    audio.fixed = true;
    EXPECT_EQ(switch_sfi_class(&audio, SWITCH_WAIT_TOUCH), unsigned{SWITCH_SFI_CLASS_OPTED_OUT});
}

TEST(SwitchSfiOverlay, FocalKernelAndOptedOutClassesAreNeverHeld)
{
    for (const uint32_t classId :
         {SWITCH_SFI_CLASS_UNSPECIFIED, SWITCH_SFI_CLASS_KERNEL, SWITCH_SFI_CLASS_OPTED_OUT,
          SWITCH_SFI_CLASS_MANAGED_FOCAL, SWITCH_SFI_CLASS_DEFAULT_FOCAL, SWITCH_SFI_CLASS_LEGACY_FOCAL,
          SWITCH_SFI_CLASS_USER_INITIATED_FOCAL, SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL,
          SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL, SWITCH_SFI_CLASS_USER_INTERACTIVE_NONFOCAL}) {
        EXPECT_EQ(switch_sfi_wait_offtime(classId), 0u) << classId;
    }
}

TEST(SwitchSfiOverlay, NoClassIsOffForAWholeRefreshPeriodAndEachKeepsItsShare)
{
    for (uint32_t i = 0; i < kMaxClass; ++i) {
        const uint64_t off = switch_sfi_wait_offtime(i);
        EXPECT_LT(off, SWITCH_SFI_REFRESH_USECS) << "class " << i;
        EXPECT_GE((SWITCH_SFI_WINDOW_USECS - off) * 3, SWITCH_SFI_WINDOW_USECS) << "class " << i;
        // No held class comes back before the default classes do: until then the waited task has the cores.
        if (off != 0)
            EXPECT_GE(off, SWITCH_SFI_OFFTIME_DEFAULT_USECS) << "class " << i;
    }
    const auto keptPermille = [](uint64_t off) {
        return (SWITCH_SFI_WINDOW_USECS - off) * 1000 / SWITCH_SFI_WINDOW_USECS;
    };
    EXPECT_EQ(keptPermille(SWITCH_SFI_OFFTIME_DEFAULT_USECS), 807u);
    EXPECT_EQ(keptPermille(SWITCH_SFI_OFFTIME_UTILITY_USECS), 750u);
    EXPECT_EQ(keptPermille(SWITCH_SFI_OFFTIME_BG_USECS), 692u);
}

TEST(SwitchSfiOverlay, DiskTiersDropInTheLaunchAndTouchWindowsOnlyAndNeverForDefaultWork)
{
    for (uint32_t i = 0; i < kMaxClass; ++i) {
        EXPECT_FALSE(switch_sfi_demotes_io(0, i)) << i;
        EXPECT_FALSE(switch_sfi_demotes_io(SWITCH_WAIT_BOOT, i))
            << "the boot window leaves disk tiers alone, class " << i;
        if (switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, i))
            EXPECT_TRUE(held(i)) << "only a class whose CPU is held, class " << i;
        EXPECT_EQ(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, i), switch_sfi_demotes_io(SWITCH_WAIT_LAUNCH, i)) << i;
        EXPECT_EQ(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, i), switch_sfi_demotes_io(SWITCH_WAIT_ALL, i)) << i;
    }
    EXPECT_TRUE(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, SWITCH_SFI_CLASS_UTILITY));
    EXPECT_TRUE(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, SWITCH_SFI_CLASS_DARWIN_BG));
    EXPECT_FALSE(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, SWITCH_SFI_CLASS_DEFAULT_NONFOCAL));
    EXPECT_FALSE(switch_sfi_demotes_io(SWITCH_WAIT_TOUCH, SWITCH_SFI_CLASS_LEGACY_NONFOCAL));
}

// The whole demotion rule, over every input: the SD driver's queue asks it directly, so nothing its other caller checks
// first may be left out. A tier a waiter raised (thread_switch's lock kick) is one of those.
TEST(SwitchSfiOverlay, DiskDemotionIsRefusedForARaisedTierAPromotionAFixedThreadAndATaskOnItsWayOut)
{
    unsigned demoted = 0;
    for (const uint32_t windows : {0u, unsigned{SWITCH_WAIT_BOOT}, unsigned{SWITCH_WAIT_LAUNCH},
                                   unsigned{SWITCH_WAIT_TOUCH}, unsigned{SWITCH_WAIT_ALL}}) {
        for (uint32_t classId = 0; classId < kMaxClass; ++classId) {
            for (unsigned bits = 0; bits < 16; ++bits) {
                const switch_sfi_io io = {classId, (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0};
                const bool expected = bits == 0 && switch_sfi_demotes_io(windows, classId);
                ASSERT_EQ(switch_sfi_demote_io(windows, &io), expected)
                    << "windows " << windows << " class " << classId << " bits " << bits;
                demoted += expected;
            }
        }
    }
    EXPECT_GT(demoted, 0u);
    switch_sfi_io utility = {SWITCH_SFI_CLASS_UTILITY, false, false, false, false};
    EXPECT_TRUE(switch_sfi_demote_io(SWITCH_WAIT_TOUCH, &utility));
    utility.tier_raised = true;
    EXPECT_FALSE(switch_sfi_demote_io(SWITCH_WAIT_TOUCH, &utility));
}

TEST(SwitchSfiOverlay, SdQueueDemotionCoversLowpriBootBandTasksWithoutBlockingPromotions)
{
    for (const uint32_t windows : {0u, unsigned{SWITCH_WAIT_BOOT}, unsigned{SWITCH_WAIT_LAUNCH},
                                   unsigned{SWITCH_WAIT_TOUCH}, unsigned{SWITCH_WAIT_ALL}}) {
        for (uint32_t classId = 0; classId < kMaxClass; ++classId) {
            for (const bool lowpri : {false, true}) {
                for (unsigned bits = 0; bits < 16; ++bits) {
                    const switch_sfi_io io = {classId, (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0,
                                              (bits & 8) != 0};
                    const bool expected = bits == 0 && (lowpri || switch_sfi_demotes_io(windows, classId));
                    ASSERT_EQ(switch_sd_demote_io(windows, lowpri, &io), expected)
                        << "windows " << windows << " class " << classId << " lowpri " << lowpri << " bits " << bits;
                }
            }
        }
    }
    const switch_sfi_io bg = {SWITCH_SFI_CLASS_DEFAULT_NONFOCAL, false, false, false, false};
    EXPECT_FALSE(switch_sfi_demote_io(SWITCH_WAIT_BOOT, &bg));
    EXPECT_TRUE(switch_sd_demote_io(SWITCH_WAIT_BOOT, true, &bg));
    EXPECT_FALSE(switch_sd_demote_io(SWITCH_WAIT_BOOT, false, &bg));
}

TEST(SwitchSfiOverlay, AThreadIsAdoptedOnlyOnAnotherGroupThatIsMarkedOrFocal)
{
    for (unsigned bits = 0; bits < 8; ++bits) {
        const bool home = (bits & 1) != 0, marked = (bits & 2) != 0, focal = (bits & 4) != 0;
        EXPECT_EQ(switch_sfi_group_adopted(home, marked, focal), !home && (marked || focal)) << bits;
    }
    EXPECT_FALSE(switch_sfi_group_adopted(true, true, true)) << "its own group, however marked, is not an adoption";
    EXPECT_FALSE(switch_sfi_group_adopted(false, false, false)) << "a daemon's request to another daemon";
}

TEST(SwitchSfiOverlay, ComposePassthroughWhenNoWindowIsOpen)
{
    uint64_t ext[kMaxClass] = {};
    uint64_t eff[kMaxClass] = {};
    uint64_t effWindow = 0;

    ext[SWITCH_SFI_CLASS_DARWIN_BG] = 12000;
    ext[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL] = 4000;
    switch_sfi_compose(ext, kMaxClass, 30000, false, kMinWindow, &effWindow, eff);

    EXPECT_EQ(effWindow, 30000u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_DARWIN_BG], 12000u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL], 4000u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_MANAGED_NONFOCAL], 0u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_DEFAULT_NONFOCAL], 0u);
}

TEST(SwitchSfiOverlay, PreWindowExternalOfftimeDoesNotLeakIntoAWaitWindow)
{
    uint64_t ext[kMaxClass] = {};
    uint64_t eff[kMaxClass] = {};
    uint64_t effWindow = 0;

    ext[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL] = 8000;
    switch_sfi_compose(ext, kMaxClass, 0, true, kMinWindow, &effWindow, eff);

    EXPECT_EQ(effWindow, SWITCH_SFI_WINDOW_USECS);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL], 0u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL], 0u);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_DEFAULT_NONFOCAL], SWITCH_SFI_OFFTIME_DEFAULT_USECS);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_MANAGED_NONFOCAL], SWITCH_SFI_OFFTIME_DEFAULT_USECS);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_UTILITY], SWITCH_SFI_OFFTIME_UTILITY_USECS);
    EXPECT_EQ(eff[SWITCH_SFI_CLASS_DARWIN_BG], SWITCH_SFI_OFFTIME_BG_USECS);
}

TEST(SwitchSfiOverlay, CoexistenceScalesIntoExternalWindowAndPreservesInvariant)
{
    uint64_t ext[kMaxClass] = {};
    uint64_t eff[kMaxClass] = {};
    uint64_t effWindow = 0;

    for (const uint64_t extWindow : {500ULL, 1000ULL, 10000ULL, 15000ULL, 20000ULL, 50000ULL, 100000ULL}) {
        ext[SWITCH_SFI_CLASS_DARWIN_BG] = extWindow > 2000 ? extWindow - 1000 : 0;
        ext[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL] = extWindow > 5000 ? 2000 : 0;
        switch_sfi_compose(ext, kMaxClass, extWindow, true, kMinWindow, &effWindow, eff);
        EXPECT_EQ(effWindow, extWindow);
        EXPECT_EQ(eff[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL], ext[SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL]);
        for (uint32_t i = 0; i < kMaxClass; ++i) {
            if (eff[i] != 0) {
                EXPECT_LT(eff[i], effWindow) << "class " << i << " window " << extWindow;
                EXPECT_GE(eff[i], ext[i]) << "class " << i << " window " << extWindow;
            }
        }
    }
}

TEST(SwitchSfiOverlay, BothKernelsClassifyThroughTheHeaderAndGuardPromotions)
{
    for (const char *tree : {"xnu-10063.141.1", "xnu-12377.121.6"}) {
        const std::string base = std::string("../") + tree + "/osfmk/kern/";
        const std::string sfiC = SourceText(base + "sfi.c");
        const std::string sfiH = SourceText(base + "sfi.h");
        const std::string tpC = SourceText(base + "thread_policy.c");
        const std::string spC = SourceText(base + "sched_prim.c");
        const std::string tgC = SourceText(base + "thread_group.c");

        EXPECT_THAT(sfiH, HasSubstr("void switch_sfi_set_windows(uint32_t windows);")) << tree;
        EXPECT_THAT(sfiH, HasSubstr("bool switch_sfi_should_demote_io(void *thread);")) << tree;
        EXPECT_THAT(sfiH, HasSubstr("bool switch_sd_should_demote_io(void *thread);")) << tree;
        EXPECT_THAT(sfiC, HasSubstr("static_assert(SWITCH_SFI_QOS_UTILITY == THREAD_QOS_UTILITY")) << tree;
        EXPECT_THAT(sfiC, HasSubstr("static_assert(SWITCH_SFI_ROLE_NONUI == TASK_NONUI_APPLICATION")) << tree;

        // A promoted thread is opted out before anything else is asked, and the class comes from the header alone:
        // no case of Apple's own order is left in the function to return a waited thread's utility class first.
        const std::string classify = Body(sfiC, "\nsfi_thread_classify(");
        ASSERT_FALSE(classify.empty()) << tree;
        EXPECT_THAT(classify, HasSubstr("thread->kern_promotion_schedpri != 0")) << tree;
        EXPECT_THAT(classify, HasSubstr("thread->user_promotion_basepri > MAXPRI_THROTTLE")) << tree;
        EXPECT_THAT(classify, HasSubstr("TH_SFLAG_PROMOTE_REASON_MASK")) << tree;
        EXPECT_THAT(classify, HasSubstr("thep_promote_above_task")) << tree;
        EXPECT_LT(classify.find("user_promotion_basepri > MAXPRI_THROTTLE"), classify.find("switch_sfi_class("))
            << tree;
        EXPECT_THAT(classify, HasSubstr("switch_thread_group_waited(thread, &t.shell, &t.adopted);")) << tree;
        EXPECT_THAT(classify,
                    HasSubstr("t.task_darwinbg = proc_get_effective_task_policy(task, TASK_POLICY_DARWIN_BG)"))
            << tree;
        EXPECT_THAT(classify, HasSubstr("t.supervised = switch_memorystatus_managed_unsafe(get_bsdtask_info(task));"))
            << tree;
        EXPECT_THAT(classify, HasSubstr("t.above_default = thread->base_pri > BASEPRI_DEFAULT;")) << tree;
        const std::string managed = Body(SourceText(std::string("../") + tree + "/bsd/kern/kern_memorystatus_notify.c"),
                                         "\nswitch_memorystatus_managed_unsafe(");
        ASSERT_FALSE(managed.empty()) << tree;
        EXPECT_THAT(managed, HasSubstr("p != PROC_NULL && (p->p_memstat_state & P_MEMSTAT_MANAGED) != 0")) << tree;
        EXPECT_THAT(classify, HasSubstr("return (sfi_class_id_t)switch_sfi_class(&t, windows);")) << tree;
        EXPECT_THAT(classify, Not(HasSubstr("return SFI_CLASS_UTILITY"))) << tree;
        EXPECT_THAT(classify, Not(HasSubstr("return SFI_CLASS_DARWIN_BG"))) << tree;

        const std::string waited = Body(tgC, "\nswitch_thread_group_waited(");
        ASSERT_FALSE(waited.empty()) << tree;
        EXPECT_THAT(waited, HasSubstr("thread_group_get_home_group(thread)")) << tree;
        EXPECT_THAT(waited,
                    HasSubstr("switch_sfi_group_adopted(tg == home, os_atomic_load(&tg->tg_switch_ui, relaxed),"))
            << tree;
        EXPECT_THAT(waited, HasSubstr("(tg->tg_flags & THREAD_GROUP_FLAGS_UI_APP) != 0")) << tree;
        // The shell's mark does not depend on THREAD_GROUP_FLAGS_CRITICAL, which an Application group cannot take.
        const std::string mark = Body(tgC, "\nthread_group_mark_ui_critical(");
        ASSERT_FALSE(mark.empty()) << tree;
        EXPECT_LT(mark.find("tg_switch_ui, true"), mark.find("switch_ui_critical_promote_flags(")) << tree;

        const std::string setWindows = Body(sfiC, "\nswitch_sfi_set_windows(");
        ASSERT_FALSE(setWindows.empty()) << tree;
        EXPECT_LT(setWindows.find("simple_unlock(&sfi_lock);"), setWindows.find("sfi_wakeup_classes_unlocked("))
            << tree;

        const std::string demoteIo = Body(sfiC, "\nswitch_sfi_should_demote_io(");
        ASSERT_FALSE(demoteIo.empty()) << tree;
        EXPECT_THAT(demoteIo, HasSubstr("TH_MODE_REALTIME")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr("thread->kern_promotion_schedpri != 0")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr("thread->user_promotion_basepri > MAXPRI_THROTTLE")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr("thep_terminated")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr(".class_id = thread->sfi_class,")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr(".tier_raised = thread->iotier_override != THROTTLE_LEVEL_NONE,")) << tree;
        EXPECT_THAT(demoteIo, HasSubstr("return switch_sfi_demote_io(windows, &io);")) << tree;

        // Apple's code counts an SFI un-throttle as an interrupt wakeup of its task; ours does the same.
        const std::string threadUnblock = Body(spC, "\nthread_unblock(");
        ASSERT_FALSE(threadUnblock.empty()) << tree;
        EXPECT_THAT(threadUnblock, Not(HasSubstr("sfi_wait_class"))) << tree;

        const std::string userPromo = Body(tpC, "\nthread_recompute_user_promotion_locked(");
        ASSERT_FALSE(userPromo.empty()) << tree;
        EXPECT_THAT(userPromo, HasSubstr("switch_sfi_active_or_waiting(thread)")) << tree;
        EXPECT_THAT(userPromo, HasSubstr("pend_token.tpt_update_thread_sfi = 1;")) << tree;

        const std::string getEff = Body(tpC, "\nproc_get_effective_thread_policy(");
        ASSERT_FALSE(getEff.empty()) << tree;
        EXPECT_THAT(getEff, HasSubstr("switch_sfi_should_demote_io(thread)")) << tree;
        EXPECT_THAT(getEff, Not(HasSubstr("switch_sd_should_demote_io"))) << tree;
        EXPECT_THAT(getEff, HasSubstr("value = THROTTLE_LEVEL_TIER2;")) << tree;

        const std::string sdDemote = Body(sfiC, "\nswitch_sd_should_demote_io(");
        ASSERT_FALSE(sdDemote.empty()) << tree;
        EXPECT_THAT(sdDemote, HasSubstr("tep_lowpri_cpu")) << tree;
        EXPECT_THAT(sdDemote, HasSubstr("return switch_sd_demote_io(windows, task_lowpri_cpu, &io);")) << tree;

        const std::string vmBase = std::string("../") + tree + "/osfmk/vm/";
        const std::string pageoutH =
            SourceText(vmBase + (std::string(tree) == "xnu-12377.121.6" ? "vm_pageout_xnu.h" : "vm_pageout.h"));
        const std::string pageoutC = SourceText(vmBase + "vm_pageout.c");
        const std::string objectC = SourceText(vmBase + "vm_object.c");
        EXPECT_THAT(pageoutH, HasSubstr("#define UPL_SWITCH_SD_DEMOTED")) << tree;
        const std::string uplCreate = Body(pageoutC, "\nupl_create(");
        ASSERT_FALSE(uplCreate.empty()) << tree;
        EXPECT_THAT(uplCreate, HasSubstr("switch_sd_should_demote_io(curthread)")) << tree;
        EXPECT_THAT(uplCreate, HasSubstr("upl->flags |= UPL_SWITCH_SD_DEMOTED;")) << tree;
        const std::string belowWaiter = Body(objectC, "\nswitch_upl_below_waiter(");
        ASSERT_FALSE(belowWaiter.empty()) << tree;
        EXPECT_THAT(belowWaiter, HasSubstr("(upl->flags & UPL_SWITCH_SD_DEMOTED) != 0")) << tree;
        EXPECT_THAT(belowWaiter, HasSubstr("!switch_sd_should_demote_io(current_thread())")) << tree;
    }
}
}  // namespace
