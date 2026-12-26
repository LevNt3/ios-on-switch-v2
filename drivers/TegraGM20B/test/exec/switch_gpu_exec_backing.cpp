// SPDX-License-Identifier: MIT
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_backing.h"
#include "drivers/TegraGM20B/SwitchGpuBackingInternal.h"
#include "drivers/TegraGM20B/test/switch_gpu_backing_stubs.h"
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>
#include <gtest/gtest.h>

namespace
{
using Key = std::tuple<uint32_t, uint32_t, uint64_t>;

// Each GM20B timeline's completed value; while `failed`, all other work failed (a test's end).
std::map<Key, uint32_t> completed;
bool failed;
std::mutex timeline_lock;
uint64_t next_page = 0x80000000;
bool &retirement_scheduled = gSwitchBackingRetirementScheduled;
std::atomic<uint64_t> statusReads;

Key key(const switch_gpu_backing_token *token)
{
	return {token->engine, token->queue, token->reset_generation};
}

int status(const switch_gpu_backing_token *token)
{
	++statusReads;
	std::lock_guard<std::mutex> held(timeline_lock);
	if (int32_t(completed[key(token)] - uint32_t(token->value)) >= 0)
		return 1;
	return failed ? -5 : 0;
}

int wait(const switch_gpu_backing_token *token)
{
	ADD_FAILURE() << "a CPU wait on GM20B queue " << token->queue << " value " << token->value;
	return status(token);
}

int retain(const switch_gpu_backing_token *)
{
	return 0;
}

void release(const switch_gpu_backing_token *)
{
}
}  // namespace

namespace switch_exec_backing
{
void register_engines()
{
	static bool registered;
	if (registered)
		return;
	const switch_gpu_backing_engine operations = {status, wait, retain, release, 32};
	for (uint32_t engine :
	     {SWITCH_GPU_ENGINE_GM20B, SWITCH_GPU_ENGINE_PROMISE, SWITCH_GPU_ENGINE_VIC})
		ASSERT_EQ(switch_gpu_backing_register_engine(engine, &operations), 0);
	registered = true;
}

switch_gpu_backing *make()
{
	const uint64_t page = next_page += 4096;
	return switch_gpu_backing_register(&page, 1, 0, nullptr, nullptr);
}

switch_gpu_backing_token token(uint64_t channel_id, uint32_t value)
{
	return {value, (channel_id >> 32) + 1, SWITCH_GPU_ENGINE_GM20B, uint32_t(channel_id)};
}

void complete(const switch_gpu_backing_token &token)
{
	std::lock_guard<std::mutex> held(timeline_lock);
	completed[key(&token)] = uint32_t(token.value);
}

void publish_write(switch_gpu_backing *backing, const switch_gpu_backing_token &token)
{
	switch_gpu_backing_use use = {backing, SWITCH_GPU_BACKING_WRITE, 0};
	switch_gpu_backing_transaction transaction = {};
	ASSERT_EQ(switch_gpu_backing_begin(&use, 1, &token, &transaction), 0);
	switch_gpu_backing_commit(&transaction);
}

uint32_t pending(switch_gpu_backing *backing)
{
	uint32_t engines = 0, owners = 0;
	EXPECT_EQ(switch_gpu_backing_pending(backing, SWITCH_GPU_BACKING_READ, &engines, &owners),
		  0);
	return engines;
}

bool recorded(switch_gpu_backing *backing, const switch_gpu_backing_token &token)
{
	for (uint32_t i = 0; i < backing->access_count; ++i) {
		const auto &record = backing->accesses[i].token;
		if (record.engine == token.engine && record.queue == token.queue &&
		    record.reset_generation == token.reset_generation &&
		    record.value == token.value)
			return true;
	}
	return false;
}

bool lock_held(switch_gpu_backing *backing)
{
	if (__atomic_load_n(&backing->fast_lock, __ATOMIC_ACQUIRE) & SWITCH_GPU_BACKING_FAST_HELD)
		return true;
	const auto &held = ioLocksHeld();
	return std::find(held.begin(), held.end(), backing->lock) != held.end();
}

bool any_lock_held()
{
	return !ioLocksHeld().empty();
}

uint64_t status_reads()
{
	return statusReads.load();
}

void retire_all()
{
	{
		std::lock_guard<std::mutex> held(timeline_lock);
		failed = true;
	}
	do {
		retirement_scheduled = false;
		switch_gpu_backing_retire();
	} while (retirement_scheduled);
	std::lock_guard<std::mutex> held(timeline_lock);
	failed = false;
	completed.clear();
}
}  // namespace switch_exec_backing
