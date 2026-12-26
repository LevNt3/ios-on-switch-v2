// SPDX-License-Identifier: MIT
#pragma once
#define GM20B_STUB_INHERITOR_C 1
#include "gm20b_test_stubs.h"

#ifdef __cplusplus
extern "C" {
#endif

void IOLockLock(IOLock *lock);
void IOLockUnlock(IOLock *lock);

#ifdef __cplusplus
}
#endif
