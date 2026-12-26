// SwitchSdReadAhead.h in the model of sd_read_ahead_model.h: when a read becomes a fill, when the buffer may answer
// one, and every event that ends it.
#include <gtest/gtest.h>

#include <cstdint>
#include <random>

#include "sd_read_ahead_model.h"

using namespace sdahead;

TEST(SdReadAhead, ARunOfSequentialReadsFillsTheBuffer)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        EXPECT_EQ(m.read(kFirst + i * kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(kFirst + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kFilling);
    m.run();
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kValid);
    EXPECT_EQ(m.read(kFirst + (kSwitchSdAheadRun + 1) * kRead, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// The FAT walk: after the reads that set the run, every 32 reads cost one command.
TEST(SdReadAhead, AWalkCostsOneCommandInThirtyTwo)
{
    Model m;
    const unsigned reads = kSwitchSdAheadRun + 10 * (kSwitchSdAheadSectors / kRead);
    for (unsigned i = 0; i < reads; ++i) {
        m.read(kFirst + i * kRead, kRead);
        m.run();
    }
    EXPECT_EQ(m.commands, kSwitchSdAheadRun + 10u);
    EXPECT_EQ(m.completed, reads);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

TEST(SdReadAhead, AReadElsewhereStartsTheRunAgain)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        EXPECT_EQ(m.read(kFirst + 4000 + i * kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(kFirst + 4000 + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
}

// Capture 34's directory records: one sector, the next four, then a jump. The queue already merges the four; a fill
// there reads 256 KiB to answer 1 KiB.
TEST(SdReadAhead, DirectoryRecordsNeverFill)
{
    Model m;
    for (uint64_t record = kFirst; record + 5 <= kEnd; record += 640) {
        for (uint32_t i = 0; i < 5; ++i)
            EXPECT_EQ(m.read(record + i, 1), SwitchSdAheadRead::kAlone);
    }
}

TEST(SdReadAhead, ALargeReadIsNeverExtended)
{
    Model m;
    const uint32_t large = kSwitchSdAheadMaxRead + 8;
    for (unsigned i = 0; i < kSwitchSdAheadRun + 4; ++i)
        EXPECT_EQ(m.read(kFirst + i * large, large), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(kFirst + (kSwitchSdAheadRun + 4) * large, kSwitchSdAheadMaxRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.ahead.run, 0u);
}

TEST(SdReadAhead, AFillStopsAtThePartitionsEnd)
{
    Model m;
    const uint64_t last = kEnd - 3 * kRead;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(last - (kSwitchSdAheadRun - i) * kRead, kRead);
    EXPECT_EQ(m.read(last, kRead), SwitchSdAheadRead::kQueued);
    EXPECT_EQ(m.queue.back().n, 3 * kRead);
}

TEST(SdReadAhead, OneFillAtATimeAndNothingAnsweredWhileItFills)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    EXPECT_EQ(m.read(at + kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(at + 2 * kRead, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_EQ(m.read(at + 3 * kRead, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

TEST(SdReadAhead, TheBufferAnswersOnlyWhatLiesWhollyInsideIt)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    const uint64_t last = m.ahead.lba + m.ahead.sectors - kRead;
    EXPECT_EQ(m.read(last, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_EQ(m.read(last + 1, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(m.ahead.lba - 1, kRead), SwitchSdAheadRead::kAlone);
    (void)next;
}

// A write queued before the fill is on the card before the fill reads it.
TEST(SdReadAhead, AWriteQueuedBeforeTheFillIsInItsBytes)
{
    Model m;
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    m.write(at + kRead, kRead);
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    ASSERT_TRUE(m.queue.front().write);
    m.run();
    EXPECT_EQ(m.read(at + kRead, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// A write queued behind the fill runs after it: the fill's bytes are right for the read it was made from, which was
// queued first, and for nobody after.
TEST(SdReadAhead, AWriteQueuedWhileTheFillWaitsLeavesNothingToAnswerFrom)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    m.write(at, 2 * kRead);
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kFillingDead);
    m.run();
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kEmpty);
    EXPECT_EQ(m.read(at + kRead, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

TEST(SdReadAhead, AnyWriteToThePartitionEndsTheBuffer)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    m.write(kEnd - kRead, kRead);
    EXPECT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// The card may spend the sleep in another machine. Wake hooks run with every core up, so a read can arrive while the
// driver is still bringing the card back.
TEST(SdReadAhead, NothingFromBeforeASleepAnswersAfterIt)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    m.ahead.sleep();
    m.editElsewhere(next, 4 * kRead);
    EXPECT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(next + kRead, kRead), SwitchSdAheadRead::kAlone);
    m.ahead.wake();
    EXPECT_EQ(m.read(next + 2 * kRead, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_EQ(m.completed - m.fromBuffer, kSwitchSdAheadRun + 4u);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// A fill still queued when the card goes to sleep runs after the wake and reads the card as it is then. Its bytes are
// right for its own read; the buffer stays ended.
TEST(SdReadAhead, AFillThatSleptInTheQueueAnswersOnlyItsOwnRead)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.run();
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    m.ahead.sleep();
    m.editElsewhere(at, 4 * kRead);
    m.held.expected = m.expect(at, kRead);
    m.ahead.wake();
    m.run();
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kEmpty);
    EXPECT_EQ(m.read(at + kRead, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

TEST(SdReadAhead, NoFillStartsWhileTheCardSleeps)
{
    Model m;
    m.ahead.sleep();
    for (unsigned i = 0; i <= kSwitchSdAheadRun + 2; ++i)
        EXPECT_EQ(m.read(kFirst + i * kRead, kRead), SwitchSdAheadRead::kAlone);
}

// Stop and shutdown fail everything queued, a fill among it.
TEST(SdReadAhead, ADrainedQueueEndsTheBufferAndFailsTheFillsRead)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.run();
    ASSERT_EQ(m.read(kFirst + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
    m.drain();
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kEmpty);
    EXPECT_EQ(m.failed, 1u);

    Model valid;
    const uint64_t next = valid.walkUntilBuffered(kFirst);
    valid.drain();
    EXPECT_EQ(valid.read(next, kRead), SwitchSdAheadRead::kAlone);
}

// verifyFilesCard: the partition no longer matches what the boot found.
TEST(SdReadAhead, AnOfflinePartitionIsNeverAnsweredFromTheBuffer)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    m.ahead.end();
    m.present = false;
    EXPECT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAlone);
    m.present = true;
    EXPECT_EQ(m.read(next + kRead, kRead), SwitchSdAheadRead::kAlone);
}

// A walk that writes every few reads: each write ends the buffer, and a fill straight after each would read 256 KiB
// for the two or three reads before the next.
TEST(SdReadAhead, AWriteStartsTheRunAgain)
{
    Model m;
    uint64_t at = m.walkUntilBuffered(kFirst);
    const unsigned before = m.commands;
    for (unsigned i = 0; i < 30; ++i) {
        if (i % 3 == 0)
            m.write(kEnd - kRead, kRead);
        EXPECT_EQ(m.read(at, kRead), SwitchSdAheadRead::kAlone);
        at += kRead;
        m.run();
    }
    EXPECT_EQ(m.commands - before, 40u);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// The driver frees the buffer's memory only when released() says so. Under a read that is still copying out of it,
// it refuses: the memory stays, the copy ends on the bytes it started on, and read-ahead is off from then on, with
// the memory never freed.
TEST(SdReadAhead, ABufferReleasedUnderACopyIsLeftAllocatedAndTurnedOff)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    bool released = true;
    m.duringCopy = [&] {
        released = m.ahead.released();
    };
    EXPECT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_FALSE(released);
    EXPECT_EQ(m.wrong + m.failed, 0u);
    EXPECT_EQ(m.ahead.pins, 0u);

    for (unsigned i = 1; i <= 2 * kSwitchSdAheadRun; ++i)
        EXPECT_EQ(m.read(next + i * kRead, kRead), SwitchSdAheadRead::kAlone);
    m.run();
    EXPECT_FALSE(m.ahead.released());
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

TEST(SdReadAhead, AReleasedBufferAnswersNothingAndTheRunStartsAgain)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    EXPECT_TRUE(m.ahead.released());
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        EXPECT_EQ(m.read(next + i * kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(next + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
}

// The copy runs outside the queue's lock, which every page-in's submit and every pick of the worker take. So others
// run meanwhile: a write that ends the buffer, and a reader far enough into a run to ask for a fill, which would put
// the card's DMA on the bytes being copied.
TEST(SdReadAhead, NoFillStartsOverBytesBeingCopiedOut)
{
    Model m;
    const uint64_t next = m.walkUntilBuffered(kFirst);
    const uint64_t elsewhere = kFirst + 4000;
    unsigned fills = 0;
    m.duringCopy = [&] {
        m.write(next, kRead);
        for (unsigned i = 0; i <= kSwitchSdAheadRun; ++i)
            fills += m.read(elsewhere + i * kRead, kRead) == SwitchSdAheadRead::kQueued;
        m.run();
    };
    EXPECT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAnswered);
    EXPECT_EQ(fills, 0u);
    EXPECT_EQ(m.ahead.pins, 0u);
    EXPECT_EQ(m.wrong + m.failed, 0u);
    EXPECT_EQ(m.read(elsewhere + (kSwitchSdAheadRun + 1) * kRead, kRead), SwitchSdAheadRead::kQueued);
}

// The moment a fill's completion hands the buffer on, another thread's read can be at the buffer's end with a run
// behind it, and its fill takes the place of the one just ended while the first fill's read is still to be completed.
TEST(SdReadAhead, AFillStartedAsTheLastEndsDoesNotTakeItsRead)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    for (uint64_t next = at + kRead; next < at + kSwitchSdAheadSectors; next += kRead)
        ASSERT_EQ(m.read(next, kRead), SwitchSdAheadRead::kAlone);
    const unsigned reads = kSwitchSdAheadRun + kSwitchSdAheadSectors / kRead + 1;
    m.afterFill = [&] {
        EXPECT_EQ(m.read(at + kSwitchSdAheadSectors, kRead), SwitchSdAheadRead::kQueued);
    };
    m.run();
    EXPECT_EQ(m.completed, reads);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// A fill reads 256 KiB for a read that asked for 8: an error anywhere in it is not that read's. It goes to the card
// again by itself, and only an error of its own fails it.
TEST(SdReadAhead, AFailedFillSendsItsReadToTheCardAlone)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.run();
    const unsigned before = m.commands;
    m.failFills = true;
    ASSERT_EQ(m.read(kFirst + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
    m.run();
    EXPECT_EQ(m.commands - before, 2u);
    EXPECT_EQ(m.completed, kSwitchSdAheadRun + 1);
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kEmpty);
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// The next read of the run would otherwise send the same 256 KiB command straight back at whatever failed.
TEST(SdReadAhead, AFailedFillStartsTheRunAgain)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.failFills = true;
    const uint64_t at = kFirst + kSwitchSdAheadRun * kRead;
    ASSERT_EQ(m.read(at, kRead), SwitchSdAheadRead::kQueued);
    m.run();
    for (unsigned i = 1; i < kSwitchSdAheadRun; ++i)
        EXPECT_EQ(m.read(at + i * kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.read(at + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
}

// The same after a stop or shutdown, where the queue takes nothing more: the read fails with the fill.
TEST(SdReadAhead, AFailedFillWhoseReadIsRefusedFailsIt)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.run();
    ASSERT_EQ(m.read(kFirst + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kQueued);
    m.refuseSubmits = true;
    m.drain();
    EXPECT_EQ(m.failed, 1u);
    EXPECT_EQ(m.completed, kSwitchSdAheadRun + 1);
}

TEST(SdReadAhead, ARefusedFillLeavesTheReadToGoAlone)
{
    Model m;
    for (unsigned i = 0; i < kSwitchSdAheadRun; ++i)
        m.read(kFirst + i * kRead, kRead);
    m.refuseSubmits = true;
    EXPECT_EQ(m.read(kFirst + kSwitchSdAheadRun * kRead, kRead), SwitchSdAheadRead::kAlone);
    EXPECT_EQ(m.ahead.state, SwitchSdAheadState::kEmpty);
    m.refuseSubmits = false;
    m.run();
    EXPECT_EQ(m.wrong + m.failed, 0u);
}

// Reads, writes, sleeps with the card edited elsewhere, and the worker running or not, in a random order: whatever the
// buffer answers is what the card holds for that read.
TEST(SdReadAhead, NoOrderOfEventsMakesTheBufferAnswerWrongly)
{
    for (uint64_t seed = 1; seed <= 40; ++seed) {
        Model m;
        std::mt19937_64 random(seed);
        uint64_t at = kFirst;
        for (unsigned step = 0; step < 3000; ++step) {
            const unsigned what = static_cast<unsigned>(random() % 100);
            if (what < 80) {
                if (at + kRead > kEnd)
                    at = kFirst;
                m.read(at, kRead);
                at += kRead;
            } else if (what < 81) {
                at = kFirst + random() % (kSectors - 2 * kSwitchSdAheadSectors);
            } else if (what < 83) {
                m.write(kFirst + random() % (kSectors - 64), 1 + static_cast<uint32_t>(random() % 64));
            } else if (what < 84) {
                m.sync();
                m.ahead.sleep();
                if (random() % 2)
                    m.editElsewhere(kFirst + random() % (kSectors - 512), 512);
                for (Model::Request &r : m.queue) {
                    if (!r.write && !r.fill)
                        r.expected = m.expect(r.at, r.n);
                }
                if (m.ahead.filling())
                    m.held.expected = m.expect(m.held.at, m.held.n);
                if (random() % 2)
                    m.read(at, kRead);
                m.ahead.wake();
            } else {
                m.run();
            }
        }
        m.run();
        EXPECT_EQ(m.wrong, 0u) << "seed " << seed;
        EXPECT_EQ(m.failed, 0u) << "seed " << seed;
        EXPECT_GT(m.fromBuffer, 100u) << "seed " << seed;
    }
}
