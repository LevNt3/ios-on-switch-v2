// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <list>
#include <memory>
#include <string>
#include <vector>
#include "../fresh_queue.h"

namespace {

struct Texture {
    std::string name;
};

struct Entry {
    std::weak_ptr<Texture> texture;
};

std::list<Entry> entryOf(const std::shared_ptr<Texture> &texture)
{
    std::list<Entry> one;
    one.push_back({texture});
    return one;
}

// The textures of `entries`, in their order
std::vector<std::shared_ptr<Texture>> texturesOf(const std::list<Entry> &entries)
{
    std::vector<std::shared_ptr<Texture>> out;
    for (const Entry &e : entries)
        out.push_back(e.texture.lock());
    return out;
}

// The raw channel, which runs its submissions in order. A command is "fill:<texture>" or "write:<texture>".
struct Gpu {
    struct Submission {
        std::vector<std::string> commands;
    };

    std::vector<Submission> raw;

    void submitRaw(std::vector<std::string> commands)
    {
        raw.push_back({std::move(commands)});
    }

    // Whether the channel fills `texture` after a write of it
    bool fillMayFollowWrite(const std::string &texture) const
    {
        std::vector<std::string> order;
        for (const Submission &s : raw)
            order.insert(order.end(), s.commands.begin(), s.commands.end());
        const auto fill = std::find(order.begin(), order.end(), "fill:" + texture);
        const auto write = std::find(order.begin(), order.end(), "write:" + texture);
        return write != order.end() && fill != order.end() && write < fill;
    }
};

// The runtime's use of the queue: a raw submission takes every pending texture and writes it ahead of its own commands
// (FreshWrites)
struct Runtime {
    gm20b::FreshQueue<Entry> fresh;
    Gpu gpu;

    std::shared_ptr<Texture> make(const std::string &name)
    {
        auto t = std::make_shared<Texture>(Texture{name});
        fresh.add(entryOf(t));
        return t;
    }

    static std::vector<std::string> fills(std::list<Entry> &entries)
    {
        std::vector<std::string> out;
        for (Entry &e : entries)
            if (auto t = e.texture.lock())
                out.push_back("fill:" + t->name);
        return out;
    }

    std::vector<std::string> takeFills()
    {
        std::list<Entry> taken = fresh.take();
        return fills(taken);
    }

    void raw(std::vector<std::string> commands)
    {
        std::vector<std::string> all = takeFills();
        all.insert(all.end(), commands.begin(), commands.end());
        gpu.submitRaw(std::move(all));
    }
};

}  // namespace

TEST(GM20BFreshQueue, TheFirstRawSubmissionWritesATextureAheadOfItsCommands)
{
    Runtime rt;
    auto a = rt.make("a");
    rt.raw({"write:a"});
    ASSERT_EQ(rt.gpu.raw.size(), 1u);
    EXPECT_EQ(rt.gpu.raw[0].commands, (std::vector<std::string>{"fill:a", "write:a"}));
    EXPECT_FALSE(rt.fresh.any());
    rt.raw({"write:a"});
    EXPECT_EQ(rt.gpu.raw[1].commands, (std::vector<std::string>{"write:a"}));
}

// replaceRegion into a fresh private texture (gpu.upload.replace_region's private cases: boot 19 and 21 read R8's fill,
// 0xff, over 25492 of its 25641 uploaded texels): the transfer extracts it and writes its fill first, so no later raw
// submission fills it over the CPU's bytes
TEST(GM20BFreshQueue, ACpuTransferWritesItsTexturesFillFirst)
{
    Runtime rt;
    auto a = rt.make("a");
    auto b = rt.make("b");
    ASSERT_EQ(rt.fresh.extract([&](const Entry &e) {
                          return e.texture.lock() == a;
                      })
                  .size(),
              1u);
    rt.gpu.submitRaw({"fill:a"});
    rt.gpu.submitRaw({"write:a"});
    rt.raw({"draw"});
    EXPECT_FALSE(rt.gpu.fillMayFollowWrite("a"));
    EXPECT_EQ(rt.gpu.raw.back().commands, (std::vector<std::string>{"fill:b", "draw"})) << "b stays fresh";
    EXPECT_TRUE(rt.fresh
                    .extract([&](const Entry &e) {
                        return e.texture.lock() == a;
                    })
                    .empty())
        << "extracted once";
}

