// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <future>
#include <thread>
#include <map>
#include <memory>
#include "switch_gpu_copy_stubs.h"

inline void IOLog(const char *, ...)
{
}

#include "drivers/TegraGM20B/TegraGM20BCopy.cpp"
#include "gm20b_ce_model.h"

struct tgm_vm {};

struct tgm_mem {
	const uint64_t *pages;
};

struct tgm_chan {
	uint32_t submitted = 0, completed = 0, killed = 0;  // killed: its first killed seqno
	bool failed = false;
};

struct switch_gpu_mapping {
	uint64_t address, bytes;
};

struct switch_gpu_backing {
	std::vector<uint64_t> pages;
	switch_gpu_backing_layout layout{};
	uint64_t id = 0, generation = 1;
	unsigned refs = 1;
	std::vector<uint8_t> bytes = std::vector<uint8_t>(4 * 4096);
};

namespace
{
constexpr uint64_t PoolPa = 0x100000;
tgm_vm space;
tgm_chan gpu;
volatile uint32_t fence;
unsigned maps, unmaps, execs, commits, aborts, tokenRefs, roomWaits, roomWaitsUnderQueueLock,
	adoptions, binds, retirementPendingAtRoomWait, lastCommittedUses, expectedCommitUses;
uint32_t lastExecFlags;
// A full ring's exec runs the retirement work on another thread, which finds queue.lock held.
bool retireAtFullRing;
// Each channel's tokens carry its id; a replaced channel keeps answering for them.
uint32_t channelId;
unsigned channelsMade, resets;
std::map<uint32_t, tgm_chan> replaced;
int nextError, guardError, promiseError, semanticStatus;
unsigned memoryCalls, memoryFailure, poolFrees, promiseCalls;
bool locked, entered, early, capture, covered;
std::vector<switch_gpu_backing_token> promiseDeps, capturedDeps, execDeps;
uint32_t leaseCount;
void (*irq)(void *);
void *irqContext;
std::map<uint64_t, switch_gpu_backing *> allocations;
std::map<uint64_t, uint32_t> surfaceKinds;
std::map<switch_gpu_backing *, tgm_mem *> canonicalMemories;
uint8_t lastMappedKind;
// The GPU as gpu_exec.c drives it, for the tests that run what the queue submits: the host fetches each push through the
// page table and the L2 (gm20b_gpu_memory.h), after the L2 invalidate chan_exec puts ahead of a submission that is not
// explicit, is host-written, or follows a GPU-ordered map (the TLB invalidate's flush).
bool emulate, mappedSinceExec;
Memory memory;
uint8_t *poolBytes;
switch_gpu_mapping pushWindow;
std::vector<CopyEngine::Syncpt> syncpts;

// The backings' retirement work, which retires the queue's ended copies first (switch_gpu_backing_retire)
bool retirementPending;
unsigned retirementRequests;

void pump()
{
	if (retirementPending) {
		retirementPending = false;
		switch_gpu_copy_retire();
	}
}

// An interrupt pass that sees the copy channel's fence move: its fence callback, then the pass's end
// (switch_gpu_backing_completed).
void pass()
{
	if (irq)
		irq(irqContext);
	switch_gpu_copy_completed();
}

void finish(int semantic = 1)
{
	gpu.completed = gpu.submitted;
	semanticStatus = semantic;
	pass();
	pump();
}

// tgm_chan_killed: the channel's error, its fence released and the kill's fenced callback; its retirement not yet run.
void kill()
{
	gpu.killed = gpu.completed + 1;
	gpu.failed = true;
	gpu.completed = gpu.submitted;
	irq(irqContext);
}

const tgm_chan &channelOf(const switch_gpu_backing_token &token)
{
	return token.queue == channelId ? gpu : replaced.at(token.queue);
}
}

extern "C" void switch_gpu_backing_schedule_retirement(void)
{
	++retirementRequests;
	retirementPending = true;
}

extern "C" void *tgm_pool_alloc(uint64_t bytes, uint64_t, uint64_t *pa)
{
	*pa = PoolPa;
	poolBytes = static_cast<uint8_t *>(calloc(1, size_t(bytes)));
	return poolBytes;
}

extern "C" void tgm_pool_free(void *va, uint64_t, uint64_t)
{
	++poolFrees;
	free(va);
}

extern "C" void tgm_vm_del(tgm_vm **out)
{
	*out = nullptr;
}

extern "C" int tgm_fence_kernel(unsigned, volatile uint32_t **cpu, uint64_t *page, uint32_t *offset)
{
	*cpu = &fence;
	*page = 0x200000;
	*offset = 0;
	return 0;
}

extern "C" int tgm_vm_new(tgm_vm **out)
{
	*out = &space;
	return 0;
}

extern "C" void tgm_vm_claim(tgm_vm *, const void *)
{
}

extern "C" int tgm_mem_new(tgm_vm *, const uint64_t *pages, uint32_t, tgm_mem **out)
{
	if (++memoryCalls == memoryFailure)
		return -12;
	*out = new tgm_mem{pages};
	return 0;
}

extern "C" void tgm_mem_del(tgm_mem **p)
{
	delete *p;
	*p = nullptr;
}

// Cacheable, as SwitchGpuVmMap.h's tgm_vm_map_raw maps it with the L2 on (vol = !l2_on()).
extern "C" int tgm_vm_map_ordered(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
				  uint64_t offset, uint8_t, int readOnly, uint8_t *)
{
	EXPECT_EQ(mem->pages[0], PoolPa);
	memory.map(va, poolBytes + offset, bytes, readOnly != 0, true);
	mappedSinceExec = true;
	return 0;
}

extern "C" int tgm_vm_kmap(tgm_vm *, tgm_mem *, uint64_t, uint64_t *va)
{
	*va = 0x300000;
	return 0;
}

