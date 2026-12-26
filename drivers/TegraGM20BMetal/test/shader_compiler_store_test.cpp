// SPDX-License-Identifier: MIT
// The shader compiler's store (compiler/compiler_store.h) and request log (compiler_log.h): a store per stack and pack
// rules, read whole by other processes and threads while the compiler writes it, whole after a writer killed mid-put, and
// a full one keeping its newest entries; the log keeps whole requests across a torn tail and only those a replay keeps,
// and a later boot reads no further than either one's durable end.
#include "../compiler/compiler_log.h"
#include "../compiler/compiler_store.h"
#include "../gm20b_cache.h"
#include "../compute_slot.h"
#include "../program_pages.h"
#include "../record_parts.h"
#include "../store_key.h"

#include <gtest/gtest.h>

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

namespace {

namespace pack = switch_seed_pack;

constexpr uint64_t kStack = 0x5357495443480004ull;

gm20b::Digest digest(uint8_t fill, uint32_t n = 0)
{
    gm20b::Digest d;
    d.fill(fill);
    memcpy(d.data(), &n, sizeof n);
    return d;
}

gm20b::CacheKey keyOf(uint32_t n)
{
    gm20b::CacheKey k;
    k.stack = kStack;
    k.key = "samples=1 topo=3 ds=0/0 | v vertex_" + std::to_string(n) + " | f fragment";
    return k;
}

std::string entryOf(uint32_t n)
{
    gm20b::RuntimeRecord record;
    record.keyString = keyOf(n).key;
    record.programs[0].id = std::to_string(n);
    record.programs[1].id = std::string(n % 900, char('a' + n % 26));
    return gm20b::encodeEntry(keyOf(n), &record, "");
}

bool whole(const std::string &bytes, uint32_t n)
{
    gm20b::RuntimeRecord record;
    std::string refusal;
    return gm20b::decodeEntry(bytes, keyOf(n), record, refusal) == gm20b::RecordCache::Found::Record &&
           record.programs[0].id == std::to_string(n);
}

// A store's file mapped read only, as a GPU client maps the kernel's view of it
struct Client {
    pack::Bytes mapped;
    pack::StoreReader reader;

    explicit Client(const std::string &path)
    {
        bool absent = false;
        EXPECT_TRUE(pack::mapFile(path, mapped, absent));
        reader.attach(mapped.data, mapped.size, nullptr);
    }

    ~Client()
    {
        pack::unmap(mapped);
    }

    bool find(uint32_t n, std::string &bytes) const
    {
        pack::Bytes found;
        if (!reader.find(digest(0x51, n).data(), found))
            return false;
        bytes.assign(reinterpret_cast<const char *>(found.data), found.size);
        return true;
    }
};

class SharedStore : public testing::Test {
protected:
    std::filesystem::path root;

    void SetUp() override
    {
        std::string pattern = std::string(getenv("TEST_TMPDIR") ?: "/tmp") + "/shared-store-XXXXXX";
        ASSERT_NE(mkdtemp(pattern.data()), nullptr);
        root = pattern;
    }

    void TearDown() override
    {
        std::filesystem::remove_all(root);
    }

    std::string pathOf(uint64_t stack, const gm20b::Digest &rules) const
    {
        return (root / switch_compiler::storeDirectory(stack, rules) / "store").string();
    }

