// SPDX-License-Identifier: MIT
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_fixture.h"
#include "drivers/TegraGM20B/test/exec/switch_gpu_exec_sched_harness.h"

namespace
{
struct WorkItem {
	void (*fn)(void *);
	void *arg;
	bool pending;
	uint64_t at;
};

uint64_t gNowNs = 10ULL * 1000ULL * 1000ULL * 1000ULL;
std::vector<WorkItem *> gWorks;
std::atomic<uint64_t> gMutexTakes;
thread_local unsigned gHeldMutexes;
}  // namespace

extern "C" {
uint64_t switch_sched_now_ns(void)
{
	return gNowNs;
}

void switch_sched_set_now_ns(uint64_t ns)
{
	gNowNs = ns;
}

void switch_sched_clear_works(void)
{
	for (WorkItem *w : gWorks)
		w->pending = false;
}

uint64_t switch_sched_next_timer_ns(void)
{
	uint64_t earliest = 0;
	for (const WorkItem *w : gWorks) {
		if (!w->pending)
			continue;
		if (!earliest || w->at < earliest)
			earliest = w->at;
	}
	return earliest;
}

void switch_sched_run_due(void)
{
	for (bool ran = true; ran;) {
		ran = false;
		for (WorkItem *w : gWorks) {
			if (w->pending && w->at <= gNowNs) {
				w->pending = false;
				w->fn(w->arg);
				ran = true;
			}
		}
	}
}

void *switch_exec_host_alloc(uint64_t bytes)
{
	return std::calloc(1, bytes);
}

void switch_exec_host_free(void *block)
{
	std::free(block);
}

void *switch_linux_mutex_alloc(void)
{
	return new std::mutex;
}

void switch_linux_mutex_free(void *mutex)
{
	delete static_cast<std::mutex *>(mutex);
}

void *switch_linux_mutex_of(void **slot)
{
	if (!*slot)
		*slot = switch_linux_mutex_alloc();
	return *slot;
}

void switch_linux_mutex_lock(void *mutex) __attribute__((no_thread_safety_analysis))
{
	static_cast<std::mutex *>(mutex)->lock();
	++gMutexTakes;
	++gHeldMutexes;
}

void switch_linux_mutex_unlock(void *mutex) __attribute__((no_thread_safety_analysis))
{
	--gHeldMutexes;
	static_cast<std::mutex *>(mutex)->unlock();
}

bool switch_linux_mutex_trylock(void *mutex) __attribute__((no_thread_safety_analysis))
{
	const bool taken = static_cast<std::mutex *>(mutex)->try_lock();
	if (taken) {
		++gMutexTakes;
		++gHeldMutexes;
	}
	return taken;
}

uint64_t switch_exec_mutex_takes(void)
{
	return gMutexTakes.load();
}

int switch_exec_mutex_held(void)
{
	return gHeldMutexes != 0 ? 1 : 0;
}

uint64_t switch_linux_nanotime(void)
{
	return gNowNs;
}

uint64_t switch_linux_abstime_to_ns(uint64_t abstime)
{
	return abstime;
}

unsigned long switch_linux_irq_save(void)
{
	return 1;
}

void switch_linux_irq_restore(unsigned long)
{
}

uintptr_t switch_linux_model_thread(void)
{
	return 1;
}

void switch_linux_spin_contended(void *, uintptr_t)
{
	ADD_FAILURE() << "unexpected spinlock contention";
}

void *switch_linux_call_alloc(void (*fn)(void *), void *arg)
{
	auto *item = new WorkItem{fn, arg, false, 0};
	gWorks.push_back(item);
	return item;
}

bool switch_linux_call_enter(void *call)
{
	auto *item = static_cast<WorkItem *>(call);
	const bool was = item->pending;
	item->pending = true;
	item->at = gNowNs;
	return was;
}

bool switch_linux_call_enter_after(void *call, uint64_t delay_ns)
{
	auto *item = static_cast<WorkItem *>(call);
	const bool was = item->pending;
	item->pending = true;
	item->at = gNowNs + delay_ns;
	return was;
}

bool switch_linux_call_cancel(void *call)
{
	auto *item = static_cast<WorkItem *>(call);
	const bool was = item->pending;
	item->pending = false;
	return was;
}

bool switch_linux_call_cancel_wait(void *call)
{
	return switch_linux_call_cancel(call);
}

void switch_linux_wakeup(const void *)
{
}

void switch_linux_udelay(uint64_t)
{
}

void switch_linux_usleep_range(uint64_t, uint64_t)
{
}

bool switch_linux_can_sleep(void)
{
	return true;
}

void nvxnu_pass_run(void (*fn)(void *), void *arg)
{
	fn(arg);
}

int nvxnu_pass_try(void (*fn)(void *), void *arg)
{
	fn(arg);
	return 1;
}

int proc_selfpid(void)
{
	return 42;
}

int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	if (!size)
		return 0;
	va_list args = {};
	va_start(args, fmt);
	const int n = std::vsnprintf(buf, size, fmt, args);
	va_end(args);
	if (n < 0)
		return 0;
	return static_cast<size_t>(n) >= size ? static_cast<int>(size - 1) : n;
}

void nvxnu_log(const char *format, ...)
{
	char line[512];
	va_list arguments = {};
	va_start(arguments, format);
	std::vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	ADD_FAILURE() << "nvxnu_log: " << line;
}

void nvxnu_stats(const char *, ...)
{
}

[[noreturn]] void nvxnu_panic(const char *format, ...)
{
	va_list arguments = {};
	va_start(arguments, format);
	std::vfprintf(stderr, format, arguments);
	va_end(arguments);
	std::fputc('\n', stderr);
	std::abort();
}

void nvxnu_kdebug(uint32_t, uint64_t, uint64_t, uint64_t)
{
}

uint32_t nvxnu_wake_seq(void)
{
	return 0;
}

int nvxnu_idle(uint32_t, uint64_t)
{
	return 0;
}
}
