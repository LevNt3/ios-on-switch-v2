// Host test of drivers/NativeSwitchBlock/SwitchSdPick.h: the SD worker's choice of chain, run in the card model
// (sd_pick_model.h) against the rule it replaced (r6-lows: a better-class read passes only a head of another class, and
// only while the head is under 100 ms old).
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "sd_pick_model.h"

using namespace sdmodel;

namespace {

Result run(Rule rule, const std::vector<Arrival> &background, bool syncWaiting = false, int faults = 10)
{
    Card card(rule, background, faults, 2 * kMs, syncWaiting);
    const Result result = card.run();
    EXPECT_TRUE(result.ordered);
    EXPECT_TRUE(result.writesFirst);
    EXPECT_TRUE(result.intact);
    EXPECT_EQ(result.unfitChains, 0u);
    return result;
}

}  // namespace

// Dump 5: 73 APFS metadata writes at tier 0 (passive) behind which SpringBoard's reads queued. Under the old rule a
// tier-0 write at the head stops every read; now the reads go first, and the writes all still finish.
TEST(SdPick, MetadataWritesNoLongerHoldTheUi)
{
    const auto background = join(scattered(73, 5 * kMs, 8, 0, true, 1), scattered(30, 20 * kMs, 64, 2, false, 2));
    const Result before = run(Rule::kOld, background);
    const Result after = run(Rule::kNew, background);
    report("dump 5: 73 tier-0 metadata writes", before, after);
    EXPECT_LT(after.uiTotalNs * 2, before.uiTotalNs);
    EXPECT_LT(after.uiWorstNs, 5 * kMs);
    EXPECT_LT(after.lowerWorstNs, 1000 * kMs);
}

// The same writes as IOSCHED marks them (metadata writes at tier 1, passive: spec_strategy). They now also pass the
// older tier-2 reads, which costs the UI a command or so at most.
TEST(SdPick, MetadataWritesAtTierOne)
{
    const auto background = join(scattered(73, 5 * kMs, 8, 1, true, 1), scattered(30, 20 * kMs, 64, 2, false, 2));
    const Result before = run(Rule::kOld, background);
    const Result after = run(Rule::kNew, background);
    report("dump 5, IOSCHED tiers", before, after);
    EXPECT_LE(after.uiTotalNs, before.uiTotalNs + kMs);
    EXPECT_LT(after.uiWorstNs, 5 * kMs);
}

// Dump 4 once the pack warm reads at tier 3 (the state lane's fix). The old rule already let tier 0 pass it. What is
// left is a 512 KiB read prepared behind the UI's; the software throttle XNU keeps for this device holds tier-3 reads
// back while tier 0 is busy.
TEST(SdPick, SingleLargeBackgroundReadsAreNoWorse)
{
    const auto background = join(stream(16, 10 * kMs, 3), scattered(21, 50 * kMs, 64, 2, false, 3));
    const Result before = run(Rule::kOld, background);
    const Result after = run(Rule::kNew, background);
    report("dump 4, pack warm at tier 3", before, after);
    EXPECT_LE(after.uiTotalNs, before.uiTotalNs);
}

// Dump 4 as it ran: the warm's 512 KiB reads at tier 0, the UI's own class. No class rule can separate them, which
// is why the warm's tier has to be fixed at its source; this rule must not make it worse.
TEST(SdPick, SameClassBulkReadsStayFirstComeFirstServed)
{
    const auto background = join(stream(16, 10 * kMs, 0), scattered(21, 50 * kMs, 64, 2, false, 3));
    const Result before = run(Rule::kOld, background);
    const Result after = run(Rule::kNew, background);
    report("dump 4 as it ran, pack warm at tier 0", before, after);
    EXPECT_LE(after.uiTotalNs, before.uiTotalNs + kMs);
}

// Dump 6: 148 other processes' tier-0 page-ins and 75 tier-2 ones. The tier-2 part no longer delays the UI; the
// tier-0 part is the UI's own class and keeps its order.
TEST(SdPick, OtherTierZeroPageInsKeepTheirOrder)
{
    const auto background = join(scattered(148, 30 * kMs, 32, 0, false, 5), scattered(75, 30 * kMs, 64, 2, false, 6));
    const Result before = run(Rule::kOld, background);
    const Result after = run(Rule::kNew, background);
    report("dump 6: 148 tier-0 + 75 tier-2 page-ins", before, after);
    EXPECT_LE(after.uiTotalNs, before.uiTotalNs + kMs);
}