// Cacheable unless volatile, as SwitchGpuVmMap.h maps with the L2 on.
extern "C" int switch_gpu_vm_map_volatile(tgm_vm *, uint64_t va, uint64_t bytes, tgm_mem *mem,
					  uint64_t offset, uint8_t kind, int readOnly, int vol,
					  switch_gpu_mapping **out)
{
	mappedSinceExec = true;
	if (mem->pages[0] == PoolPa) {
		memory.map(va, poolBytes + offset, bytes, readOnly != 0, !vol);
		pushWindow = {va, bytes};
		*out = &pushWindow;
		return 0;
	}
	++maps;
	lastMappedKind = kind;
	memory.map(va, allocations.at(mem->pages[0])->bytes, readOnly != 0, !vol);
	*out = new switch_gpu_mapping{va, bytes};
	return 0;
}

extern "C" uint32_t tegra_gm20b_surface_kind(uint64_t page)
{
	const auto found = surfaceKinds.find(page);
	return found == surfaceKinds.end() ? 0u : found->second;
}

extern "C" int switch_gpu_backing_tgm_mem(switch_gpu_backing *backing, uint32_t, tgm_mem **out)
{
	const auto found = canonicalMemories.find(backing);
	if (found == canonicalMemories.end())
		return -95;
	*out = found->second;
	return 0;
}

extern "C" int switch_gpu_backing_tgm_mem_existing(switch_gpu_backing *backing, uint32_t,
						   tgm_mem **out)
{
	const auto found = canonicalMemories.find(backing);
	if (found == canonicalMemories.end())
		return -2;
	*out = found->second;
	return 0;
}

extern "C" int switch_gpu_backing_tgm_mem_existing_or_direct(switch_gpu_backing *backing,
							     uint32_t count, tgm_mem **out)
{
	return switch_gpu_backing_tgm_mem_existing(backing, count, out);
}

extern "C" int switch_gpu_vm_map(tgm_vm *vm, uint64_t va, uint64_t bytes, tgm_mem *mem,
				 uint64_t offset, uint8_t kind, int readOnly,
				 switch_gpu_mapping **out)
{
	return switch_gpu_vm_map_volatile(vm, va, bytes, mem, offset, kind, readOnly, 0, out);
}

extern "C" void switch_gpu_mapping_mark_l2_flushed(switch_gpu_mapping *)
{
}

extern "C" void switch_gpu_vm_unmap(tgm_vm *, switch_gpu_mapping **p)
{
	if (!*p)
		return;
	memory.unmap((*p)->address, (*p)->bytes);
	if (*p != &pushWindow) {
		++unmaps;
		delete *p;
	}
	*p = nullptr;
}

extern "C" int tgm_chan_new_copy(tgm_vm *, const void *, volatile uint32_t *, uint64_t,
				 const char *, int, tgm_chan **out)
{
	if (channelsMade++)
		replaced[channelId] = gpu;
	++channelId;
	gpu = {};
	*out = &gpu;
	return 0;
}

extern "C" void tgm_chan_del(tgm_chan **p)
{
	*p = nullptr;
}

extern "C" uint32_t tgm_chan_error(tgm_chan *p)
{
	return p->failed;
}

extern "C" void tgm_chan_on_fence(tgm_chan *, void (*fn)(void *), void *p)
{
	irq = fn;
	irqContext = p;
}

extern "C" void switch_gpu_chan_submit_enter(tgm_chan *)
{
	EXPECT_FALSE(entered);
	entered = true;
}

extern "C" void switch_gpu_chan_submit_leave()
{
	EXPECT_FALSE(locked);
	entered = false;
}

extern "C" void switch_gpu_chan_next_token(tgm_chan *, switch_gpu_backing_token *out)
{
	*out = {gpu.submitted + 1, 1, SWITCH_GPU_ENGINE_GM20B, channelId};
}

extern "C" int switch_gpu_chan_exec_visibility(tgm_chan *, const tgm_push *push, uint32_t count,
					       const switch_gpu_backing_token *deps,
					       uint32_t depCount, uint32_t *sequence,
					       const tgm_prof *, uint32_t flags)
{
	EXPECT_TRUE(entered);
	lastExecFlags = flags;
	if (count) {
		EXPECT_TRUE(locked);
		EXPECT_GT(binds, 0u);
		EXPECT_TRUE(flags & SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY);
	}
	execDeps.assign(deps, deps + depCount);
	++execs;
	if (nextError) {
		int result = nextError;
		nextError = 0;
		if (retireAtFullRing)
			std::async(std::launch::async, [] {
				switch_gpu_copy_retire();
			}).get();
		return result;
	}
	if (emulate) {
		if (!(flags & SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT) ||
		    (flags & SWITCH_GPU_SUBMIT_HOST_WRITTEN) || mappedSinceExec)
			memory.invalidateL2();
		mappedSinceExec = false;
		EXPECT_EQ(count, 1u);
		CopyEngine engine(memory);
		engine.runAt(push->va, push->dwords);
		EXPECT_FALSE(engine.fault);
		syncpts.insert(syncpts.end(), engine.syncpts.begin(), engine.syncpts.end());
	}
	*sequence = ++gpu.submitted;
	if (early) {
		gpu.completed = gpu.submitted;
		irq(irqContext);
	}
	return 0;
}

extern "C" int switch_gpu_chan_wait_submission_room(tgm_chan *, const tgm_push *, uint32_t,
						    uint32_t, const tgm_prof *)
{
	EXPECT_FALSE(locked);
	++roomWaits;
	const bool queueFree = std::async(std::launch::async, [] {
				       if (!queue.lock->try_lock())
					       return false;
				       queue.lock->unlock();
				       return true;
			       }).get();
	roomWaitsUnderQueueLock += queueFree ? 0 : 1;
	retirementPendingAtRoomWait += retirementPending ? 1 : 0;
	return 0;
}

extern "C" switch_gpu_backing *switch_gpu_backing_find_pa(uint64_t pa)
{
	auto i = allocations.find(pa);
	if (i == allocations.end())
		return nullptr;
	++i->second->refs;
	return i->second;
}

extern "C" void switch_gpu_backing_retain(switch_gpu_backing *p)
{
	if (p)
		++p->refs;
}

