// kernel/switch/include/switch/memstat_warn.h: a daemon that goes clean above 80% of its inactive limit is warned once per
// growth, not at every clean transition (review-memory3: iconservicesagent at ~16 MB against 15 MB was warned at every XPC
// transaction's end), and both trees' memorystatus_dirty_set use it.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"
#include "switch/memstat_warn.h"

using switch_ios::test::Body;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;

namespace {
constexpr uint64_t kMiB = 1ull << 20;
constexpr const char *k10063 = "../xnu-10063.141.1/bsd/kern/kern_memorystatus.c";
constexpr const char *k12377 = "../xnu-12377.121.6/bsd/kern/kern_memorystatus.c";
constexpr const char *kNotify10063 = "../xnu-10063.141.1/bsd/kern/kern_memorystatus_notify.c";
constexpr const char *kNotify12377 = "../xnu-12377.121.6/bsd/kern/kern_memorystatus_notify.c";
}  // namespace

TEST(XnuMemstatWarn, ADaemonThatStaysHighIsWarnedOnceNotPerTransaction)
{
    uint64_t warned = 0;
    unsigned warnings = 0;
    for (int transaction = 0; transaction < 100; ++transaction)
        warnings += switch_memstat_inactive_warn(16 * kMiB + uint64_t(transaction) * 4096, 15 * kMiB, &warned);
    EXPECT_EQ(warnings, 1u);
}

TEST(XnuMemstatWarn, OneThatGrewAStepIsWarnedAgain)
{
    uint64_t warned = 0;
    EXPECT_TRUE(switch_memstat_inactive_warn(13 * kMiB, 15 * kMiB, &warned));
    EXPECT_FALSE(switch_memstat_inactive_warn(13 * kMiB + 512 * 1024, 15 * kMiB, &warned)) << "half a MiB: under 5%";
    EXPECT_TRUE(switch_memstat_inactive_warn(14 * kMiB, 15 * kMiB, &warned)) << "a MiB more: past 5% of 15 MiB";
}

TEST(XnuMemstatWarn, BelowTheLevelOrWithNoLimitNothingIsWarned)
{
    uint64_t warned = 0;
    EXPECT_FALSE(switch_memstat_inactive_warn(11 * kMiB, 15 * kMiB, &warned)) << "73% of 15 MiB";
    EXPECT_FALSE(switch_memstat_inactive_warn(100 * kMiB, 0, &warned));
    EXPECT_EQ(warned, 0u);
}

TEST(XnuMemstatWarn, TheInactiveLimitAppliedRearmsIt)
{
    uint64_t warned = 0;
    EXPECT_TRUE(switch_memstat_inactive_warn(13 * kMiB, 15 * kMiB, &warned));
    EXPECT_FALSE(switch_memstat_inactive_warn(13 * kMiB, 15 * kMiB, &warned));
    warned = 0;
    EXPECT_TRUE(switch_memstat_inactive_warn(13 * kMiB, 15 * kMiB, &warned));
}

TEST(XnuMemstatWarn, BelowLimitOrSoftLimitUsesProcLimitOnlyWithoutFrameworkPressureBlast)
{
    uint64_t warned = 0;
    EXPECT_EQ(switch_memstat_inactive_warn_kind(13 * kMiB, 15 * kMiB, true, &warned), SWITCH_MEMSTAT_WARN_PROC_LIMIT);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(14 * kMiB, 15 * kMiB, true, &warned), SWITCH_MEMSTAT_WARN_PROC_LIMIT);

    uint64_t soft_warned = 0;
    EXPECT_EQ(switch_memstat_inactive_warn_kind(13 * kMiB, 15 * kMiB, false, &soft_warned),
              SWITCH_MEMSTAT_WARN_PROC_LIMIT);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(16 * kMiB, 15 * kMiB, false, &soft_warned),
              SWITCH_MEMSTAT_WARN_PROC_LIMIT);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(16 * kMiB + 4096, 15 * kMiB, false, &soft_warned),
              SWITCH_MEMSTAT_WARN_NONE);
}