// Tier-0 reads arriving faster than the card serves them (every 0.5 ms, 16 KiB each) never let the queue empty. A
// tier-3 read still finishes: once the head is kSwitchSdStarveNs old it goes first after kSwitchSdShareNs or
// kSwitchSdShareChains passes.
TEST(SdPick, BackgroundIsNeverStarved)
{
    std::vector<Arrival> background = scattered(20, kMs, 64, 3, false, 7);
    background.reserve(background.size() + 4000);
    for (int i = 0; i < 4000; ++i)
        background.push_back(
            {static_cast<uint64_t>(i) * 500 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
    const Result before = run(Rule::kOld, background, false, 0);
    const Result after = run(Rule::kNew, background, false, 0);
    std::printf("starvation: worst tier-3 read %.1f -> %.1f ms, worst tier-0 read %.1f -> %.1f ms\n",
                before.worstByClass[3] / 1e6, after.worstByClass[3] / 1e6, before.worstByClass[0] / 1e6,
                after.worstByClass[0] / 1e6);
    EXPECT_GT(after.worstByClass[3], 0u);
    EXPECT_LT(after.worstByClass[3], 400 * kMs);  // 224 ms; the 50 ms share alone, without 8 passes, gave 1,010 ms
}

// The boot replay keeps up to 1.5 MiB of 512 KiB reads queued for as long as it runs (SWITCH_PREFETCH_INFLIGHT_LIMIT:
// three queued at once, then one as each completes). In tier 0's class the UI's page-ins wait behind all of them; one
// class lower they pass the queued ones and wait for the chain on the card and the one prepared behind it. Runs of
// different files (the replay list's usual order) stay 512 KiB chains; one file's consecutive runs merge into 1 MiB
// chains, which the pipeline holds either way.
TEST(SdPick, BootReplayRanksBelowTierZeroDemand)
{
    const auto replay = [](uint8_t klass, uint64_t stride) {
        std::vector<Arrival> out;
        for (int i = 0; i < 300; ++i)
            out.push_back({i < 3 ? 0 : static_cast<uint64_t>(i - 2) * 5700 * kUs,
                           80000000 + static_cast<uint64_t>(i) * stride, 1024, klass, false, false, true});
        return out;
    };
    EXPECT_EQ(switchSdClassOf(0, false), 0u);
    EXPECT_EQ(switchSdClassOf(2, true), 2u);
    const Result before = run(Rule::kNew, replay(0, 8192));
    const Result after = run(Rule::kNew, replay(switchSdClassOf(0, true), 8192));
    report("boot replay of separate files, below tier 0", before, after);
    EXPECT_LT(after.uiTotalNs * 3, before.uiTotalNs * 2);  // 439.1 -> 239.6 ms
    EXPECT_LT(after.uiWorstNs, 15 * kMs);                  // 28.9 -> 11.8 ms
    EXPECT_LE(after.endNs, before.endNs + 20 * kMs);       // the replay's last read: 1,723.6 ms both
    const Result mergedBefore = run(Rule::kNew, replay(0, 1024));
    const Result mergedAfter = run(Rule::kNew, replay(switchSdClassOf(0, true), 1024));
    report("boot replay of one file, below tier 0", mergedBefore, mergedAfter);
    EXPECT_LE(mergedAfter.uiTotalNs, mergedBefore.uiTotalNs);  // 342.6 -> 336.9 ms
}

// Other processes' tier-0 page-ins keep the card about 87% busy (16 KiB every 0.85 ms) while the replay reads 512 KiB
// every 40 ms (25.3 ms worst in class 0). One class lower,
// a replay read waits for the share turn, and a UI thread sleeping on one of its busy pages waits with it: XNU's
// busy-page raise is not yet seen reaching the card. After kSwitchSdReplayAgeNs it goes back to class 0, so it waits
// at most about that much longer than it did in class 0.
TEST(SdPick, AReplayReadWaitsNoLongerThanItsAgeBehindTierZero)
{
    const auto load = [](uint8_t klass, bool replay) {
        std::vector<Arrival> out;
        for (int i = 0; i < 12; ++i)
            out.push_back({static_cast<uint64_t>(i) * 40 * kMs, 80000000 + static_cast<uint64_t>(i) * 8192, 1024, klass,
                           false, false, replay});
        for (int i = 0; i < 560; ++i)
            out.push_back(
                {static_cast<uint64_t>(i) * 850 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
        return out;
    };
    const Result tierZero = run(Rule::kNew, load(0, true));
    const Result aged = run(Rule::kNew, load(switchSdClassOf(0, true), true));
    const Result unaged = run(Rule::kNew, load(switchSdClassOf(0, true), false));
    std::printf("replay beside a near-full tier-0 load: worst replay read %.1f ms in class 0, %.1f ms one class lower "
                "with the "
                "age, %.1f ms without\n",
                tierZero.replayWorstNs / 1e6, aged.replayWorstNs / 1e6, unaged.worstByClass[1] / 1e6);
    EXPECT_LE(aged.replayWorstNs, tierZero.replayWorstNs + kSwitchSdReplayAgeNs + 12 * kMs);
    EXPECT_GT(unaged.worstByClass[1], aged.replayWorstNs + kSwitchSdReplayAgeNs);
}

// A synchronize waiting for writes makes them rank with tier-0 reads: its writes are not passed, at tier 0 or at
// IOSCHED's tier 1.
TEST(SdPick, WritesASynchronizeWaitsForAreNotPassed)
{
    for (uint8_t klass : {uint8_t{0}, uint8_t{1}}) {
        const auto background = scattered(40, kMs, 8, klass, true, 8);
        const Result waiting = run(Rule::kNew, background, true);
        const Result free = run(Rule::kNew, background, false);
        std::printf("tier-%u writes with a synchronize waiting: worst write %.1f ms, without %.1f ms\n", klass,
                    waiting.lowerWorstNs / 1e6, free.lowerWorstNs / 1e6);
        EXPECT_LT(waiting.lowerWorstNs, free.lowerWorstNs);
    }
}

// A synchronize waits for writes queued behind older tier-2 reads while tier-0 reads keep arriving: the oldest write
// passes the reads, so the synchronize is not held to the one-in-eight share of a passed-over head.
TEST(SdPick, AwaitedWritesPassOlderLowerReads)
{
    std::vector<Arrival> background = scattered(60, kMs, 128, 2, false, 10);
    const auto writes = scattered(20, kMs, 8, 1, true, 11);
    background.insert(background.end(), writes.begin(), writes.end());
    for (Arrival &write : background) {
        if (write.write)
            write.at += kMs;
    }
    const Result before = run(Rule::kOld, background, true, 40);
    const Result after = run(Rule::kNew, background, true, 40);
    std::printf("awaited writes behind tier-2 reads: worst write %.1f -> %.1f ms, UI %.1f -> %.1f ms\n",
                before.worstByClass[1] / 1e6, after.worstByClass[1] / 1e6, before.uiTotalNs / 1e6,
                after.uiTotalNs / 1e6);
    EXPECT_LE(after.worstByClass[1], before.worstByClass[1]);
    EXPECT_LT(after.worstByClass[1], 25 * kMs);  // 20.9 ms; held to the share turn, as before c91064983, 100 ms
}

// APFS writing steadily (200 scattered 4 KiB writes a second, tier 1) beside tier-0 reads that keep the card ~75% busy
// on their own: the writes keep up and the queue stays far below the request pool (1024).
TEST(SdPick, SteadyWritesKeepUpUnderATierZeroFlood)
{
    std::vector<Arrival> background = scattered(400, 2000 * kMs, 8, 1, true, 9);
    background.reserve(background.size() + 2000);
    for (int i = 0; i < 2000; ++i)
        background.push_back({static_cast<uint64_t>(i) * kMs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
    const Result before = run(Rule::kOld, background, false, 0);
    const Result after = run(Rule::kNew, background, false, 0);
    std::printf("steady writes under a flood: worst write %.1f -> %.1f ms, worst tier-0 read %.1f -> %.1f ms, deepest "
                "queue %zu -> %zu\n",
                before.worstByClass[1] / 1e6, after.worstByClass[1] / 1e6, before.worstByClass[0] / 1e6,
                after.worstByClass[0] / 1e6, before.maxDepth, after.maxDepth);
    EXPECT_LT(after.maxDepth, 256u);
    EXPECT_LT(after.worstByClass[1], 1000 * kMs);
}

TEST(SdPick, RankAndPass)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 0, true, false, 0, 0, false, 0};   // tier-0 write, head
    q[1] = {&q[2], 300, 8, 0, false, false, 0, 1, false, 0};  // passes
    q[2] = {&q[3], 100, 8, 0, false, false, 0, 2, false, 0};  // overlaps the head
    q[3] = {nullptr, 500, 8, 2, false, false, 0, 3, false, 0};
    SwitchSdPickState state = {};
    SwitchSdPicked<Request> picked = switchSdPick(q.data(), kNoSync, kMs, &state);
    EXPECT_EQ(picked.first, &q[1]);
    EXPECT_EQ(picked.prev, q.data());
    EXPECT_TRUE(picked.passed);
    picked = switchSdPick(q.data(), kSyncAfterAll, kMs, &state);
    EXPECT_EQ(picked.first, q.data());
    picked = switchSdPick(q.data(), kNoSync, kSwitchSdStarveNs, &state);
    EXPECT_EQ(picked.first, &q[1]);
    EXPECT_TRUE(picked.passed);
    picked = switchSdPick(q.data(), kNoSync, kSwitchSdStarveNs + 1, &state);
    EXPECT_EQ(picked.first, q.data());
    EXPECT_TRUE(picked.starved);
    picked = switchSdPick(q.data(), kNoSync, kSwitchSdStarveNs + 2, &state);
    EXPECT_EQ(picked.first, &q[1]);
    state = {};
    picked = switchSdPick(q.data(), kNoSync, kSwitchSdStarveNs, &state);
    EXPECT_EQ(picked.first, q.data());
    EXPECT_TRUE(picked.starved);
    picked = switchSdPick(q.data(), kNoSync, kSwitchSdStarveNs + 1, &state);
    EXPECT_EQ(picked.first, &q[1]);
}

// RankAndPass's earlier layout: a tier-0 read inside the tier-0 head write is older than the tier-0 read that may
// pass, so it lends rank 0 to the head and the head goes first (review N2: pinned beside the new layout).
TEST(SdPick, AnOlderBlockedReadLendsToTheHeadBeforeAYoungerOneMayPass)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 0, true, false, 0, 0, false, 0};   // tier-0 write, head
    q[1] = {&q[2], 100, 8, 0, false, false, 0, 1, false, 0};  // overlaps it: lends rank 0
    q[2] = {&q[3], 300, 8, 0, false, false, 0, 2, false, 0};  // could pass, but is younger
    q[3] = {nullptr, 500, 8, 2, false, false, 0, 3, false, 0};
    SwitchSdPickState state = {};
    const SwitchSdPicked<Request> picked = switchSdPick(q.data(), kNoSync, kMs, &state);
    EXPECT_EQ(picked.first, q.data());
    EXPECT_FALSE(picked.passed);
}

// A better request that may not pass an older one lends its rank to it, however its rank came to be better: queued at
// tier 0, raised by doSetPriority, or counted by a synchronize that began.
TEST(SdPick, ABlockedRequestLendsItsRankToWhatHoldsItBack)
{
    std::vector<Request> q(5);
    q[0] = {&q[1], 900, 8, 1, false, false, 0, 0, false, 0};    // tier-1 read, head
    q[1] = {&q[2], 100, 64, 3, true, false, 0, 1, false, 0};    // tier-3 write
    q[2] = {&q[3], 2000, 8, 1, false, false, 0, 2, false, 0};   // tier-1 read
    q[3] = {&q[4], 3000, 8, 1, false, false, 0, 3, false, 0};   // tier-1 read
    q[4] = {nullptr, 160, 8, 0, false, false, 0, 4, false, 0};  // tier-0 page-in over the write's end
    SwitchSdPickState state = {};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, &q[1]);

    q[4].klass = 2;
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, q.data());
    uint32_t reads[4] = {0, 3, 1, 0};
    uint32_t replay = 0;
    EXPECT_EQ(switchSdPromote(q.data(), 164, 4, 0, reads, replay), 1u);  // the page-in's part past the write
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, &q[1]);

    std::vector<Request> w(3);
    w[0] = {&w[1], 900, 8, 1, false, false, 5, 0, false, 0};   // tier-1 read, head
    w[1] = {&w[2], 100, 64, 2, false, false, 6, 1, false, 0};  // tier-2 read
    w[2] = {nullptr, 104, 8, 2, true, false, 7, 2, false, 0};  // tier-2 write inside it
    EXPECT_EQ(switchSdPick(w.data(), kNoSync, kMs, &state).first, w.data());
    const uint64_t rootWaits[2] = {10, 0};
    const SwitchSdPicked<Request> picked = switchSdPick(w.data(), rootWaits, kMs, &state);
    EXPECT_EQ(picked.first, &w[1]);
    EXPECT_EQ(picked.prev, w.data());
}

// The pick on a queue 1,024 deep: a tier-0 page-in at the tail inside the newest of 1,023 tier-3 writes lends its rank
// to the oldest write, which the newest may not pass.
TEST(SdPick, ADeepQueue)
{
    std::vector<Request> q(1024);
    for (size_t i = 0; i + 1 < q.size(); ++i)
        q[i] = {&q[i + 1], 1000 + i * 64, 64, 3, true, false, 0, static_cast<int>(i), false, 0};
    q.back() = {nullptr, 1000 + (q.size() - 2) * 64, 8, 0, false, false, 0, 1023, false, 0};
    SwitchSdPickState state = {};
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, q.data());
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
    std::printf("1,024-deep pick: %.1f us each (host)\n", us / 1000);
}