extern "C" void switch_gpu_backing_release(switch_gpu_backing *p)
{
	if (p)
		--p->refs;
}

extern "C" void switch_gpu_backing_describe(switch_gpu_backing *p, switch_gpu_backing_info *out)
{
	*out = {};
	out->allocation_id = p->id;
	out->allocation_generation = p->generation;
	out->page_count = uint32_t(p->pages.size());
	out->pages = p->pages.data();
	out->layout = p->layout;
}

extern "C" switch_gpu_backing *switch_gpu_backing_register(const uint64_t *pages, uint32_t,
							   uint32_t, void *owner,
							   void (*release)(void *))
{
	auto *p = switch_gpu_backing_find_pa(pages[0]);
	if (p)
		release(owner);
	return p;
}

extern "C" int switch_gpu_backing_token_retain(const switch_gpu_backing_token *)
{
	++tokenRefs;
	return 0;
}

extern "C" void switch_gpu_backing_token_release(const switch_gpu_backing_token *)
{
	--tokenRefs;
}

extern "C" int switch_gpu_backing_token_external_status(const switch_gpu_backing_token *p)
{
	const tgm_chan &chan = channelOf(*p);
	if (chan.killed && p->value >= chan.killed)
		return -5;
	return p->value > chan.completed ? 0 : semanticStatus;
}

extern "C" int switch_gpu_backing_token_physical_status(const switch_gpu_backing_token *p, int)
{
	const tgm_chan &chan = channelOf(*p);
	if (chan.killed && p->value >= chan.killed)
		return -5;
	return p->value > chan.completed ? 0 : 1;
}

extern "C" int switch_gpu_backing_begin_checked(switch_gpu_backing_use *uses, uint32_t count,
						const switch_gpu_backing_guard *, uint32_t,
						const switch_gpu_backing_token *token,
						switch_gpu_backing_transaction *out)
{
	if (guardError)
		return guardError;
	EXPECT_TRUE(entered);
	EXPECT_FALSE(locked);
	locked = true;
	*out = {};
	out->uses = uses;
	out->count = out->locked = out->prepared = count;
	out->completion = *token;
	return 0;
}

extern "C" int switch_gpu_backing_begin_conversion_checked(
	switch_gpu_backing_use *uses, uint32_t count, switch_gpu_cpu_lease *const *,
	uint32_t leases, const switch_gpu_backing_guard *guards, uint32_t ng,
	const switch_gpu_backing_token *token, switch_gpu_backing_transaction *out)
{
	leaseCount = leases;
	return switch_gpu_backing_begin_checked(uses, count, guards, ng, token, out);
}

extern "C" int switch_gpu_backing_dependencies(const switch_gpu_backing_transaction *,
					       switch_gpu_backing_token *out, uint32_t,
					       uint32_t *count)
{
	EXPECT_TRUE(locked);
	*count = 1;
	out[0] = {1, 2, SWITCH_GPU_ENGINE_VIC, 9};
	return 0;
}

extern "C" int switch_gpu_backing_promise_dependencies(switch_gpu_backing_transaction *,
						       switch_gpu_backing_token *out,
						       uint32_t capacity, uint32_t *count,
						       uint32_t ownFirst, uint32_t ownEnd)
{
	EXPECT_TRUE(locked);
	EXPECT_EQ(ownFirst, 0u);
	EXPECT_EQ(ownEnd, 0u);
	++promiseCalls;
	if (promiseError)
		return promiseError;
	if (*count + promiseDeps.size() > capacity)
		return -28;
	for (const auto &token : promiseDeps)
		out[(*count)++] = token;
	return 0;
}

extern "C" void switch_gpu_backing_commit(switch_gpu_backing_transaction *p)
{
	EXPECT_TRUE(locked);
	EXPECT_EQ(p->count, expectedCommitUses);
	lastCommittedUses = p->count;
	++commits;
	locked = false;
	*p = {};
}

extern "C" void switch_gpu_backing_abort(switch_gpu_backing_transaction *p)
{
	if (p->locked) {
		++aborts;
		locked = false;
	}
	*p = {};
}

extern "C" tgm_coh *tgm_coh_find_pa(uint64_t)
{
	return nullptr;
}

extern "C" void tgm_coh_lock(tgm_coh *)
{
}

extern "C" void tgm_coh_unlock(tgm_coh *)
{
}

extern "C" tgm_tiled **tgm_coh_tiled(tgm_coh *)
{
	static tgm_tiled *p = nullptr;
	return &p;
}

extern "C" void tgm_coherency_put(tgm_coh *)
{
}

bool SwitchGpuEventChannel::initialize()
{
	return true;
}

void SwitchGpuEventChannel::reset()
{
	++resets;
}

int SwitchGpuEventJob::prepareKernel(const switch_gpu_event_submission *p)
{
	clear();
	dirty_ = true;
	kernelPrepared_ = true;
	borrowedSignals_ = p ? p->signals : nullptr;
	signalCount_ = p ? p->signal_count : 0;
	return 0;
}

int SwitchGpuEventJob::sequenceSlow(SwitchGpuEventChannel &)
{
	EXPECT_FALSE(locked);
	++adoptions;
	return 0;
}

int SwitchGpuEventJob::appendSlow(switch_gpu_backing_token *, uint32_t, uint32_t *) const
{
	return 0;
}

int SwitchGpuEventJob::captureDependenciesSlow(switch_gpu_backing_token *deps, uint32_t count)
{
	capturedDeps.assign(deps, deps + count);
	return capture && !covered ? 1 : 0;
}

int SwitchGpuEventJob::inheritDependencies()
{
	EXPECT_FALSE(locked);
	covered = true;
	return 0;
}

int SwitchGpuEventJob::bindSlow(const switch_gpu_backing_token *)
{
	EXPECT_TRUE(locked);
	++binds;
	return 0;
}

void SwitchGpuEventJob::commitSlow()
{
	for (uint32_t i = 0; i < signalCount_; ++i)
		borrowedSignals_[i] = nullptr;
}

void SwitchGpuEventChannel::destroy()
{
}

