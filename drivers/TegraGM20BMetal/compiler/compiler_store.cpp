// SPDX-License-Identifier: MIT
// See compiler_store.h.
#include "compiler_store.h"
#include "../compute_slot.h"
#include "../program_pages.h"
#include "../cache_io.h"
#include "../store_key.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace switch_compiler {
namespace {

constexpr char kPrefix[] = "rec-";

void identityOf(uint64_t stack, const gm20b::Digest &rules, uint8_t identity[switch_seed_pack::kIdentityBytes])
{
    static_assert(switch_seed_pack::kIdentityBytes == 32, "the stack and 24 bytes of the rules' digest");
    memcpy(identity, &stack, sizeof stack);
    memcpy(identity + sizeof stack, rules.data(), switch_seed_pack::kIdentityBytes - sizeof stack);
}

// Every store directory under `root` but `ours`, with what a store writer leaves there. A process still mapping one of
// their files keeps reading it: unlinking never cuts a file short.
void removeOthers(const std::string &root, const std::string &ours)
{
    DIR *d = opendir(root.c_str());
    if (!d)
        return;
    std::vector<std::string> stale;
    while (const dirent *e = readdir(d)) {
        const std::string name = e->d_name;
        if (!name.compare(0, sizeof kPrefix - 1, kPrefix) && name != ours &&
            name.find_first_not_of("0123456789abcdef-", sizeof kPrefix - 1) == std::string::npos)
            stale.push_back(root + "/" + name);
    }
    closedir(d);
    for (const std::string &dir : stale) {
        for (const char *file : {"/store", "/store.new", "/store.new.new"})
            unlink((dir + file).c_str());
        rmdir(dir.c_str());
    }
}

}  // namespace

std::string storeDirectory(uint64_t stack, const gm20b::Digest &rules)
{
    char name[48];
    uint64_t r = 0;
    memcpy(&r, rules.data(), sizeof r);
    snprintf(name, sizeof name, "%s%016llx-%016llx", kPrefix, static_cast<unsigned long long>(stack),
             static_cast<unsigned long long>(r));
    return name;
}

bool Store::open(const std::string &root, uint64_t stack, const gm20b::Digest &rules, std::string &error)
{
    const std::string ours = storeDirectory(stack, rules), dir = root + "/" + ours;
    if ((mkdir(root.c_str(), 0755) && errno != EEXIST) || (mkdir(dir.c_str(), 0755) && errno != EEXIST))
        return error = "cannot make " + dir + ": " + strerror(errno), false;
    removeOthers(root, ours);
    identityOf(stack, rules, identity_);
    switch_seed_pack::currentBoot(boot_);
    const uint8_t *identity = identity_;
    path_ = dir + "/store";
    std::lock_guard<std::mutex> l(lock_);
    if (!writer_.open(path_, identity, kSlots, kDataBytes, error, boot_))
        return false;
    // Retired entries are reclaimed here, before this compiler registers the file
    if (!crowdedLocked()) {
        ++mappingGen_;
        return true;
    }
    writer_.close();
    std::string compacted;
    if (!switch_seed_pack::compactStore(path_, identity, kSlots, kDataBytes, compacted, UINT64_MAX, UINT32_MAX, boot_))
        unlink(path_.c_str());
    if (!writer_.open(path_, identity, kSlots, kDataBytes, error, boot_))
        return false;
    ++mappingGen_;
    return true;
}

bool Store::crowdedLocked() const
{
    return writer_.retired() * 4 > kSlots || writer_.dataUsed() > kDataBytes / 4 * 3 ||
           (writer_.used() + writer_.retired()) * 4 > kSlots * 3 - kSlots / 4;
}

bool Store::needsCompaction() const
{
    std::lock_guard<std::mutex> l(lock_);
    return writer_.base() != nullptr && crowdedLocked();
}

bool Store::find(const gm20b::Digest &name, std::string &bytes) const
{
    std::lock_guard<std::mutex> l(lock_);
    switch_seed_pack::Bytes found;
    if (!writer_.reader().find(name.data(), found))
        return false;
    bytes.assign(reinterpret_cast<const char *>(found.data), found.size);
    return true;
}

void Store::retire(const gm20b::Digest &name)
{
    std::lock_guard<std::mutex> l(lock_);
    if (writer_.retire(name.data()) && compacting_)
        delta_.push_back({true, false, name, {}});
}

bool Store::holdsLocked(const gm20b::Digest &name, const gm20b::CacheKey &key) const
{
    switch_seed_pack::Bytes found;
    if (!writer_.reader().find(name.data(), found))
        return false;
    const std::string_view view(reinterpret_cast<const char *>(found.data), found.size);
    gm20b::Reader r(view);
    uint32_t kind = 0;
    return gm20b::readEntryHead(view, r, key, kind);
}

