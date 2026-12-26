// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-ahead for small sequential reads of the FAT partition (NativeSwitchBlock.cpp readFilesAhead, aheadFilled). Free
// of kernel types: test/sd_read_ahead_test.cpp runs this code against a model of the card.
//
// UVFSService reads that partition from the raw device, one small read at a time, each sent after the one before
// has returned: the queue never holds two to merge. A walk of the FAT in 8 KiB reads, or of a directory in single
// sectors, was one card command and one interrupt per read (capture 34 of 2 Dec: 1073 commands in 1.3 s). Once
// kSwitchSdAheadRun reads in a row have each continued from where the last ended, one command reads
// kSwitchSdAheadSectors into a buffer and the reads that fall inside it are copied from there.
//
// The run is that long because the other half of that traffic is directory records: one sector, then the next four
// queued together (which the queue merges by itself), then a jump. Filling on the third read made those 536 ms of card
// time into 850 (the captured requests replayed on 0.58 ms + 10 us per KiB); at eight it is 403 ms, and the FAT walks
// of captures 3, 4 and 12 go from 902 commands to 96.
//
// The buffer answers a read only in kValid, and end() is the one way out of it. The driver calls it, under the queue's
// lock, for everything after which the card may hold other bytes than the buffer: a write to the partition entering
// the queue, the queue being drained, the partition going offline, the driver's resources being released, and sleep.
// The fill is a read in the queue like any other, so it returns what every write queued before it left on the card; a
// write queued behind it leaves its bytes good for the read it was made from and for nobody else (kFillingDead).
#pragma once

#include <stdint.h>

constexpr uint32_t kSwitchSdAheadSectors = 256 * 1024 / 512;
constexpr uint32_t kSwitchSdAheadMaxRead = 32 * 1024 / 512;
constexpr unsigned kSwitchSdAheadRun = 8;

enum class SwitchSdAheadState : uint8_t {
    kEmpty,
    kFilling,
    kFillingDead,
    kValid,
};

struct SwitchSdReadAhead {
    uint64_t lba = 0;
    uint32_t sectors = 0;
    SwitchSdAheadState state = SwitchSdAheadState::kEmpty;
    // False from sleep() until wake(): the card is off, and may come back from another machine with other contents. A
    // read then is neither answered nor made a fill; it waits in the queue for the card.
    bool awake = true;
    // Reads copying out of the buffer with the queue's lock dropped. Their bytes were the card's when each was
    // answered, so ending the buffer leaves them be; a fill would overwrite them, so none begins until they are done.
    uint32_t pins = 0;
    // Set for good by a release that found a read still copying (released()).
    bool off = false;
    uint64_t nextLba = 0;
    unsigned run = 0;

    bool filling() const
    {
        return state == SwitchSdAheadState::kFilling || state == SwitchSdAheadState::kFillingDead;
    }

    bool holds(uint64_t at, uint32_t n) const
    {
        return state == SwitchSdAheadState::kValid && awake && !off && at >= lba && at + n <= lba + sectors;
    }

    // Counts the read into the run. The sectors to read from `at` in its place (it and what follows it, up to `end`,
    // the window's), or 0 to read it alone.
    uint32_t note(uint64_t at, uint32_t n, uint64_t end)
    {
        run = at == nextLba ? run + 1 : 0;
        nextLba = at + n;
        if (filling() || pins || !awake || off || n > kSwitchSdAheadMaxRead || run < kSwitchSdAheadRun)
            return 0;
        const uint64_t left = end - at;
        return left < kSwitchSdAheadSectors ? static_cast<uint32_t>(left) : kSwitchSdAheadSectors;
    }

    void began(uint64_t at, uint32_t n)
    {
        lba = at;
        sectors = n;
        state = SwitchSdAheadState::kFilling;
    }

    void ended(bool ok)
    {
        state = state == SwitchSdAheadState::kFilling && ok ? SwitchSdAheadState::kValid : SwitchSdAheadState::kEmpty;
        if (!ok)
            run = 0;
    }

