// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

#define GM20B_STUB_ALLOC 1
#define GM20B_STUB_IOMEMORY_SIMPLE 1
#define GM20B_STUB_IOMEMORY_PREPARED 0
#include "gm20b_test_stubs.h"

constexpr int kIOReturnSuccess = 0;

struct IOMemoryMap {
	unsigned identity;
};