    void open(switch_compiler::Store &store, uint64_t stack = kStack, const gm20b::Digest &rules = digest(0x77))
    {
        std::string error;
        ASSERT_TRUE(store.open(root.string(), stack, rules, error)) << error;
    }
};

TEST_F(SharedStore, AStoreIsKeyedByStackAndPackRulesAndAnOldOneStaysWholeForItsReaders)
{
    const gm20b::Digest rules = digest(0x77), otherRules = digest(0x78);
    {
        switch_compiler::Store store;
        open(store);
        ASSERT_EQ(store.put(digest(0x51, 1), entryOf(1)), switch_compiler::Store::Put::Added);
    }
    Client old(pathOf(kStack, rules));
    std::string bytes;
    ASSERT_TRUE(old.find(1, bytes));
    switch_compiler::Store store;
    open(store, kStack, otherRules);
    EXPECT_FALSE(std::filesystem::exists(root / switch_compiler::storeDirectory(kStack, rules)));
    EXPECT_FALSE(store.find(digest(0x51, 1), bytes));
    EXPECT_TRUE(old.find(1, bytes) && whole(bytes, 1));
    switch_compiler::Store next;
    open(next, kStack + 1, otherRules);
    EXPECT_NE(next.path(), store.path());
}

// Two contents compiled at once under one name (a name any client can steer, store_key.h): each found the name free
// before its compile, and the second to publish takes the next candidate rather than replacing the first. A content's
// entry is found and replaced wherever it sits, past a free candidate too; a content-checked retire leaves another's.
TEST_F(SharedStore, AContentsEntryIsFoundAndReplacedUnderWhicheverCandidateHoldsIt)
{
    using switch_compiler::Store;
    Store store;
    open(store);
    const gm20b::Digest name = digest(0x53);
    const auto candidate = [&](uint32_t k) {
        return gm20b::candidateName(name, k);
    };
    gm20b::Digest at{};
    std::string bytes;
    ASSERT_EQ(store.put(name, keyOf(1), entryOf(1), at), Store::Put::Added);
    EXPECT_EQ(at, candidate(0));
    ASSERT_EQ(store.put(name, keyOf(2), entryOf(2), at), Store::Put::Added);
    EXPECT_EQ(at, candidate(1));
    ASSERT_EQ(store.put(name, keyOf(2), entryOf(2), at), Store::Put::Added);
    EXPECT_EQ(at, candidate(1));

    store.retire(candidate(0));
    ASSERT_TRUE(store.find(name, keyOf(2), bytes, at));
    EXPECT_EQ(at, candidate(1));
    EXPECT_TRUE(whole(bytes, 2));
    ASSERT_EQ(store.put(name, keyOf(2), entryOf(2), at), Store::Put::Added);
    EXPECT_EQ(at, candidate(1));
    EXPECT_FALSE(store.find(name, keyOf(3), bytes, at));
    EXPECT_EQ(at, candidate(0));

    store.retire(candidate(1), keyOf(3));
    EXPECT_TRUE(store.find(name, keyOf(2), bytes, at));
    store.retire(candidate(1), keyOf(2));
    EXPECT_FALSE(store.find(name, keyOf(2), bytes, at));

    for (uint32_t n = 1; n <= gm20b::kStoreCandidates; ++n) {
        ASSERT_EQ(store.put(name, keyOf(n), entryOf(n), at), Store::Put::Added);
        EXPECT_EQ(at, candidate(n - 1));
    }
    ASSERT_EQ(store.put(name, keyOf(9), entryOf(9), at), Store::Put::Added);
    EXPECT_EQ(at, candidate(gm20b::kStoreCandidates - 1));
    for (uint32_t n = 1; n < gm20b::kStoreCandidates; ++n) {
        ASSERT_TRUE(store.find(name, keyOf(n), bytes, at)) << n;
        EXPECT_TRUE(whole(bytes, n)) << n;
    }
    EXPECT_FALSE(store.find(name, keyOf(gm20b::kStoreCandidates), bytes, at));
    EXPECT_TRUE(store.find(name, keyOf(9), bytes, at));
}

// A put told to keep what is there leaves an entry of its content as it is, decided under the store's lock: a plain
// compile racing a full form's filing (compiler_service.mm filedAsPlain) can't put the plain record back over the full
// one. Another content at the name is not asked about; the put goes to the next candidate.
TEST_F(SharedStore, AKeptEntryOfTheContentStaysWhereAPutIsToldToKeepIt)
{
    using switch_compiler::Store;
    Store store;
    open(store);
    const gm20b::Digest name = digest(0x54);
    gm20b::Digest at{};
    std::string bytes;
    const std::string full = entryOf(1), plain = gm20b::encodeEntry(keyOf(1), nullptr, "plain");
    ASSERT_EQ(store.put(name, keyOf(1), full, at), Store::Put::Added);
    std::vector<std::string> asked;
    const auto keep = [&](const std::string &held) {
        asked.push_back(held);
        return true;
    };
    EXPECT_EQ(store.put(name, keyOf(1), plain, at, keep), Store::Put::Kept);
    EXPECT_EQ(at, name);
    ASSERT_TRUE(store.find(name, keyOf(1), bytes, at));
    EXPECT_EQ(bytes, full);
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(asked[0], full);
    EXPECT_EQ(store.put(name, keyOf(1), plain, at,
                        [](const std::string &) {
                            return false;
                        }),
              Store::Put::Added);
    ASSERT_TRUE(store.find(name, keyOf(1), bytes, at));
    EXPECT_EQ(bytes, plain);
    asked.clear();
    ASSERT_EQ(store.put(name, keyOf(2), entryOf(2), at, keep), Store::Put::Added);
    EXPECT_EQ(at, gm20b::candidateName(name, 1));
    EXPECT_TRUE(asked.empty());
}

// A made record's program slots of a page or more land on pages of their own, found by their bytes' name, ahead of the
// record: what a client runs in place from its mapping
TEST_F(SharedStore, ARecordsLargeSlotsArePublishedOnPagesOfTheirOwn)
{
    gm20b::RuntimeRecord record;
    record.keyString = keyOf(7).key;
    record.programs[0].id = "small";
    record.programs[0].image.assign(80 + 512, 0x11);
    record.programs[1].id = "large";
    record.programs[1].image.assign(80 + 200 * 1024, 0x22);
    record.programs[1].data.assign(512, 0x33);
    const std::string entry = gm20b::encodeEntry(keyOf(7), &record, "");
    switch_compiler::Store store;
    open(store);
    ASSERT_EQ(store.putProgramSlots(keyOf(7), entry), switch_compiler::Store::Put::Added);
    EXPECT_EQ(store.entries(), 1u) << "the small slot is copied by its client";
    EXPECT_EQ(store.putProgramSlots(keyOf(7), entry), switch_compiler::Store::Put::Added);
    EXPECT_EQ(store.entries(), 1u) << "a slot is kept once";
    ASSERT_EQ(store.put(digest(0x51, 7), entry), switch_compiler::Store::Put::Added);
    gm20b::PackProgram info;
    const std::vector<uint8_t> slot = gm20b::programSlot(record.programs[1], info);
    const gm20b::Digest name = gm20b::programSlotName(slot.data(), slot.size());
    Client client(store.path());
    pack::Bytes found;
    ASSERT_TRUE(client.reader.find(name.data(), found));
    EXPECT_EQ(uint64_t(found.data - client.mapped.data) % gm20b::kProgramSlotPage, 0u);
    EXPECT_EQ(found.size, gm20b::programSlotEntryBytes(slot.size()));
    EXPECT_EQ(memcmp(found.data, slot.data(), slot.size()), 0);
    for (size_t i = slot.size(); i < found.size; i++)
        ASSERT_EQ(found.data[i], 0) << "zeros through the prefetch past its end";
    std::string bytes, refusal;
    gm20b::RuntimeRecord read;
    ASSERT_TRUE(client.find(7, bytes));
    EXPECT_EQ(gm20b::decodeEntry(bytes, keyOf(7), read, refusal), gm20b::RecordCache::Found::Record);

    gm20b::ComputeRecord kernel;
    kernel.code.assign(48 * 1024, 0x44);
    kernel.data.assign(256, 0x55);
    EXPECT_EQ(store.putProgramSlots(keyOf(8), gm20b::encodeKernelEntry(keyOf(8), &kernel, "")),
              switch_compiler::Store::Put::Added);
    EXPECT_EQ(store.entries(), 3u) << "a kernel's slot as compute.cpp places it";
    const std::vector<uint8_t> kernelSlot = gm20b::computeSlot(kernel);
    const gm20b::Digest kernelName = gm20b::programSlotName(kernelSlot.data(), kernelSlot.size());
    Client again(store.path());
    ASSERT_TRUE(again.reader.find(kernelName.data(), found));
    EXPECT_EQ(uint64_t(found.data - again.mapped.data) % gm20b::kProgramSlotPage, 0u);
}

TEST_F(SharedStore, ReadersInOtherThreadsAndProcessesOnlyEverSeeWholeEntries)
{
    switch_compiler::Store store;
    open(store);
    const std::string path = store.path();
    constexpr uint32_t kEntries = 3000;
    std::vector<pid_t> children;
    for (int c = 0; c < 2; ++c) {
        const pid_t child = fork();
        ASSERT_GE(child, 0);
        if (!child) {
            Client client(path);
            std::string bytes;
            for (int round = 0; round < 50; ++round)
                for (uint32_t n = 0; n < kEntries; ++n)
                    if (client.find(n, bytes) && !whole(bytes, n))
                        _exit(3);
            _exit(0);
        }
        children.push_back(child);
    }
    std::atomic<bool> writing{true};
    std::atomic<uint32_t> torn{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t)
        readers.emplace_back([&] {
            Client client(path);
            std::string bytes;
            while (writing.load())
                for (uint32_t n = 0; n < kEntries; n += 7)
                    if (client.find(n, bytes) && !whole(bytes, n))
                        torn++;
        });
    for (uint32_t n = 0; n < kEntries; ++n)
        ASSERT_EQ(store.put(digest(0x51, n), entryOf(n)), switch_compiler::Store::Put::Added);
    writing = false;
    for (std::thread &t : readers)
        t.join();
    EXPECT_EQ(torn.load(), 0u);
    for (pid_t child : children) {
        int status = 0;
        waitpid(child, &status, 0);
        EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
    }
    Client after(path);
    std::string bytes;
    for (uint32_t n = 0; n < kEntries; ++n)
        EXPECT_TRUE(after.find(n, bytes) && whole(bytes, n)) << n;
}

TEST_F(SharedStore, AWriterKilledMidPutLeavesEveryEntryAReaderFindsWhole)
{
    for (uint32_t round = 0; round < 6; ++round) {
        const pid_t child = fork();
        ASSERT_GE(child, 0);
        if (!child) {
            switch_compiler::Store store;
            std::string error;
            if (!store.open(root.string(), kStack, digest(0x77), error))
                _exit(2);
            for (uint32_t n = round * 1000; n < round * 1000 + 1000; ++n)
                store.put(digest(0x51, n), entryOf(n));
            _exit(0);
        }
        usleep(300 + round * 700);
        kill(child, SIGKILL);
        int status = 0;
        waitpid(child, &status, 0);
        switch_compiler::Store store;
        open(store);
        Client client(store.path());
        std::string bytes;
        for (uint32_t n = 0; n < (round + 1) * 1000; ++n)
            if (client.find(n, bytes))
                EXPECT_TRUE(whole(bytes, n)) << "round " << round << " entry " << n;
    }
}

TEST_F(SharedStore, AFullStoreKeepsItsNewestEntriesAndTakesTheNext)
{
    switch_compiler::Store store;
    open(store);
    const std::string big(1u << 20, 'x');
    uint32_t added = 0;
    while (store.put(digest(0x52, added), big + std::to_string(added)) == switch_compiler::Store::Put::Added)
        added++;
    ASSERT_GT(added, 100u);
    Client before(store.path());
    std::string error;
    ASSERT_TRUE(store.makeRoom(error)) << error;
    EXPECT_EQ(store.put(digest(0x52, added), big + std::to_string(added)), switch_compiler::Store::Put::Added);
    std::string bytes;
    EXPECT_FALSE(store.find(digest(0x52, 0), bytes));
    ASSERT_TRUE(store.find(digest(0x52, added - 1), bytes));
    EXPECT_EQ(bytes, big + std::to_string(added - 1));
    EXPECT_LE(store.entries(), added / 2 + 2);
    pack::Bytes found;
    EXPECT_TRUE(before.reader.find(digest(0x52, 0).data(), found));
}

// A slot the full store had no room for says so, so the compiler makes room and puts it with its record
TEST_F(SharedStore, ASlotAFullStoreRefusesIsPutAfterItsRoomIsMade)
{
    switch_compiler::Store store;
    open(store);
    const std::string big(1u << 20, 'x');
    uint32_t added = 0;
    while (store.put(digest(0x53, added), big + std::to_string(added)) == switch_compiler::Store::Put::Added)
        added++;
    gm20b::RuntimeRecord record;
    record.keyString = keyOf(9).key;
    record.programs[0].image.assign(80 + 512, 0x11);
    record.programs[1].image.assign(80 + 2048 * 1024, 0x22);
    const std::string entry = gm20b::encodeEntry(keyOf(9), &record, "");
    EXPECT_EQ(store.putProgramSlots(keyOf(9), entry), switch_compiler::Store::Put::Full);
    std::string error;
    ASSERT_TRUE(store.makeRoom(error)) << error;
    EXPECT_EQ(store.putProgramSlots(keyOf(9), entry), switch_compiler::Store::Put::Added);
    gm20b::PackProgram info;
    const std::vector<uint8_t> slot = gm20b::programSlot(record.programs[1], info);
    Client client(store.path());
    pack::Bytes found;
    EXPECT_TRUE(client.reader.find(gm20b::programSlotName(slot.data(), slot.size()).data(), found));
}

TEST_F(SharedStore, TheLogKeepsWholeRequestsAcrossATornTail)
{
    const std::string path = (root / "requests").string();
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path));
        for (uint8_t i = 0; i < 3; ++i)
            log.add(digest(0x60 + i), "request " + std::to_string(i));
        log.add(digest(0x60), "request 0 again");
        log.add(digest(0x70), std::string(switch_compiler::RequestLog::kRequestBytes + 1, 'z'));
    }
    const char torn[] = {0x20, 0, 0, 0, 1, 2, 3, 4, 't', 'o', 'r', 'n'};
    std::ofstream(path, std::ios::app | std::ios::binary).write(torn, sizeof torn);
    switch_compiler::RequestLog log;
    ASSERT_TRUE(log.open(path));
    std::vector<std::string> seen;
    log.replay([&](const std::string &request, gm20b::Digest &name) {
        seen.push_back(request);
        name = digest(uint8_t(0x60 + seen.size()));
        return request != "request 1";
    });
    EXPECT_EQ(seen, (std::vector<std::string>{"request 0", "request 1", "request 2"}));
    log.add(digest(0x90), "request 9");
    switch_compiler::RequestLog again;
    ASSERT_TRUE(again.open(path));
    seen.clear();
    again.replay([&](const std::string &request, gm20b::Digest &name) {
        seen.push_back(request);
        name = digest(0x99, uint32_t(seen.size()));
        return true;
    });
    EXPECT_EQ(seen, (std::vector<std::string>{"request 0", "request 2", "request 9"}));
}