TEST(XnuMemstatWarn, CrossingFatalInactiveLimitEscalatesImmediatelyOnceThenThrottles)
{
    uint64_t warned = 0;
    EXPECT_EQ(switch_memstat_inactive_warn_kind(14 * kMiB + 700 * 1024, 15 * kMiB, true, &warned),
              SWITCH_MEMSTAT_WARN_PROC_LIMIT);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(15 * kMiB, 15 * kMiB, true, &warned), SWITCH_MEMSTAT_WARN_PRESSURE);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(15 * kMiB + 256 * 1024, 15 * kMiB, true, &warned),
              SWITCH_MEMSTAT_WARN_NONE);
    EXPECT_EQ(switch_memstat_inactive_warn_kind(16 * kMiB, 15 * kMiB, true, &warned), SWITCH_MEMSTAT_WARN_PRESSURE);
}

// Both trees warn through it at the clean transition, with the mark on the proc, and clear the mark where they apply the
// inactive limit; 10063 warns only while the process ages (its equivalent of 12377's memstat_proc_is_active_locked)
TEST(XnuMemstatWarnSource, BothTreesWarnThroughItAndClearItAtTheInactiveLimit)
{
    for (const char *path : {k10063, k12377}) {
        const CodeText code(SourceText(path));
        EXPECT_TRUE(code.has("#include <switch/memstat_warn.h>")) << path;
        EXPECT_TRUE(code.has("switch_memstat_inactive_warn_kind(footprint, limit, is_fatal, "
                             "&p->p_memstat_inactive_warned)"))
            << path;
        EXPECT_TRUE(code.has("switch_memorystatus_warn_proc_limit_ref(p)")) << path;
        EXPECT_FALSE(code.has("footprint >= limit / 100 * MEMSTAT_INACTIVE_WARNING_LEVEL")) << path;
    }
    for (const char *path : {kNotify10063, kNotify12377}) {
        const std::string body = Body(SourceText(path), "switch_memorystatus_warn_proc_limit_ref(const proc_t p)");
        EXPECT_THAT(body, HasSubstr("NOTE_MEMORYSTATUS_PROC_LIMIT_WARN")) << path;
        EXPECT_EQ(body.find("NOTE_MEMORYSTATUS_PRESSURE_CRITICAL"), std::string::npos) << path;
        EXPECT_EQ(body.find("NOTE_MEMORYSTATUS_PRESSURE_WARN"), std::string::npos) << path;
    }
    EXPECT_TRUE(Body(SourceText(k12377), "memstat_update_memlimit_locked(proc_t p, bool use_active)")
                    .find("p->p_memstat_inactive_warned = 0;") != std::string::npos);
    const std::string memorystatus10063 = SourceText(k10063);
    const size_t macro = memorystatus10063.find("#define CACHE_INACTIVE_LIMITS_LOCKED(p, is_fatal)");
    ASSERT_NE(macro, std::string::npos);
    EXPECT_THAT(memorystatus10063.substr(macro, memorystatus10063.find("MACRO_END", macro) - macro),
                HasSubstr("(p)->p_memstat_inactive_warned = 0;"));
    EXPECT_TRUE(CodeText(SourceText(k10063))
                    .has("if (was_dirty && p == current_proc() && p->p_memstat_memlimit_inactive > 0 && "
                         "(p->p_memstat_dirty & P_DIRTY_AGING_IN_PROGRESS))"));
    for (const char *path :
         {"../xnu-10063.141.1/bsd/sys/proc_internal.h", "../xnu-12377.121.6/bsd/sys/proc_internal.h"})
        EXPECT_THAT(SourceText(path), HasSubstr("p_memstat_inactive_warned;")) << path;
    const std::string queueWarnBody =
        Body(SourceText(k12377),
             "_switch_memstat_queue_idle_warn_locked(proc_t p, struct switch_idle_demotion_warns *warns)");
    EXPECT_THAT(queueWarnBody, HasSubstr("switch_memstat_inactive_warn_kind(footprint, limit, is_fatal, "
                                         "&p->p_memstat_inactive_warned)"));
    const std::string demoteBody =
        Body(SourceText(k12377), "_memstat_perform_idle_demotion_for_band(unsigned int demote_prio_band, struct "
                                 "switch_idle_demotion_warns *warns)");
    EXPECT_THAT(demoteBody, HasSubstr("_switch_memstat_queue_idle_warn_locked(p, warns);"));
    const std::string performBody =
        Body(SourceText(k12377), "memorystatus_perform_idle_demotion(__unused void *spare1, __unused void *spare2)\n{");
    EXPECT_THAT(performBody, HasSubstr("memorystatus_warn_process_ref("));
    EXPECT_THAT(performBody, HasSubstr("switch_memorystatus_warn_proc_limit_ref("));
}