// Writes and reads pass by the same rank: a tier-0 write goes ahead of an older tier-2 read even when no read could
// pass that head, but never past an older write or a request it overlaps.
TEST(SdPick, AWritePassesByRankAlone)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 2, false, false, 0, 0, false, 0};  // tier-2 read, head
    q[1] = {&q[2], 200, 8, 2, false, false, 0, 1, false, 0};
    q[2] = {&q[3], 300, 8, 0, true, false, 0, 2, false, 0};  // tier-0 write: passes both reads
    q[3] = {nullptr, 400, 8, 0, true, false, 0, 3, false, 0};
    SwitchSdPickState state = {};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, &q[2]);
    q[2].lba = 104;  // now overlaps the head read: it waits, and the write behind it may not pass it
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, q.data());
}

// Only the writes a waiting synchronize counts are promoted: Tier-0/1 writes to rank 0 under an urgent sync (rank 1
// under a background sync) and Tier-2/3 writes to rank 1 so they never jump ahead of Tier-0 interactive reads.
TEST(SdPick, OnlyCountedWritesRankWithTierZero)
{
    Request countedMeta = {nullptr, 0, 8, 1, true, false, 10, 0, false, 0};
    Request countedBg = {nullptr, 0, 8, 2, true, false, 10, 1, false, 0};
    Request later = {nullptr, 0, 8, 2, true, false, 30, 2, false, 0};
    Request otherWindow = {nullptr, 0, 8, 2, true, false, 10, 3, false, 0, true};
    Request read = {nullptr, 0, 8, 2, false, false, 10, 4, false, 0};
    const uint64_t rootWaits[2] = {20, 0};
    const uint64_t noUrgent[2] = {0, 0};
    EXPECT_EQ(switchSdRank(&countedMeta, rootWaits), 0u);
    EXPECT_EQ(switchSdRank(&countedMeta, rootWaits, rootWaits), 0u);
    EXPECT_EQ(switchSdRank(&countedMeta, rootWaits, noUrgent), 1u);
    EXPECT_EQ(switchSdRank(&countedBg, rootWaits), 1u);
    EXPECT_EQ(switchSdRank(&countedBg, rootWaits, rootWaits), 1u);
    EXPECT_EQ(switchSdRank(&later, rootWaits), 5u);
    EXPECT_EQ(switchSdRank(&otherWindow, rootWaits), 5u);
    EXPECT_EQ(switchSdRank(&read, rootWaits), 4u);
    EXPECT_EQ(switchSdRank(&countedBg, kNoSync), 5u);
}

// Pre-barrier Tier-3 writes rank at 1 (below Tier-0 interactive reads at 0, above Tier-1/2/3 reads): UI page-ins pass
// a backlog of pre-barrier background writes even while a synchronize waits, while those writes still pass lower reads.
TEST(SdPick, TierZeroReadsPassPreBarrierTierThreeWrites)
{
    std::vector<Arrival> background = scattered(40, kMs, 8, 3, true, 17);
    const Result waiting = run(Rule::kNew, background, true, 10);
    EXPECT_LT(waiting.uiWorstNs, 5 * kMs);

    std::vector<Request> q(3);
    q[0] = {&q[1], 100, 8, 3, true, false, 5, 0, false, 0};     // pre-barrier Tier-3 write (rank 1)
    q[1] = {&q[2], 200, 8, 1, true, false, 6, 1, false, 0};     // pre-barrier Tier-1 write
    q[2] = {nullptr, 300, 8, 0, false, false, 7, 2, false, 0};  // Tier-0 read (rank 0)
    SwitchSdPickState state = {};
    const uint64_t bgSync[2] = {10, 0};
    const uint64_t noUrgent[2] = {0, 0};
    // Background sync barrier: neither write jumps to rank 0, so the Tier-0 read passes both.
    EXPECT_EQ(switchSdPick(q.data(), bgSync, kMs, &state, noUrgent).first, &q[2]);
    // Urgent Tier-0 sync barrier waiting on q[1] (Tier-1 metadata write): q[1] lends rank 0 to q[0] directly blocking it.
    EXPECT_EQ(switchSdPick(q.data(), bgSync, kMs, &state, bgSync).first, &q[0]);
    // With only Tier-3 writes ahead of the Tier-0 read, even an urgent barrier lets the Tier-0 read pass.
    q[1].klass = 3;
    EXPECT_EQ(switchSdPick(q.data(), bgSync, kMs, &state, bgSync).first, &q[2]);
}

TEST(SdPick, AgedSyncBarrierSharesWithTierZeroReadsBehindLowerHead)
{
    std::vector<Request> q(3);
    q[0] = {&q[1], 100, 8, 2, false, false, 1, 0, false, 0};    // older Tier-2 read at head
    q[1] = {&q[2], 200, 8, 3, true, false, 5, 1, false, 0};     // pre-barrier Tier-3 write
    q[2] = {nullptr, 300, 8, 0, false, false, 7, 2, false, 0};  // Tier-0 read
    SwitchSdPickState state = {};
    const uint64_t bgSync[2] = {10, 0};
    const uint64_t noUrgent[2] = {0, 0};
    EXPECT_EQ(switchSdPick(q.data(), bgSync, 10 + kSwitchSdSyncGraceNs - 1, &state, noUrgent, bgSync).first, &q[2]);
    const uint64_t t0 = 10 + kSwitchSdSyncGraceNs;
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t0, &state, noUrgent, bgSync).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t0 + kMs, &state, noUrgent, bgSync).first, &q[2]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t0 + 2 * kMs, &state, noUrgent, bgSync).first, &q[2]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t0 + 3 * kMs, &state, noUrgent, bgSync).first, &q[1]);
    const uint64_t t1 = 10 + kSwitchSdSyncEscalateNs;
    q[0].queuedNs = t1 - kMs;  // keep head below kSwitchSdStarveNs to isolate sync 1:1 sharing
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t1, &state, noUrgent, bgSync).first, &q[2]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t1 + kMs, &state, noUrgent, bgSync).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t1 + 2 * kMs, &state, noUrgent, bgSync).first, &q[2]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t1 + 3 * kMs, &state, noUrgent, bgSync).first, &q[1]);
    const uint64_t t2 = 10 + kSwitchSdSyncUrgentNs;
    q[0].queuedNs = t2 - kMs;
    state = {};
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t2, &state, noUrgent, bgSync).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t2 + kMs, &state, noUrgent, bgSync).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t2 + 2 * kMs, &state, noUrgent, bgSync).first, &q[2]);
    EXPECT_EQ(switchSdPick(q.data(), bgSync, t2 + 3 * kMs, &state, noUrgent, bgSync).first, &q[1]);
}

TEST(SdPick, AgedMetaWriteAndFuaShareBehindReads)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 2, false, false, 0, 0, false, 0};     // older Tier-2 read at head
    q[1] = {&q[2], 200, 8, 3, true, false, 1, 1, false, 0};      // older Tier-3 write blocking q[2]
    q[2] = {&q[3], 300, 8, 1, true, false, 10, 2, false, 0};     // Tier-1 APFS metadata write (no sync yet)
    q[3] = {nullptr, 400, 8, 1, false, false, 12, 3, false, 0};  // Tier-1 read (rank 2 < write rank 3)
    SwitchSdPickState state = {};
    // Before Tier-1 grace, the Tier-1 read still wins.
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, 10 + kSwitchSdMetaWriteTier1GraceNs - 1, &state).first, &q[3]);
    // Past Tier-1 grace, q[2] lends to blocking older write q[1] and shares 1:1 with Tier-1 reads.
    const uint64_t tTier1 = 10 + kSwitchSdMetaWriteTier1GraceNs;
    q[0].queuedNs = tTier1 - kMs;
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tTier1, &state).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tTier1 + kMs, &state).first, &q[3]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tTier1 + 2 * kMs, &state).first, &q[1]);

    // Against Tier-0 reads: stays behind during UI burst grace, then shares 1:2 -> 1:1 -> 2:1.
    q[3].klass = 0;
    state = {};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, 10 + kSwitchSdMetaWriteGraceNs - 1, &state).first, &q[3]);
    const uint64_t t0 = 10 + kSwitchSdMetaWriteGraceNs;
    q[0].queuedNs = t0 - kMs;
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, t0, &state).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, t0 + kMs, &state).first, &q[3]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, t0 + 2 * kMs, &state).first, &q[3]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, t0 + 3 * kMs, &state).first, &q[1]);
    const uint64_t tUrgent = 10 + kSwitchSdMetaWriteUrgentNs;
    q[0].queuedNs = tUrgent - kMs;
    state = {};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tUrgent, &state).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tUrgent + kMs, &state).first, &q[1]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, tUrgent + 2 * kMs, &state).first, &q[3]);

    // A FUA write shares at kSwitchSdSyncGraceNs even at lower class.
    q[0].queuedNs = 0;
    q[2].klass = 2;
    q[2].fua = true;
    state = {};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, 10 + kSwitchSdSyncGraceNs - 1, &state).first, &q[3]);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, 10 + kSwitchSdSyncGraceNs, &state).first, &q[1]);
}

