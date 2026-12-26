// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraDisplayColorPublish.h with its writers on their own threads, against a model of DC A's CMU (LUT words that change
// the moment they are written, CMU_ENABLE latching at a frame start after GENERAL_ACT_REQ): the filter never reads a
// snapshot a setter is writing, two setter calls during one filter read leave the snapshot it reads alone, the enable
// never latches while the filter writes whole tables, no LUT word changes while the latched CMU scans, every
// generation's frame-end hold is released, and DC A ends on the newest tables. Built with ThreadSanitizer as well.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "../TegraDisplayColorPublish.h"

using namespace switch_color;

namespace {

std::atomic<int> gHolds{0};

struct Platform {
    static void hold()
    {
        ++gHolds;
    }

    static void release()
    {
        if (--gHolds < 0)
            throw std::runtime_error("a frame-end hold released twice");
    }

    static void deviceWritesDone()
    {}
};

using Unit = ColourPublication<Platform>;

// The writing thread's own hook before each register write (a pause, a frame start landing mid-write).
thread_local std::function<void(uint32_t)> tBeforeWrite;

// DC A's registers the colour unit touches. Writes are seen by the model's own thread-safe state.
struct DcModel {
    std::array<std::atomic<uint32_t>, 0x1000> words{};
    std::atomic<bool> assemblyEnable{false}, latchedEnable{false}, actRequest{false}, inBlank{true};
    std::atomic<unsigned> lutWritesScanned{0}, lutWrites{0}, cscWrites{0}, paletteWrites{0}, enableWrites{0},
        mmioReads{0};

    struct Ref {
        DcModel *dc;
        uint32_t word;

        operator uint32_t() const
        {
            return dc->read(word);
        }

        Ref &operator=(uint32_t value)
        {
            dc->write(word, value);
            return *this;
        }
    };

    Ref operator[](uint32_t word)
    {
        return {this, word};
    }

    uint32_t read(uint32_t word)
    {
        ++mmioReads;
        if (word == kDcStateControl)
            return actRequest ? kGeneralActReq : 0u;
        if (word == kDcDispDbgTiming)
            return inBlank ? kDbgVBlank : 0u;
        return words[word];
    }

    void write(uint32_t word, uint32_t value)
    {
        if (tBeforeWrite)
            tBeforeWrite(word);
        if (word == kDcCmuLut1 || word == kDcCmuLut2) {
            ++lutWrites;
            if (latchedEnable)
                ++lutWritesScanned;
            const uint32_t at = (word == kDcCmuLut1 ? 0x2000u : 0x3000u) + (value & 0xfffu);
            luts[at & 0x3fffu] = value >> 16;
            return;
        }
        if (word >= kDcCmuCsc && word < kDcCmuCsc + kCscWords)
            ++cscWrites;
        if ((word >= kPaletteBase[0] && word < kPaletteBase[0] + kPaletteWords) ||
            (word >= kPaletteBase[1] && word < kPaletteBase[1] + kPaletteWords) ||
            (word >= kPaletteBase[2] && word < kPaletteBase[2] + kPaletteWords))
            ++paletteWrites;
        if (word == kDcDispColorControl) {
            ++enableWrites;
            assemblyEnable = (value & kCmuEnable) != 0u;
        } else if (word == kDcStateControl) {
            if (value & kGeneralActReq)
                actRequest = true;
            return;
        }
        words[word] = value;
    }

    // A frame start: a requested CMU_ENABLE latches.
    void boundary()
    {
        if (actRequest.exchange(false))
            latchedEnable = assemblyEnable.load();
    }

    // What DC A shows that `t` does not, or nothing.
    std::string differs(const Tables &t)
    {
        if (latchedEnable != t.enabled)
            return std::string("CMU_ENABLE latched ") + (latchedEnable ? "on" : "off");
        if (!t.enabled)
            return {};
        for (unsigned i = 0; i < kLut1Entries; ++i)
            if (luts[0x2000 + i] != t.lut1[i])
                return "LUT1 " + std::to_string(i);
        for (unsigned k = 0; k < kLut2Entries; ++k)
            if (luts[0x3000 + k] != t.lut2[k])
                return "LUT2 " + std::to_string(k);
        for (unsigned i = 0; i < kCscWords; ++i)
            if (words[kDcCmuCsc + i] != t.csc[i])
                return "CSC " + std::to_string(i);
        return {};
    }

