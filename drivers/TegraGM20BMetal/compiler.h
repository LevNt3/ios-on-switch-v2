// SPDX-License-Identifier: MIT
#pragma once
#include "lock.h"
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <vector>
#include "gm20b_cache.h"
#include "stats.h"

namespace gm20b {

class CompileSlots;

// The states this process completes: each asked state made once, by the disk cache or `make` (the probe and record), with per-key exclusion
// on bounded user-initiated workers, or on the creating thread (makeNow). A later ask of a state answers its result or
// that it is still being made. A refusal sticks; a probe that could not run fails that ask alone, and a later ask makes it
// afresh.
class Compiler {
public:
    using Outcome = CompileOutcome;

    using Make = std::function<Outcome(const CacheKey &k, RuntimeRecord &record, std::string &why)>;
    // Called on the queue once the state is made (`record` null: refused, `why`)
    using Done = std::function<void(std::shared_ptr<const RuntimeRecord> record, const std::string &why)>;

    Compiler(RecordCache *cache, Make make);
    ~Compiler();

    enum class State : uint8_t {
        Pending,
        Ready,
        Refused,
        Failed
    };

    // The state's result so far; the first ask of it queues its making. Every ask made while it is being made has its `done`
    // called once it is
    State ask(const CacheKey &k, Done done, std::shared_ptr<const RuntimeRecord> *record = nullptr);
    // The state's record or refusal if it is made or on disk, on the caller's thread: what a state's creation takes at once (the
    // disk's entry is kept as the state's result). None: not made yet (being made, or never asked)
    RecordCache::Found lookup(const CacheKey &k, RuntimeRecord &record, std::string &why, bool *seeded = nullptr);
    // The state made now, on the caller's thread (sharing the bounded compile slots with queued work), as a queued ask would: Ready with
    // its record, Refused, or Failed (that ask alone: a later one makes it afresh). A make
    // another thread runs is waited for with the caller's class lent to it; one the queue has not started is made here.
    State makeNow(const CacheKey &k, RuntimeRecord &record, std::string &why);
    // A state's record or refusal found outside this table (the shader compiler's store), kept as its result unless an ask
    // came first
    void keep(const CacheKey &k, RecordCache::Found found, const RuntimeRecord &record, const std::string &why);
    // Drop settled in-memory entries with no active maker or waiters; returns how many entries were freed.
    size_t trim();
    void drain();  // host tests: waits for everything asked so far
    void enqueue(std::function<void()> work);

    struct Stats {
#if SWITCH_METAL_DIAGNOSTICS
        uint64_t hits = 0, misses = 0, refusals = 0, failures = 0, makeUs = 0;
        uint64_t lookupHits = 0, lookupUs = 0;  // hits found by lookup() at a state's creation, and their cost
        uint64_t seedHits = 0, ownHits = 0;     // of lookupHits, the installed seed's and this process's directory's
        uint64_t waitUs = 0;                    // of makeUs, the makes' waits for a compile slot
#endif
    };

    Stats stats() const;
#if SWITCH_METAL_DIAGNOSTICS
    // The calling thread's wait for the compile slot of the make it is running (make_ may ask)
    static uint64_t slotWaitUs();
#endif

private:
    struct Entry {
        State state = State::Pending;
        std::shared_ptr<const RuntimeRecord> record;
        std::string why;
        std::vector<Done> waiters;  // the asks made while it was being made
        pthread_t maker = nullptr;  // the thread making it; none while it waits in the queue
        uint32_t waiting = 0;       // threads blocked in waitForMaker on this entry
        bool seeded = false;
    };

    struct Job;
    struct Store;
    struct Task;

    RecordCache *cache_;
    Make make_;
    void *queue_;
    void *persistence_;
    std::unique_ptr<CompileSlots> slots_;  // at most two cold compiles; unrelated warm keys never take a slot
    mutable gm20b::Mutex lock_;
    gm20b::CondVar idle_, settled_;
    uint64_t queued_ = 0;
    std::map<uint64_t, Entry> entries_;
#if SWITCH_METAL_DIAGNOSTICS
    Stats stats_;
#endif
    static void run(void *job);
    static void store(void *job);
    static void runTask(void *task);
    Outcome produce(const CacheKey &k, RuntimeRecord &record, std::string &why, RecordCache::Found &found);
    std::vector<Done> settle(const CacheKey &k, Outcome outcome, RecordCache::Found found,
                             std::shared_ptr<const RuntimeRecord> record, const std::string &why, uint64_t began,
                             std::shared_ptr<const RuntimeRecord> &made);
    void queue(const CacheKey &k);
    void waitForMaker(std::unique_lock<gm20b::Mutex> &l, Entry &e);
};

}  // namespace gm20b