TEST(SdPick, PreBarrierMetaWritesDoNotStarveUnderContinuousReadFlood)
{
    // Models APFS tx_flush:1185 (awaitedBeforeNs == 0): 20 older Tier-2 reads + 50 scattered 4 KiB Tier-1 metadata
    // writes under a saturated stream of alternating Tier-0 and Tier-1 reads.
    std::vector<Arrival> load = scattered(20, kMs, 64, 2, false, 41);
    const auto writes = scattered(50, 2 * kMs, 8, 1, true, 42);
    for (Arrival w : writes) {
        w.at += 2 * kMs;
        load.push_back(w);
    }
    for (int i = 0; i < 2000; ++i) {
        load.push_back({static_cast<uint64_t>(i) * 700 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32,
                        static_cast<uint8_t>(i & 1), false});
    }
    const Result after = run(Rule::kNew, load, false, 0);
    std::printf("pre-barrier tx_flush:1185 under read flood: worst tier-1 write %.1f ms, worst tier-0 read %.1f ms\n",
                after.worstByClass[1] / 1e6, after.worstByClass[0] / 1e6);
    EXPECT_LT(after.worstByClass[1], 350 * kMs);
}

TEST(SdPick, SuperblockWriteBehindBackgroundWritesDoesNotStarve)
{
    // Models APFS tx_flush:1280 superblock write right after barrier 1: 30 Tier-3 background writes followed by 1
    // Tier-1 superblock write (awaitedBeforeNs == 0) under a continuous Tier-0 + Tier-1 read flood.
    std::vector<Arrival> load = scattered(30, 2 * kMs, 8, 3, true, 43);
    load.push_back({3 * kMs, 90000000, 8, 1, true});
    for (int i = 0; i < 1500; ++i) {
        load.push_back({static_cast<uint64_t>(i) * 700 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32,
                        static_cast<uint8_t>(i & 1), false});
    }
    const Result after = run(Rule::kNew, load, false, 0);
    std::printf("superblock write behind 30 bg writes: worst tier-1 %.1f ms, worst tier-3 %.1f ms\n",
                after.worstByClass[1] / 1e6, after.worstByClass[3] / 1e6);
    EXPECT_LT(after.worstByClass[1], 250 * kMs);
}

namespace {

// Captures 5 and 6 of boot 28A64A48: APFS's flusher keeps about a dozen 4 KiB metadata writes queued (160 in all), many
// processes page in at tier 0 (a 16 KiB read every 2.5 ms), and 60 tier-2 reads are queued behind them.
std::vector<Arrival> flusherUnderPageIns()
{
    std::vector<Arrival> load;
    for (int i = 0; i < 160; ++i)
        load.push_back({static_cast<uint64_t>(i) * 5 * kMs, 198000000 + static_cast<uint64_t>(i) * 24, 8, 0, true});
    for (int i = 0; i < 800; ++i)
        load.push_back(
            {static_cast<uint64_t>(i) * 2500 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
    for (int i = 0; i < 60; ++i)
        load.push_back(
            {kMs + static_cast<uint64_t>(i) * 10 * kUs, 90000000 + static_cast<uint64_t>(i) * 4099, 32, 2, false});
    return load;
}

Result runSlow(const std::vector<Arrival> &load, int faults)
{
    Card card(Rule::kNew, load, faults, 600 * kMs);
    card.slowWrites();
    const Result result = card.run();
    EXPECT_TRUE(result.ordered);
    EXPECT_TRUE(result.writesFirst);
    EXPECT_TRUE(result.intact);
    return result;
}

}  // namespace

// With the card's cache full a write chain costs ten reads. Shares counted in chains gave tier-0 reads one chain per
// two writes, 0.6 ms of every 12: capture 5's reads 15 deep waited 218 ms. Counted in card time the reads keep up. The
// writes pay for it, and the bound on them is here so that neither side is tuned without the other: 160 writes are
// 1.5 s of card time alone.
TEST(SdPick, SlowWritesAreSharedByCardTimeNotByChains)
{
    const Result after = runSlow(flusherUnderPageIns(), 10);
    std::printf(
        "slow writes under page-ins: UI 10 faults %.1f ms, worst UI request %.1f ms, worst tier-0 read %.1f ms, "
        "worst tier-2 read %.1f ms, worst write %.1f ms\n",
        after.uiTotalNs / 1e6, after.uiWorstNs / 1e6, after.worstReadByClass[0] / 1e6, after.worstReadByClass[2] / 1e6,
        after.worstWriteNs / 1e6);
    EXPECT_LT(after.uiWorstNs, 45 * kMs);
    EXPECT_LT(after.worstReadByClass[0], 60 * kMs);
    EXPECT_LT(after.worstWriteNs, 1500 * kMs);
}

// The same stretch for the requests nothing is waiting on by name: a tier-2 reader may hold a user-space lock the UI
// wants (capture 6: the Objective-C runtime lock, behind a page-in; capture 5's head waited 5.3 s). Their bound is what
// one chain in nine or one in 50 ms gives them, served without fail: tier 0 keeps the rest
// (ALowerTierStreamCostsTierZeroNoMoreThanBefore).
TEST(SdPick, AStarvedBacklogDrainsWhileWritesAreSlow)
{
    const Result after = runSlow(flusherUnderPageIns(), 0);
    std::printf("slow writes under page-ins: worst tier-2 read %.1f ms\n", after.worstReadByClass[2] / 1e6);
    EXPECT_LT(after.worstReadByClass[2], 1400 * kMs);
}

// A queue the card can only just serve: tier-0 reads take 87% of it and 200 tier-2 reads wait. The backlog drains on
// one chain in nine, which the tier-0 reads can spare: they wait no longer than they would alone.
TEST(SdPick, AStarvedBacklogDrainsUnderATierZeroFlood)
{
    std::vector<Arrival> load;
    for (int i = 0; i < 4000; ++i)
        load.push_back({static_cast<uint64_t>(i) * 850 * kUs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
    for (int i = 0; i < 200; ++i)
        load.push_back(
            {kMs + static_cast<uint64_t>(i) * 10 * kUs, 90000000 + static_cast<uint64_t>(i) * 4099, 32, 2, false});
    const Result after = run(Rule::kNew, load, false, 0);
    std::printf("tier-0 flood over 200 tier-2 reads: worst tier-2 read %.1f ms, worst tier-0 read %.1f ms\n",
                after.worstReadByClass[2] / 1e6, after.worstReadByClass[0] / 1e6);
    EXPECT_LT(after.worstReadByClass[2], 1200 * kMs);
    EXPECT_LT(after.worstReadByClass[0], 5 * kMs);
}

namespace {

// Tier-0 16 KiB reads asking for `tier0` percent of the card and a tier-2 stream asking for `tier2`, both for 2 s,
// with 10 UI faults from 1 s. The stream's reads are 16 KiB at places of their own, or `tier2Sectors` each and one
// after the other on the card, which the queue merges.
Result runStreams(unsigned tier0, unsigned tier2, uint32_t tier2Sectors = 32)
{
    const uint64_t readNs = serviceNs(32, false);
    std::vector<Arrival> load;
    std::mt19937_64 random(11);
    for (uint64_t at = 0; at < 2000 * kMs; at += readNs * 100 / tier0)
        load.push_back({at, 30000000 + random() % 20000000, 32, 0, false});
    uint64_t next = 90000000;
    for (uint64_t at = 500 * kUs; at < 2000 * kMs; at += serviceNs(tier2Sectors, false) * 100 / tier2) {
        load.push_back({at, tier2Sectors == 32 ? 90000000 + random() % 20000000 : next, tier2Sectors, 2, false});
        next += tier2Sectors;
    }
    Card card(Rule::kNew, load, 10, 1000 * kMs);
    const Result result = card.run();
    EXPECT_TRUE(result.ordered);
    EXPECT_TRUE(result.intact);
    std::printf("tier 0 at %u%% over a tier-2 stream of %u KiB reads at %u%%: worst tier-0 read %.1f ms, worst UI "
                "request %.1f ms, UI 10 faults %.1f ms, worst tier-2 read %.1f ms\n",
                tier0, tier2Sectors / 2, tier2, result.worstReadByClass[0] / 1e6, result.uiWorstNs / 1e6,
                result.uiTotalNs / 1e6, result.worstReadByClass[2] / 1e6);
    return result;
}

}  // namespace

// More asked of the card than it has, for as long as the test runs: every later head of the tier-2 stream is starved
// too, so whatever share the starved head has is tier 0's loss for good. Tier 0 must lose no more to it than it did on
// the rules before the shares were settled in card time (e16947b3d, whose flaw was a head that could go unserved, not
// one served too often). `base` is what those rules give for the same arrivals: worst tier-0 read, worst UI request.
// The stream's wait grows with the overload, which is the side that gives.
TEST(SdPick, ALowerTierStreamCostsTierZeroNoMoreThanBefore)
{
    const Result under = runStreams(57, 25);
    EXPECT_LT(under.worstReadByClass[0], 5 * kMs);
    EXPECT_LT(under.worstReadByClass[2], 50 * kMs);

    struct {
        unsigned tier0, tier2;
        uint64_t baseTier0Us, baseUiUs;
    } const loads[] = {{57, 49, 2600, 2700}, {65, 49, 3400, 3400},   {75, 49, 5100, 4900},
                       {80, 49, 7500, 7100}, {85, 49, 11400, 10800}, {90, 49, 41400, 33700},
                       {80, 25, 7100, 7100}, {85, 25, 11400, 10800}, {90, 25, 40800, 33000}};

    constexpr uint64_t kSlackUs = 100;  // the base figures were read to a tenth of a millisecond
    for (const auto &load : loads) {
        const Result over = runStreams(load.tier0, load.tier2);
        EXPECT_LE(over.worstReadByClass[0], (load.baseTier0Us + kSlackUs) * kUs)
            << "tier 0 at " << load.tier0 << "% over " << load.tier2 << "%";
        EXPECT_LE(over.uiWorstNs, (load.baseUiUs + kSlackUs) * kUs)
            << "tier 0 at " << load.tier0 << "% over " << load.tier2 << "%";
        if (load.tier0 <= 75) {
            EXPECT_LT(over.worstReadByClass[0], 10 * kMs);
            EXPECT_LT(over.uiWorstNs, 10 * kMs);
            EXPECT_LT(over.uiTotalNs, 150 * kMs);
        }
    }
}

// The same with a stream whose reads merge to 1 MiB, 10.8 ms on the card. One such chain in nine is two thirds of the
// card; what its turn owes holds it to the ninth a short chain gets, and tier 0 at 85% of the card keeps up.
TEST(SdPick, ALowerTierStreamOfLongChainsTakesNoMoreOfTheCardThanOneOfShort)
{
    const Result over = runStreams(85, 49, 1024);
    EXPECT_LT(over.worstReadByClass[0], 35 * kMs);
    EXPECT_LT(over.uiWorstNs, 35 * kMs);
}

// A starved backlog whose reads merge: 40 tier-2 reads of 512 KiB in a row make 1 MiB chains of 10.8 ms. A turn in
// chains would cost the tier-0 reads behind it 10.8 ms a place; in card time it costs them what any head's does.
TEST(SdPick, AStarvedSequentialBacklogDoesNotTakeTheCardFromTierZero)
{
    std::vector<Arrival> load = stream(40, 10 * kUs, 2);
    for (int i = 0; i < 600; ++i)
        load.push_back({static_cast<uint64_t>(i) * 2 * kMs, 30000000 + static_cast<uint64_t>(i) * 977, 32, 0, false});
    Card card(Rule::kNew, load, 10, 250 * kMs);
    const Result after = card.run();
    EXPECT_TRUE(after.ordered);
    EXPECT_TRUE(after.intact);
    std::printf(
        "tier-0 reads over a 20 MiB tier-2 stream: UI 10 faults %.1f ms, worst UI request %.1f ms, worst tier-0 "
        "read %.1f ms, worst tier-2 read %.1f ms\n",
        after.uiTotalNs / 1e6, after.uiWorstNs / 1e6, after.worstReadByClass[0] / 1e6, after.worstReadByClass[2] / 1e6);
    EXPECT_LT(after.uiWorstNs, 35 * kMs);
    EXPECT_LT(after.worstReadByClass[0], 50 * kMs);
    EXPECT_LT(after.worstReadByClass[2], 700 * kMs);
}

TEST(SdPick, TheHeadsTurnsOweOnTheirOwnAccount)
{
    SwitchSdPickState state = {};
    const uint8_t headTurn = kSwitchSdOweHead | kSwitchSdOweHeadTurn;
    switchSdNoteServed(&state, false, headTurn, 750 * kUs);
    EXPECT_EQ(state.headOwedNs, 6 * kMs);
    EXPECT_EQ(state.readOwedNs, 0u);
    EXPECT_FALSE(state.slowShares);
    switchSdNoteServed(&state, true, kSwitchSdOweUrgent, kSwitchSdShareChainNs + 2 * kMs);
    EXPECT_EQ(state.readOwedNs, kMs);
    EXPECT_EQ(state.headOwedNs, 6 * kMs);
    switchSdNoteServed(&state, false, 0, kSwitchSdReadFloorNs + 2 * kMs);
    EXPECT_EQ(state.readOwedNs, 0u);
    EXPECT_EQ(state.headOwedNs, 4 * kMs);
    switchSdNoteServed(&state, false, headTurn, 100 * kMs);
    EXPECT_EQ(state.headOwedNs, kSwitchSdHeadOwedCapNs);

    std::vector<Request> q(2);
    q[0] = {&q[1], 0, 8, 3, false, false, 0, 0, false, 0};
    q[1] = {nullptr, 200, 8, 0, false, false, 0, 1, false, 0};
    const uint64_t now = kSwitchSdStarveNs + kMs;
    state.lowerDueNs = now + kSwitchSdShareNs;
    state.passes = kSwitchSdShareChains;
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, now, &state).first, &q[1]);
    state.headOwedNs = 0;
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, now, &state).first, &q[0]);
}

