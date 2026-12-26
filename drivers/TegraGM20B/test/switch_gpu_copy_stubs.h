// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

#define GM20B_STUB_ALLOC 1
#define GM20B_STUB_IOLOCK_SLEEP 1
#define GM20B_STUB_THREAD_CALL_MANUAL 1
#define GM20B_STUB_IOMEMORY_SIMPLE 1
#include "gm20b_test_stubs.h"

constexpr int kIOReturnSuccess = 0, kIOMemoryMapperNone = 0;

inline auto &switchCopyThreadCalls = gm20b_thread_call_enters;