void SwitchGpuEventJob::clearSlow()
{
	borrowedSignals_ = nullptr;
	signalCount_ = 0;
	kernelPrepared_ = false;
	dirty_ = false;
	channel_ = nullptr;
}

namespace
{
class CheckedCopy : public testing::Test
{
protected:
	std::vector<std::unique_ptr<switch_gpu_backing>> owners;
	std::vector<std::unique_ptr<IOMemoryDescriptor>> descriptors;

	void SetUp() override
	{
		maps = unmaps = execs = commits = aborts = tokenRefs = roomWaits =
			roomWaitsUnderQueueLock = adoptions = binds = leaseCount = channelsMade =
				resets = retirementPendingAtRoomWait = lastCommittedUses = 0;
		expectedCommitUses = 2;
		retireAtFullRing = false;
		replaced.clear();
		nextError = guardError = promiseError = 0;
		memoryCalls = memoryFailure = poolFrees = promiseCalls = 0;
		promiseDeps.clear();
		capturedDeps.clear();
		execDeps.clear();
		semanticStatus = 1;
		locked = entered = early = capture = covered = false;
		emulate = mappedSinceExec = false;
		memory = Memory{};
		syncpts.clear();
		gpu = {};
		allocations.clear();
		surfaceKinds.clear();
		canonicalMemories.clear();
		lastMappedKind = 0;
	}

	void TearDown() override
	{
		finish();
		switch_gpu_copy_mappings_clear(queue.space.vm, &queue.mappings);
		for (const auto &p : owners)
			EXPECT_EQ(p->refs, 1u);
		for (const auto &p : descriptors) {
			EXPECT_EQ(p->refs, 1u);
			EXPECT_EQ(p->prepared, 1u);
		}
		EXPECT_EQ(tokenRefs, 0u);
		EXPECT_EQ(maps, unmaps);
		tgm_mem_del(&queue.space.push);
		tgm_mem_del(&queue.space.fence);
		free(queue.space.words);
		free(queue.dependencies);
		if (queue.lock)
			IOLockFree(queue.lock);
		queue.~Copier();
		new (&queue) Copier{};
	}

	std::pair<IOMemoryDescriptor *, switch_gpu_backing *> allocation(uint32_t prefix = 0,
									 uint32_t pageCount = 4)
	{
		auto b = std::make_unique<switch_gpu_backing>();
		b->id = owners.size() + 1;
		b->bytes.assign(size_t(pageCount) * 4096, 0);
		for (uint32_t i = 0; i < pageCount; i++)
			b->pages.push_back((b->id << 28) + uint64_t(i) * 4096);
		auto d = std::make_unique<IOMemoryDescriptor>();
		for (uint32_t i = 0; i < prefix; i++)
			d->pages.push_back(0x90000000 + i * 4096);
		d->pages.insert(d->pages.end(), b->pages.begin(), b->pages.end());
		d->length = d->pages.size() * 4096;
		auto result = std::pair(d.get(), b.get());
		allocations[b->pages[0]] = b.get();
		owners.push_back(std::move(b));
		descriptors.push_back(std::move(d));
		return result;
	}

	unsigned calls = 0;
	int callbackStatus = 42;

	static void callback(void *p, int status)
	{
		auto &f = *static_cast<CheckedCopy *>(p);
		++f.calls;
		f.callbackStatus = status;
	}

	int copy(std::pair<IOMemoryDescriptor *, switch_gpu_backing *> a,
		 std::pair<IOMemoryDescriptor *, switch_gpu_backing *> b,
		 uint64_t descriptorOffset = 0,
		 const switch_gpu_copy_ownership *ownership = nullptr,
		 const tegra_gm20b_ce_wait *wait = nullptr)
	{
		tegra_gm20b_ce_plane src = {a.first, descriptorOffset, 256},
				     dst = {b.first, 0, 256};
		tegra_gm20b_ce_done done = {TEGRA_GM20B_CE_NO_SYNCPT, callback, this};
		return tegra_gm20b_ce_copy_plane_checked(&src, &dst, 256, 8, wait, &done, a.second,
							 0, b.second, 0, ownership, nullptr);
	}
};

TEST_F(CheckedCopy, FailedOpenIsUndoneAndTheNextCopyOpensAgain)
{
	auto a = allocation(), b = allocation();
	memoryFailure = 1;
	EXPECT_EQ(copy(a, b), -12);
	EXPECT_EQ(poolFrees, 1u);
	EXPECT_EQ(calls, 0u);
	ASSERT_EQ(copy(a, b), 0);
	finish();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, 0);
}

TEST_F(CheckedCopy, WarmCopiesKeepPreparedDescriptorsAndMappings)
{
	auto a = allocation(), b = allocation();
	for (unsigned i = 0; i < 1000; i++) {
		ASSERT_EQ(copy(a, b), 0);
		finish();
	}
	EXPECT_EQ(maps, 2u);
	EXPECT_EQ(a.first->prepares, 1u);
	EXPECT_EQ(b.first->prepares, 1u);
	EXPECT_EQ(a.first->walks, 4u);
	EXPECT_EQ(calls, 1000u);
}

// A pass that sees copies end hands their retirement to the backings' retirement work, which that pass schedules anyway:
// no thread call of the copy queue's own.
TEST_F(CheckedCopy, ACompletedCopyTakesNoThreadCallOfItsOwn)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	ASSERT_EQ(copy(b, a), 0);
	switchCopyThreadCalls = retirementRequests = 0;
	gpu.completed = gpu.submitted;
	pass();
	EXPECT_EQ(switchCopyThreadCalls, 0u) << "thread calls of the copy queue's own for one pass";
	EXPECT_GE(retirementRequests, 1u);
	pump();
	EXPECT_EQ(calls, 2u);
	EXPECT_EQ(tokenRefs, 0u);
}

