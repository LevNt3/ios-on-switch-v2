// A model of the card and the queue under SwitchSdReadAhead.h, for sd_read_ahead_test.cpp: every read answered from
// the buffer is checked against what the card holds once every write queued before that read has run.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

#include "../SwitchSdReadAhead.h"

namespace sdahead {

constexpr uint64_t kFirst = 32768;  // the partition's first sector
constexpr uint64_t kSectors = 8192;
constexpr uint64_t kEnd = kFirst + kSectors;
constexpr uint32_t kRead = 16;  // 8 KiB, what the FAT walk reads

// The queue is run first in, first out, which is one of the orders the real one allows (it never lets a request pass a
// write it overlaps). A sector's value is the number of the write that last wrote it, and until one has, a value of
// its own: bytes from the wrong place are wrong bytes.
struct Model {
    Model()
    {
        for (uint32_t i = 0; i < kSectors; ++i)
            card[i] = queued[i] = 0x40000000u + i;
    }

    SwitchSdReadAhead ahead;
    std::vector<uint32_t> card = std::vector<uint32_t>(kSectors);
    std::vector<uint32_t> queued = std::vector<uint32_t>(kSectors);  // the card once every queued write has run
    std::vector<uint32_t> buffer = std::vector<uint32_t>(kSwitchSdAheadSectors);
    uint32_t lastWrite = 0;

    struct Request {
        bool write, fill;
        uint64_t at;
        uint32_t n;
        uint32_t version;
        std::vector<uint32_t> expected;  // a read: what it must return
    };

    std::deque<Request> queue;
    Request held = {};  // the read a fill was made from

    bool locked = false;
    std::function<void()> duringCopy;  // run once, while a read's bytes are being copied out of the buffer
    std::function<void()> afterFill;   // run once, as a fill's completion drops the lock with the buffer handed on
    bool present = true;
    bool refuseSubmits = false;
    bool failFills = false;
    unsigned commands = 0, fromBuffer = 0, wrong = 0, failed = 0, completed = 0;

    std::vector<uint32_t> expect(uint64_t at, uint32_t n) const
    {
        return {queued.begin() + static_cast<long>(at - kFirst), queued.begin() + static_cast<long>(at - kFirst + n)};
    }

    void complete(const Request &read, const std::vector<uint32_t> &got, bool ok)
    {
        EXPECT_FALSE(locked);
        ++completed;
        if (!ok)
            ++failed;
        else if (got != read.expected)
            ++wrong;
    }

    struct ReadOps {
        Model &m;
        Request read;
        std::vector<uint32_t> got;

        void lock()
        {
            EXPECT_FALSE(m.locked);
            m.locked = true;
        }

        void unlock()
        {
            EXPECT_TRUE(m.locked);
            m.locked = false;
        }

        bool usable() const
        {
            EXPECT_TRUE(m.locked);
            return m.present;
        }

        bool copyOut(uint64_t from, uint32_t bytes)
        {
            EXPECT_FALSE(m.locked);
            if (m.duringCopy) {
                const std::function<void()> then = m.duringCopy;
                m.duringCopy = nullptr;
                then();
            }
            got.assign(m.buffer.begin() + static_cast<long>(from / 512),
                       m.buffer.begin() + static_cast<long>((from + bytes) / 512));
            return true;
        }

        void answered(bool copied)
        {
            ++m.fromBuffer;
            m.complete(read, got, copied);
        }

        void hold()
        {
            EXPECT_TRUE(m.locked);
            m.held = read;
        }

        bool submitFill(uint32_t sectors)
        {
            EXPECT_FALSE(m.locked);
            if (m.refuseSubmits)
                return false;
            m.queue.push_back({false, true, read.at, sectors, 0, {}});
            return true;
        }

        void unhold()
        {}
    };

    struct FilledOps {
        Model &m;
        std::vector<uint32_t> got;

        Request takeFill() const
        {
            return m.held;
        }

        bool submitAlone(const Request &read)
        {
            EXPECT_FALSE(m.locked);
            if (m.refuseSubmits)
                return false;
            m.queue.push_back(read);
            return true;
        }

        void lock()
        {
            EXPECT_FALSE(m.locked);
            m.locked = true;
        }

        void unlock()
        {
            m.locked = false;
            if (m.afterFill) {
                const std::function<void()> then = m.afterFill;
                m.afterFill = nullptr;
                then();
            }
        }

        bool copyFill(const Request &read)
        {
            EXPECT_FALSE(m.locked);
            got.assign(m.buffer.begin(), m.buffer.begin() + read.n);
            return true;
        }

        void answerFill(const Request &read, bool copied)
        {
            m.complete(read, got, copied);
        }
    };

    // doAsyncReadWrite for a read of the partition.
    SwitchSdAheadRead read(uint64_t at, uint32_t n)
    {
        const Request request = {false, false, at, n, 0, expect(at, n)};
        const SwitchSdAheadRead how = switchSdAheadRead(ahead, at, n, kEnd, ReadOps{*this, request, {}});
        if (how == SwitchSdAheadRead::kAlone)
            queue.push_back(request);
        return how;
    }

    // enqueueLocked for a write to the partition.
    void write(uint64_t at, uint32_t n)
    {
        ++lastWrite;
        for (uint32_t i = 0; i < n; ++i)
            queued[at - kFirst + i] = lastWrite;
        queue.push_back({true, false, at, n, lastWrite, {}});
        ahead.end();
    }

    // The worker: every queued request, in order.
    void run()
    {
        while (!queue.empty()) {
            const Request r = queue.front();
            queue.pop_front();
            ++commands;
            if (r.write) {
                for (uint32_t i = 0; i < r.n; ++i)
                    card[r.at - kFirst + i] = r.version;
            } else if (r.fill) {
                const bool ok = !failFills;
                if (ok)
                    std::copy_n(card.begin() + static_cast<long>(r.at - kFirst), r.n, buffer.begin());
                switchSdAheadFilled(ahead, ok, FilledOps{*this, {}});
            } else {
                complete(r,
                         {card.begin() + static_cast<long>(r.at - kFirst),
                          card.begin() + static_cast<long>(r.at - kFirst + r.n)},
                         true);
            }
        }
    }

    // syncLocked, as suspend() runs it: every queued write, and what is queued ahead of the last of them.
    void sync()
    {
        size_t through = 0;
        for (size_t i = 0; i < queue.size(); ++i) {
            if (queue[i].write)
                through = i + 1;
        }
        std::deque<Request> later(queue.begin() + static_cast<long>(through), queue.end());
        queue.resize(through);
        run();
        queue = later;
    }

    // drainQueueLocked: stop and shutdown fail what is queued.
    void drain()
    {
        ahead.end();
        while (!queue.empty()) {
            const Request r = queue.front();
            queue.pop_front();
            if (r.fill)
                switchSdAheadFilled(ahead, false, FilledOps{*this, {}});
            else if (!r.write)
                complete(r, {}, false);
        }
    }

    // The card in another machine while this one sleeps.
    void editElsewhere(uint64_t at, uint32_t n)
    {
        ++lastWrite;
        for (uint32_t i = 0; i < n; ++i)
            card[at - kFirst + i] = queued[at - kFirst + i] = lastWrite;
    }

    // Sequential reads from `at` until one has been answered from the buffer; the sector after the last.
    uint64_t walkUntilBuffered(uint64_t at)
    {
        const unsigned before = fromBuffer;
        while (fromBuffer == before && at + kRead <= kEnd) {
            read(at, kRead);
            run();
            at += kRead;
        }
        EXPECT_GT(fromBuffer, before);
        return at;
    }
};

}  // namespace sdahead