TEST_F(SharedStore, ALaterBootReadsTheLogToItsDurableEnd)
{
    const std::string path = (root / "requests").string();
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path, "boot A"));
        log.add(digest(0x60), "request 0");
        log.add(digest(0x61), "request 1");
        ASSERT_TRUE(log.persist());
        log.add(digest(0x62), "request 2");
    }
    const auto replayed = [&](const char *boot) {
        switch_compiler::RequestLog log;
        EXPECT_TRUE(log.open(path, boot));
        std::vector<std::string> seen;
        log.replay([&](const std::string &request, gm20b::Digest &name) {
            seen.push_back(request);
            name = digest(0x63, uint32_t(seen.size()));
            return true;
        });
        return seen;
    };
    EXPECT_EQ(replayed("boot A"), (std::vector<std::string>{"request 0", "request 1", "request 2"}));
    EXPECT_EQ(replayed("boot B"), (std::vector<std::string>{"request 0", "request 1"}));
}

// The first layout: each request's length and its FNV-1a, with no header. Its requests are kept, unchecked, in the second.
TEST_F(SharedStore, ALogOfTheFirstLayoutIsReadAndWrittenInTheSecond)
{
    const std::string path = (root / "requests").string();
    {
        std::ofstream file(path, std::ios::binary);
        for (const std::string request : {"request 0", "request 1"}) {
            const uint32_t head[2] = {uint32_t(request.size()), 0x12345678};
            file.write(reinterpret_cast<const char *>(head), sizeof head);
            file.write(request.data(), std::streamsize(request.size()));
        }
    }
    switch_compiler::RequestLog log;
    ASSERT_TRUE(log.open(path));
    std::vector<std::string> seen;
    log.replay([&](const std::string &request, gm20b::Digest &name) {
        seen.push_back(request);
        name = digest(0x64, uint32_t(seen.size()));
        return true;
    });
    EXPECT_EQ(seen, (std::vector<std::string>{"request 0", "request 1"}));
    std::ifstream file(path, std::ios::binary);
    char magic[8] = {};
    file.read(magic, sizeof magic);
    EXPECT_EQ(std::string(magic, sizeof magic), "SWCLOG02");
}

