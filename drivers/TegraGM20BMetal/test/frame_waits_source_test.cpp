// SPDX-License-Identifier: MIT
// Waits with no owner the kernel can see: a thread sleeping on a condition variable, a semaphore, a dispatch group, a
// synchronous dispatch or a ChangeWord cannot lend its priority to the thread that will wake it, so on a frame path a
// utility-QoS thread that loses its core holds the frame. Every one in the plugin is listed here, file by file, with
// why it may stay; a new one fails until it is listed with its reason, or made a wait on an owner (OwnedWord,
// os_unfair_lock).
#include <gtest/gtest.h>

#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::PackagePath;
using switch_ios::test::SourceText;

struct Allowed {
    int waits;        // condition-variable, semaphore, group and synchronous-dispatch waits
    int changeWords;  // ChangeWord uses: a word waited on with no owner
    const char *why;
};

// The surviving exceptions. Frame-path ones carry the class list's name (A1..A12) and are fixes still owed.
const std::map<std::string, Allowed> &allowed()
{
    static const std::map<std::string, Allowed> table = {
        {"TegraGM20BMetalCompiledLibraries.mm",
         {1, 0, "a library made once by its first asker; creation, not a frame"}},
        {"TegraGM20BMetalComplete.mm", {4, 0, "the completion thread's idle sleeps: it holds nothing while it waits"}},
        {"arena.cpp", {1, 0, "A4: an arena marked busy (owed: the marker owns an OwnedWord)"}},
        {"channel_recovery.h", {1, 0, "A7: only after a channel kill (owed: the reopener owns an OwnedWord)"}},
        {"command_buffer.cpp", {1, 0, "a GPU wait after a partly refused submission: an error path"}},
        {"compiler.cpp",
         {4, 0,
          "a compile slot and a maker's compile lend the waiter's class to the holder by hand "
          "(pthread_override_qos_class_start_np); drain() at teardown"}},
        {"comp.cpp", {2, 0, "the compressed-memory thread's idle sleeps: a helper thread, not a frame path"}},
        {"device_channel.cpp", {2, 0, "a channel's reopen after a kill (A7's other side)"}},
        {"gpu.cpp", {7, 0, "A3 make-once flags and A12 the pack window, once a process (owed: OwnedWords)"}},
        {"memory.cpp", {4, 0, "A1/A2 an allocation behind the pool's grower, A3 blPitchVa, the grower's idle sleep"}},
        {"parked_chunks.cpp", {4, 0, "A5 a chunk parking or unparking, and the device's close"}},
        {"pipelines.cpp", {1, 0, "A3 the shader heap's growth, once"}},
        {"plugin/GpuMemoryRelease.h",
         {2, 0, "the release's synchronous turn on its queue: memory pressure, not a frame"}},
        {"remote.cpp", {4, 0, "A10 a compile asked of the compiler daemon"}},
        {"transfer.cpp", {5, 0, "A6 the transfer channel's open or close"}},
        {"TegraGM20BMetalIndirectComputeKernels.mm", {0, 1, "A11 a kernel another thread is requesting (a gap)"}},
        {"TegraGM20BMetalInternal.h", {0, 1, "A9 a command buffer's changes word, the no-owner fallback"}},
        {"TegraGM20BMetalObjects.h", {0, 1, "A9 the same word's member"}},
        {"TegraGM20BMetalSchedule.mm", {0, 1, "A8 the device owner while a client commits directly"}},
        {"remote.h", {0, 1, "A10 a held ask's word"}},
    };
    return table;
}

// The primitives' own definitions, not uses
bool primitive(const std::string &file)
{
    return file == "lock.h" || file == "word_wait.h" || file == "handoff_queue.h";
}

int count(const std::string &text, std::initializer_list<const char *> tokens)
{
    int n = 0;
    for (const char *token : tokens)
        for (size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + 1))
            n++;
    return n;
}

TEST(GM20BFrameWaitsSource, EveryWaitWithNoOwnerIsListedWithItsReason)
{
    const std::filesystem::path root = PackagePath("..");
    int files = 0;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(root)) {
        const std::string ext = entry.path().extension().string();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".mm" && ext != ".h"))
            continue;
        const std::string file = std::filesystem::relative(entry.path(), root).generic_string();
        if (file.rfind("test/", 0) == 0 || primitive(file))
            continue;
        files++;
        const std::string text = SourceText("../" + file);
        const auto at = allowed().find(file);
        const int w = count(text, {".wait(", ".wait_for(", ".wait_until(", "waitUnderLock(", "semaphore_wait(",
                                   "dispatch_group_wait", "dispatch_sync"}),
                  c = count(text, {"ChangeWord"});
        const Allowed none{0, 0, ""};
        const Allowed &a = at == allowed().end() ? none : at->second;
        EXPECT_LE(w, a.waits) << file << ": a wait with no owner the kernel can see, not listed with its reason";
        EXPECT_LE(c, a.changeWords) << file << ": a ChangeWord waited on with no owner, not listed with its reason";
        EXPECT_FALSE(at != allowed().end() && w < a.waits) << file << ": fewer waits than listed; lower its count";
    }
    EXPECT_GT(files, 300) << "the plugin's sources are not this test's data";
}

// The resource set's registrations wait on an owner (syncLock_), and an add, an unpark or a member's free on none at
// all
TEST(GM20BFrameWaitsSource, TheResourceSetWaitsOnNoConditionVariable)
{
    for (const char *file : {"../resource_set.cpp", "../resource_set.h"}) {
        const std::string text = SourceText(file);
        EXPECT_EQ(text.find("CondVar"), std::string::npos) << file;
        EXPECT_EQ(text.find("condition_variable"), std::string::npos) << file;
        EXPECT_EQ(text.find(".wait("), std::string::npos) << file;
    }
}

}  // namespace