// The retirement work never waits for the queue's lock, which a submission holds across its wait for room: it asks the
// holder, which brings the work back once it lets the lock go.
TEST_F(CheckedCopy, RetirementNeverWaitsForTheQueuesLock)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	gpu.completed = gpu.submitted;
	pass();
	std::atomic<int> step{0};
	std::thread holder([&] {
		IOLockLock(queue.lock);
		step.store(1);
		while (step.load() != 2)
			;
		IOLockUnlock(queue.lock);
		copyUnlocked();
	});
	while (step.load() != 1)
		;
	pump();
	EXPECT_EQ(calls, 0u) << "retired under another thread's hold of the lock";
	EXPECT_FALSE(retirementPending);
	step.store(2);
	holder.join();
	EXPECT_TRUE(retirementPending) << "the holder brings the retirement back";
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(tokenRefs, 0u);
}

TEST_F(CheckedCopy, PhysicalCompletionWaitsForSemanticAuthority)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	finish(0);
	EXPECT_EQ(calls, 0u);
	EXPECT_EQ(tokenRefs, 1u);
	EXPECT_EQ(queue.mappings.descriptors[0].users, 1u);
	semanticStatus = -5;
	switch_gpu_copy_completed();
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, -5);
	EXPECT_EQ(tokenRefs, 0u);
}

TEST_F(CheckedCopy, EarlyInterruptCannotLoseAcceptedLifetime)
{
	auto a = allocation(), b = allocation();
	early = true;
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(calls, 0u);
	EXPECT_EQ(tokenRefs, 1u);
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(tokenRefs, 0u);
}

TEST_F(CheckedCopy, RingWaitAndSemanticCaptureOccurOutsideOwnershipLocks)
{
	auto a = allocation(), b = allocation();
	nextError = -11;
	capture = true;
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(roomWaits, 1u);
	EXPECT_TRUE(covered);
	EXPECT_EQ(commits, 1u);
	EXPECT_EQ(execs, 2u);
}

TEST_F(CheckedCopy, TheQueueLockIsFreeWhileACopyWaitsForRoom)
{
	auto a = allocation(), b = allocation();
	nextError = -11;
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(roomWaits, 1u);
	// base 1: queue.lock held across the wait for ring room
	EXPECT_EQ(roomWaitsUnderQueueLock, 0u);
}

// A retirement asked while a copy held the lock (its exec found the ring full) runs during that copy's wait for room,
// not after it: the wait lets the lock go, and every unlock but retire's own brings an asked retirement back.
TEST_F(CheckedCopy, ARetirementAskedBeforeARoomWaitRunsDuringIt)
{
	auto a = allocation(), b = allocation(), c = allocation(), d = allocation();
	ASSERT_EQ(copy(a, b), 0);
	gpu.completed = gpu.submitted;
	pass();
	retirementPending = false;
	nextError = -11;
	retireAtFullRing = true;
	ASSERT_EQ(copy(c, d), 0);
	EXPECT_EQ(roomWaits, 1u);
	EXPECT_EQ(retirementPendingAtRoomWait, 1u)
		<< "the asked retirement waited for the copy's end";
	pump();
	EXPECT_EQ(calls, 1u);
}

TEST_F(CheckedCopy, GuardFailurePublishesNothingAndCallsNobody)
{
	auto a = allocation(), b = allocation();
	guardError = SWITCH_GPU_BACKING_STALE;
	EXPECT_EQ(copy(a, b), SWITCH_GPU_BACKING_STALE);
	EXPECT_EQ(execs, 0u);
	EXPECT_EQ(calls, 0u);
	EXPECT_EQ(tokenRefs, 0u);
}

TEST_F(CheckedCopy, DescriptorBaseOffsetIsCheckedAgainstAllocationOrigin)
{
	auto a = allocation(1), b = allocation();
	ASSERT_EQ(copy(a, b, 4096), 0);
	finish();
	EXPECT_EQ(copy(a, b, 0), -22);
	EXPECT_EQ(execs, 1u);
}

TEST_F(CheckedCopy, OwnedConversionReservationReachesExactTransaction)
{
	auto a = allocation(), b = allocation();
	auto *lease = reinterpret_cast<switch_gpu_cpu_lease *>(uintptr_t(1));
	const switch_gpu_copy_ownership ownership = {&lease, 1, nullptr, 0};
	ASSERT_EQ(copy(a, b, 0, &ownership), 0);
	EXPECT_EQ(leaseCount, 1u);
}

TEST_F(CheckedCopy, RejectedLaterStageKeepsAcceptedPrefixAlive)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	nextError = -5;
	EXPECT_EQ(copy(a, b), -5);
	EXPECT_EQ(tokenRefs, 1u);
	EXPECT_EQ(calls, 0u);
	finish();
	EXPECT_EQ(calls, 1u);
}

// A VIC copy back (a syncpoint wait, then the rows) in the slot a shorter copy used last, with warm mappings and no
// host-written surface: the host fetches what was written for it, not the last push's L2 lines and the zero words past
// them (PBENTRY after that push's LAUNCH_DMA on the device).
TEST_F(CheckedCopy, ARewrittenSlotIsFetchedAsWritten)
{
	emulate = true;
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	finish();
	const tegra_gm20b_ce_wait afterVic = {7, 3, 0, 0};
	ASSERT_EQ(copy(a, b, 0, nullptr, &afterVic), 0);
	ASSERT_EQ(syncpts.size(), 1u);
	EXPECT_FALSE(syncpts[0].incr);
	EXPECT_EQ(syncpts[0].id, 7u);
	EXPECT_EQ(syncpts[0].threshold, 3u);
}

// The copy engine's predicate is proven only on a 16-byte-aligned structure (Mesa's nak
// hw_tests): a guard word at 8 mod 16 is refused, not left to a unit that may read the 16 bytes
// below it.
TEST_F(CheckedCopy, APredicateWordOffSixteenBytesIsRefused)
{
	auto a = allocation(), b = allocation();
	const tegra_gm20b_ce_wait off = {7, 3, 1, 8}, on = {7, 3, 1, 16};
	EXPECT_EQ(copy(a, b, 0, nullptr, &off), -22);
	EXPECT_EQ(copy(a, b, 0, nullptr, &on), 0);
}