TEST_F(SharedStore, AReplayThatDropsNothingLeavesTheLogFileAsItIs)
{
    const std::string path = (root / "requests").string();
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path));
        for (uint8_t i = 0; i < 3; ++i)
            log.add(digest(0x65, i), "request " + std::to_string(i));
    }
    struct stat before = {}, after = {};
    ASSERT_EQ(stat(path.c_str(), &before), 0);
    switch_compiler::RequestLog log;
    ASSERT_TRUE(log.open(path));
    uint32_t seen = 0;
    log.replay([&](const std::string &, gm20b::Digest &name) {
        name = digest(0x66, seen++);
        return true;
    });
    EXPECT_EQ(seen, 3u);
    ASSERT_EQ(stat(path.c_str(), &after), 0);
    EXPECT_EQ(after.st_ino, before.st_ino) << "the log was written again with what it already held";
}

TEST_F(SharedStore, APersistedStoreSyncsOnceForWhatWasPublished)
{
    switch_compiler::Store store;
    open(store);
    EXPECT_TRUE(store.persist());
    ASSERT_EQ(store.put(digest(0x54, 1), entryOf(1)), switch_compiler::Store::Put::Added);
    EXPECT_TRUE(store.persist());
    EXPECT_TRUE(store.persist());
    std::string bytes;
    EXPECT_TRUE(store.find(digest(0x54, 1), bytes) && whole(bytes, 1));
}

