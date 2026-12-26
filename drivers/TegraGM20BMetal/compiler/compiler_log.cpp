// SPDX-License-Identifier: MIT
// See compiler_log.h.
#include "compiler_log.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include "compiler_warm.h"
#include "../../../kits/SwitchSeedPack/SwitchSeedStore.h"

namespace switch_compiler {
namespace {

constexpr char kMagic[8] = {'S', 'W', 'C', 'L', 'O', 'G', '0', '2'};
constexpr uint32_t kRecordMark = 0x51455257;  // "WREQ"
constexpr size_t kDurableAt = 8, kBootAt = 16;
constexpr size_t kScanBufferBytes = 256u << 10;
static_assert(kBootAt + switch_seed_pack::kStoreBootBytes <= RequestLog::kHeaderBytes, "the log's header");

bool writeAll(int fd, const void *bytes, size_t size)
{
    for (size_t at = 0; at < size;) {
        const ssize_t wrote = write(fd, static_cast<const uint8_t *>(bytes) + at, size - at);
        if (wrote <= 0)
            return false;
        at += size_t(wrote);
    }
    return true;
}

bool readSpan(int fd, const RequestLog::Span &s, std::string &out)
{
    out.resize(s.length);
    return pread(fd, out.data(), s.length, off_t(s.at)) == ssize_t(s.length);
}

ssize_t readAtLeast(int fd, uint8_t *buf, size_t want, size_t minBytes, uint64_t off)
{
    size_t total = 0;
    while (total < minBytes) {
        const ssize_t n = pread(fd, buf + total, want - total, off_t(off + total));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        total += size_t(n);
    }
    return ssize_t(total);
}

bool append(int fd, const std::string &request)
{
    const uint32_t head[2] = {uint32_t(request.size()), kRecordMark};
    return writeAll(fd, head, sizeof head) && writeAll(fd, request.data(), request.size());
}

bool writeHeader(int fd, uint64_t durable, const char *boot)
{
    uint8_t header[RequestLog::kHeaderBytes] = {};
    memcpy(header, kMagic, sizeof kMagic);
    memcpy(header + kDurableAt, &durable, sizeof durable);
    memcpy(header + kBootAt, boot, switch_seed_pack::kStoreBootBytes);
    return pwrite(fd, header, sizeof header, 0) == ssize_t(sizeof header);
}

// Where each request between `from` and `limit` is, and the end of the last: a head that does not fit ends it. `marked`:
// heads carry kRecordMark (a log of the first layout carries a checksum there, which nothing reads)
std::vector<RequestLog::Span> scan(int fd, uint64_t from, uint64_t limit, bool marked, uint64_t &good)
{
    std::vector<RequestLog::Span> out;
    good = from;
    limit = std::min(limit, RequestLog::kLogBytes);
    if (from >= limit || limit - from < 8)
        return out;
    (void)fcntl(fd, F_RDAHEAD, 1);
    std::vector<uint8_t> buf(size_t(std::min<uint64_t>(kScanBufferBytes, limit - from)));
    uint64_t bufStart = 0;
    size_t bufLen = 0;
    for (uint64_t at = from; at + 8 <= limit;) {
        if (at < bufStart || at + 8 > bufStart + bufLen) {
            const size_t want = size_t(std::min<uint64_t>(buf.size(), limit - at));
            const ssize_t got = readAtLeast(fd, buf.data(), want, 8, at);
            if (got < 8)
                break;
            bufStart = at;
            bufLen = size_t(got);
        }
        uint32_t head[2];
        memcpy(head, buf.data() + (at - bufStart), sizeof head);
        if (head[0] > RequestLog::kRequestBytes || head[0] > limit - at - 8 || (marked && head[1] != kRecordMark))
            break;
        out.push_back({at + 8, head[0]});
        at += 8 + head[0];
        good = at;
    }
    return out;
}

bool rewriteFile(const std::string &path, int &fd, const char *boot, const std::vector<RequestLog::Span> &spans,
                 uint64_t &bytes, std::vector<RequestLog::Span> *moved)
{
    const std::string fresh = path + ".new";
    const int nextFd = ::open(fresh.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    bool written =
        nextFd >= 0 && lseek(nextFd, off_t(RequestLog::kHeaderBytes), SEEK_SET) == off_t(RequestLog::kHeaderBytes);
    uint64_t nextBytes = RequestLog::kHeaderBytes;
    std::vector<RequestLog::Span> at;
    std::string request;
    at.reserve(spans.size());
    for (const RequestLog::Span &s : spans) {
        written = written && readSpan(fd, s, request) && append(nextFd, request);
        if (!written)
            break;
        at.push_back({nextBytes + 8, s.length});
        nextBytes += 8 + s.length;
    }
    written = written && writeHeader(nextFd, nextBytes, boot) && switch_seed_pack::syncBarrier(nextFd);
    if (!written || rename(fresh.c_str(), path.c_str())) {
        if (nextFd >= 0)
            close(nextFd);
        unlink(fresh.c_str());
        return false;
    }
    close(fd);
    fd = nextFd;
    bytes = nextBytes;
    if (moved)
        *moved = std::move(at);
    return true;
}

}  // namespace

RequestLog::~RequestLog()
{
    if (fd_ >= 0)
        close(fd_);
}

void RequestLog::defer()
{
    std::lock_guard<std::mutex> l(lock_);
    if (fd_ < 0)
        deferred_ = true;
}

bool RequestLog::dirty() const
{
    std::lock_guard<std::mutex> l(lock_);
    return fd_ >= 0 && bytes_ != durable_;
}

bool RequestLog::open(const std::string &path, const char *boot)
{
    static_assert(sizeof boot_ == switch_seed_pack::kStoreBootBytes, "a boot as the store names it");
    char bootBuf[48] = {};
    bool known = false;
    if (boot) {
        memcpy(bootBuf, boot, strnlen(boot, sizeof bootBuf - 1));
        known = bootBuf[0] != 0;
    } else {
        known = switch_seed_pack::currentBoot(bootBuf);
    }
    const auto dropDeferred = [&] {
        std::lock_guard<std::mutex> l(lock_);
        if (deferred_) {
            deferred_ = false;
            std::vector<std::pair<gm20b::Digest, std::string>>().swap(pending_);
            pendingBytes_ = 0;
            names_.clear();
        }
    };
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    struct stat info = {};
    if (fd < 0 || fstat(fd, &info) || !S_ISREG(info.st_mode)) {
        if (fd >= 0)
            close(fd);
        dropDeferred();
        return false;
    }
    const uint64_t size = uint64_t(info.st_size);
    uint8_t header[kHeaderBytes] = {};
    const bool ours = size >= kHeaderBytes && pread(fd, header, sizeof header, 0) == ssize_t(sizeof header) &&
                      memcmp(header, kMagic, sizeof kMagic) == 0;
    uint64_t bytes = 0, durable = 0;
    std::vector<Span> read;
    bool written = true;
    if (ours) {
        memcpy(&durable, header + kDurableAt, sizeof durable);
        const bool sameBoot = known && memcmp(header + kBootAt, bootBuf, sizeof bootBuf) == 0;
        read = scan(fd, kHeaderBytes, sameBoot ? size : std::min(size, durable), true, bytes);
        durable = std::min(durable, bytes);
        written = ftruncate(fd, off_t(bytes)) == 0 && writeHeader(fd, durable, bootBuf);
    } else if (size != 0) {
        uint64_t end = 0;
        const std::vector<Span> legacy = scan(fd, 0, size, false, end);
        written = rewriteFile(path, fd, bootBuf, legacy, bytes, &read);
        durable = bytes;
    } else {
        bytes = durable = kHeaderBytes;
        written = writeHeader(fd, durable, bootBuf);
    }
    if (!written || lseek(fd, 0, SEEK_END) < 0) {
        close(fd);
        dropDeferred();
        return false;
    }
    std::vector<std::pair<gm20b::Digest, std::string>> pending;
    {
        std::lock_guard<std::mutex> l(lock_);
        if (fd_ >= 0)
            close(fd_);
        path_ = path;
        memcpy(boot_, bootBuf, sizeof boot_);
        fd_ = fd;
        bytes_ = bytes;
        durable_ = durable;
        read_ = std::move(read);
        deferred_ = false;
        pending.swap(pending_);
        pendingBytes_ = 0;
        for (const auto &[name, request] : pending) {
            if ((bytes_ + 8 + request.size() > kLogBytes && !trimLocked(8 + request.size())) || !append(fd_, request)) {
                names_.erase(name);
                continue;
            }
            const Span span = {bytes_ + 8, uint32_t(request.size())};
            bytes_ += 8 + request.size();
            if (!replayed_)
                added_.emplace_back(name, span);
        }
    }
    return true;
}

bool RequestLog::persist()
{
    int fd = -1;
    uint64_t end = 0;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> l(lock_);
        if (fd_ < 0 || bytes_ == durable_)
            return true;
        fd = dup(fd_);
        end = bytes_;
        generation = generation_;
    }
    if (fd < 0)
        return false;
    bool synced = switch_seed_pack::syncBarrier(fd);
    if (synced) {
        std::lock_guard<std::mutex> l(lock_);
        // a log written again meanwhile was synced whole before it was renamed in
        if (generation == generation_ && end > durable_) {
            durable_ = end;
            synced = pwrite(fd, &end, sizeof end, off_t(kDurableAt)) == ssize_t(sizeof end);
        }
    }
    synced = synced && switch_seed_pack::syncBarrier(fd);
    close(fd);
    return synced;
}

// lock held: `spans` of the open file (in its order) written as the log, each read on its own, and synced before it is
// renamed in; the file it replaces closed. `moved`: where each span is in the new file. False: the log is as it was
bool RequestLog::rewriteLocked(const std::vector<Span> &spans, std::vector<Span> *moved)
{
    uint64_t bytes = 0;
    if (!rewriteFile(path_, fd_, boot_, spans, bytes, moved))
        return false;
    bytes_ = durable_ = bytes;
    generation_++;
    return true;
}

// lock held: the log written again without its oldest requests, so `room` more bytes fit in three quarters of it. Before
// the replay, what it replays is then what the log kept, added since or not
bool RequestLog::trimLocked(uint64_t room)
{
    uint64_t good = 0;
    std::vector<Span> kept = scan(fd_, kHeaderBytes, bytes_, true, good);
    uint64_t total = 0;
    for (const Span &s : kept)
        total += 8 + s.length;
    size_t first = 0;
    while (first < kept.size() && total + room > kLogBytes / 4 * 3)
        total -= 8 + kept[first++].length;
    kept.erase(kept.begin(), kept.begin() + ptrdiff_t(first));
    std::vector<Span> moved;
    if (!rewriteLocked(kept, &moved))
        return false;
    if (!replayed_) {
        read_ = std::move(moved);
        added_.clear();
    }
    return true;
}

void RequestLog::add(const gm20b::Digest &name, const std::string &request)
{
    std::lock_guard<std::mutex> l(lock_);
    if (names_.count(name) || request.size() > kRequestBytes)
        return;
    if (fd_ < 0) {
        if (!deferred_ || pendingBytes_ + request.size() > kPendingBytes)
            return;
        names_.insert(name);
        pendingBytes_ += request.size();
        pending_.emplace_back(name, request);
        return;
    }
    if (bytes_ + 8 + request.size() > kLogBytes && !trimLocked(8 + request.size()))
        return;
    if (!append(fd_, request))
        return;
    const Span span = {bytes_ + 8, uint32_t(request.size())};
    bytes_ += 8 + request.size();
    names_.insert(name);
    if (!replayed_)
        added_.emplace_back(name, span);
}

bool RequestLog::readReplaySpan(uint64_t generation, const Span &s, std::string &request, bool &stale)
{
    std::lock_guard<std::mutex> l(lock_);
    if (generation != generation_) {
        stale = true;
        return false;
    }
    return fd_ >= 0 && readSpan(fd_, s, request);
}

void RequestLog::finishReplay(uint64_t generation, size_t readCount, std::vector<std::pair<gm20b::Digest, Span>> &kept,
                              std::set<gm20b::Digest> &seen)
{
    std::lock_guard<std::mutex> l(lock_);
    replayed_ = true;
    // a full log written again meanwhile holds what it kept, at other places than `kept`'s
    if (fd_ < 0 || generation != generation_) {
        added_.clear();
        return;
    }
    // the file already holds exactly `kept` then `added_` when the replay dropped nothing
    bool unchanged = kept.size() == readCount;
    for (const auto &entry : added_) {
        if (seen.insert(entry.first).second)
            kept.push_back(entry);
        else
            unchanged = false;
    }
    added_.clear();
    std::vector<Span> spans;
    spans.reserve(kept.size());
    for (const auto &entry : kept)
        spans.push_back(entry.second);
    if (unchanged || rewriteLocked(spans))
        names_ = std::move(seen);
}

void RequestLog::replay(const std::function<bool(const std::string &request, gm20b::Digest &name)> &keep)
{
    std::vector<Span> read;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> l(lock_);
        read.swap(read_);
        generation = generation_;
    }
    std::vector<std::pair<gm20b::Digest, Span>> kept;
    std::set<gm20b::Digest> seen;
    std::string request;
    for (const Span &s : read) {
        gm20b::Digest name{};
        bool stale = false;
        const bool got = readReplaySpan(generation, s, request, stale);
        if (stale)
            break;
        if (got && keep(request, name) && seen.insert(name).second)
            kept.emplace_back(name, s);
    }
    request = std::string();
    finishReplay(generation, read.size(), kept, seen);
}