// The debt is the reads' alone: with no better read queued a share owes nothing, and what was owed is forgotten.
TEST(SdPick, CardTimeIsOwedOnlyToReadsThatWait)
{
    SwitchSdPickState state = {};
    switchSdNoteServed(&state, true, kSwitchSdOweUrgent, kSwitchSdShareChainNs);
    EXPECT_EQ(state.readOwedNs, 0u);
    switchSdNoteServed(&state, true, kSwitchSdOweUrgent, kSwitchSdShareChainNs + 6 * kMs);
    EXPECT_EQ(state.readOwedNs, 3 * kMs);
    switchSdNoteServed(&state, true, kSwitchSdOweEven, 100 * kMs);
    EXPECT_EQ(state.readOwedNs, kSwitchSdReadOwedCapNs);
    switchSdNoteServed(&state, true, 0, 6 * kMs);
    EXPECT_EQ(state.readOwedNs, kSwitchSdReadOwedCapNs);
    switchSdNoteServed(&state, false, 0, 2 * kMs);
    EXPECT_EQ(state.readOwedNs, kSwitchSdReadOwedCapNs - (2 * kMs - kSwitchSdReadFloorNs));
    switchSdNoteRead(&state, false, true);
    EXPECT_EQ(state.readOwedNs, kSwitchSdReadOwedCapNs - 2 * kMs);

    std::vector<Request> q(2);
    q[0] = {&q[1], 0, 8, 3, false, false, 0, 0, false, 0};
    q[1] = {nullptr, 100, 8, 1, true, false, 0, 1, false, 0};
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, kMs, &state).first, &q[1]);
    EXPECT_EQ(state.readOwedNs, 0u);
}

// While reads are owed card time no share goes ahead of them, whatever its age; once they have had it the write goes.
TEST(SdPick, NoShareWhileReadsAreOwed)
{
    std::vector<Request> q(2);
    q[0] = {&q[1], 100, 8, 0, true, false, 0, 0, false, 0};
    q[1] = {nullptr, 200, 8, 0, false, false, 0, 1, false, 0};
    const uint64_t now = kSwitchSdMetaWriteUrgentNs + kMs;
    SwitchSdPickState state = {};
    state.readOwedNs = kMs;
    SwitchSdPicked<Request> picked = switchSdPick(q.data(), kNoSync, now, &state);
    EXPECT_EQ(picked.first, &q[1]);
    EXPECT_EQ(picked.owes, 0u);
    EXPECT_EQ(state.readOwedNs, kMs - kSwitchSdReadFloorNs);
    switchSdNoteServed(&state, false, 0, kMs);
    EXPECT_EQ(state.readOwedNs, 0u);
    picked = switchSdPick(q.data(), kNoSync, now, &state);
    EXPECT_EQ(picked.first, &q[0]);
    EXPECT_EQ(picked.owes, kSwitchSdOweUrgent);
}

// The writes a tier-0 synchronize waits for rank with tier-0 reads. One that took the card 6 ms owes the reads 4, and
// the read behind it goes before the next; with nothing owed, or no tier-0 read queued, the writes go in a row.
TEST(SdPick, AnOwedTierZeroReadGoesBetweenAwaitedWrites)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 0, true, false, 0, 0, false, 0};
    q[1] = {&q[2], 300, 8, 0, true, false, 0, 1, false, 0};
    q[2] = {&q[3], 500, 8, 2, false, false, 0, 2, false, 0};
    q[3] = {nullptr, 700, 8, 0, false, false, 0, 3, false, 0};
    SwitchSdPickState state = {};
    SwitchSdPicked<Request> picked = switchSdPick(q.data(), kSyncAfterAll, kMs, &state);
    EXPECT_EQ(picked.first, &q[0]);
    EXPECT_EQ(picked.owes, kSwitchSdOweEven);
    EXPECT_EQ(switchSdPick(q.data(), kSyncAfterAll, kMs, &state).first, &q[0]);

    switchSdNoteServed(&state, true, picked.owes, kSwitchSdShareChainNs + 4 * kMs);
    EXPECT_EQ(state.readOwedNs, 4 * kMs);
    picked = switchSdPick(q.data(), kSyncAfterAll, kMs, &state);
    EXPECT_EQ(picked.first, &q[3]);
    EXPECT_EQ(picked.owes, 0u);
    EXPECT_EQ(state.readOwedNs, 4 * kMs - kSwitchSdReadFloorNs);

    q[2].next = nullptr;
    EXPECT_EQ(switchSdPick(q.data(), kSyncAfterAll, kMs, &state).first, &q[0]);
    EXPECT_EQ(state.readOwedNs, 0u);
}

