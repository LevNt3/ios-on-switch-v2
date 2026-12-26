// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which queued request the SD worker starts its next chain with (NativeSwitchBlock.cpp pickLocked), and the raise-only
// reprioritisation behind doSetPriority. Free of kernel types: test/sd_pick_test.cpp runs this code in a model of the
// card.
//
// A request's rank is its IOStoragePriority class (0 = I/O tier 0, the UI's page-ins) doubled, plus one for a write:
// a read goes before a write of its own class, because a write's completion blocks no thread unless a synchronize
// waits for it. The writes a waiting synchronize counts rank with tier-0 reads (IOSCHED puts metadata writes at tier 1,
// and the waiter may be the UI); a write queued after it began keeps its own tier. `awaitedBeforeNs` holds, per window
// (indexed by `shared`), SwitchSdWriteFence::awaitedBeforeNs(). The oldest request of the best rank goes before a head
// of worse rank, past every older request it is allowed to pass; for a write that is only the oldest write.
//
// Nothing ages back into FIFO order: a head passed over for kSwitchSdStarveNs goes first once, then again after
// kSwitchSdShareNs or kSwitchSdShareChains passes, whichever comes first, so lower classes keep at least one chain in
// kSwitchSdShareChains under a tier-0 flood. A tier-0 read waits for the chain on the card, the chain prepared behind
// it, older tier-0 requests, and those passed-over chains.
//
// A turn is counted in chains, and chains are not equal: with its cache full the SR01T programs a 4 KiB write in 5 to
// 6 ms (17 to 22 ms every third or fourth, 30 to 45 ms for 1 MiB) where a read takes 0.6 ms. Two aged writes for each
// read was then 12 ms of writes per read chain, and tier-0 page-ins 15 deep waited 200 ms. So a chain taken ahead of a
// better read owes the reads card time: an aged write's share what it took beyond an ordinary chain's, the starved
// head's turn eight times all of it. The worker reports each chain's time on the card (switchSdNoteServed) and no
// further share or turn is taken until the reads have had theirs back.
#pragma once

#include <stdint.h>

#include "SwitchQueue.h"

constexpr unsigned kSwitchSdPickClasses = 4;
constexpr uint64_t kSwitchSdStarveNs = 100000000;      // 100 ms
constexpr uint64_t kSwitchSdShareNs = 50000000;        // 50 ms
constexpr uint64_t kSwitchSdReadOwedCapNs = 20000000;  // 20 ms
// What the chain counts already allow a share's chain: a read of up to 128 KiB, or a write the card's cache takes.
constexpr uint64_t kSwitchSdShareChainNs = 2000000;  // 2 ms
// The least a read command takes on the card, credited when the read is picked: the pick runs up to two chains ahead
// of the card, and waiting for the read's own report would hand it two chains more than it is owed.
constexpr uint64_t kSwitchSdReadFloorNs = 500000;  // 0.5 ms
// Card time owed to reads for a share's, in halves: an early share leaves the reads two thirds of the card, an
// escalated one half, an urgent one a third (the chain counts kSwitchSdSyncShareChains and kSwitchSdWriteBurstLimit set
// for writes that cost what a read does).
constexpr uint8_t kSwitchSdOweEarly = 4, kSwitchSdOweEven = 2, kSwitchSdOweUrgent = 1;
// Set beside kSwitchSdOweHeadTurn for the starved head's turn, whose debt is kept apart from the write shares'. The
// head goes no more often than one chain in kSwitchSdShareChains, or once in kSwitchSdShareNs: under a stream of
// lower-tier requests every later head is starved too, so its share is tier 0's loss for as long as the stream lasts,
// and the UI must lose no more than that. Its turn also owes the reads eight times the whole of its card time, so
// that a head whose chain is long (reads merged to 1 MiB, a slow write) is held to the same ninth of the card that
// eight chains for one give a short one. The requests that give are the lower tiers', whose wait grows with the
// overload. What the head is owed in return is that nothing keeps it out: see the pick's last lines.
constexpr uint8_t kSwitchSdOweHead = 0x80;
constexpr uint8_t kSwitchSdOweHeadTurn = 16;
constexpr uint64_t kSwitchSdHeadOwedCapNs = 400000000;  // 400 ms: eight times the longest chain seen on the card
constexpr uint32_t kSwitchSdShareChains = 8;
constexpr uint64_t kSwitchSdSyncGraceNs = 40000000;      // 40 ms
constexpr uint64_t kSwitchSdSyncEscalateNs = 120000000;  // 120 ms
constexpr uint64_t kSwitchSdSyncUrgentNs = 200000000;    // 200 ms
constexpr uint64_t kSwitchSdSyncShareNs = 10000000;      // 10 ms
constexpr uint64_t kSwitchSdSyncFastShareNs = 5000000;   // 5 ms
constexpr uint32_t kSwitchSdSyncShareChains = 2;
constexpr uint64_t kSwitchSdMetaWriteGraceNs = 60000000;       // 60 ms vs tier-0 reads
constexpr uint64_t kSwitchSdMetaWriteTier1GraceNs = 20000000;  // 20 ms vs tier-1 reads
constexpr uint64_t kSwitchSdMetaWriteEscalateNs = 120000000;   // 120 ms -> 1:1
constexpr uint64_t kSwitchSdMetaWriteUrgentNs = 200000000;     // 200 ms -> 2:1
constexpr uint32_t kSwitchSdWriteBurstLimit = 2;