TEST_F(SharedStore, AFullLogDropsItsOldestRequests)
{
    const std::string path = (root / "requests").string();
    const std::string big(1000000, 'r');
    constexpr uint32_t kRequests = 40;
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path));
        for (uint32_t i = 0; i < kRequests; ++i)
            log.add(digest(0x40, i), std::to_string(i) + big);
    }
    switch_compiler::RequestLog log;
    ASSERT_TRUE(log.open(path));
    std::vector<std::string> seen;
    log.replay([&](const std::string &request, gm20b::Digest &name) {
        seen.push_back(request.substr(0, request.size() - big.size()));
        name = digest(0x41, uint32_t(seen.size()));
        return true;
    });
    ASSERT_FALSE(seen.empty());
    EXPECT_LT(seen.size(), kRequests);
    EXPECT_EQ(seen.back(), std::to_string(kRequests - 1));
    EXPECT_NE(seen.front(), "0");
}

TEST_F(SharedStore, TwoPhaseReplayDeduplicatesSupersededPlainRequestsAndPrioritizesPrimary)
{
    const std::string path = (root / "requests").string();
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path));
        log.add(digest(0x70, 1), "plain-A");
        log.add(digest(0x70, 2), "full-A");
        log.add(digest(0x70, 3), "kernel-B");
        log.add(digest(0x70, 4), "invalid-C");
        ASSERT_TRUE(log.persist());
    }
    switch_compiler::RequestLog log;
    ASSERT_TRUE(log.open(path));
    std::vector<std::string> ran;
    log.replay(
        [&](const std::string &request, gm20b::Digest &name, bool &full, gm20b::Digest &primaryName) {
            if (request == "invalid-C")
                return false;
            if (request == "plain-A") {
                name = digest(0x80, 1);
                full = false;
                return true;
            }
            if (request == "full-A") {
                name = digest(0x80, 2);
                primaryName = digest(0x80, 1);
                full = true;
                return true;
            }
            name = digest(0x80, 3);
            full = false;
            return true;
        },
        [&](const std::string &request, gm20b::Digest &name) {
            ran.push_back(request);
            name = request == "full-A" ? digest(0x80, 2) : digest(0x80, 3);
            return true;
        });
    EXPECT_EQ(ran, (std::vector<std::string>{"kernel-B", "full-A"}));

    switch_compiler::RequestLog reopened;
    ASSERT_TRUE(reopened.open(path));
    std::vector<std::string> persisted;
    reopened.replay([&](const std::string &request, gm20b::Digest &name) {
        persisted.push_back(request);
        name = digest(0x81, uint32_t(persisted.size()));
        return true;
    });
    EXPECT_EQ(persisted, (std::vector<std::string>{"kernel-B", "full-A"}));
}