// A write may also hold rank 0 on loan from a tier-0 page-in that overlaps it and cannot pass it. That one is the
// page-in's way to the card, not a barrier's write: it goes at once whatever the reads are owed, and owes nothing.
TEST(SdPick, AWriteLentItsRankByAPageInIsNotABarriersWrite)
{
    std::vector<Request> q(3);
    q[0] = {&q[1], 100, 8, 3, true, false, 0, 0, false, 0};
    q[1] = {&q[2], 100, 8, 0, false, false, 0, 1, false, 0};
    q[2] = {nullptr, 700, 8, 0, false, false, 0, 2, false, 0};
    SwitchSdPickState state = {};
    state.readOwedNs = 4 * kMs;
    const SwitchSdPicked<Request> picked = switchSdPick(q.data(), kNoSync, kMs, &state);
    EXPECT_EQ(picked.first, &q[0]);
    EXPECT_EQ(picked.owes, 0u);
}

// An aged write's share and the starved head's turn come due together after every read, and the one that went last
// waits. A share that always went first kept capture 5's head out for 5.3 s.
TEST(SdPick, AnAgedWriteShareDoesNotKeepTheStarvedHeadOut)
{
    std::vector<Request> q(3);
    q[0] = {&q[1], 0, 8, 3, false, false, 0, 0, false, 0};
    q[1] = {&q[2], 100, 8, 0, true, false, 0, 1, false, 0};
    q[2] = {nullptr, 200, 8, 0, false, false, 0, 2, false, 0};
    const uint64_t now = kSwitchSdStarveNs + kSwitchSdMetaWriteUrgentNs;
    SwitchSdPickState state = {};
    state.lowerDueNs = now + kSwitchSdShareNs;
    state.passes = kSwitchSdShareChains;
    state.shareWentLast = true;
    SwitchSdPicked<Request> picked = switchSdPick(q.data(), kNoSync, now, &state);
    EXPECT_EQ(picked.first, &q[0]);
    EXPECT_TRUE(picked.starved);
    EXPECT_EQ(picked.owes, kSwitchSdOweHead | kSwitchSdOweHeadTurn);
    EXPECT_EQ(state.turn, SwitchSdPickTurn::kReadDue);
    EXPECT_EQ(switchSdPick(q.data(), kNoSync, now, &state).first, &q[2]);
    state.passes = 1;
    picked = switchSdPick(q.data(), kNoSync, now, &state);
    EXPECT_EQ(picked.first, &q[1]);
    EXPECT_EQ(picked.owes, kSwitchSdOweUrgent);
    EXPECT_TRUE(state.shareWentLast);
}

TEST(SdPick, PickReadOnlyRespectsRawOrdering)
{
    std::vector<Request> q(4);
    q[0] = {&q[1], 100, 8, 3, true, false, 0, 0, false, 0};     // older write at LBA 100
    q[1] = {&q[2], 100, 8, 0, false, false, 1, 1, false, 0};    // Tier-0 read overlapping q[0]: blocked
    q[2] = {&q[3], 200, 8, 1, false, false, 2, 2, false, 0};    // Tier-1 read: exceeds maxClass 0
    q[3] = {nullptr, 300, 8, 0, false, false, 3, 3, false, 0};  // unblocked Tier-0 read
    const SwitchSdPicked<Request> picked = switchSdPickRead(q.data(), 0);
    EXPECT_EQ(picked.first, &q[3]);
    EXPECT_EQ(picked.prev, &q[2]);
    EXPECT_TRUE(picked.passed);
    q[3].lba = 104;  // now overlaps q[0]
    EXPECT_EQ(switchSdPickRead(q.data(), 0).first, nullptr);
}

TEST(SdPick, AgedWritesBoundDelayBeforeDemandReadAcrossPickGaps)
{
    const auto unlink = [](Request *&head, const SwitchSdPicked<Request> &picked) {
        if (picked.prev)
            picked.prev->next = picked.first->next;
        else
            head = picked.first->next;
        picked.first->next = nullptr;
    };

    for (const uint64_t gapMs : {1u, 4u, 5u, 6u, 10u}) {
        for (const bool readFirst : {true, false}) {
            std::vector<Request> q(65);
            const unsigned readIndex = readFirst ? 0u : static_cast<unsigned>(q.size() - 1);
            for (unsigned i = 0; i < q.size(); ++i) {
                const bool write = i != readIndex;
                const uint64_t arrival = readFirst ? (i + 1u) * kUs : (write ? (i + 1u) * kUs : 210 * kMs);
                q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                        100000ULL + 256ULL * i,
                        8,
                        static_cast<uint8_t>(write ? 1 : 0),
                        write,
                        false,
                        arrival,
                        static_cast<int>(i),
                        false,
                        0};
            }
            Request *head = q.data();
            SwitchSdPickState state = {};
            unsigned writesBeforeRead = 0;
            bool readPicked = false;
            int lastWriteId = -1;
            for (unsigned n = 0; head; ++n) {
                const SwitchSdPicked<Request> picked = switchSdPick(head, kNoSync, (211 + gapMs * n) * kMs, &state);
                if (!picked.first->write) {
                    EXPECT_EQ(picked.first->id, static_cast<int>(readIndex));
                    writesBeforeRead = n;
                    readPicked = true;
                    break;
                }
                EXPECT_GT(picked.first->id, lastWriteId);
                lastWriteId = picked.first->id;
                unlink(head, picked);
            }
            std::printf("gap=%llu ms  read=%s  writes before read=%u\n", static_cast<unsigned long long>(gapMs),
                        readFirst ? "oldest" : "newest", writesBeforeRead);
            EXPECT_TRUE(readPicked);
            EXPECT_EQ(writesBeforeRead, kSwitchSdWriteBurstLimit);
        }
    }

    // Non-urgent aged metadata writes (burst limit 1) also yield after 1 write when gaps meet or exceed 10 ms.
    for (const uint64_t gapMs : {1u, 10u, 15u}) {
        for (const bool readFirst : {true, false}) {
            std::vector<Request> q(16);
            const unsigned readIndex = readFirst ? 0u : static_cast<unsigned>(q.size() - 1);
            for (unsigned i = 0; i < q.size(); ++i) {
                const bool write = i != readIndex;
                q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                        200000ULL + 256ULL * i,
                        8,
                        static_cast<uint8_t>(write ? 1 : 0),
                        write,
                        false,
                        (i + 1u) * kUs,
                        static_cast<int>(i),
                        false,
                        0};
            }
            Request *head = q.data();
            SwitchSdPickState state = {};
            unsigned writesBeforeRead = 0;
            for (unsigned n = 0; head; ++n) {
                const SwitchSdPicked<Request> picked = switchSdPick(head, kNoSync, (70 + gapMs * n) * kMs, &state);
                if (!picked.first->write) {
                    writesBeforeRead = n;
                    break;
                }
                unlink(head, picked);
            }
            EXPECT_EQ(writesBeforeRead, 1u);
        }
    }

    // Aged-head starvation (Tier-3 writes) yields to an eligible Tier-0 read after 1 head turn even at >= 50 ms gaps.
    for (const uint64_t gapMs : {1u, 50u, 60u}) {
        std::vector<Request> q(16);
        for (unsigned i = 0; i < q.size(); ++i) {
            const bool write = i + 1 < q.size();
            q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                    300000ULL + 256ULL * i,
                    8,
                    static_cast<uint8_t>(write ? 3 : 0),
                    write,
                    false,
                    (i + 1u) * kUs,
                    static_cast<int>(i),
                    false,
                    0};
        }
        Request *head = q.data();
        SwitchSdPickState state = {};
        unsigned writesBeforeRead = 0;
        for (unsigned n = 0; head; ++n) {
            const SwitchSdPicked<Request> picked = switchSdPick(head, kNoSync, (211 + gapMs * n) * kMs, &state);
            if (!picked.first->write) {
                writesBeforeRead = n;
                break;
            }
            unlink(head, picked);
        }
        EXPECT_EQ(writesBeforeRead, 1u);
    }
}