enum class SwitchSdPickTurn : uint8_t {
    kOpen = 0,
    kWriteBurst = 1,
    kReadDue = 2,
};

struct SwitchSdPickState {
    uint64_t lowerDueNs;  // a passed-over head may go first again from here
    uint32_t passes;      // chains taken ahead of the head since it last went first
    uint64_t syncDueNs;   // an awaited/aged write may share with reads from here
    uint32_t syncPasses;  // higher-rank read chains taken ahead of an aged write since its last turn
    uint32_t syncBurst;   // consecutive write/share chains taken since the last read turn
    SwitchSdPickTurn turn;
    uint64_t readOwedNs;  // card time shares took that better reads have not had back; the worker thread's alone
    uint64_t headOwedNs;  // the same for the starved head's turns
    bool shareWentLast;   // of an aged write's share and the starved head's turn, the share was the later
    bool slowShares;      // the last share's chain took the card longer than kSwitchSdShareChainNs
};

template <typename Request> struct SwitchSdPicked {
    Request *first;
    Request *prev;  // first's predecessor in the queue, nullptr when first is the head
    bool passed;    // first was taken before older requests
    bool starved;   // the head went first because it had been passed over for too long
    uint8_t owes;   // kSwitchSdOwe*: the chain went ahead of a better read, which is owed its card time; 0 otherwise
};

template <typename Request>
inline unsigned switchSdRank(const Request *r, const uint64_t awaitedBeforeNs[2],
                             const uint64_t urgentBeforeNs[2] = nullptr)
{
    if (!r->write)
        return 2u * r->klass;
    const unsigned window = r->shared ? 1u : 0u;
    const uint64_t awaited = awaitedBeforeNs[window];
    if (awaited && r->queuedNs <= awaited) {
        // Tier-2/3 background writes never jump to rank 0 ahead of Tier-0 interactive reads unless an awaited Tier-0/1
        // write behind them lends its rank through switchSdBlocker; non-Tier-0 sync barriers cap all writes at rank 1.
        const bool urgent = urgentBeforeNs ? (urgentBeforeNs[window] && r->queuedNs <= urgentBeforeNs[window]) : true;
        return urgent && r->klass <= 1u ? 0u : 1u;
    }
    return 2u * r->klass + 1u;
}

// The oldest request older than `r` that `r` may not pass (and its predecessor), or nullptr. A read may not pass a
// write it overlaps; a write passes no request it overlaps and no older write, because the write fence counts
// completions in submission order.
template <typename Request> inline Request *switchSdBlocker(Request *head, const Request *r, Request **prev)
{
    *prev = nullptr;
    for (Request *before = nullptr, *older = head; older != r; before = older, older = older->next) {
        if ((older->write && r->write) || ((older->write || r->write) && switchOverlaps(older, r))) {
            *prev = before;
            return older;
        }
    }
    return nullptr;
}