// The same push length in a rewritten slot: a stale fetch would run the slot's last copy again, and report success.
TEST_F(CheckedCopy, ASameShapeCopyInARewrittenSlotMovesItsOwnPlanes)
{
	emulate = true;
	auto a = allocation(), b = allocation();
	std::fill(a.second->bytes.begin(), a.second->bytes.end(), 0xa1);
	ASSERT_EQ(copy(a, b), 0);
	finish();
	EXPECT_EQ(b.second->bytes[0], 0xa1);
	std::fill(a.second->bytes.begin(), a.second->bytes.end(), 0xc3);
	ASSERT_EQ(copy(b, a), 0);
	finish();
	EXPECT_EQ(a.second->bytes[0], 0xa1);
	EXPECT_EQ(b.second->bytes[0], 0xa1);
}
}

// The kill left nothing of the old channel's copies to order behind: the next copy goes on a new channel at once, and
// the killed one fails alone when its retirement runs.
TEST_F(CheckedCopy, AKilledChannelTakesTheNextCopyOnANewChannelBeforeItsCopiesRetire)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	kill();
	ASSERT_EQ(copy(b, a), 0);
	EXPECT_EQ(channelsMade, 2u);
	EXPECT_EQ(resets, 1u);
	EXPECT_EQ(calls, 0u);
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, -5);
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(channelsMade, 2u);
	EXPECT_EQ(resets, 1u);
	finish();
	EXPECT_EQ(calls, 3u);
	EXPECT_EQ(callbackStatus, 0);
}

// A failed event order starts over at once while the channel keeps running its copies; the copy behind the failure
// that fails with it belongs to the old order and does not restart the new one. The channel, whose timeline keeps the
// failure, is replaced at the first copy that finds it idle.
TEST_F(CheckedCopy, AFailedEventOrderStartsOverWithoutRefusingAndTheChannelGoesWhenIdle)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	ASSERT_EQ(copy(b, a), 0);
	gpu.completed = 1;
	semanticStatus = -5;
	irq(irqContext);
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, -5);
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(channelsMade, 1u);
	EXPECT_EQ(resets, 1u);
	gpu.completed = 2;
	irq(irqContext);
	pump();
	EXPECT_EQ(calls, 2u);
	ASSERT_EQ(copy(b, a), 0);
	EXPECT_EQ(channelsMade, 1u);
	EXPECT_EQ(resets, 1u);
	finish();
	EXPECT_EQ(calls, 4u);
	EXPECT_EQ(callbackStatus, 0);
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(channelsMade, 2u);
	EXPECT_EQ(resets, 1u);
}

// The one refusal left: a copy done on the GPU whose events are still pending must complete before what follows, and a
// new order cannot follow it without inheriting the kill's failure.
TEST_F(CheckedCopy, ACopyWaitingOnlyForItsEventsHoldsTheRestartUntilItRetires)
{
	auto a = allocation(), b = allocation();
	ASSERT_EQ(copy(a, b), 0);
	ASSERT_EQ(copy(b, a), 0);
	gpu.completed = 1;
	semanticStatus = 0;
	kill();
	pump();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, -5);
	EXPECT_EQ(copy(a, b), -16);
	EXPECT_EQ(channelsMade, 1u);
	semanticStatus = 1;
	switch_gpu_copy_completed();
	pump();
	EXPECT_EQ(calls, 2u);
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(channelsMade, 2u);
}

TEST_F(CheckedCopy, PartialInitializationReturnsItsControlAllocation)
{
	auto a = allocation(), b = allocation();
	memoryFailure = 2;
	EXPECT_EQ(copy(a, b), -12);
	EXPECT_EQ(poolFrees, 1u);
	EXPECT_EQ(queue.space.vm, nullptr);
	EXPECT_EQ(queue.space.push, nullptr);
	EXPECT_EQ(queue.space.fence, nullptr);
	EXPECT_EQ(queue.space.words, nullptr);
	EXPECT_EQ(queue.dependencies, nullptr);
	EXPECT_EQ(execs, 0u);
}

TEST_F(CheckedCopy, CopyMappingChecksTiledKindAndEvictsIdleConflictingSlot)
{
	auto a = allocation();
	tgm_mem canonical{a.second->pages.data()};
	canonicalMemories[a.second] = &canonical;
	SwitchGpuCopyMappings cache{};
	SwitchGpuCopyMapping *first = nullptr, *second = nullptr;
	ASSERT_EQ(switch_gpu_copy_mapping(&space, &cache, a.first, 0, a.second, 0, 4096, true,
					  &first),
		  0);
	EXPECT_EQ(first->mapping->tiledKind, 0xfeu);
	EXPECT_EQ(lastMappedKind, 0xfeu);
	switch_gpu_copy_mapping_put(first);

	surfaceKinds[a.second->pages[0]] = 0xdbu;
	ASSERT_EQ(switch_gpu_copy_mapping(&space, &cache, a.first, 0, a.second, 0, 4096, true,
					  &second),
		  0);
	EXPECT_EQ(second->mapping->tiledKind, 0xdbu);
	EXPECT_EQ(second->mapping->memory, &canonical);
	EXPECT_EQ(lastMappedKind, 0xdbu);
	EXPECT_EQ(unmaps, 2u);
	switch_gpu_copy_mapping_put(second);
	switch_gpu_copy_mappings_clear(&space, &cache);
}

TEST_F(CheckedCopy, WriterPromisesAreRequestedAfterEventCaptureAndPassedToExec)
{
	auto a = allocation(), b = allocation();
	promiseDeps = {{7, 0, SWITCH_GPU_ENGINE_PROMISE, 2048}};
	ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(promiseCalls, 1u);
	ASSERT_EQ(capturedDeps.size(), 1u);
	EXPECT_EQ(capturedDeps[0].engine, uint32_t(SWITCH_GPU_ENGINE_VIC));
	ASSERT_EQ(execDeps.size(), 2u);
	EXPECT_EQ(execDeps[1].engine, uint32_t(SWITCH_GPU_ENGINE_PROMISE));
	EXPECT_EQ(execDeps[1].queue, 2048u);
	EXPECT_EQ(execDeps[1].value, 7u);
}