// Every candidate is read before a free one is chosen: makeRoom keeps the newest entries and retire steps one over, so
// a content's entry can sit past a free candidate, where clients still find it (Completion::storedEntry)
bool Store::findViewLocked(const gm20b::Digest &name, const gm20b::CacheKey &key, std::string_view &bytes,
                           gm20b::Digest &at) const
{
    bool free = false;
    for (uint32_t k = 0; k < gm20b::kStoreCandidates; ++k) {
        const gm20b::Digest candidate = gm20b::candidateName(name, k);
        switch_seed_pack::Bytes found;
        if (!writer_.reader().find(candidate.data(), found)) {
            if (!free)
                at = candidate;
            free = true;
            continue;
        }
        const std::string_view view(reinterpret_cast<const char *>(found.data), found.size);
        gm20b::Reader r(view);
        uint32_t kind = 0;
        if (gm20b::readEntryHead(view, r, key, kind)) {
            bytes = view;
            at = candidate;
            return true;
        }
        if (!free)
            at = candidate;
    }
    bytes = {};
    return false;
}

bool Store::find(const gm20b::Digest &name, const gm20b::CacheKey &key, std::string &bytes, gm20b::Digest &at) const
{
    std::lock_guard<std::mutex> l(lock_);
    std::string_view view;
    if (!findViewLocked(name, key, view, at)) {
        bytes.clear();
        return false;
    }
    bytes.assign(view.data(), view.size());
    return true;
}

void Store::retire(const gm20b::Digest &name, const gm20b::CacheKey &key)
{
    std::lock_guard<std::mutex> l(lock_);
    if (holdsLocked(name, key) && writer_.retire(name.data()) && compacting_)
        delta_.push_back({true, false, name, {}});
}

Store::Put Store::put(const gm20b::Digest &name, const std::string &entry, uint64_t *writtenGen)
{
    std::lock_guard<std::mutex> l(lock_);
    if (entry.size() > UINT32_MAX)
        return Put::Failed;
    switch (writer_.put(name.data(), reinterpret_cast<const uint8_t *>(entry.data()), uint32_t(entry.size()), true)) {
    case switch_seed_pack::StoreWriter::Put::Added:
        if (writtenGen && mappingGen_ > *writtenGen)
            *writtenGen = mappingGen_;
        if (compacting_)
            delta_.push_back({false, true, name, entry});
        return Put::Added;
    case switch_seed_pack::StoreWriter::Put::Full:
        return Put::Full;
    default:
        return Put::Failed;
    }
}

Store::Put Store::put(const gm20b::Digest &name, const gm20b::CacheKey &key, const std::string &entry,
                      gm20b::Digest &at, const std::function<bool(const std::string &held)> &keep, uint64_t *writtenGen)
{
    std::lock_guard<std::mutex> l(lock_);
    if (entry.size() > UINT32_MAX)
        return Put::Failed;
    std::string_view held;
    if (findViewLocked(name, key, held, at) && keep && keep(std::string(held))) {
        if (writtenGen && mappingGen_ > *writtenGen)
            *writtenGen = mappingGen_;
        return Put::Kept;
    }
    switch (writer_.put(at.data(), reinterpret_cast<const uint8_t *>(entry.data()), uint32_t(entry.size()), true)) {
    case switch_seed_pack::StoreWriter::Put::Added:
        if (writtenGen && mappingGen_ > *writtenGen)
            *writtenGen = mappingGen_;
        if (compacting_)
            delta_.push_back({false, true, at, entry});
        return Put::Added;
    case switch_seed_pack::StoreWriter::Put::Full:
        return Put::Full;
    default:
        return Put::Failed;
    }
}

// The slots a record's or a kernel's entry holds, as the client lays each out to place it (completed.cpp, compute.cpp)
static std::vector<std::vector<uint8_t>> entrySlots(const gm20b::CacheKey &key, const std::string &entry)
{
    std::vector<std::vector<uint8_t>> slots;
    std::string refusal;
    gm20b::RuntimeRecord record;
    if (gm20b::decodeEntry(entry, key, record, refusal) == gm20b::RecordCache::Found::Record) {
        for (const gm20b::CapturedProgram *program : gm20b::slotPrograms(record)) {
            gm20b::PackProgram info;
            if (!program->image.empty())
                slots.push_back(gm20b::programSlot(*program, info));
        }
        return slots;
    }
    gm20b::ComputeRecord kernel;
    if (gm20b::decodeKernelEntry(entry, key, kernel, refusal) == gm20b::RecordCache::Found::Record)
        slots.push_back(gm20b::computeSlot(kernel));
    return slots;
}

