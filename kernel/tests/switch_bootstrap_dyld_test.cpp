#include <gtest/gtest.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include "../switch/include/switch/bootstrap_rules.h"
#include "../switch/include/switch/bootstrap_policy_21H461.h"

namespace {
using user_addr_t = uintptr_t;
constexpr int SWITCH_SANDBOX_CHECK_CALL = 2;
constexpr uint64_t SWITCH_SANDBOX_FILTER_PATH = 1u;

struct proc {
    bool enabled;
    bool compat = false;
};

bool switch_bootstrap_process(proc *p)
{
    return p && p->enabled;
}

bool switch_compat_process(proc *p)
{
    return p && p->compat;
}

bool gpu_addon_sandbox_allow = false;
std::string last_sandbox_op;
std::string last_sandbox_path;

bool switch_gpu_addon_sandbox_check_allow(const char *operation, const char *path)
{
    last_sandbox_op = operation ? operation : "";
    last_sandbox_path = path ? path : "";
    return gpu_addon_sandbox_allow;
}

int copyin(user_addr_t source, void *target, size_t size)
{
    if (!source)
        return EFAULT;
    std::memcpy(target, reinterpret_cast<void *>(source), size);
    return 0;
}

int copyinstr(user_addr_t source, void *target, size_t max_len, size_t *done)
{
    if (!source)
        return EFAULT;
    const char *src = reinterpret_cast<const char *>(source);
    const size_t len = std::strlen(src) + 1;
    if (len > max_len)
        return ENAMETOOLONG;
    std::memcpy(target, src, len);
    if (done)
        *done = len;
    return 0;
}

int copyout(const void *source, user_addr_t target, size_t size)
{
    if (!target)
        return EFAULT;
    std::memcpy(reinterpret_cast<void *>(target), source, size);
    return 0;
}

#include "bootstrap_dyld.h"

TEST(BootstrapDyld, UpdatesTheOutputPointerAndPreservesOtherPolicyBits)
{
    proc target{true};
    uint64_t flags = 0x1000;

    struct {
        uint64_t input;
        user_addr_t output;
    } request{0, reinterpret_cast<user_addr_t>(&flags)};

    ASSERT_EQ(switch_bootstrap_dyld_result(&target, "AMFI", 90, reinterpret_cast<user_addr_t>(&request), 0), 0);
    EXPECT_EQ(flags, 0x1043u);
    EXPECT_EQ(request.input, 0u);
    EXPECT_EQ(request.output, reinterpret_cast<user_addr_t>(&flags));
}

TEST(BootstrapDyld, CannotTurnAnAmfiFailureOrAnotherProcessIntoSuccess)
{
    proc enabled{true}, ordinary{false};
    uint64_t flags = 0;

    struct {
        uint64_t input;
        user_addr_t output;
    } request{0, reinterpret_cast<user_addr_t>(&flags)};

    auto argument = reinterpret_cast<user_addr_t>(&request);
    EXPECT_EQ(switch_bootstrap_dyld_result(&enabled, "AMFI", 90, argument, EACCES), EACCES);
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "AMFI", 90, argument, 0), 0);
    EXPECT_EQ(switch_bootstrap_dyld_result(&enabled, "Sandbox", 90, argument, 0), 0);
    EXPECT_EQ(switch_bootstrap_dyld_result(&enabled, "AMFI", 91, argument, 0), 0);
    EXPECT_EQ(flags, 0u);
    EXPECT_EQ(switch_bootstrap_dyld_result(&enabled, "AMFI", 90, 0, 0), EFAULT);
    request.output = 0;
    EXPECT_EQ(switch_bootstrap_dyld_result(&enabled, "AMFI", 90, argument, 0), EFAULT);
}

TEST(BootstrapDyld, GrantsCompatProcessDyldPolicyWithoutBootstrapTweaks)
{
    proc compat{false, true};
    uint64_t flags = 0x2000;

    struct {
        uint64_t input;
        user_addr_t output;
    } request{0, reinterpret_cast<user_addr_t>(&flags)};

    ASSERT_EQ(switch_bootstrap_dyld_result(&compat, "AMFI", 90, reinterpret_cast<user_addr_t>(&request), 0), 0);
    EXPECT_EQ(flags, 0x2043u);
    EXPECT_EQ(switch_bootstrap_dyld_result(&compat, "AMFI", 90, reinterpret_cast<user_addr_t>(&request), EPERM), EPERM);
}

TEST(BootstrapDyld, SandboxCheckOverridesDeniedGpuAddonPathQueriesOnly)
{
    proc ordinary{false, false};
    uint64_t verdict = 1;
    const char *op = "file-read-data";
    const char *path = "/System/Library/Extensions/TegraGM20BMetal.pack/pack.bin";

    struct {
        user_addr_t out_result;
        int64_t pid;
        user_addr_t operation;
        uint64_t filter_type;
        user_addr_t filter_arg;
        uint64_t flags;
    } request{
        reinterpret_cast<user_addr_t>(&verdict), 42,
        reinterpret_cast<user_addr_t>(op),       SWITCH_SANDBOX_FILTER_PATH,
        reinterpret_cast<user_addr_t>(path),     0x40000000u,
    };

    gpu_addon_sandbox_allow = false;
    last_sandbox_op.clear();
    last_sandbox_path.clear();
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "Sandbox", SWITCH_SANDBOX_CHECK_CALL,
                                           reinterpret_cast<user_addr_t>(&request), 0),
              0);
    EXPECT_EQ(verdict, 1u);
    EXPECT_EQ(last_sandbox_op, op);
    EXPECT_EQ(last_sandbox_path, path);

    gpu_addon_sandbox_allow = true;
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "Sandbox", SWITCH_SANDBOX_CHECK_CALL,
                                           reinterpret_cast<user_addr_t>(&request), EPERM),
              EPERM);
    EXPECT_EQ(verdict, 1u);

    request.filter_type = 2u;
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "Sandbox", SWITCH_SANDBOX_CHECK_CALL,
                                           reinterpret_cast<user_addr_t>(&request), 0),
              0);
    EXPECT_EQ(verdict, 1u);

    request.filter_type = SWITCH_SANDBOX_FILTER_PATH;
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "Sandbox", SWITCH_SANDBOX_CHECK_CALL,
                                           reinterpret_cast<user_addr_t>(&request), 0),
              0);
    EXPECT_EQ(verdict, 0u);

    last_sandbox_op.clear();
    EXPECT_EQ(switch_bootstrap_dyld_result(&ordinary, "Sandbox", SWITCH_SANDBOX_CHECK_CALL,
                                           reinterpret_cast<user_addr_t>(&request), 0),
              0);
    EXPECT_TRUE(last_sandbox_op.empty());
}
}
