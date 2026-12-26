// XNU's kalloc_large() panics if Z_NOFAIL is passed with a size above KHEAP_MAX_SIZE (32 KiB on arm64). Our code in
// kernel/switch, drivers, kits, diagnostics, switch_kprof.c and switch_bootstrap_environment never passes Z_NOFAIL to
// kalloc; every fallible allocation uses Z_WAITOK and handles NULL cleanly.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include "kernel/tests/test_text.h"

using switch_ios::test::Body;
using switch_ios::test::ReadFile;
using switch_ios::test::SourceText;
using switch_ios::test::StripComments;
using testing::HasSubstr;
using testing::Not;

namespace {

bool isTestPath(const std::filesystem::path &path)
{
    for (const auto &part : path) {
        if (part == "test" || part == "tests")
            return true;
    }
    return false;
}

std::vector<std::filesystem::path> switchSources()
{
    std::vector<std::filesystem::path> found;
    for (const char *root : {"drivers", "kits", "diagnostics", "kernel/switch"}) {
        if (!std::filesystem::exists(root))
            continue;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::follow_directory_symlink)) {
            if (!entry.is_regular_file() || isTestPath(entry.path()))
                continue;
            const std::string ext = entry.path().extension().string();
            if (ext == ".c" || ext == ".cpp" || ext == ".h" || ext == ".mm")
                found.push_back(entry.path());
        }
    }
    return found;
}

}  // namespace

TEST(XnuKallocNoFail, SwitchSourcesNeverPassZNoFail)
{
    const std::vector<std::filesystem::path> files = switchSources();
    ASSERT_GT(files.size(), 100u);
    for (const auto &path : files) {
        EXPECT_THAT(StripComments(ReadFile(path)), Not(HasSubstr("Z_NOFAIL"))) << path;
    }
}

TEST(XnuKallocNoFail, CustomXnuHooksNeverPassZNoFail)
{
    const std::string kprof = SourceText("../switch/diag/kprof.c");
    EXPECT_THAT(StripComments(kprof), Not(HasSubstr("Z_NOFAIL"))) << "diag/kprof.c";

    for (const char *tree : {"xnu-10063.141.1", "xnu-12377.121.6"}) {
        const std::string exec = SourceText(std::string("../") + tree + "/bsd/kern/kern_exec.c");
        for (const char *fn : {"\nswitch_bootstrap_environment(", "\nswitch_compat_environment("}) {
            const std::string env = Body(exec, fn);
            ASSERT_FALSE(env.empty()) << tree << " " << fn;
            EXPECT_THAT(StripComments(env), Not(HasSubstr("Z_NOFAIL"))) << tree << " " << fn;
        }
    }
}
