// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_ENTITLEMENTS_ENTRY_HARNESS_H
#define SWITCH_ENTITLEMENTS_ENTRY_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool switch_test_entitlements_entry(uintptr_t address, const uint32_t *expected, size_t count);

#ifdef __cplusplus
}
#endif

#endif