TEST_F(CheckedCopy, WriterPromiseErrorAbortsWithoutBindingOrExecuting)
{
	auto a = allocation(), b = allocation();
	promiseError = -28;
	EXPECT_EQ(copy(a, b), -28);
	EXPECT_EQ(promiseCalls, 1u);
	EXPECT_EQ(binds, 0u);
	EXPECT_EQ(execs, 0u);
	EXPECT_EQ(aborts, 1u);
	EXPECT_EQ(tokenRefs, 0u);
}

TEST_F(CheckedCopy, QueuedFlushesCoalesceWhenBusyAndPropagateTlbInvalAll)
{
	auto a = allocation(), b = allocation();
	for (uint32_t i = 0; i < Jobs; ++i)
		ASSERT_EQ(copy(a, b), 0);
	EXPECT_EQ(execs, Jobs);

	unsigned doneCount = 0;
	auto onDone = [](void *arg, int status) {
		EXPECT_EQ(status, 0);
		++*static_cast<unsigned *>(arg);
	};
	EXPECT_EQ(switch_gpu_copy_l2_flush_queued(onDone, &doneCount, 0), 0);
	EXPECT_EQ(switch_gpu_copy_l2_flush_queued(onDone, &doneCount, 1), 0);
	EXPECT_EQ(execs, Jobs) << "all slots busy: queued without submitting";
	EXPECT_EQ(doneCount, 0u);

	finish();
	EXPECT_EQ(execs, Jobs + 1u) << "both queued flushes coalesced into one GPU flush";
	EXPECT_TRUE(lastExecFlags & SWITCH_GPU_SUBMIT_L2_FLUSH_INVALIDATE);
	EXPECT_TRUE(lastExecFlags & SWITCH_GPU_SUBMIT_TLB_INVAL_ALL);
	EXPECT_EQ(doneCount, 0u);

	finish();
	EXPECT_EQ(doneCount, 2u);
}

TEST_F(CheckedCopy, TiledToTiledCopyEmulatesBetweenDistinctBlockLinearLayouts)
{
	emulate = true;
	tgm_layout srcLayout = {}, dstLayout = {};
	ASSERT_TRUE(tgm_layout_tiled(32, 24, 4, &srcLayout));
	dstLayout = srcLayout;
	dstLayout.y_log2 = 1;
	dstLayout.row_bytes = srcLayout.row_bytes + 64;
	dstLayout.rows = 32;
	dstLayout.align = 4096;
	dstLayout.bytes = (uint64_t(dstLayout.row_bytes) * dstLayout.rows + dstLayout.align - 1) /
			  dstLayout.align * dstLayout.align;

	auto a = allocation(0, uint32_t((srcLayout.bytes + 4095) / 4096));
	auto b = allocation(0, uint32_t((dstLayout.bytes + 4095) / 4096));
	a.second->layout.plane_count = 1;
	a.second->layout.planes[0] = {0,
				      srcLayout.bytes,
				      srcLayout.width,
				      srcLayout.height,
				      srcLayout.row_bytes,
				      srcLayout.bpp,
				      SWITCH_GPU_BACKING_BLOCK_LINEAR,
				      srcLayout.y_log2};
	b.second->layout.plane_count = 1;
	b.second->layout.planes[0] = {0,
				      dstLayout.bytes,
				      dstLayout.width,
				      dstLayout.height,
				      dstLayout.row_bytes,
				      dstLayout.bpp,
				      SWITCH_GPU_BACKING_BLOCK_LINEAR,
				      dstLayout.y_log2};

	std::vector<uint8_t> rows(size_t(srcLayout.width) * srcLayout.height * srcLayout.bpp);
	for (size_t i = 0; i < rows.size(); ++i)
		rows[i] = uint8_t(i * 37 + 13);
	tgm_layout_write(&srcLayout, a.second->bytes.data(), 0, 0, srcLayout.width,
			 srcLayout.height, rows.data(), srcLayout.width * srcLayout.bpp);

	const tegra_gm20b_ce_plane src = {a.first, 0, 0}, dst = {b.first, 0, 0};
	const tegra_gm20b_ce_done done = {TEGRA_GM20B_CE_NO_SYNCPT, callback, this};
	ASSERT_EQ(tegra_gm20b_ce_copy_plane_checked(&src, &dst, srcLayout.width * srcLayout.bpp,
						    srcLayout.height, nullptr, &done, a.second, 0,
						    b.second, 0, nullptr, nullptr),
		  0);
	finish();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, 0);

	std::vector<uint8_t> gotRows(rows.size(), 0);
	tgm_layout_read(&dstLayout, b.second->bytes.data(), 0, 0, dstLayout.width, dstLayout.height,
			gotRows.data(), dstLayout.width * dstLayout.bpp);
	EXPECT_EQ(gotRows, rows);

	b.second->layout.planes[0].width = srcLayout.width * 2;
	b.second->layout.planes[0].bytes_per_element = 2;
	EXPECT_EQ(tegra_gm20b_ce_copy_plane_checked(&src, &dst, srcLayout.width * srcLayout.bpp,
						    srcLayout.height, nullptr, &done, a.second, 0,
						    b.second, 0, nullptr, nullptr),
		  -22);
	EXPECT_EQ(execs, 1u);
}

