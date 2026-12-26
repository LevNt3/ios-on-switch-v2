// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#define GM20B_STUB_LOCKS_UNCHECKED 1
#define GM20B_STUB_ALLOC 1
#define GM20B_STUB_IOLOG_NOOP 1
#define GM20B_STUB_PANIC_ABORT 1
#define GM20B_STUB_DCACHE_NOOP 1
#include "gm20b_test_stubs.h"

class IOBufferMemoryDescriptor;
