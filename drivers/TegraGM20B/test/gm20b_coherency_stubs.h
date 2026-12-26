// SPDX-License-Identifier: MIT
// The kernel calls TegraGM20BCoherency.cpp makes, on the host: IOLock as a real mutex (the concurrency test runs traps
// against releases on two threads), IONew/IODelete, IOLog counted, and tgm_cpu_clean_pages recording each call's pages.
#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

class IOService;
using IOServiceInterestHandler = int (*)(void *target, void *refCon, uint32_t messageType,
					 IOService *provider, void *messageArgument,
					 size_t argSize);
constexpr uint32_t kIOMessageServiceIsTerminated = 0xe0000010u;
inline const void *gIOGeneralInterest = &kIOMessageServiceIsTerminated;

class IONotifier
{
public:
	virtual ~IONotifier() = default;
	virtual void remove() = 0;
};

class IOUserClient
{
public:
	struct HostNotifier : IONotifier {
		IOUserClient *owner;
		IOServiceInterestHandler handler;
		void *target;
		void *refCon;

		void remove() override
		{
			if (owner) {
				std::lock_guard<std::mutex> hold(owner->notifierLock);
				auto &list = owner->notifiers;
				const auto at = std::find(list.begin(), list.end(), this);
				if (at != list.end())
					list.erase(at);
				owner = nullptr;
			}
			delete this;
		}
	};

	bool inactive = false;
	unsigned refs = 1;
	std::mutex notifierLock;
	std::vector<HostNotifier *> notifiers;

	~IOUserClient()
	{
		std::lock_guard<std::mutex> hold(notifierLock);
		for (auto *n : notifiers)
			n->owner = nullptr;
		notifiers.clear();
	}

	bool isInactive() const
	{
		return inactive;
	}

	void retain()
	{
		++refs;
	}

	void release()
	{
		--refs;
	}

	IONotifier *registerInterest(const void *, IOServiceInterestHandler handler, void *target,
				     void *ref = nullptr)
	{
		std::lock_guard<std::mutex> hold(notifierLock);
		if (inactive)
			return nullptr;
		auto *n = new HostNotifier;
		n->owner = this;
		n->handler = handler;
		n->target = target;
		n->refCon = ref;
		notifiers.push_back(n);
		return n;
	}

	void terminate()
	{
		std::vector<std::tuple<IOServiceInterestHandler, void *, void *>> callbacks;
		{
			std::lock_guard<std::mutex> hold(notifierLock);
			inactive = true;
			for (auto *n : notifiers)
				callbacks.emplace_back(n->handler, n->target, n->refCon);
		}
		for (const auto &cb : callbacks)
			std::get<0>(cb)(std::get<1>(cb), std::get<2>(cb),
					kIOMessageServiceIsTerminated, nullptr, nullptr, 0);
	}
};

struct IOLock {
	std::mutex m;
	std::condition_variable condition;
	std::atomic<std::thread::id> owner{};
	uint64_t takes = 0;  // under m
};

// Every IOLockLock of the process
inline std::atomic<uint64_t> &ioLockTakes()
{
	static std::atomic<uint64_t> takes;
	return takes;
}

inline IOLock *IOLockAlloc()
{
	return new IOLock;
}

// While a test records (ioLockOrder().recording), every IOLock a thread takes while it holds others adds the edges
// held -> taken. A cycle among them is a lock-order inversion, whether or not the run happened to deadlock.
struct IOLockOrder {
	std::mutex m;
	std::set<std::pair<const IOLock *, const IOLock *>> edges;
	std::atomic<bool> recording{false};
};

inline IOLockOrder &ioLockOrder()
{
	static IOLockOrder order;
	return order;
}

inline std::vector<const IOLock *> &ioLocksHeld()
{
	static thread_local std::vector<const IOLock *> held;
	return held;
}

inline void ioLockOrderTake(const IOLock *lock)
{
	if (ioLockOrder().recording.load(std::memory_order_relaxed)) {
		std::lock_guard<std::mutex> hold(ioLockOrder().m);
		for (const IOLock *held : ioLocksHeld())
			ioLockOrder().edges.insert({held, lock});
	}
	ioLocksHeld().push_back(lock);
}

inline void ioLockOrderDrop(const IOLock *lock)
{
	auto &held = ioLocksHeld();
	const auto at = std::find(held.begin(), held.end(), lock);
	if (at != held.end())
		held.erase(at);
}

// The locks along one cycle of the recorded edges; empty when there is none.
inline std::vector<const IOLock *> ioLockOrderCycle()
{
	std::lock_guard<std::mutex> hold(ioLockOrder().m);
	std::map<const IOLock *, std::vector<const IOLock *>> next;
	for (const auto &edge : ioLockOrder().edges)
		next[edge.first].push_back(edge.second);
	std::map<const IOLock *, int> state;
	std::vector<const IOLock *> path;
	const std::function<bool(const IOLock *)> visit = [&](const IOLock *at) {
		state[at] = 1;
		path.push_back(at);
		for (const IOLock *to : next[at]) {
			if (state[to] == 1) {
				path.erase(path.begin(), std::find(path.begin(), path.end(), to));
				return true;
			}
			if (!state[to] && visit(to))
				return true;
		}
		state[at] = 2;
		path.pop_back();
		return false;
	};
	for (const auto &entry : next)
		if (!state[entry.first] && visit(entry.first))
			return path;
	return {};
}