TEST(SdPick, OverlappingReadAndAgedWritesPreserveOrderAndChargeSelectedChain)
{
    const auto unlink = [](Request *&head, const SwitchSdPicked<Request> &picked) {
        if (picked.prev)
            picked.prev->next = picked.first->next;
        else
            head = picked.first->next;
        picked.first->next = nullptr;
    };

    // RAW overlap: q[0] write must run before overlapping Tier-0 read q[1], and charging q[0] caps total writes at 2.
    {
        std::vector<Request> q(65);
        for (unsigned i = 0; i < q.size(); ++i) {
            const bool isRead = (i == 1);
            q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                    isRead ? 100000ULL : 100000ULL + 256ULL * i,
                    8,
                    static_cast<uint8_t>(isRead ? 0 : 1),
                    !isRead,
                    false,
                    isRead ? 210 * kMs : (i + 1u) * kUs,
                    static_cast<int>(i),
                    false,
                    0};
        }
        Request *head = q.data();
        SwitchSdPickState state = {};
        const auto p0 = switchSdPick(head, kNoSync, 211 * kMs, &state);
        EXPECT_EQ(p0.first, &q[0]);
        unlink(head, p0);
        const auto p1 = switchSdPick(head, kNoSync, 221 * kMs, &state);
        EXPECT_EQ(p1.first, &q[2]);
        unlink(head, p1);
        const auto p2 = switchSdPick(head, kNoSync, 231 * kMs, &state);
        EXPECT_EQ(p2.first, &q[1]);
    }

    // Two blocking writes (write-fence + RAW): both must run in order and exhaust the burst so q[2] runs immediately.
    {
        std::vector<Request> q(66);
        for (unsigned i = 0; i < q.size(); ++i) {
            const bool isRead = (i == 2);
            q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                    isRead ? 100256ULL : 100000ULL + 256ULL * i,
                    8,
                    static_cast<uint8_t>(isRead ? 0 : 1),
                    !isRead,
                    false,
                    isRead ? 210 * kMs : (i + 1u) * kUs,
                    static_cast<int>(i),
                    false,
                    0};
        }
        Request *head = q.data();
        SwitchSdPickState state = {};
        const auto p0 = switchSdPick(head, kNoSync, 211 * kMs, &state);
        EXPECT_EQ(p0.first, &q[0]);
        unlink(head, p0);
        const auto p1 = switchSdPick(head, kNoSync, 221 * kMs, &state);
        EXPECT_EQ(p1.first, &q[1]);
        unlink(head, p1);
        const auto p2 = switchSdPick(head, kNoSync, 231 * kMs, &state);
        EXPECT_EQ(p2.first, &q[2]);
    }

    // WAR overlap: an aged write overlapping the head Tier-0 read cannot bypass it, nor can younger writes bypass it.
    {
        std::vector<Request> q(10);
        for (unsigned i = 0; i < q.size(); ++i) {
            const bool isRead = (i == 0);
            q[i] = {i + 1 < q.size() ? &q[i + 1] : nullptr,
                    i <= 1 ? 100000ULL : 100000ULL + 256ULL * i,
                    8,
                    static_cast<uint8_t>(isRead ? 0 : 1),
                    !isRead,
                    false,
                    (i + 1u) * kUs,
                    static_cast<int>(i),
                    false,
                    0};
        }
        SwitchSdPickState state = {};
        EXPECT_EQ(switchSdPick(q.data(), kNoSync, 211 * kMs, &state).first, &q[0]);
    }

    // WAR blocker on an aged write: q[0] (Tier-2 read) blocks q[1] (aged write), so q[0] and q[1] consume the 2-chain
    // burst and the independent Tier-0 read q[65] runs next at 10 ms gaps.
    {
        std::vector<Request> q(66);
        q[0] = {&q[1], 100000ULL, 8, 2, false, false, 1 * kUs, 0, false, 0};
        for (unsigned i = 1; i < 65; ++i) {
            q[i] = {&q[i + 1],
                    i == 1 ? 100000ULL : 100000ULL + 256ULL * i,
                    8,
                    1,
                    true,
                    false,
                    (i + 1u) * kUs,
                    static_cast<int>(i),
                    false,
                    0};
        }
        q[65] = {nullptr, 500000ULL, 8, 0, false, false, 210 * kMs, 65, false, 0};
        Request *head = q.data();
        SwitchSdPickState state = {};
        const auto p0 = switchSdPick(head, kNoSync, 211 * kMs, &state);
        EXPECT_EQ(p0.first, &q[0]);
        unlink(head, p0);
        const auto p1 = switchSdPick(head, kNoSync, 221 * kMs, &state);
        EXPECT_EQ(p1.first, &q[1]);
        unlink(head, p1);
        const auto p2 = switchSdPick(head, kNoSync, 231 * kMs, &state);
        EXPECT_EQ(p2.first, &q[65]);
    }
}

TEST(SdPick, MixedTiersAndContinuousReadStreamWithPendingFlush)
{
    const auto unlink = [](Request *&head, const SwitchSdPicked<Request> &picked) {
        if (picked.prev)
            picked.prev->next = picked.first->next;
        else
            head = picked.first->next;
        picked.first->next = nullptr;
    };

    // Mixed tiers at 10 ms spacing: aged Tier-2 head cannot steal the guaranteed Tier-0 read turn, write-fence order
    // holds across Tier-3/Tier-1/FUA writes, and both Tier-1 read and aged Tier-2 head complete without starving.
    {
        std::vector<Request> q(12);
        q[0] = {&q[1], 100000ULL, 8, 2, false, false, 1 * kUs, 0, false, 0};  // aged Tier-2 read head
        q[1] = {&q[2], 101000ULL, 8, 3, true, false, 2 * kUs, 1, false, 0};   // aged Tier-3 write
        for (unsigned i = 2; i < 9; ++i) {
            q[i] = {&q[i + 1],      100000ULL + 1000ULL * i, 8,     1, true, false,
                    (i + 1u) * kUs, static_cast<int>(i),     false, 0};
        }
        q[9] = {&q[10], 109000ULL, 8, 3, true, false, 160 * kMs, 9, false, 0, false, false, false, true};
        q[10] = {&q[11], 200000ULL, 8, 1, false, false, 210 * kMs, 10, false, 0};   // Tier-1 read
        q[11] = {nullptr, 201000ULL, 8, 0, false, false, 210 * kMs, 11, false, 0};  // Tier-0 read

        Request *head = q.data();
        SwitchSdPickState state = {};
        int lastWriteId = -1;
        unsigned tier0At = 999;
        unsigned tier1At = 999;
        unsigned tier2At = 999;
        for (unsigned step = 0; head; ++step) {
            const auto picked = switchSdPick(head, kNoSync, (211 + 10 * step) * kMs, &state);
            if (picked.first->write) {
                EXPECT_GT(picked.first->id, lastWriteId);
                lastWriteId = picked.first->id;
            } else if (picked.first->id == 11) {
                tier0At = step;
            } else if (picked.first->id == 10) {
                tier1At = step;
            } else if (picked.first->id == 0) {
                tier2At = step;
            }
            unlink(head, picked);
        }
        EXPECT_EQ(tier0At, 2u);
        EXPECT_LE(tier1At, 5u);
        EXPECT_LT(tier2At, q.size());
    }

    // Continuous Tier-0 read stream beside an urgent pending sync barrier across 1, 5, and 10 ms pick gaps:
    // demand reads never wait behind more than kSwitchSdWriteBurstLimit writes, and all 24 barrier writes finish.
    for (const uint64_t gapMs : {1u, 5u, 10u}) {
        constexpr unsigned kWrites = 24;
        constexpr unsigned kMaxSteps = 48;
        std::vector<Request> writes(kWrites);
        for (unsigned i = 0; i < kWrites; ++i) {
            writes[i] = {i + 1 < kWrites ? &writes[i + 1] : nullptr,
                         300000ULL + 256ULL * i,
                         8,
                         3,
                         true,
                         false,
                         (i + 1u) * kUs,
                         static_cast<int>(i),
                         false,
                         0};
        }
        std::vector<Request> reads(kMaxSteps);
        Request *head = writes.data();
        Request *tail = &writes.back();
        const uint64_t bgSync[2] = {10 * kMs, 0};
        const uint64_t noUrgent[2] = {0, 0};
        SwitchSdPickState state = {};

        unsigned writesDone = 0;
        unsigned readsDone = 0;
        unsigned writeRun = 0;
        unsigned maxWriteRun = 0;
        int lastWriteId = -1;
        unsigned step = 0;
        for (; step < kMaxSteps && writesDone < kWrites; ++step) {
            const uint64_t now = (211 + gapMs * step) * kMs;
            reads[step] = {nullptr, 500000ULL + 256ULL * step,     8,     0, false, false,
                           now,     1000 + static_cast<int>(step), false, 0};
            if (tail)
                tail->next = &reads[step];
            else
                head = &reads[step];
            tail = &reads[step];

            const auto picked = switchSdPick(head, bgSync, now, &state, noUrgent, bgSync);
            if (picked.first->write) {
                EXPECT_GT(picked.first->id, lastWriteId);
                lastWriteId = picked.first->id;
                ++writesDone;
                ++writeRun;
                if (writeRun > maxWriteRun)
                    maxWriteRun = writeRun;
            } else {
                ++readsDone;
                writeRun = 0;
            }
            if (picked.first == tail)
                tail = picked.prev;
            unlink(head, picked);
        }
        EXPECT_EQ(writesDone, kWrites);
        EXPECT_LE(maxWriteRun, kSwitchSdWriteBurstLimit);
        EXPECT_GE(readsDone, kWrites / kSwitchSdWriteBurstLimit - 1u);
        EXPECT_LE(step, kWrites + kWrites / kSwitchSdWriteBurstLimit);
    }

    // A Tier-0 read served by switchSdPickRead during an async flush satisfies the owed read turn.
    {
        std::vector<Request> q(3);
        q[0] = {&q[1], 100, 8, 1, true, false, 1 * kUs, 0, false, 0};
        q[1] = {&q[2], 200, 8, 1, true, false, 2 * kUs, 1, false, 0};
        q[2] = {nullptr, 300, 8, 0, false, false, 210 * kMs, 2, false, 0};
        SwitchSdPickState state = {};
        EXPECT_EQ(switchSdPick(q.data(), kNoSync, 211 * kMs, &state).first, &q[0]);
        EXPECT_EQ(switchSdPick(q.data(), kNoSync, 216 * kMs, &state).first, &q[0]);
        EXPECT_EQ(state.turn, SwitchSdPickTurn::kReadDue);
        EXPECT_EQ(switchSdPickRead(q.data(), 0, &state).first, &q[2]);
        EXPECT_EQ(state.turn, SwitchSdPickTurn::kOpen);
        EXPECT_EQ(switchSdPick(q.data(), kNoSync, 221 * kMs, &state).first, &q[0]);
    }
}