// How far a better request's rank is lent down the requests that hold it back before the pick gives up on it.
constexpr unsigned kSwitchSdLendHops = 4;

template <typename Request> inline auto switchSdIsFua(const Request *r, int) -> decltype(r->fua)
{
    return r->fua;
}

template <typename Request> inline bool switchSdIsFua(const Request *, ...)
{
    return false;
}

template <typename Request> inline bool switchSdIsAwaitedWrite(const Request *r, const uint64_t awaitedBeforeNs[2])
{
    if (!r->write)
        return false;
    const uint64_t awaited = awaitedBeforeNs[r->shared ? 1u : 0u];
    return awaited != 0 && r->queuedNs <= awaited;
}

template <typename Request>
inline Request *switchSdResolveBlocker(Request *head, Request *candidate, Request *before, Request **outPrev)
{
    Request *go = candidate;
    Request *goPrev = before;
    for (unsigned hops = 0; go; ++hops) {
        Request *blockerPrev = nullptr;
        Request *const blocker = switchSdBlocker(head, go, &blockerPrev);
        if (!blocker)
            break;
        go = hops < kSwitchSdLendHops ? blocker : nullptr;
        goPrev = blockerPrev;
    }
    *outPrev = goPrev;
    return go;
}

inline void switchSdNoteRead(SwitchSdPickState *state, bool agedWriteWaiting, bool wasHead)
{
    state->turn = SwitchSdPickTurn::kOpen;
    state->syncBurst = 0;
    if (agedWriteWaiting) {
        if (state->syncPasses < kSwitchSdSyncShareChains)
            ++state->syncPasses;
    } else {
        state->syncPasses = 0;
    }
    state->passes = wasHead ? 0u : state->passes + 1u;
    state->readOwedNs -= state->readOwedNs < kSwitchSdReadFloorNs ? state->readOwedNs : kSwitchSdReadFloorNs;
    state->headOwedNs -= state->headOwedNs < kSwitchSdReadFloorNs ? state->headOwedNs : kSwitchSdReadFloorNs;
}

// The worker thread, as a chain's command ends: `wireNs` is the time the card took for it, `owes` its pick's.
inline void switchSdNoteServed(SwitchSdPickState *state, bool write, uint8_t owes, uint64_t wireNs)
{
    if (owes) {
        const uint64_t over = wireNs > kSwitchSdShareChainNs ? wireNs - kSwitchSdShareChainNs : 0;
        if (owes & kSwitchSdOweHead) {
            const uint64_t owed = state->headOwedNs + wireNs * (owes & ~kSwitchSdOweHead) / 2u;
            state->headOwedNs = owed < kSwitchSdHeadOwedCapNs ? owed : kSwitchSdHeadOwedCapNs;
        } else {
            state->slowShares = over != 0;
            const uint64_t owed = state->readOwedNs + over * owes / 2u;
            state->readOwedNs = owed < kSwitchSdReadOwedCapNs ? owed : kSwitchSdReadOwedCapNs;
        }
    } else if (!write) {
        const uint64_t rest = wireNs > kSwitchSdReadFloorNs ? wireNs - kSwitchSdReadFloorNs : 0;
        state->readOwedNs -= state->readOwedNs < rest ? state->readOwedNs : rest;
        state->headOwedNs -= state->headOwedNs < rest ? state->headOwedNs : rest;
    }
}

inline void switchSdNoteWriteShare(SwitchSdPickState *state, uint64_t now, uint64_t shareNs, uint32_t burstLimit,
                                   bool wasHead)
{
    state->syncDueNs = now + shareNs;
    state->syncPasses = 0;
    ++state->syncBurst;
    state->turn = state->syncBurst >= burstLimit ? SwitchSdPickTurn::kReadDue : SwitchSdPickTurn::kWriteBurst;
    state->shareWentLast = true;
    if (wasHead) {
        state->lowerDueNs = now + kSwitchSdShareNs;
        state->passes = 0;
    }
}