    // The run starts again too: a reader that writes as it goes would otherwise pay a fill for every write.
    void end()
    {
        state = filling() ? SwitchSdAheadState::kFillingDead : SwitchSdAheadState::kEmpty;
        run = 0;
    }

    void sleep()
    {
        awake = false;
        end();
    }

    void wake()
    {
        end();
        awake = true;
    }

    // The driver's buffer is going, which ends it. False when a read still copies out of it, now or at an earlier
    // release: freeing the memory would pull it from under the copy, so the driver leaves it allocated, and the
    // buffer neither answers nor fills again.
    bool released()
    {
        end();
        nextLba = 0;
        if (pins)
            off = true;
        return !off;
    }
};

enum class SwitchSdAheadRead : uint8_t {
    kAlone,     // the caller queues the read as it is
    kAnswered,  // completed from the buffer
    kQueued,    // a fill was queued in its place; its completion (switchSdAheadFilled) completes the read
};

// A read of `n` sectors at `at` of a window that ends at `end`. `ops`: lock() and unlock(), the queue's lock;
// usable(), under it, whether the buffer exists and the partition is there; copyOut(from, bytes), the buffer's bytes
// from byte `from` into the read's memory; answered(copied), the read's completion; hold(), under the lock, keeps the
// read as the one the fill is made from; submitFill(sectors) queues the fill at `at`; unhold() gives the read back
// when that was refused.
//
// The copy and the completions run outside the lock: every page-in's submit and every pick of the worker take it, and
// a completion may send the next read.
template <typename Ops>
inline SwitchSdAheadRead switchSdAheadRead(SwitchSdReadAhead &ahead, uint64_t at, uint32_t n, uint64_t end, Ops &&ops)
{
    if (n > kSwitchSdAheadMaxRead)
        return SwitchSdAheadRead::kAlone;
    ops.lock();
    if (!ops.usable()) {
        ops.unlock();
        return SwitchSdAheadRead::kAlone;
    }
    if (ahead.holds(at, n)) {
        (void)ahead.note(at, n, end);
        const uint64_t from = (at - ahead.lba) * 512;
        ++ahead.pins;
        ops.unlock();
        const bool copied = ops.copyOut(from, n * 512);
        ops.lock();
        --ahead.pins;
        ops.unlock();
        ops.answered(copied);
        return SwitchSdAheadRead::kAnswered;
    }
    const uint32_t fill = ahead.note(at, n, end);
    if (!fill) {
        ops.unlock();
        return SwitchSdAheadRead::kAlone;
    }
    ahead.began(at, fill);
    ops.hold();
    ops.unlock();
    if (ops.submitFill(fill))
        return SwitchSdAheadRead::kQueued;
    ops.lock();
    ahead.ended(false);
    ops.unlock();
    ops.unhold();
    return SwitchSdAheadRead::kAlone;
}

// The fill's completion. `ops`: takeFill(), the read the fill was made from, by value; copyFill(read), the buffer's
// first bytes into it; answerFill(read, copied), its completion; submitAlone(read) queues it as it was asked.
//
// The read is taken, and gets its bytes, before ended(): until then nothing but this touches the buffer or the held
// read, and from then on another thread's read may be answered from the one and replace the other with a new fill's.
//
// A fill that failed says nothing about its read, which asked for a thirty-second of it: the read goes to the card by
// itself, and fails here only when the queue takes nothing more (stop, shutdown).
template <typename Ops> inline void switchSdAheadFilled(SwitchSdReadAhead &ahead, bool ok, Ops &&ops)
{
    const auto read = ops.takeFill();
    const bool copied = ok && ops.copyFill(read);
    ops.lock();
    ahead.ended(ok);
    ops.unlock();
    if (copied || !ops.submitAlone(read))
        ops.answerFill(read, copied);
}