// Without the extract the next raw submission fills the texture over what the transfer wrote
TEST(GM20BFreshQueue, WithoutTheExtractACpuTransferIsOverwritten)
{
    Runtime rt;
    auto a = rt.make("a");
    rt.gpu.submitRaw({"write:a"});
    rt.raw({"draw"});
    EXPECT_TRUE(rt.gpu.fillMayFollowWrite("a"));
}

TEST(GM20BFreshQueue, AFailedSubmissionGivesItsTexturesBack)
{
    gm20b::FreshQueue<Entry> q;
    auto a = std::make_shared<Texture>(Texture{"a"});
    auto b = std::make_shared<Texture>(Texture{"b"});
    q.add(entryOf(a));
    auto taken = q.take();
    q.add(entryOf(b));
    q.settle(std::move(taken), false);
    auto again = q.take();
    EXPECT_EQ(texturesOf(again), (std::vector<std::shared_ptr<Texture>>{a, b}));
    q.settle(std::move(again), true);
    EXPECT_FALSE(q.any());
    EXPECT_TRUE(q.take().empty());
}

TEST(GM20BFreshQueue, ATextureReleasedBeforeAnySubmissionIsNeverFilled)
{
    Runtime rt;
    rt.make("gone");
    rt.raw({"draw"});
    EXPECT_EQ(rt.gpu.raw[0].commands, (std::vector<std::string>{"draw"}));
}

// A submission extracts what it names and leaves the rest where it was: what waits for another submission is neither
// taken nor put back
TEST(GM20BFreshQueue, AnExtractionTakesWhatMatchesInOrderAndLeavesTheRest)
{
    gm20b::FreshQueue<Entry> q;
    std::vector<std::shared_ptr<Texture>> made;
    for (const char *name : {"a", "b", "c", "d"}) {
        made.push_back(std::make_shared<Texture>(Texture{name}));
        q.add(entryOf(made.back()));
    }
    auto taken = q.extract([&](const Entry &e) {
        const auto t = e.texture.lock();
        return t == made[3] || t == made[1];
    });
    EXPECT_EQ(texturesOf(taken), (std::vector<std::shared_ptr<Texture>>{made[1], made[3]}));
    EXPECT_TRUE(q.any());
    EXPECT_EQ(q.size(), 2u);
    EXPECT_TRUE(q.extract([](const Entry &) {
                     return false;
                 })
                    .empty());
    auto rest = q.take();
    EXPECT_EQ(texturesOf(rest), (std::vector<std::shared_ptr<Texture>>{made[0], made[2]}));
    EXPECT_FALSE(q.any());
}

// An entry of the runtime's holds weak references, whose copy or move retains and releases its object, and an object
// freed while it is queued extracts its own entry: an entry copied or moved under the queue's lock could free its
// object there and lock the queue again. So the queue copies and moves none. This entry can be neither, and every
// operation of the queue compiles and works on it.
struct Pinned {
    explicit Pinned(int n) : name(n)
    {}
    Pinned(const Pinned &) = delete;
    Pinned &operator=(const Pinned &) = delete;

    int name;
};

TEST(GM20BFreshQueue, TheQueueNeitherCopiesNorMovesAnEntry)
{
    gm20b::FreshQueue<Pinned> q;
    for (int name = 1; name <= 4; name++) {
        std::list<Pinned> one;
        one.emplace_back(name);
        q.add(std::move(one));
    }
    auto even = q.extract([](const Pinned &e) {
        return e.name % 2 == 0;
    });
    ASSERT_EQ(even.size(), 2u);
    EXPECT_EQ(even.front().name, 2);
    EXPECT_EQ(even.back().name, 4);
    q.settle(std::move(even), false);
    auto all = q.take();
    std::vector<int> names;
    for (const Pinned &e : all)
        names.push_back(e.name);
    EXPECT_EQ(names, (std::vector<int>{2, 4, 1, 3})) << "what was given back goes ahead of what was added since";
    EXPECT_FALSE(q.any());
}
