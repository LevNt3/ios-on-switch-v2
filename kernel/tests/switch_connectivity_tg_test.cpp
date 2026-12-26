// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"
#include "switch/connectivity_tg.h"

namespace {

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

TEST(SwitchConnectivityTg, MatchesExpectedExecBasenames)
{
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/sbin/wifid"), "wifid");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/sbin/bluetoothd"), "bluetoothd");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/libexec/sharingd"), "sharingd");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/libexec/wifip2pd"), "wifip2pd");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/sbin/mDNSResponder"), "mDNSResponder");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("/usr/libexec/configd"), "configd");
    EXPECT_STREQ(switch_connectivity_tg_exec_name("wifid"), "wifid");

    EXPECT_EQ(switch_connectivity_tg_exec_name(nullptr), nullptr);
    EXPECT_EQ(switch_connectivity_tg_exec_name(""), nullptr);
    EXPECT_EQ(switch_connectivity_tg_exec_name("/usr/sbin/wifid/"), nullptr);
    EXPECT_EQ(switch_connectivity_tg_exec_name("/usr/sbin/wifid_helper"), nullptr);
    EXPECT_EQ(switch_connectivity_tg_exec_name("/usr/libexec/modelcatalogd"), nullptr);
    EXPECT_EQ(switch_connectivity_tg_exec_name("/System/Library/CoreServices/SpringBoard.app/SpringBoard"), nullptr);
}

TEST(SwitchConnectivityTg, SingleClusterDfOrderingPreservesInteractiveHeadroom)
{
    constexpr uint32_t kFgWcelUs = 0u;
    constexpr uint32_t kInWcelUs = 37500u;
    constexpr uint32_t kUtWcelUs = 150000u;
    constexpr uint32_t kFgQuantumUs = 10000u;

    EXPECT_GT(SWITCH_SCHED_CLUTCH_DF_WCEL_US, kFgWcelUs);
    EXPECT_GT(SWITCH_SCHED_CLUTCH_DF_WCEL_US, kInWcelUs);
    EXPECT_LT(SWITCH_SCHED_CLUTCH_DF_WCEL_US, kUtWcelUs);
    EXPECT_GE(SWITCH_SCHED_CLUTCH_DF_QUANTUM_US, kFgQuantumUs);
}

TEST(SwitchConnectivityTg, BothXnuTreesWireIsolationAndSingleClusterDfTuning)
{
    for (const char *tree : {"../xnu-10063.141.1", "../xnu-12377.121.6"}) {
        SCOPED_TRACE(tree);
        const std::string coal = SourceText(std::string(tree) + "/osfmk/kern/coalition.c");
        const CodeText getTg(Block(coal, "task_coalition_get_thread_group("));
        EXPECT_TRUE(getTg.has("task->switch_thread_group"));

        const std::string task = SourceText(std::string(tree) + "/osfmk/kern/task.c");
        const CodeText dealloc(Block(task, "task_deallocate_internal("));
        EXPECT_TRUE(dealloc.has("thread_group_release(task->switch_thread_group)"));

        const std::string tg = SourceText(std::string(tree) + "/osfmk/kern/thread_group.c");
        const CodeText isolate(Block(tg, "switch_task_isolate_thread_group("));
        EXPECT_TRUE(isolate.has("THREAD_GROUP_FLAGS_DEFAULT | THREAD_GROUP_FLAGS_STRICT_TIMERS"));
        EXPECT_TRUE(isolate.has("task->switch_thread_group"));
        EXPECT_TRUE(isolate.has("thread_set_resolved_thread_group("));

        const std::string exec = SourceText(std::string(tree) + "/bsd/kern/kern_exec.c");
        EXPECT_TRUE(CodeText(exec).has("switch_connectivity_tg_exec_name("));
        EXPECT_TRUE(CodeText(exec).has("switch_task_isolate_thread_group("));

        const std::string clutch = SourceText(std::string(tree) + "/osfmk/kern/sched_clutch.c");
        EXPECT_TRUE(CodeText(clutch).has("SWITCH_SCHED_CLUTCH_DF_WCEL_US"));
        EXPECT_TRUE(CodeText(clutch).has("SWITCH_SCHED_CLUTCH_DF_QUANTUM_US"));
    }
}

}  // namespace