inline void switchSdNoteWriteChain(SwitchSdPickState *state, uint64_t now, bool wasHead)
{
    state->syncDueNs = now + kSwitchSdSyncShareNs;
    state->syncPasses = 0;
    if (state->syncBurst < kSwitchSdWriteBurstLimit)
        ++state->syncBurst;
    if (state->turn != SwitchSdPickTurn::kReadDue) {
        state->turn =
            state->syncBurst >= kSwitchSdWriteBurstLimit ? SwitchSdPickTurn::kReadDue : SwitchSdPickTurn::kWriteBurst;
    }
    state->passes = wasHead ? 0u : state->passes + 1u;
}

inline void switchSdNoteAgedHead(SwitchSdPickState *state, uint64_t now, bool preemptedRead, bool headIsWrite)
{
    state->lowerDueNs = now + kSwitchSdShareNs;
    state->passes = 0;
    state->shareWentLast = false;
    if (preemptedRead) {
        state->syncPasses = 0;
        state->syncBurst = headIsWrite ? 1u : 0u;
        if (headIsWrite)
            state->syncDueNs = now + kSwitchSdSyncShareNs;
        state->turn = SwitchSdPickTurn::kReadDue;
    }
}

template <typename Request>
inline SwitchSdPicked<Request> switchSdPickRead(Request *head, uint8_t maxClass = 0,
                                                SwitchSdPickState *state = nullptr);