// The CPU a thread runs on (a test may move it), and its preemption level, which no IOLock may be taken under
inline int &hostCpu()
{
	static thread_local int cpu;
	return cpu;
}

inline int &preemptionOff()
{
	static thread_local int level;
	return level;
}

extern "C" inline int cpu_number(void)
{
	return hostCpu();
}

extern "C" inline void _disable_preemption(void)
{
	++preemptionOff();
}

extern "C" inline void _enable_preemption(void)
{
	--preemptionOff();
}

inline void IOLockFree(IOLock *lock)
{
	if (ioLockOrder().recording.load(std::memory_order_relaxed)) {
		std::lock_guard<std::mutex> hold(ioLockOrder().m);
		auto &edges = ioLockOrder().edges;
		for (auto at = edges.begin(); at != edges.end();)
			at = at->first == lock || at->second == lock ? edges.erase(at) : ++at;
	}
	delete lock;
}

// XNU's IOLock (lck_mtx) is not recursive: a thread taking one it holds never returns. The model aborts there.
inline void IOLockLock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
	if (lock->owner.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
		std::fputs("IOLockLock: the thread already holds this lock\n", stderr);
		std::abort();
	}
	if (preemptionOff()) {
		std::fputs("IOLockLock: preemption is off\n", stderr);
		std::abort();
	}
	ioLockOrderTake(lock);
	lock->m.lock();
	lock->owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
	++lock->takes;
	ioLockTakes().fetch_add(1, std::memory_order_relaxed);
}

inline void IOLockUnlock(IOLock *lock) __attribute__((no_thread_safety_analysis))
{
	ioLockOrderDrop(lock);
	lock->owner.store(std::thread::id(), std::memory_order_relaxed);
	lock->m.unlock();
}

inline void IOLockSleep(IOLock *lock, void *, int) __attribute__((no_thread_safety_analysis))
{
	std::unique_lock<std::mutex> held(lock->m, std::adopt_lock);
	ioLockOrderDrop(lock);
	lock->owner.store(std::thread::id(), std::memory_order_relaxed);
	lock->condition.wait(held);
	lock->owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
	held.release();
	ioLockOrderTake(lock);
}

enum IOLockAssertState {
	kIOLockAssertOwned = 1,
	kIOLockAssertNotOwned = 2
};

inline void IOLockAssert(IOLock *lock, IOLockAssertState state)
{
	const bool owned =
		lock->owner.load(std::memory_order_relaxed) == std::this_thread::get_id();
	if (owned != (state == kIOLockAssertOwned)) {
		std::fputs(owned ? "IOLockAssert: the thread holds the lock\n"
				 : "IOLockAssert: the thread does not hold the lock\n",
			   stderr);
		std::abort();
	}
}

inline void IOLockWakeup(IOLock *lock, void *, bool)
{
	lock->condition.notify_all();
}

#define THREAD_UNINT 0

inline void *current_thread()
{
	static thread_local int identity;
	return &identity;
}

inline void *current_task()
{
	return current_thread();
}

inline bool &failZeroAllocation()
{
	static bool fail = false;
	return fail;
}

// Objects of each type IONew or IONewZero made that IODelete has not freed yet.
template <typename T> inline std::atomic<long> &ioLive()
{
	static std::atomic<long> live;
	return live;
}

template <typename T> inline T *ioMade(T *made)
{
	if (made)
		++ioLive<T>();
	return made;
}

template <typename T> inline void ioFreed(bool freed)
{
	if (freed)
		--ioLive<T>();
}

#define IONewZero(type, count) (failZeroAllocation() ? nullptr : ioMade<type>(new type[(count)]{}))

inline bool &failAllocation()
{
	static bool fail = false;
	return fail;
}

#define IONew(type, count) (failAllocation() ? nullptr : ioMade<type>(new type[(count)]))
#define IODelete(ptr, type, count) (ioFreed<type>((ptr) != nullptr), delete[] (ptr))

inline void bzero(void *p, size_t n)
{
	std::memset(p, 0, n);
}

// IOLog's lines, counted (the ownership layer's one-shot lines).
inline int &ioLogLines()
{
	static int lines;
	return lines;
}

inline void IOLog(const char *, ...)
{
	__atomic_fetch_add(&ioLogLines(), 1, __ATOMIC_RELAXED);
}

// Every tgm_cpu_clean_pages call: its page list.
std::vector<std::vector<uint64_t>> &cleanCalls();
