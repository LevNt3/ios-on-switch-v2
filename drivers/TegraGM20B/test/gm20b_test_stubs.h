// SPDX-License-Identifier: MIT
#pragma once

#if defined(GM20B_STUB_IOLOCK_HOOK) && !defined(GM20B_STUB_IOLOCK_SLEEP)
#define GM20B_STUB_IOLOCK_SLEEP 1
#endif
#if defined(GM20B_STUB_IOLOCK_SLEEP) && !defined(GM20B_STUB_IOLOCK)
#define GM20B_STUB_IOLOCK 1
#endif

#if defined(GM20B_STUB_LOCKS_UNCHECKED)
#ifndef SWITCH_TEST_UNCHECKED_LOCKS
#define SWITCH_TEST_UNCHECKED_LOCKS 1
#endif
#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#endif

#if defined(GM20B_STUB_MUTEX_LOCKS_DEADLINE)
#include <chrono>
#include <cstdint>

inline uint64_t mach_absolute_time()
{
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count());
}

inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *absolute)
{
	*absolute = ns;
}

#ifndef SWITCH_TEST_MUTEX_SLEEP_DEADLINE
#define SWITCH_TEST_MUTEX_SLEEP_DEADLINE 1
#endif
#define GM20B_STUB_MUTEX_LOCKS 1
#endif

#if defined(GM20B_STUB_MUTEX_LOCKS)
#include "kits/SwitchTestStubs/SwitchTestMutexLocks.h"
#endif

#if defined(GM20B_STUB_ALLOC)
#include <cstdlib>
#ifndef IONew
#define IONew(type, count) static_cast<type *>(::calloc((count), sizeof(type)))
#endif
#ifndef IONewZero
#define IONewZero(type, count) static_cast<type *>(::calloc((count), sizeof(type)))
#endif
#ifndef IODelete
#define IODelete(pointer, type, count) \
	do {                           \
		(void)(count);         \
		::free(pointer);       \
	} while (0)
#endif
#elif defined(GM20B_STUB_ALLOC_NEW)
#undef IONew
#undef IODelete
#define IONew(type, count) (new type[(count)])
#define IODelete(pointer, type, count) (delete[] (pointer))
#endif

#if defined(GM20B_STUB_OSSAFERELEASE) || defined(GM20B_STUB_OSOBJECT)
#ifndef OSSafeReleaseNULL
#define OSSafeReleaseNULL(object)            \
	do {                                 \
		if (object)                  \
			(object)->release(); \
		(object) = nullptr;          \
	} while (0)
#endif
#endif

#if defined(GM20B_STUB_OSOBJECT)
#include <atomic>
#ifndef OSDeclareDefaultStructors
#define OSDeclareDefaultStructors(type) \
public:                                 \
	type() = default;               \
	~type() override = default;
#endif
#ifndef OSDefineMetaClassAndStructors
#define OSDefineMetaClassAndStructors(type, base)
#endif

class OSObject
{
public:
	std::atomic<unsigned> refs{1};
	virtual ~OSObject() = default;

	bool init()
	{
		return true;
	}

	virtual void free()
	{
		delete this;
	}

	void retain()
	{
		++refs;
	}

	void release()
	{
		if (--refs == 0)
			free();
	}
};
#endif

#if defined(GM20B_STUB_IOLOCK)
#include <condition_variable>
#if defined(GM20B_STUB_IOLOCK_HOOK)
#include <functional>
#endif
#include <mutex>

struct IOLock {
	std::mutex mutex;
	std::condition_variable changed;
#if defined(GM20B_STUB_IOLOCK_HOOK)
	std::function<void()> sleeping;
#endif

	void lock() __attribute__((no_thread_safety_analysis))
	{
		mutex.lock();
	}

	bool try_lock() __attribute__((no_thread_safety_analysis))
	{
		return mutex.try_lock();
	}

	void unlock() __attribute__((no_thread_safety_analysis))
	{
		mutex.unlock();
	}
};

inline IOLock *IOLockAlloc()
{
	return new IOLock;
}

inline void IOLockFree(IOLock *lock)
{
	delete lock;
}

inline void IOLockLock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
	lock->mutex.lock();
}

inline bool IOLockTryLock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
	return lock->mutex.try_lock();
}

inline void IOLockUnlock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
	lock->mutex.unlock();
}
#endif

#if defined(GM20B_STUB_IOLOCK_SLEEP)
constexpr int THREAD_UNINT = 0;

inline void IOLockSleep(IOLock *lock, void *, int) __attribute__((no_thread_safety_analysis))
{
#if defined(GM20B_STUB_IOLOCK_HOOK)
	if (lock->sleeping)
		lock->sleeping();
#endif
	std::unique_lock held(lock->mutex, std::adopt_lock);
	lock->changed.wait(held);
	held.release();
}

inline void IOLockWakeup(IOLock *lock, void *, bool)
{
	lock->changed.notify_all();
}
#endif

#if defined(GM20B_STUB_THREAD_CALL_MANUAL)
#include <atomic>
#include <cstdint>
#include <vector>

constexpr int THREAD_CALL_PRIORITY_KERNEL = 0, THREAD_CALL_OPTIONS_ONCE = 1;
using thread_call_param_t = void *;