// The oldest request of the best rank goes first. One that may not pass an older request lends its rank to the oldest
// request holding it back, and that one's own oldest blocker in turn, until one may go: a tier-0 page-in behind a
// tier-3 write it overlaps, or a write a synchronize waits for behind older writes, does not wait for the share turn.
template <typename Request>
inline SwitchSdPicked<Request> switchSdPick(Request *head, const uint64_t awaitedBeforeNs[2], uint64_t now,
                                            SwitchSdPickState *state, const uint64_t urgentBeforeNs[2] = nullptr,
                                            const uint64_t syncBeganNs[2] = nullptr)
{
    Request *first = head;
    Request *prev = nullptr;
    const Request *rankOf = head;  // whose rank `first` goes at: its own, or the request's it holds back
    unsigned firstRank = switchSdRank(head, awaitedBeforeNs, urgentBeforeNs);
    for (Request *before = head, *candidate = head->next; candidate && firstRank;
         before = candidate, candidate = candidate->next) {
        const unsigned rank = switchSdRank(candidate, awaitedBeforeNs, urgentBeforeNs);
        if (rank >= firstRank)
            continue;
        Request *goPrev = nullptr;
        Request *const go = switchSdResolveBlocker(head, candidate, before, &goPrev);
        if (go) {
            first = go;
            prev = goPrev;
            firstRank = rank;
            rankOf = candidate;
        }
    }

    // The writes a tier-0 synchronize waits for rank with the tier-0 reads and are older, so they go in a row. Slow,
    // that is 6 to 22 ms each with no read between them: they owe the reads their time like an aged write's share
    // (kSwitchSdOweEven), and a tier-0 read that is owed goes first.
    // A write at rank 0 on loan from a page-in that overlaps it is that page-in's way to the card: it goes at once.
    const bool awaitedFirst = first->write && firstRank == 0u && rankOf->write;
    if (awaitedFirst && state->readOwedNs != 0) {
        const SwitchSdPicked<Request> read = switchSdPickRead(head);
        if (read.first) {
            switchSdNoteRead(state, false, read.first == head);
            return read;
        }
    }

    const unsigned firstNativeRank = switchSdRank(first, awaitedBeforeNs, urgentBeforeNs);
    const bool nativeRead = !first->write && firstRank == firstNativeRank;
    const bool highRead = nativeRead && firstRank <= 2u;

    Request *agedWrite = nullptr;
    Request *agedWritePrev = nullptr;
    uint32_t shareChains = kSwitchSdSyncShareChains;
    uint64_t shareNs = kSwitchSdSyncShareNs;
    uint32_t burstLimit = 1u;
    uint8_t owes = kSwitchSdOweEarly;

    if (!highRead) {
        state->readOwedNs = 0;
        state->headOwedNs = 0;
    }
    if (highRead) {
        Request *writeCandidate = nullptr;
        Request *writePrev = nullptr;

        if (firstRank == 0u && (awaitedBeforeNs[0] || awaitedBeforeNs[1])) {
            uint64_t maxWaited = 0;
            bool aged[2] = {false, false};
            for (unsigned w = 0; w < 2u; ++w) {
                const uint64_t began = syncBeganNs
                                           ? syncBeganNs[w]
                                           : (awaitedBeforeNs[w] && awaitedBeforeNs[w] <= now ? awaitedBeforeNs[w] : 0);
                if (awaitedBeforeNs[w] && began && now >= began && now - began >= kSwitchSdSyncGraceNs) {
                    aged[w] = true;
                    if (now - began > maxWaited)
                        maxWaited = now - began;
                }
            }
            if (aged[0] || aged[1]) {
                for (Request *before = nullptr, *r = head; r; before = r, r = r->next) {
                    if (aged[r->shared ? 1u : 0u] && switchSdIsAwaitedWrite(r, awaitedBeforeNs)) {
                        writeCandidate = r;
                        writePrev = before;
                        break;
                    }
                }
                if (writeCandidate) {
                    if (maxWaited >= kSwitchSdSyncUrgentNs) {
                        shareChains = 1u;
                        shareNs = kSwitchSdSyncFastShareNs;
                        burstLimit = kSwitchSdWriteBurstLimit;
                        owes = kSwitchSdOweUrgent;
                    } else if (maxWaited >= kSwitchSdSyncEscalateNs) {
                        shareChains = 1u;
                        shareNs = kSwitchSdSyncFastShareNs;
                        owes = kSwitchSdOweEven;
                    }
                }
            }
        }

        // APFS tx_flush writes dirty metadata blocks and the checkpoint superblock before calling synchronize(), so
        // awaitedBeforeNs is 0 during both phases. Share with higher-rank reads once a Tier-0/1 or FUA write ages past
        // its grace window, lending to any older write blocking it so tx_flush cannot stall for seconds.
        if (!writeCandidate) {
            for (Request *before = nullptr, *r = head; r; before = r, r = r->next) {
                if (!r->write)
                    continue;
                const bool fua = switchSdIsFua(r, 0);
                if (r->klass > 1u && !fua)
                    continue;
                if (switchSdRank(r, awaitedBeforeNs, urgentBeforeNs) <= firstRank)
                    continue;
                const uint64_t waited = now >= r->queuedNs ? now - r->queuedNs : 0;
                const uint64_t grace = firstRank == 2u ? kSwitchSdMetaWriteTier1GraceNs
                                                       : (fua ? kSwitchSdSyncGraceNs : kSwitchSdMetaWriteGraceNs);
                if (waited < grace)
                    continue;
                writeCandidate = r;
                writePrev = before;
                if (firstRank == 2u) {
                    shareChains = 1u;
                    shareNs = kSwitchSdSyncFastShareNs;
                    burstLimit = waited >= kSwitchSdMetaWriteEscalateNs ? kSwitchSdWriteBurstLimit : 1u;
                    owes = waited >= kSwitchSdMetaWriteEscalateNs ? kSwitchSdOweUrgent : kSwitchSdOweEven;
                } else if (waited >= kSwitchSdMetaWriteUrgentNs) {
                    shareChains = 1u;
                    shareNs = kSwitchSdSyncFastShareNs;
                    burstLimit = kSwitchSdWriteBurstLimit;
                    owes = kSwitchSdOweUrgent;
                } else if (waited >= kSwitchSdMetaWriteEscalateNs) {
                    shareChains = 1u;
                    shareNs = kSwitchSdSyncFastShareNs;
                    owes = kSwitchSdOweEven;
                }
                break;
            }
        }

        if (writeCandidate) {
            Request *goPrev = nullptr;
            Request *const go = switchSdResolveBlocker(head, writeCandidate, writePrev, &goPrev);
            if (go && go != first) {
                agedWrite = go;
                agedWritePrev = goPrev;
            }
        }
    }

    // Two shares back to back sit on the card and behind it together: while they are slow that is 11 to 27 ms no read
    // can enter, so each then goes alone.
    if (state->slowShares)
        burstLimit = 1u;

    // Once a discretionary write/head quota is spent, elapsed time cannot preempt an eligible read until a read runs,
    // and neither can a share while the reads are owed card time.
    const bool owed = state->readOwedNs != 0;
    const bool takeAgedWrite =
        agedWrite != nullptr && !owed &&
        ((state->turn == SwitchSdPickTurn::kWriteBurst && state->syncBurst < burstLimit) ||
         (state->turn == SwitchSdPickTurn::kOpen && (now >= state->syncDueNs || state->syncPasses >= shareChains)));

    const uint64_t headWaited = now >= head->queuedNs ? now - head->queuedNs : 0;
    const bool headDue = state->lowerDueNs == 0 || (state->passes > 0 && now >= state->lowerDueNs) ||
                         state->passes >= kSwitchSdShareChains;
    const bool readTurnBlocksHead = !first->write && state->turn != SwitchSdPickTurn::kOpen;
    const bool takeHead = first != head && !readTurnBlocksHead && headWaited >= kSwitchSdStarveNs && headDue &&
                          !(owed && head->write) && state->headOwedNs == 0;

    // With both due the one that went last waits: an aged write's share must not keep the starved head out, nor the
    // head's turn the write.
    if (takeAgedWrite && !(takeHead && state->shareWentLast && agedWrite != head)) {
        switchSdNoteWriteShare(state, now, shareNs, burstLimit, agedWrite == head);
        return {agedWrite, agedWritePrev, agedWrite != head, agedWrite == head, owes};
    }
    if (takeHead) {
        switchSdNoteAgedHead(state, now, !first->write, head->write);
        return {head, nullptr, false, true,
                highRead ? static_cast<uint8_t>(kSwitchSdOweHead | kSwitchSdOweHeadTurn) : uint8_t{0}};
    }

    if (nativeRead) {
        switchSdNoteRead(state, agedWrite != nullptr, first == head);
    } else {
        switchSdNoteWriteChain(state, now, first == head);
    }
    return {first, prev, first != head, false, awaitedFirst ? kSwitchSdOweEven : uint8_t{0}};
}

