// SPDX-License-Identifier: GPL-2.0-only
#include "switch_entitlements_entry_harness.h"

#include "app_entitlements_entry.h"

bool switch_test_entitlements_entry(uintptr_t address, const uint32_t *expected, size_t count)
{
    return switch_entitlements_entry(address, expected, count);
}