struct SwitchManualThreadCall {
	void (*fn)(void *, void *);
	void *arg;
	std::atomic<bool> pending{false};
	uint64_t deadline = 0;
};

using thread_call_t = SwitchManualThreadCall *;
inline std::vector<thread_call_t> gm20b_thread_calls;
inline std::atomic<thread_call_t> gm20b_last_thread_call{nullptr};
inline std::atomic<unsigned> gm20b_thread_call_enters{0};
inline std::atomic<unsigned> gm20b_thread_call_arms{0};
inline std::atomic<unsigned> gm20b_thread_call_cancels{0};

inline thread_call_t thread_call_allocate_with_options(void (*fn)(void *, void *), void *arg, int,
						       int)
{
	auto *call = new SwitchManualThreadCall{fn, arg};
	gm20b_thread_calls.push_back(call);
	return call;
}

inline void thread_call_free(thread_call_t call)
{
	delete call;
}

inline void thread_call_enter(thread_call_t call)
{
	gm20b_last_thread_call.store(call, std::memory_order_release);
	++gm20b_thread_call_enters;
	call->pending.store(true);
}

inline bool thread_call_enter_delayed(thread_call_t call, uint64_t deadline)
{
	call->deadline = deadline;
	++gm20b_thread_call_arms;
#if __cplusplus >= 202002L
	gm20b_thread_call_arms.notify_all();
#endif
	return false;
}

inline bool thread_call_cancel(thread_call_t call)
{
	call->deadline = 0;
	++gm20b_thread_call_cancels;
	return true;
}
#endif

#if defined(GM20B_STUB_IOMEMORY_SIMPLE)
#include <cstdint>
#include <vector>

class IOMemoryDescriptor
{
public:
	std::vector<uint64_t> pages;
	uint64_t length = 0;
#ifndef GM20B_STUB_IOMEMORY_PREPARED
#define GM20B_STUB_IOMEMORY_PREPARED 1
#endif
	unsigned refs = 1, prepared = GM20B_STUB_IOMEMORY_PREPARED, walks = 0, prepares = 0;
	bool refuse = false;

	int prepare()
	{
		if (refuse)
			return -1;
		++prepared;
		++prepares;
		return 0;
	}

	void complete()
	{
		--prepared;
	}

	void retain()
	{
		++refs;
	}

	void release()
	{
		--refs;
	}

	uint64_t getLength() const
	{
		return length;
	}

	uint64_t getPhysicalSegment(uint64_t offset, void *, int)
	{
		++walks;
		if (offset >= length)
			return 0;
		return pages.at(size_t(offset / 4096)) + (offset % 4096);
	}
};
#endif

#if defined(GM20B_STUB_DCACHE_NOOP)
#ifndef SWITCH_DCACHE_OP
#define SWITCH_DCACHE_OP(op, address) \
	do {                          \
		(void)(op);           \
		(void)(address);      \
	} while (0)
#endif
#ifndef SWITCH_DCACHE_BARRIER
#define SWITCH_DCACHE_BARRIER() \
	do {                    \
	} while (0)
#endif
#endif

#if defined(GM20B_STUB_IOLOG_NOOP)
#include <cstdarg>
#include <cstdio>

inline void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void IOLog(const char *format, ...)
{
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
}
#endif

#if defined(GM20B_STUB_PANIC_ABORT)
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

[[noreturn]] inline void panic(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void panic(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	abort();
}
#endif

#if defined(GM20B_STUB_INHERITOR_C)
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lck_mtx lck_mtx_t;
typedef struct IOLock IOLock;
typedef struct thread *thread_t;
typedef void *event_t;
typedef unsigned int lck_sleep_action_t;
typedef int wait_interrupt_t;
typedef int wait_result_t;
typedef int kern_return_t;
typedef uint32_t UInt32;

#define LCK_SLEEP_DEFAULT 0u
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define TIMEOUT_WAIT_FOREVER ((uint64_t)0)

lck_mtx_t *IOLockGetMachLock(IOLock *lock);
int IOLockSleep(IOLock *lock, void *event, UInt32 interType);
void IOLockWakeup(IOLock *lock, void *event, bool oneThread);
thread_t current_thread(void);

#ifdef __cplusplus
}
#endif
#endif

#if defined(GM20B_STUB_LINUX_TYPES)
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;

struct list_head {
	struct list_head *next, *prev;
};

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define list_for_each_entry(pos, head, member)                               \
	for ((pos) = container_of((head)->next, __typeof__(*(pos)), member); \
	     &(pos)->member != (head);                                       \
	     (pos) = container_of((pos)->member.next, __typeof__(*(pos)), member))

#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)

#ifdef __cplusplus
}
#endif
#endif

#if defined(GM20B_STUB_PATH_STATS_NOOP)
extern "C" uint32_t switch_gpu_info_flags(void)
{
	return 0;
}

extern "C" void tgm_hold_samples_take(int, uint32_t *n, uint64_t *max_ns,
				      switch_gpu_preempt_counts *)
{
	*n = 0;
	*max_ns = 0;
}

extern "C" void tgm_spare_seeds_line(char *, unsigned long)
{
}

extern "C" int tgm_deadline_counts(struct tgm_deadline_counts *)
{
	return 0;
}

extern "C" void tgm_hold_counts(struct tgm_hold_counts *)
{
}
#endif