// Picks the oldest unblocked read with klass <= maxClass (lowest klass first), preserving RAW ordering against older
// queued writes. Used while an async CMD49 cache flush waits on CMD48 read-back so Tier-0 reads never stall behind it.
template <typename Request>
inline SwitchSdPicked<Request> switchSdPickRead(Request *head, uint8_t maxClass, SwitchSdPickState *state)
{
    Request *best = nullptr;
    Request *bestPrev = nullptr;
    uint8_t bestClass = static_cast<uint8_t>(maxClass + 1u);
    for (Request *before = nullptr, *r = head; r; before = r, r = r->next) {
        if (r->write || r->klass > maxClass || r->klass >= bestClass)
            continue;
        Request *blockerPrev = nullptr;
        if (switchSdBlocker(head, r, &blockerPrev))
            continue;
        best = r;
        bestPrev = before;
        bestClass = r->klass;
        if (bestClass == 0)
            break;
    }
    if (best && state)
        switchSdNoteRead(state, true, best == head);
    return {best, bestPrev, best != nullptr && best != head, false, 0};
}

// The boot replay's reads (the kernel's prefetch thread, kernel/switch/vm/prefetch.c) are tier 0 by policy but read
// ahead of use: they queue one class below the UI's demand reads. A tier-0 thread can still wait on a replay read: on a
// VM page it holds busy, which XNU's busy-page raise (doSetPriority) lifts, or on a buffer the replay's vget or pagein
// read for APFS, which no raise reaches. So a replay read that has waited kSwitchSdReplayAgeNs goes back to tier 0's
// class (switchSdAgeReplay), and the UI waits at most that long behind it.
constexpr uint8_t kSwitchSdReplayClass = 1;
constexpr uint64_t kSwitchSdReplayAgeNs = 20000000;  // 20 ms