TEST_F(SharedStore, DeferredLogBuffersAddsUntilOpenAndKeepsThemAcrossReplay)
{
    const std::string path = (root / "requests").string();
    {
        switch_compiler::RequestLog seed;
        ASSERT_TRUE(seed.open(path));
        seed.add(digest(0x71, 1), "old-0");
        seed.add(digest(0x71, 2), "old-1");
        ASSERT_TRUE(seed.persist());
    }
    switch_compiler::RequestLog log;
    log.defer();
    EXPECT_FALSE(log.dirty());
    EXPECT_TRUE(log.persist());
    log.add(digest(0x72, 1), "live-A");
    log.add(digest(0x72, 1), "live-A-duplicate");
    log.add(digest(0x72, 2), "live-B");
    log.add(digest(0x72, 3), std::string(switch_compiler::RequestLog::kRequestBytes + 1, 'z'));
    ASSERT_TRUE(log.open(path));
    EXPECT_TRUE(log.dirty());
    std::vector<std::string> seen;
    log.replay([&](const std::string &request, gm20b::Digest &name) {
        seen.push_back(request);
        name = digest(0x73, uint32_t(seen.size()));
        return request != "old-1";
    });
    EXPECT_EQ(seen, (std::vector<std::string>{"old-0", "old-1"}));
    ASSERT_TRUE(log.persist());

    switch_compiler::RequestLog reopened;
    ASSERT_TRUE(reopened.open(path));
    std::vector<std::string> persisted;
    reopened.replay([&](const std::string &request, gm20b::Digest &name) {
        persisted.push_back(request);
        name = digest(0x74, uint32_t(persisted.size()));
        return true;
    });
    EXPECT_EQ(persisted, (std::vector<std::string>{"old-0", "live-A", "live-B"}));
}