    std::array<std::atomic<uint32_t>, 0x4000> luts{};
};

Inputs defaults()
{
    Inputs in;
    identityGamma(in.gamma);
    return in;
}

// A setter call as TegraDisplayColor makes one, under the setters' lock.
struct Setters {
    explicit Setters(Unit &publication) : unit(publication)
    {}

    Unit &unit;
    std::mutex lock;
    Inputs in = defaults();

    void set(const std::function<void(Inputs &)> &change, bool attached = true)
    {
        const std::lock_guard<std::mutex> hold(lock);
        change(in);
        Snapshot &next = unit.spare();
        build(in, next.tables);
        memset(next.palette, 0, sizeof(next.palette));
        unit.publish(false, false, attached);
    }
};

void inverted(Inputs &in)
{
    in.remapMode = in.remapMode == kRemapInverted ? kRemapNormal : kRemapInverted;
}

void warmer(Inputs &in)
{
    in.harmony.m[2][2] = in.harmony.m[2][2] == kOne ? kOne / 2 : kOne;
}

class ColourPublish : public testing::Test {
protected:
    Unit unit;
    DcModel dc;
    Setters setters{unit};

    void SetUp() override
    {
        gHolds = 0;
        build(defaults(), unit.initial().tables);
        unit.initialPublished();
        unit.reset(0);
    }

    void frame()
    {
        unit.frameEnd(dc);
        dc.boundary();
        unit.frameEndAction(dc, true);
    }