// The kernel's boot replay thread (kernel/switch/vm/prefetch_vm.c), set for the length of the replay. The drivers are
// linked into the kernel; host tests have no definition and never call it.
extern "C" bool switch_vm_prefetch_is_replay_thread(void *thread) __attribute__((weak));
extern "C" bool switch_sfi_should_demote_io(void *thread) __attribute__((weak));
extern "C" bool switch_sd_should_demote_io(void *thread) __attribute__((weak));

constexpr uint8_t kSwitchSdInteractiveDemoteClass = 2;

inline uint8_t switchSdClassOf(uint8_t asked, bool replay)
{
    return replay && asked < kSwitchSdReplayClass ? kSwitchSdReplayClass : asked;
}

inline uint8_t switchSdInteractiveDemote(uint8_t klass, bool demote)
{
    return demote && klass < kSwitchSdInteractiveDemoteClass ? kSwitchSdInteractiveDemoteClass : klass;
}

// The FAT partition is read through UVFSService for whichever process asked, at that daemon's tier: a crawl of it
// (capture 34: 76% of the picks, 8 KiB and single-sector reads at tier 0 during a Settings scroll) queued with the UI's
// page-ins from the system volumes. Its requests rank below tier 0 whoever asked.
constexpr uint8_t kSwitchSdFilesClass = 1;

inline uint8_t switchSdFilesClass(uint8_t klass, bool files)
{
    return files && klass < kSwitchSdFilesClass ? kSwitchSdFilesClass : klass;
}

// A queued request the ager may move: a replay read in the replay class. A replay read asked at a lower priority keeps
// it. Their count (queuedReplay) gates the ager's walk, so tier-1 and cryptex reads in class 1 cost a pick nothing.
template <typename Request> inline bool switchSdAgeable(const Request *r)
{
    return r->replay && !r->write && r->klass == kSwitchSdReplayClass;
}

// Puts each replay read queued for kSwitchSdReplayAgeNs or more back in class 0, keeping queuedReads (reads only) and
// queuedReplay in step. Returns how many it moved.
template <typename Request>
inline uint32_t switchSdAgeReplay(Request *head, uint64_t now, uint32_t queuedReads[kSwitchSdPickClasses],
                                  uint32_t &queuedReplay)
{
    uint32_t aged = 0;
    for (Request *r = head; r && queuedReplay; r = r->next) {
        if (!switchSdAgeable(r) || now - r->queuedNs < kSwitchSdReplayAgeNs)
            continue;
        --queuedReads[r->klass];
        ++queuedReads[0];
        --queuedReplay;
        r->klass = 0;
        ++aged;
    }
    return aged;
}

// Raises every queued request overlapping [lba, lba + sectors) to `klass` (never lowers one), keeping queuedReads and
// queuedReplay in step. Returns how many it raised. Requests already taken into a chain are not in the queue and keep
// their class.
template <typename Request>
inline uint32_t switchSdPromote(Request *head, uint64_t lba, uint64_t sectors, uint8_t klass,
                                uint32_t queuedReads[kSwitchSdPickClasses], uint32_t &queuedReplay)
{
    uint32_t raised = 0;
    for (Request *r = sectors ? head : nullptr; r; r = r->next) {
        if (r->klass <= klass || !(r->lba < lba + sectors && lba < r->lba + r->sectors))
            continue;
        if (!r->write) {
            --queuedReads[r->klass];
            ++queuedReads[klass];
        }
        const bool wasAgeable = switchSdAgeable(r);
        r->klass = klass;
        if (wasAgeable != switchSdAgeable(r))
            wasAgeable ? --queuedReplay : ++queuedReplay;
        ++raised;
    }
    return raised;
}