void RequestLog::replay(const std::function<bool(const std::string &request, gm20b::Digest &name, bool &full,
                                                 gm20b::Digest &primaryName)> &inspect,
                        const std::function<bool(const std::string &request, gm20b::Digest &name)> &run)
{
    std::vector<Span> read;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> l(lock_);
        read.swap(read_);
        generation = generation_;
    }
    std::vector<ReplayEntry> entries;
    entries.reserve(read.size());
    std::string request;
    for (const Span &s : read) {
        bool stale = false;
        const bool got = readReplaySpan(generation, s, request, stale);
        if (stale)
            break;
        ReplayEntry entry{};
        if (got)
            entry.valid = inspect(request, entry.name, entry.full, entry.primaryName);
        entries.push_back(entry);
    }
    const std::vector<size_t> order = planReplayOrder(entries);
    std::vector<std::pair<gm20b::Digest, Span>> kept;
    kept.reserve(order.size());
    std::set<gm20b::Digest> seen;
    for (const size_t idx : order) {
        gm20b::Digest name{};
        bool stale = false;
        const bool got = readReplaySpan(generation, read[idx], request, stale);
        if (stale)
            break;
        if (got && run(request, name) && seen.insert(name).second)
            kept.emplace_back(name, read[idx]);
    }
    request = std::string();
    finishReplay(generation, read.size(), kept, seen);
}

}  // namespace switch_compiler