TEST_F(CheckedCopy, FillPlaneEmulatesLargeMultiLineAndStridedPitchFills)
{
	emulate = true;
	expectedCommitUses = 1;

	constexpr uint32_t kPages = 72;
	constexpr uint32_t kTotalBytes = kPages * 4096;
	auto buf = allocation(0, kPages);
	std::fill(buf.second->bytes.begin(), buf.second->bytes.end(), 0x55);

	const tegra_gm20b_ce_plane dst = {buf.first, 0, kTotalBytes};
	const tegra_gm20b_ce_wait wait = {19, 42, 0, 0};
	const tegra_gm20b_ce_done done = {20, callback, this};
	const uint32_t pattern = 0xa1b2c3d4u;
	ASSERT_EQ(tegra_gm20b_ce_fill_plane_checked(&dst, kTotalBytes, 1, pattern, 0, &wait, &done,
						    buf.second, 0, nullptr, nullptr),
		  0);
	EXPECT_EQ(lastCommittedUses, 1u);
	EXPECT_EQ(calls, 0u) << "async DMA fill must not spin-wait for completion";
	finish();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, 0);
	ASSERT_EQ(syncpts.size(), 1u + TGM_SYNCPT_INCRS);
	EXPECT_FALSE(syncpts.front().incr);
	EXPECT_EQ(syncpts.front().id, 19u);
	EXPECT_TRUE(syncpts.back().incr);
	EXPECT_EQ(syncpts.back().id, 20u);
	for (uint32_t i = 0; i < kTotalBytes; ++i)
		ASSERT_EQ(buf.second->bytes[i], uint8_t(pattern >> (8 * (i & 3)))) << i;

	auto rect = allocation(0, 4);
	std::fill(rect.second->bytes.begin(), rect.second->bytes.end(), 0xee);
	const tegra_gm20b_ce_plane rectDst = {rect.first, 0, 256};
	ASSERT_EQ(tegra_gm20b_ce_fill_plane_checked(&rectDst, 96, 8, 0x3cu, 1, nullptr, &done,
						    rect.second, 0, nullptr, nullptr),
		  0);
	finish();
	EXPECT_EQ(calls, 2u);
	for (uint32_t y = 0; y < 8; ++y)
		for (uint32_t x = 0; x < 256; ++x)
			ASSERT_EQ(rect.second->bytes[y * 256 + x], x < 96 ? 0x3c : 0xee);
}

TEST_F(CheckedCopy, FillPlaneEmulatesBlockLinearTiledFill)
{
	emulate = true;
	expectedCommitUses = 1;
	tgm_layout tiled = {};
	ASSERT_TRUE(tgm_layout_tiled(32, 24, 4, &tiled));
	auto surf = allocation(0, uint32_t(tiled.bytes / 4096));
	std::fill(surf.second->bytes.begin(), surf.second->bytes.end(), 0x77);
	surf.second->layout.plane_count = 1;
	surf.second->layout.planes[0] = {0,
					 tiled.bytes,
					 tiled.width,
					 tiled.height,
					 tiled.row_bytes,
					 tiled.bpp,
					 SWITCH_GPU_BACKING_BLOCK_LINEAR,
					 tiled.y_log2};

	const tegra_gm20b_ce_plane dst = {surf.first, 0, 0};
	const tegra_gm20b_ce_done done = {TEGRA_GM20B_CE_NO_SYNCPT, callback, this};
	const uint32_t value = 0x10203040u;
	ASSERT_EQ(tegra_gm20b_ce_fill_plane_checked(&dst, tiled.width * tiled.bpp, tiled.height,
						    value, 0, nullptr, &done, surf.second, 0,
						    nullptr, nullptr),
		  0);
	finish();
	EXPECT_EQ(calls, 1u);
	EXPECT_EQ(callbackStatus, 0);

	std::vector<uint8_t> rows(size_t(tiled.width) * tiled.height * tiled.bpp, 0);
	tgm_layout_read(&tiled, surf.second->bytes.data(), 0, 0, tiled.width, tiled.height,
			rows.data(), tiled.width * tiled.bpp);
	for (size_t i = 0; i < rows.size(); ++i)
		ASSERT_EQ(rows[i], uint8_t(value >> (8 * (i & 3)))) << i;
}

TEST_F(CheckedCopy, FillPlaneRefusesInvalidAlignmentPredicationAndLayout)
{
	expectedCommitUses = 1;
	auto buf = allocation();
	const tegra_gm20b_ce_plane dst = {buf.first, 0, 256};
	const tegra_gm20b_ce_plane badOff = {buf.first, 8, 256};
	const tegra_gm20b_ce_plane badPitch = {buf.first, 0, 64};
	const tegra_gm20b_ce_wait pred = {7, 3, 1, 0};
	const tegra_gm20b_ce_done done = {TEGRA_GM20B_CE_NO_SYNCPT, callback, this};

	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&dst, 256, 4, 0, 0, &pred, &done, buf.second, 0,
						    nullptr, nullptr),
		  -22);
	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&badOff, 256, 4, 0, 0, nullptr, &done,
						    buf.second, 0, nullptr, nullptr),
		  -22);
	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&badPitch, 128, 4, 0, 0, nullptr, &done,
						    buf.second, 0, nullptr, nullptr),
		  -22);
	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&dst, 102, 4, 0x12345678u, 0, nullptr, &done,
						    buf.second, 0, nullptr, nullptr),
		  -22);
	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&dst, 0, 4, 0, 1, nullptr, &done, buf.second, 0,
						    nullptr, nullptr),
		  -22);

	tgm_layout bpp1 = {};
	ASSERT_TRUE(tgm_layout_tiled(64, 16, 1, &bpp1));
	auto tiled = allocation(0, uint32_t(bpp1.bytes / 4096));
	tiled.second->layout.plane_count = 1;
	tiled.second->layout.planes[0] = {0,
					  bpp1.bytes,
					  bpp1.width,
					  bpp1.height,
					  bpp1.row_bytes,
					  bpp1.bpp,
					  SWITCH_GPU_BACKING_BLOCK_LINEAR,
					  bpp1.y_log2};
	const tegra_gm20b_ce_plane tiledDst = {tiled.first, 0, 0};
	EXPECT_EQ(tegra_gm20b_ce_fill_plane_checked(&tiledDst, bpp1.width, bpp1.height, 0x12345678u,
						    0, nullptr, &done, tiled.second, 0, nullptr,
						    nullptr),
		  -22);
	EXPECT_EQ(execs, 0u);
	EXPECT_EQ(calls, 0u);
	EXPECT_EQ(tokenRefs, 0u);
}