TEST_F(SharedStore, BufferedScanHandlesRecordsAcrossBufferBoundariesAndLargeEntries)
{
    const std::string path = (root / "requests").string();
    std::vector<std::string> expected;
    // Choose lengths so an 8-byte record head straddles the 256 KiB scan buffer and a later record exceeds it.
    expected.push_back(std::string((256u << 10) - 64 - 8 - 4, 'a'));
    expected.push_back(std::string(300u << 10, 'b'));
    expected.push_back("tail-small-0");
    expected.push_back(std::string(120u << 10, 'c'));
    expected.push_back("tail-small-1");
    {
        switch_compiler::RequestLog log;
        ASSERT_TRUE(log.open(path));
        for (size_t i = 0; i < expected.size(); ++i)
            log.add(digest(0x75, uint32_t(i)), expected[i]);
        ASSERT_TRUE(log.persist());
    }
    const char torn[] = {0x40, 0, 0, 0, 'W', 'R', 'E', 'Q', 't', 'o', 'r', 'n'};
    std::ofstream(path, std::ios::app | std::ios::binary).write(torn, sizeof torn);

    switch_compiler::RequestLog reopened;
    ASSERT_TRUE(reopened.open(path));
    std::vector<std::string> got;
    reopened.replay([&](const std::string &request, gm20b::Digest &name) {
        got.push_back(request);
        name = digest(0x76, uint32_t(got.size()));
        return true;
    });
    EXPECT_EQ(got, expected);
}

}  // namespace