    void settle()
    {
        for (int i = 0; i < 12; ++i)
            frame();
    }
};

// The action adopts a snapshot and, its CMU off, writes it whole on the work loop; two setter calls land while it
// writes. Neither takes the snapshot it reads, and DC A gets exactly the tables it adopted.
TEST_F(ColourPublish, TwoSettersDuringOneActionReadNeverReuseItsSnapshot)
{
    setters.set(warmer);
    const Tables adopted = unit.newest().tables;
    std::mutex m;
    std::condition_variable cv;
    bool writing = false, resume = false;
    const auto pauseAtLut = [&](uint32_t word) {
        if (word != kDcCmuLut1 || writing)
            return;
        std::unique_lock<std::mutex> hold(m);
        writing = true;
        cv.notify_all();
        cv.wait(hold, [&] {
            return resume;
        });
    };
    std::thread action([&] {
        tBeforeWrite = pauseAtLut;
        unit.frameEndAction(dc, true);
    });
    {
        std::unique_lock<std::mutex> hold(m);
        cv.wait(hold, [&] {
            return writing;
        });
    }
    const Snapshot *reading = &unit.newest();
    Snapshot copy;
    memcpy(&copy, reading, sizeof(copy));
    setters.set(inverted);
    EXPECT_NE(&unit.newest(), reading);
    setters.set(warmer);
    EXPECT_NE(&unit.newest(), reading);
    EXPECT_EQ(memcmp(&copy, reading, sizeof(copy)), 0) << "a setter wrote the snapshot the action reads";
    {
        const std::lock_guard<std::mutex> hold(m);
        resume = true;
    }
    cv.notify_all();
    action.join();
    for (unsigned i = 0; i < kLut1Entries; ++i)
        EXPECT_EQ(dc.luts[0x2000 + i].load(), adopted.lut1[i]) << "LUT1 " << i;
    for (unsigned k = 0; k < kLut2Entries; ++k)
        EXPECT_EQ(dc.luts[0x3000 + k].load(), adopted.lut2[k]) << "LUT2 " << k;
    settle();
    EXPECT_EQ(dc.lutWritesScanned.load(), 0u);
    EXPECT_EQ(dc.differs(unit.newest().tables), "");
    EXPECT_EQ(gHolds.load(), 0);
}

// Primary-IRQ frameEnd writes zero LUT and zero palette registers (all bulk programming runs on the work loop in
// frameEndAction), writes at most 9 CSC words when CMU is already live, and touches zero MMIO on steady-state frames.
TEST_F(ColourPublish, PrimaryFilterWritesZeroLutsAndZeroPalettesAndSteadyStateDoesZeroMmio)
{
    setters.set(warmer);
    unit.frameEnd(dc);
    EXPECT_EQ(dc.lutWrites.load(), 0u);
    EXPECT_EQ(dc.paletteWrites.load(), 0u);
    EXPECT_EQ(dc.cscWrites.load(), 0u);

    unit.frameEndAction(dc, true);
    dc.boundary();
    EXPECT_GT(dc.lutWrites.load(), 0u);
    EXPECT_EQ(dc.lutWritesScanned.load(), 0u);
    EXPECT_TRUE(dc.latchedEnable.load());
    EXPECT_EQ(gHolds.load(), 0);

    unit.frameEnd(dc);
    const unsigned readsBefore = dc.mmioReads.load();
    const unsigned lutsBefore = dc.lutWrites.load();
    const unsigned cscBefore = dc.cscWrites.load();
    const unsigned palBefore = dc.paletteWrites.load();
    for (int i = 0; i < 8; ++i) {
        unit.frameEnd(dc);
        unit.frameEndAction(dc, true);
    }
    EXPECT_EQ(dc.mmioReads.load(), readsBefore);
    EXPECT_EQ(dc.lutWrites.load(), lutsBefore);
    EXPECT_EQ(dc.cscWrites.load(), cscBefore);
    EXPECT_EQ(dc.paletteWrites.load(), palBefore);

    setters.set([](Inputs &in) {
        in.correction = kUnity16 / 2;
    });
    unit.frameEnd(dc);
    EXPECT_EQ(dc.lutWrites.load(), lutsBefore);
    EXPECT_GT(dc.cscWrites.load(), cscBefore);
    EXPECT_LE(dc.cscWrites.load() - cscBefore, kCscWords);
    unit.frameEndAction(dc, true);
    EXPECT_EQ(gHolds.load(), 0);

    {
        const std::lock_guard<std::mutex> hold(setters.lock);
        Snapshot &next = unit.spare();
        build(setters.in, next.tables);
        for (uint32_t i = 0; i < kPaletteWords; ++i)
            next.palette[i] = i | (i << 8) | ((255u - i) << 16);
        unit.publish(true, true, true);
    }
    unit.frameEnd(dc);
    EXPECT_EQ(dc.paletteWrites.load(), palBefore);
    unit.frameEndAction(dc, true);
    EXPECT_EQ(dc.paletteWrites.load() - palBefore, 3u * kPaletteWords);
    EXPECT_EQ(unit.windowOptions(), kCpEnable);
    EXPECT_EQ(gHolds.load(), 0);
}

// Two setter calls during a primary-IRQ CSC write never reuse the snapshot the filter reads.
TEST_F(ColourPublish, TwoSettersDuringOneFilterCscReadNeverReuseItsSnapshot)
{
    setters.set(warmer);
    settle();
    ASSERT_TRUE(dc.latchedEnable.load());

    setters.set([](Inputs &in) {
        in.correction = kUnity16 / 2;
    });
    std::mutex m;
    std::condition_variable cv;
    bool writing = false, resume = false;
    const auto pauseAtCsc = [&](uint32_t word) {
        if (word != kDcCmuCsc || writing)
            return;
        std::unique_lock<std::mutex> hold(m);
        writing = true;
        cv.notify_all();
        cv.wait(hold, [&] {
            return resume;
        });
    };
    std::thread filter([&] {
        tBeforeWrite = pauseAtCsc;
        unit.frameEnd(dc);
    });
    {
        std::unique_lock<std::mutex> hold(m);
        cv.wait(hold, [&] {
            return writing;
        });
    }
    const Snapshot *reading = &unit.newest();
    Snapshot copy;
    memcpy(&copy, reading, sizeof(copy));
    setters.set(inverted);
    EXPECT_NE(&unit.newest(), reading);
    setters.set(warmer);
    EXPECT_NE(&unit.newest(), reading);
    EXPECT_EQ(memcmp(&copy, reading, sizeof(copy)), 0) << "a setter wrote the snapshot the filter reads";
    {
        const std::lock_guard<std::mutex> hold(m);
        resume = true;
    }
    cv.notify_all();
    filter.join();
    settle();
    EXPECT_EQ(dc.lutWritesScanned.load(), 0u);
    EXPECT_EQ(dc.differs(unit.newest().tables), "");
    EXPECT_EQ(gHolds.load(), 0);
}

// The bypass's GENERAL_ACT_REQ is in DC A before the filter can read the bypass as latched: a LUT change with the CMU on
// writes no word until the frame start after the action's bypass.
TEST_F(ColourPublish, ALutChangeWaitsForTheBypassToLatch)
{
    setters.set(warmer);
    settle();
    ASSERT_TRUE(dc.latchedEnable);
    setters.set(inverted);
    for (int i = 0; i < 12; ++i) {
        frame();
        EXPECT_EQ(dc.lutWritesScanned.load(), 0u) << "frame " << i;
    }
    EXPECT_EQ(dc.differs(unit.newest().tables), "");
    EXPECT_EQ(gHolds.load(), 0);
}

// Setters on two threads, the filter and the action on theirs, frame starts landing anywhere in the filter's writes:
// no LUT word written while the latched CMU scans, every hold released, DC A on the newest tables once the setters stop.
TEST_F(ColourPublish, WritersOnTheirOwnThreads)
{
    std::atomic<bool> stop{false};
    std::atomic<unsigned> frames{0};
    std::thread filter([&] {
        std::mt19937 random(7);
        tBeforeWrite = [&](uint32_t) {
            if (random() % 512 == 0)
                dc.boundary();
        };
        while (!stop) {
            unit.frameEnd(dc);
            dc.boundary();
            ++frames;
            std::this_thread::yield();
        }
    });
    std::thread action([&] {
        std::mt19937 random(11);
        tBeforeWrite = [&](uint32_t) {
            if (random() % 512 == 0)
                dc.boundary();
        };
        while (!stop) {
            unit.frameEndAction(dc, random() % 4 != 0);
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> setterThreads;
    for (int t = 0; t < 2; ++t) {
        setterThreads.emplace_back([&, t] {
            std::mt19937 random(static_cast<uint32_t>(100 + t));
            for (int i = 0; i < 300; ++i) {
                switch (random() % 4) {
                case 0:
                    setters.set(inverted);
                    break;
                case 1:
                    setters.set(warmer);
                    break;
                case 2:
                    setters.set([&](Inputs &in) {
                        in.contrast = random() % 2 ? kUnity16 : kUnity16 + kUnity16 / 4;
                    });
                    break;
                default:
                    setters.set([](Inputs &in) {
                        in = defaults();
                    });
                    break;
                }
                std::this_thread::yield();
            }
        });
    }
    for (auto &t : setterThreads)
        t.join();
    const unsigned at = frames;
    while (frames < at + 50)
        std::this_thread::yield();
    stop = true;
    filter.join();
    action.join();
    settle();
    EXPECT_EQ(dc.lutWritesScanned.load(), 0u);
    EXPECT_EQ(dc.differs(unit.newest().tables), "");
    EXPECT_EQ(unit.holdsOut(), 0u);
    EXPECT_EQ(gHolds.load(), 0);
}

// Detached (no frame end will come), a setter takes no hold; the stop releases every hold out.
TEST_F(ColourPublish, NoHoldOutlivesTheDisplay)
{
    setters.set(warmer, false);
    EXPECT_EQ(gHolds.load(), 0);
    setters.set(inverted);
    setters.set(warmer);
    EXPECT_EQ(gHolds.load(), 2);
    unit.stop(dc);
    EXPECT_EQ(gHolds.load(), 0);
}

// SC7 restore applies the current generation directly and releases any pre-SC7 frame-end holds so idle never stays at 60 Hz.
TEST_F(ColourPublish, RestoreReleasesPreSc7Holds)
{
    setters.set(inverted);
    setters.set(warmer);
    EXPECT_EQ(gHolds.load(), 2);
    EXPECT_EQ(unit.holdsOut(), 2u);

    DcModel coldDc;
    unit.restore(coldDc);
    EXPECT_EQ(gHolds.load(), 0);
    EXPECT_EQ(unit.holdsOut(), 0u);
    coldDc[kDcStateControl] = kGeneralUpdate | kGeneralActReq;
    coldDc.boundary();
    EXPECT_EQ(coldDc.differs(unit.newest().tables), "");
}

// Primary-IRQ frameEnd() uses a bounded claim loop instead of spinning unboundedly when the setter publishes concurrently.
TEST_F(ColourPublish, BoundedClaimDefersCleanlyUnderContention)
{
    std::atomic<bool> stop{false};
    std::thread churn([&] {
        for (int i = 0; !stop && i < 2000; ++i) {
            setters.set(i % 2 ? inverted : warmer);
        }
    });
    for (int i = 0; i < 200; ++i) {
        unit.frameEnd(dc);
        dc.boundary();
        unit.frameEndAction(dc, true);
    }
    stop = true;
    churn.join();
    settle();
    EXPECT_EQ(dc.differs(unit.newest().tables), "");
    EXPECT_EQ(unit.holdsOut(), 0u);
    EXPECT_EQ(gHolds.load(), 0);
}

}  // namespace
