// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <cstring>
#include <map>

#define GM20B_STUB_ALLOC_NEW 1
#define GM20B_STUB_IOLOCK 1
#include "gm20b_test_stubs.h"

typedef struct task *task_t;
typedef struct pmap *pmap_t;

struct IOMemoryDescriptor {
	int completed = 0, released = 0;

	void complete()
	{
		completed++;
	}

	void release()
	{
		released++;
	}
};

// Each task's mapping: user address -> physical address of its page.
std::map<std::pair<task_t, uint64_t>, uint64_t> &mappings();
