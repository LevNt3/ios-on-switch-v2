// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <string>
#include "kits/SwitchEngineIO/test/switch_engine_completion_stubs.h"

struct SwitchTestCacheOp {
    std::string op;
    uintptr_t address;
};

inline std::vector<SwitchTestCacheOp> switch_test_cache_ops;
inline std::function<void()> switch_test_on_send;

inline IOReturn switch_test_send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *arguments,
                                 UInt32 count)
{
    if (switch_test_on_send)
        switch_test_on_send();
    const auto port = mach_port_t(reference[0]);
    EXPECT_GT(switch_test_rights[port], 0) << "a reply on a port the kernel holds no right to";
    switch_test_sent.push_back({port, result, {arguments, arguments + count}});
    return kIOReturnSuccess;
}
