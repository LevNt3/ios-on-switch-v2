// SPDX-License-Identifier: MIT
#pragma once
#include <stdexcept>
#include "switch_gpu_cached_zero_stubs.h"
#include "drivers/TegraGM20B/TegraGM20BGpu.h"

struct tgm_vm {};

struct tgm_mem {
	const uint64_t *pages;
	uint32_t count;
};

struct switch_gpu_mapping {
	uint64_t address, bytes;
};

struct tgm_chan {
	uint32_t submitted = 0, completed = 0;
	bool failed = false;
};

std::atomic<unsigned> switch_zero_sleepers{0};
uint64_t switch_zero_now = 1000000000;

namespace switch_kqueue_fixture
{
inline tgm_vm space;
inline tgm_chan gpu;
inline void (*fenceCallback)(void *) = nullptr;
inline void *fenceContext = nullptr;
inline uint64_t kmapVa = 0x800000;
inline uint64_t nextCheckNs = 0;
inline unsigned progressChecks = 0;
inline void (*onBeforeCompleted)(tgm_chan *) = nullptr;

inline void pump()
{
	for (auto call : switch_zero_calls)
		if (call->pending.exchange(false))
			call->fn(call->arg, nullptr);
}
}  // namespace switch_kqueue_fixture

#ifndef SWITCH_KQUEUE_CUSTOM_CACHE
void switch_zero_cache(const char *, uintptr_t)
{
}
#endif

#ifndef SWITCH_KQUEUE_NO_PANIC
[[noreturn]] void panic(const char *message, ...)
{
	throw std::runtime_error(message ? message : "panic");
}
#endif

extern "C" {
void tgm_pool_free(void *, uint64_t, uint64_t)
{
}

int tgm_vm_new(tgm_vm **out)
{
	*out = &switch_kqueue_fixture::space;
	return 0;
}

void tgm_vm_del(tgm_vm **out)
{
	*out = nullptr;
}

void tgm_vm_claim(tgm_vm *, const void *)
{
}

int tgm_mem_new(tgm_vm *, const uint64_t *pages, uint32_t count, tgm_mem **out)
{
	*out = new tgm_mem{pages, count};
	return 0;
}

void tgm_mem_del(tgm_mem **value)
{
	delete *value;
	*value = nullptr;
}

int tgm_vm_kmap(tgm_vm *, tgm_mem *, uint64_t, uint64_t *va)
{
	*va = switch_kqueue_fixture::kmapVa;
	return 0;
}

#ifndef SWITCH_KQUEUE_NO_VM_MAP_WRAPPER
int switch_gpu_vm_map_volatile(tgm_vm *, uint64_t, uint64_t, tgm_mem *, uint64_t, uint8_t, int, int,
			       switch_gpu_mapping **);

int switch_gpu_vm_map(tgm_vm *vm, uint64_t va, uint64_t bytes, tgm_mem *mem, uint64_t offset,
		      uint8_t kind, int readOnly, switch_gpu_mapping **out)
{
	return switch_gpu_vm_map_volatile(vm, va, bytes, mem, offset, kind, readOnly, 0, out);
}

void switch_gpu_mapping_mark_l2_flushed(switch_gpu_mapping *)
{
}
#endif

#ifndef SWITCH_KQUEUE_NO_COPY_CHAN
int tgm_chan_new_copy(tgm_vm *, const void *, volatile uint32_t *, uint64_t, const char *, int,
		      tgm_chan **out)
{
	switch_kqueue_fixture::gpu = {};
	*out = &switch_kqueue_fixture::gpu;
	return 0;
}
#endif

void tgm_chan_del(tgm_chan **chan)
{
	*chan = nullptr;
}

void tgm_chan_on_fence(tgm_chan *, void (*fn)(void *), void *arg)
{
	switch_kqueue_fixture::fenceCallback = fn;
	switch_kqueue_fixture::fenceContext = arg;
}

uint32_t tgm_chan_error(tgm_chan *chan)
{
	return chan->failed ? 1u : 0u;
}

uint32_t tgm_chan_completed(tgm_chan *chan)
{
	if (switch_kqueue_fixture::onBeforeCompleted)
		switch_kqueue_fixture::onBeforeCompleted(chan);
	return chan->completed;
}

uint32_t tgm_chan_settled(tgm_chan *chan, int *failed)
{
	const uint32_t done = tgm_chan_completed(chan);
	*failed = chan->failed ? 1 : 0;
	return done;
}

uint64_t tgm_chan_check_progress(tgm_chan *, const char *, uint32_t)
{
	++switch_kqueue_fixture::progressChecks;
	return switch_kqueue_fixture::nextCheckNs;
}
}
