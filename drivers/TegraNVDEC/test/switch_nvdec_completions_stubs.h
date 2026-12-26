// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "kits/SwitchEngineIO/test/switch_engine_completion_stubs.h"

inline std::function<void(mach_port_t)> switch_test_on_send;

inline IOReturn switch_test_send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *arguments,
                                 UInt32 count)
{
    EXPECT_EQ(switch_test_active_locks, 0u) << "sendAsyncResult64 must never run while holding any lock";
    const auto port = mach_port_t(reference[0]);
    EXPECT_GT(switch_test_rights[port], 0) << "a reply on a port the kernel holds no right to";
    if (switch_test_on_send)
        switch_test_on_send(port);
    switch_test_sent.push_back({port, result, {arguments, arguments + count}});
    return kIOReturnSuccess;
}
