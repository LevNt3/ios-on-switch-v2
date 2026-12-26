// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

extern "C" {
#include "translate/arm64e/macho/pretranslate.h"
}

extern char **environ;

namespace {

const char *kTarget = "drivers/SwitchAOT/aot_opt_target";

std::vector<uint8_t> slurp(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string run_bin(const std::string &path)
{
    const std::string out = path + ".out";
    posix_spawn_file_actions_t fa = nullptr;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    std::string argv0 = path;
    char *argv[] = {argv0.data(), nullptr};
    pid_t pid = 0;
    int status = -1;
    if (posix_spawn(&pid, path.c_str(), &fa, nullptr, argv, environ) == 0) {
        waitpid(pid, &status, 0);
    }
    posix_spawn_file_actions_destroy(&fa);
    std::vector<uint8_t> text = slurp(out.c_str());
    return std::to_string(status) + ":" + std::string(text.begin(), text.end());
}

TEST(SwitchAotOptExec, OptimizedA12BinaryVerifiesAndMatchesNativeOutput)
{
    std::vector<uint8_t> in = slurp(kTarget);
    ASSERT_GT(in.size(), 4096u);

    struct a64x_macho m = {};
    char err[256] = {};
    ASSERT_EQ(a64x_macho_parse(in.data(), in.size(), &m, err, sizeof(err)), 0) << err;

    std::vector<uint8_t> out_signed(in.size(), 0);
    struct a64x_pt_opts opts = {};
    opts.optimize = true;
    opts.require_adhoc_cs = true;
    struct a64x_pt_result r_signed = {};
    ASSERT_EQ(a64x_pretranslate_opts(&m, out_signed.data(), &opts, &r_signed, err, sizeof(err)), 0) << err;
    ASSERT_EQ(r_signed.status, A64X_PT_TRANSLATED) << r_signed.why;
    EXPECT_GT(r_signed.opt_fns, 0u) << "a64opt must optimize A12 leaf functions";
    EXPECT_GT(r_signed.opt_inlined_sites, 0u) << "a64opt must inline LSE/FP16 sites";

    struct a64x_pt_check v_signed = {};
    ASSERT_GE(a64x_pt_verify(&m, out_signed.data(), &v_signed, err, sizeof(err)), 0) << err;
    EXPECT_EQ(v_signed.left_baseline, 0u);
    EXPECT_EQ(v_signed.entered_stub_words, 0u);
    EXPECT_EQ(v_signed.opt_fns, r_signed.opt_fns);

    std::vector<uint8_t> out_aot(in.size(), 0);
    struct a64x_pt_result r_aot = {};
    ASSERT_EQ(a64x_pretranslate_aot(&m, out_aot.data(), &r_aot, err, sizeof(err)), 0) << err;
    ASSERT_EQ(r_aot.status, A64X_PT_TRANSLATED) << r_aot.why;
    EXPECT_EQ(r_aot.opt_fns, r_signed.opt_fns);
    EXPECT_EQ(r_aot.opt_clone_fns, r_signed.opt_clone_fns);
    EXPECT_EQ(r_aot.opt_inlined_sites, r_signed.opt_inlined_sites);

    struct a64x_pt_check v_aot = {};
    ASSERT_GE(a64x_pt_verify_aot(&m, out_aot.data(), &v_aot, err, sizeof(err)), 0) << err;
    EXPECT_EQ(v_aot.left_baseline, 0u);
    EXPECT_EQ(v_aot.entered_stub_words, 0u);
    EXPECT_EQ(v_aot.opt_fns, r_aot.opt_fns);

    const char *tmpdir = getenv("TEST_TMPDIR");
    const std::string dir = tmpdir != nullptr ? tmpdir : "/tmp";
    const std::string original = dir + "/aot_opt_orig";
    const std::string optimized = dir + "/aot_opt_xlated";
    for (const auto &[path, bytes] : {std::pair{original, &in}, std::pair{optimized, &out_signed}}) {
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        chmod(path.c_str(), 0755);
    }
    const std::string want = run_bin(original);
    const std::string got = run_bin(optimized);
    EXPECT_EQ(want.substr(0, 2), "0:") << want;
    EXPECT_EQ(got, want);
}

}  // namespace