Store::Put Store::putProgramSlots(const gm20b::CacheKey &key, const std::string &entry, uint64_t *writtenGen)
{
    for (std::vector<uint8_t> &slot : entrySlots(key, entry)) {
        if (slot.size() < gm20b::kProgramSlotPage)
            continue;
        const gm20b::Digest name = gm20b::programSlotName(slot.data(), slot.size());
        slot.resize(gm20b::programSlotEntryBytes(slot.size()));
        std::lock_guard<std::mutex> l(lock_);
        const auto put = writer_.put(name.data(), slot.data(), uint32_t(slot.size()));
        if (put == switch_seed_pack::StoreWriter::Put::Full)
            return Put::Full;
        if (writtenGen && mappingGen_ > *writtenGen)
            *writtenGen = mappingGen_;
        if (put == switch_seed_pack::StoreWriter::Put::Added && compacting_)
            delta_.push_back(
                {false, false, name, std::string(reinterpret_cast<const char *>(slot.data()), slot.size())});
    }
    return Put::Added;
}

bool Store::compactShadowLocked(uint64_t keepBytes, uint32_t keepEntries, std::string &error)
{
    {
        std::lock_guard<std::mutex> l(lock_);
        if (!writer_.base())
            return error = "store not open", false;
        compacting_ = true;
        delta_.clear();
    }
    const std::string shadowPath = path_ + ".new";
    switch_seed_pack::StoreWriter shadow;
    if (!switch_seed_pack::buildCompactedShadow(writer_, shadowPath, identity_, kSlots, kDataBytes, shadow, error,
                                                keepBytes, keepEntries, boot_)) {
        std::lock_guard<std::mutex> l(lock_);
        compacting_ = false;
        delta_.clear();
        return false;
    }
    bool replayed = false;
    {
        std::lock_guard<std::mutex> l(lock_);
        for (const Delta &d : delta_) {
            if (d.retire) {
                shadow.retire(d.name.data());
            } else if (shadow.put(d.name.data(), reinterpret_cast<const uint8_t *>(d.bytes.data()),
                                  uint32_t(d.bytes.size()), d.replace) == switch_seed_pack::StoreWriter::Put::Full) {
                break;
            }
            replayed = true;
        }
        if (rename(shadowPath.c_str(), path_.c_str())) {
            error = "cannot replace " + path_ + ": " + strerror(errno);
            compacting_ = false;
            delta_.clear();
            shadow.close();
            unlink(shadowPath.c_str());
            return false;
        }
        writer_.swap(shadow);
        ++mappingGen_;
        compacting_ = false;
        delta_.clear();
    }
    shadow.close();
    if (replayed) {
        switch_seed_pack::StoreWriter::Pending pending;
        bool needSync = false;
        {
            std::lock_guard<std::mutex> l(lock_);
            needSync = writer_.pending(pending);
        }
        if (needSync && writer_.sync(pending)) {
            {
                std::lock_guard<std::mutex> l(lock_);
                writer_.markDurable(pending);
            }
            writer_.syncMark();
        }
    }
    return true;
}

bool Store::makeRoom(std::string &error)
{
    std::lock_guard<std::mutex> p(persistLock_);
    if (compactShadowLocked(kDataBytes / 2, kSlots / 4, error))
        return true;
    const std::string rebuildError = error;
    const std::string freshPath = path_ + ".new";
    switch_seed_pack::StoreWriter fresh;
    if (fresh.openFresh(freshPath, identity_, kSlots, kDataBytes, error, boot_)) {
        {
            std::lock_guard<std::mutex> l(lock_);
            if (!rename(freshPath.c_str(), path_.c_str())) {
                writer_.swap(fresh);
                ++mappingGen_;
                error = "the full store could not be written again (" + rebuildError + "): made anew";
                goto done;
            }
        }
        fresh.close();
        unlink(freshPath.c_str());
    }
    {
        std::lock_guard<std::mutex> l(lock_);
        writer_.close();
        unlink(path_.c_str());
        error = "the full store could not be written again (" + rebuildError + "): made anew";
        if (!writer_.open(path_, identity_, kSlots, kDataBytes, error, boot_))
            return false;
        ++mappingGen_;
        return true;
    }
done:
    fresh.close();
    return true;
}

bool Store::compactIfCrowded(bool &compacted, std::string &error)
{
    compacted = false;
    std::lock_guard<std::mutex> p(persistLock_);
    {
        std::lock_guard<std::mutex> l(lock_);
        if (!writer_.base() || !crowdedLocked())
            return true;
    }
    if (!compactShadowLocked(kDataBytes / 2, kSlots / 2, error))
        return false;
    compacted = true;
    return true;
}

bool Store::persist()
{
    std::lock_guard<std::mutex> p(persistLock_);
    switch_seed_pack::StoreWriter::Pending pending;
    {
        std::lock_guard<std::mutex> l(lock_);
        if (!writer_.pending(pending))
            return true;
    }
    if (!writer_.sync(pending))
        return false;
    {
        std::lock_guard<std::mutex> l(lock_);
        writer_.markDurable(pending);
    }
    return writer_.syncMark();
}

}  // namespace switch_compiler