// The ager moves replay reads only: a replay-flagged write keeps its class and the read counts stay in step.
TEST(SdPick, OnlyReplayReadsAge)
{
    std::vector<Request> q(3);
    for (size_t i = 0; i < q.size(); ++i) {
        q[i] = {};
        q[i].next = i + 1 < q.size() ? &q[i + 1] : nullptr;
        q[i].lba = 1000 * i;
        q[i].sectors = 8;
        q[i].klass = kSwitchSdReplayClass;
        q[i].replay = true;
    }
    q[1].write = true;
    q[2].queuedNs = kSwitchSdReplayAgeNs;
    uint32_t reads[kSwitchSdPickClasses] = {0, 2, 0, 0};
    uint32_t replay = 2;
    EXPECT_EQ(switchSdAgeReplay(&q[0], kSwitchSdReplayAgeNs, reads, replay), 1u);
    EXPECT_EQ(q[0].klass, 0u);
    EXPECT_EQ(q[1].klass, kSwitchSdReplayClass);
    EXPECT_EQ(q[2].klass, kSwitchSdReplayClass);
    EXPECT_EQ(reads[0], 1u);
    EXPECT_EQ(reads[1], 1u);
    EXPECT_EQ(replay, 1u);
}

// After the boot, class 1 still holds tier-1 and cryptex reads, and queuedReads[1] counts them. The ager's walk is
// gated on the replay count alone: the queued read here is flagged so that a walk would show by moving it.
TEST(SdPick, TheAgerWalksOnlyWhileAReplayReadIsCounted)
{
    Request queued = {};
    queued.klass = kSwitchSdReplayClass;
    queued.replay = true;
    uint32_t reads[kSwitchSdPickClasses] = {0, 1, 0, 0};
    uint32_t replay = 0;
    EXPECT_EQ(switchSdAgeReplay(&queued, 10 * kSwitchSdReplayAgeNs, reads, replay), 0u);
    EXPECT_EQ(queued.klass, kSwitchSdReplayClass);
}

// The walk ends once the count is spent: the second read here is ageable but uncounted, so a walk past the first would
// move it and take the count below zero.
TEST(SdPick, TheAgerStopsOnceItsCountIsSpent)
{
    std::vector<Request> q(2);
    for (size_t i = 0; i < q.size(); ++i) {
        q[i] = {};
        q[i].next = i + 1 < q.size() ? &q[i + 1] : nullptr;
        q[i].lba = 100 * i;
        q[i].sectors = 8;
        q[i].klass = kSwitchSdReplayClass;
        q[i].replay = true;
    }
    uint32_t reads[kSwitchSdPickClasses] = {0, 2, 0, 0};
    uint32_t replay = 1;
    EXPECT_EQ(switchSdAgeReplay(q.data(), 10 * kSwitchSdReplayAgeNs, reads, replay), 1u);
    EXPECT_EQ(replay, 0u);
    EXPECT_EQ(q[1].klass, kSwitchSdReplayClass);
}

// A raise to class 0 takes a replay read out of the ager's count; a raise to class 1 leaves it there.
TEST(SdPick, PromotingAReplayReadToClassZeroLeavesTheAgerNothingToCount)
{
    std::vector<Request> q(2);
    for (size_t i = 0; i < q.size(); ++i) {
        q[i] = {};
        q[i].next = i + 1 < q.size() ? &q[i + 1] : nullptr;
        q[i].lba = 100 * i;
        q[i].sectors = 8;
        q[i].replay = true;
    }
    q[0].klass = 2;
    q[1].klass = kSwitchSdReplayClass;
    uint32_t reads[kSwitchSdPickClasses] = {0, 1, 1, 0};
    uint32_t replay = 1;
    EXPECT_EQ(switchSdPromote(q.data(), 0, 8, 1, reads, replay), 1u);
    EXPECT_EQ(replay, 2u);
    EXPECT_EQ(switchSdPromote(q.data(), 0, 200, 0, reads, replay), 2u);
    EXPECT_EQ(replay, 0u);
    EXPECT_EQ(reads[0], 2u);
}

// The age bounds the replay class only: a replay read asked at a lower priority is not lifted to class 0 by waiting, and
// a promote into the replay class makes it ageable.
TEST(SdPick, OnlyTheReplayClassAgesAndAPromoteIntoItCounts)
{
    std::vector<Request> q(2);
    for (size_t i = 0; i < q.size(); ++i) {
        q[i] = {};
        q[i].next = i + 1 < q.size() ? &q[i + 1] : nullptr;
        q[i].lba = 100 * i;
        q[i].sectors = 8;
        q[i].replay = true;
    }
    q[0].klass = 2;
    q[1].klass = 3;
    uint32_t reads[kSwitchSdPickClasses] = {0, 0, 1, 1};
    uint32_t replay = 0;
    EXPECT_EQ(switchSdPromote(q.data(), 0, 8, kSwitchSdReplayClass, reads, replay), 1u);
    EXPECT_EQ(replay, 1u);
    EXPECT_EQ(switchSdAgeReplay(q.data(), 10 * kSwitchSdReplayAgeNs, reads, replay), 1u);
    EXPECT_EQ(q[0].klass, 0u);
    EXPECT_EQ(q[1].klass, 3u);
    EXPECT_EQ(replay, 0u);
    EXPECT_EQ(reads[0], 1u);
    EXPECT_EQ(reads[3], 1u);
}

TEST(SdPick, PromoteRaisesOnly)
{
    std::vector<Request> q(3);
    q[0] = {&q[1], 0, 64, 3, false, false, 0, 0, false, 0};
    q[1] = {&q[2], 64, 64, 1, true, false, 0, 1, false, 0};
    q[2] = {nullptr, 200, 8, 0, false, false, 0, 2, false, 0};
    uint32_t reads[4] = {1, 0, 0, 1};
    uint32_t replay = 0;
    EXPECT_EQ(switchSdPromote(q.data(), 32, 300, 1, reads, replay), 1u);
    EXPECT_EQ(q[0].klass, 1);
    EXPECT_EQ(q[1].klass, 1);
    EXPECT_EQ(q[2].klass, 0);
    EXPECT_EQ(reads[0], 1u);
    EXPECT_EQ(reads[1], 1u);
    EXPECT_EQ(reads[3], 0u);
    EXPECT_EQ(switchSdPromote(q.data(), 0, 1000, 0, reads, replay), 2u);
    EXPECT_EQ(reads[0], 2u);
    EXPECT_EQ(reads[1], 0u);
}

// An empty extent raises nothing, not even a request that straddles its start.
TEST(SdPick, AnEmptyExtentRaisesNothing)
{
    std::vector<Request> q(1);
    q[0] = {nullptr, 100, 64, 3, false, false, 0, 0, false, 0};
    uint32_t reads[4] = {0, 0, 0, 1};
    uint32_t replay = 0;
    EXPECT_EQ(switchSdPromote(q.data(), 120, 0, 0, reads, replay), 0u);
    EXPECT_EQ(q[0].klass, 3);
}

TEST(SdPick, TheFilesPartitionNeverQueuesAtTierZero)
{
    EXPECT_EQ(switchSdFilesClass(0, true), kSwitchSdFilesClass);
    EXPECT_EQ(switchSdFilesClass(0, false), 0u);
    EXPECT_EQ(switchSdFilesClass(2, true), 2u);
    EXPECT_EQ(switchSdFilesClass(3, true), 3u);
}

TEST(SdPick, InteractiveDemoteCapsNonFocalClassesAtTierTwo)
{
    EXPECT_EQ(switchSdInteractiveDemote(0, false), 0u);
    EXPECT_EQ(switchSdInteractiveDemote(1, false), 1u);
    EXPECT_EQ(switchSdInteractiveDemote(0, true), 2u);
    EXPECT_EQ(switchSdInteractiveDemote(1, true), 2u);
    EXPECT_EQ(switchSdInteractiveDemote(2, true), 2u);
    EXPECT_EQ(switchSdInteractiveDemote(3, true), 3u);
}
