// SPDX-License-Identifier: MIT
#include "lock.h"
#include "resource_set.h"
#include "encode_profile.h"
#include "TegraGM20BJobABI.h"

#include <IOKit/IOReturn.h>
#include <mach/kern_return.h>
#include <os/log.h>
#include <algorithm>
#include <cstdio>

namespace gm20b {
namespace {
os_log_t setLog()
{
    static os_log_t log = os_log_create("com.brunostjohn.switch.TegraGM20BMetal", "gm20b");
    return log;
}

const char *refusedWhy(uint32_t reason)
{
    switch (reason) {
    case TegraGM20BSetRefusedReserved:
        return "its reserved word is not zero";
    case TegraGM20BSetRefusedAccess:
        return "its access is neither read nor write";
    case TegraGM20BSetRefusedGone:
        return "the connection holds no such BO";
    default:
        return "no reason given";
    }
}

bool byHandle(const TegraGM20BAbiSurfaceUse &a, const TegraGM20BAbiSurfaceUse &b)
{
    return a.handle < b.handle;
}

// One record per BO, by handle, with the accesses of every member of it OR'd: an arena's view aliases are members of its
// handle at other VAs
void registration(const std::vector<SetMember> &members, std::vector<TegraGM20BAbiSurfaceUse> &uses)
{
    uses.clear();
    for (const SetMember &m : members)
        uses.push_back({m.handle, m.access, 0});
    std::sort(uses.begin(), uses.end(), byHandle);
    size_t unique = 0;
    for (size_t i = 0; i < uses.size(); ++i) {
        if (unique && uses[unique - 1].handle == uses[i].handle)
            uses[unique - 1].access |= uses[i].access;
        else
            uses[unique++] = uses[i];
    }
    uses.resize(unique);
}

// What the kernel answered for `handle`'s record in a registration: 0 when it kept the BO out
uint32_t registered(const std::vector<TegraGM20BAbiSurfaceUse> &uses, uint64_t handle)
{
    const auto at = std::lower_bound(uses.begin(), uses.end(), TegraGM20BAbiSurfaceUse{handle, 0, 0}, byHandle);
    return at != uses.end() && at->handle == handle ? at->access : 0;
}
}  // namespace

const SetMember *SetView::findSlow(uint64_t va, uint64_t bytes) const
{
    const auto after = std::upper_bound(members.begin(), members.end(), va, [](uint64_t at, const SetMember &m) {
        return at < m.va;
    });
    if (after == members.begin())
        return nullptr;
    const auto it = std::prev(after);
    const SetMember &m = *it;
    if (va - m.va < m.bytes && bytes <= m.bytes - (va - m.va)) {
        const uint32_t idx = uint32_t(it - members.begin());
        if (findHint_[0] != idx) {
            findHint_[1] = findHint_[0];
            findHint_[0] = idx;
        }
        return &m;
    }
    return nullptr;
}

const SetMember *SetView::findHandle(uint64_t handle) const
{
    for (const SetMember &m : members)
        if (m.handle == handle)
            return &m;
    return nullptr;
}

uint32_t SetView::handleAccess(uint64_t handle) const
{
    uint32_t access = 0;
    for (const SetMember &m : members)
        if (m.handle == handle)
            access |= m.access;
    return access;
}

bool SetView::UseCache::matches(uint32_t ch, uint32_t setId, bool isAdmitted, const TegraGM20BAbiSurfaceUse *items,
                                uint32_t count) const
{
    if (!valid || channel != ch || set != setId || admitted != isAdmitted || uses.size() != count)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (uses[i].handle != items[i].handle || uses[i].access != items[i].access ||
            uses[i].reserved != items[i].reserved)
            return false;
    return true;
}

void SetView::UseCache::save(uint32_t ch, uint32_t setId, bool isAdmitted, const TegraGM20BAbiSurfaceUse *items,
                             uint32_t count)
{
    channel = ch;
    set = setId;
    admitted = isAdmitted;
    uses.assign(items, items + count);
    valid = true;
}

// A registration by syncLock_'s owner, lock_ held through `l`: at its end, one more round for what joined during it
class ResourceSet::SyncGuard {
public:
    SyncGuard(ResourceSet &set, std::unique_lock<gm20b::UnfairMutex> &own, std::unique_lock<gm20b::Mutex> &l, Kernel &k)
        : set_(set), own_(own), l_(l), k_(k)
    {
        set_.syncing_ = true;
    }

    ~SyncGuard()
    {
        set_.foldLocked(l_, k_);
        set_.syncing_ = false;
        set_.leftDuringSync_.clear();
        // Unlock syncLock_ before lock_ so a joiner that acquires lock_ after foldLocked() cannot miss this owner's
        // fold and still fail syncLock_.try_lock().
        own_.unlock();
    }

    SyncGuard(const SyncGuard &) = delete;
    SyncGuard &operator=(const SyncGuard &) = delete;

private:
    ResourceSet &set_;
    std::unique_lock<gm20b::UnfairMutex> &own_;
    std::unique_lock<gm20b::Mutex> &l_;
    Kernel &k_;
};

// Candidates of another owner's registration, until its last round: in no kernel set yet, so a job that records a use of
// one names it (a job names the set meanwhile, view.joining); an `always` one, which jobs write without recording a use
// (a zcull slot, the draw-time marks), every job names (view's outside). Each is made before its caller hands it out,
// an always one at a command buffer's begin, before its first job, so no admitted command buffer's uses grow
void ResourceSet::joinLocked(const Candidate *first, const Candidate *last, bool always)
{
    for (const Candidate *c = first; c != last; ++c) {
        if (std::any_of(members_.begin(), members_.end(), [&](const SetMember &m) {
                return m.handle == c->bo->handle;
            }))
            continue;
        insertInto(joined_, *c->bo, c->access, always);
    }
    version_.fetch_add(1, std::memory_order_release);
}

// One round, no more, for what joined or left during the owner's registration: what arrives during this round stays
// every job's use (or the kernel's ended generation, for a free) until the next registration, so a stream of arrivals
// never holds the owner
void ResourceSet::foldLocked(std::unique_lock<gm20b::Mutex> &l, Kernel &k)
{
    if (joined_.empty() && !leftPending_)
        return;
    leftPending_ = false;
    const std::vector<SetMember> taking = joined_;
    std::vector<SetMember> trial = members_;
    appendExcludedLocked(trial);
    for (const SetMember &m : taking)
        insertMemberInto(trial, m);
    syncLocked(l, k, trial, "for members that joined a registration");
    for (const SetMember &m : taking) {
        const auto same = [&](const SetMember &e) {
            return e.handle == m.handle && e.va == m.va;
        };
        // leaving() takes a freed one out of joined_
        const auto at = std::find_if(joined_.begin(), joined_.end(), same);
        if (at == joined_.end())
            continue;
        joined_.erase(at);
        if (std::any_of(members_.begin(), members_.end(), same))
            continue;
        // not taken in (refused, or no set made): an always one stays every job's use, as add() told its caller
        if (m.always) {
            excluded_.erase(std::remove_if(excluded_.begin(), excluded_.end(), same), excluded_.end());
            insertMemberInto(outside_, m);
        }
    }
    version_.fetch_add(1, std::memory_order_release);
}

void ResourceSet::insertMemberInto(std::vector<SetMember> &list, const SetMember &member)
{
    for (SetMember &m : list)
        if (m.handle == member.handle && m.va == member.va) {
            m.access |= member.access;
            m.always = m.always || member.always;
            return;
        }
    list.insert(std::upper_bound(list.begin(), list.end(), member,
                                 [](const SetMember &a, const SetMember &b) {
                                     return a.va < b.va;
                                 }),
                member);
}

void ResourceSet::insertInto(std::vector<SetMember> &list, const Bo &bo, uint32_t access, bool always)
{
    const uint64_t va = bo.vaBase ? bo.vaBase : bo.va;
    insertMemberInto(list, {bo.handle, va, bo.bytes, access, always});
}

void ResourceSet::appendExcludedLocked(std::vector<SetMember> &trial) const
{
    for (const SetMember &m : excluded_)
        insertMemberInto(trial, m);
    for (const SetMember &m : outside_)
        insertMemberInto(trial, m);
}

bool ResourceSet::eraseLocked(uint64_t handle)
{
    const auto gone = [&](const SetMember &m) {
        return m.handle == handle;
    };
    const size_t before = members_.size() + outside_.size() + excluded_.size() + joined_.size();
    members_.erase(std::remove_if(members_.begin(), members_.end(), gone), members_.end());
    outside_.erase(std::remove_if(outside_.begin(), outside_.end(), gone), outside_.end());
    excluded_.erase(std::remove_if(excluded_.begin(), excluded_.end(), gone), excluded_.end());
    joined_.erase(std::remove_if(joined_.begin(), joined_.end(), gone), joined_.end());
    pendingHostWrites_.erase(std::remove(pendingHostWrites_.begin(), pendingHostWrites_.end(), handle),
                             pendingHostWrites_.end());
    return members_.size() + outside_.size() + excluded_.size() + joined_.size() != before;
}

void ResourceSet::noteHostWrite(uint64_t handle)
{
    if (!handle)
        return;
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (std::find(pendingHostWrites_.begin(), pendingHostWrites_.end(), handle) == pendingHostWrites_.end())
        pendingHostWrites_.push_back(handle);
}

// A refused registration: refusal_ and one error line say which member the kernel named and why, and that member leaves
// the list with every record of its BO (a use of the jobs that touch it from now on). True: it named one.
bool ResourceSet::refusedLocked(const std::vector<TegraGM20BAbiSurfaceUse> &uses, std::vector<SetMember> &trial,
                                const char *when, bool again)
{
    refusals_.fetch_add(1, std::memory_order_relaxed);
    const auto named = std::find_if(uses.begin(), uses.end(), [](const TegraGM20BAbiSurfaceUse &u) {
        return u.reserved != 0;
    });
    char line[256];
    if (named == uses.end())
        snprintf(line, sizeof line, "the kernel refused resource set %u (%zu members) %s and named no member", set_,
                 uses.size(), when);
    else
        snprintf(line, sizeof line, "the kernel refused resource set %u's member %zu of %zu %s (BO %llu: %s)", set_,
                 size_t(named - uses.begin()), uses.size(), when, (unsigned long long)named->handle,
                 refusedWhy(named->reserved));
    refusal_ = lastRefusal_ = line;
    os_log_error(setLog(), "SwitchMetal: %{public}s; %{public}s", line,
                 again                 ? "the set was not made"
                 : named == uses.end() ? "made anew"
                                       : "made again without it");
    if (named == uses.end())
        return false;
    const uint64_t handle = named->handle;
    const auto match = [&](const SetMember &m) {
        return m.handle == handle;
    };
    trial.erase(std::remove_if(trial.begin(), trial.end(), match), trial.end());
    excluded_.erase(std::remove_if(excluded_.begin(), excluded_.end(), match), excluded_.end());
    outside_.erase(std::remove_if(outside_.begin(), outside_.end(), match), outside_.end());
    pendingHostWrites_.erase(std::remove(pendingHostWrites_.begin(), pendingHostWrites_.end(), handle),
                             pendingHostWrites_.end());
    const size_t before = members_.size();
    members_.erase(std::remove_if(members_.begin(), members_.end(), match), members_.end());
    if (members_.size() != before) {
        removals_ += uint32_t(before - members_.size());
        version_.fetch_add(1, std::memory_order_release);
    }
    return true;
}

// Every member out, as uses of the jobs that touch them (always ones of every job): a set the kernel holds under no id
// names nothing.
void ResourceSet::leaveAllLocked(const std::vector<SetMember> &trial)
{
    for (const SetMember &m : trial) {
        if (!m.always)
            continue;
        if (std::find(leftDuringSync_.begin(), leftDuringSync_.end(), m.handle) != leftDuringSync_.end())
            continue;
        const bool already = std::any_of(outside_.begin(), outside_.end(), [&](const SetMember &o) {
            return o.handle == m.handle && o.va == m.va;
        });
        if (!already)
            outside_.push_back(m);
    }
    removals_ += uint32_t(members_.size());
    members_.clear();
    version_.fetch_add(1, std::memory_order_release);
}

// lock_ held and syncing_ owned: makes the kernel set with `trial` while dropping lock_ across ResourceSetCreate and
// ResourceSetRelease. Uncommitted candidates stay out of members_ until the kernel accepts them so concurrent view()
// never omits an unregistered BO from job uses.
bool ResourceSet::syncLocked(std::unique_lock<gm20b::Mutex> &l, Kernel &k, std::vector<SetMember> &trial,
                             const char *when)
{
    const auto pruneLeft = [&](std::vector<SetMember> &list) {
        if (leftDuringSync_.empty())
            return;
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const SetMember &m) {
                                      return std::find(leftDuringSync_.begin(), leftDuringSync_.end(), m.handle) !=
                                             leftDuringSync_.end();
                                  }),
                   list.end());
    };
    const auto clearEmpty = [&] {
        if (!members_.empty())
            removals_ += uint32_t(members_.size());
        members_.clear();
        excluded_.clear();
        outside_.clear();
        refusal_.clear();
        generation_ = 0;
        mirror_ = nullptr;
        version_.fetch_add(1, std::memory_order_release);
        if (const uint32_t oldSet = set_) {
            set_ = 0;
            l.unlock();
            k.releaseSet(oldSet);
            l.lock();
        }
    };
    pruneLeft(trial);
    if (trial.empty()) {
        clearEmpty();
        return true;
    }
    std::vector<TegraGM20BAbiSurfaceUse> uses;
    uses.reserve(trial.size());
    bool again = false;
    for (;;) {
        registration(trial, uses);
        uint32_t set = set_, generation = 0;
        const volatile uint32_t *mirror = nullptr;
        leftDuringSync_.clear();
        l.unlock();
        const int kr = k.resourceSet(uses, set, generation, mirror);
        l.lock();
        if (kr == KERN_SUCCESS) {
            std::vector<SetMember> kept;
            kept.reserve(trial.size());
            std::vector<SetMember> nextExcluded;
            std::vector<SetMember> nextOutside;
            uint32_t droppedExisting = 0;
            bool readmittedHostWrite = false;
            bool leftRegistered = false;
            for (const SetMember &m : trial) {
                if (std::find(leftDuringSync_.begin(), leftDuringSync_.end(), m.handle) != leftDuringSync_.end()) {
                    if (registered(uses, m.handle))
                        leftRegistered = true;
                    continue;
                }
                if (registered(uses, m.handle)) {
                    if (!pendingHostWrites_.empty()) {
                        const auto hw = std::find(pendingHostWrites_.begin(), pendingHostWrites_.end(), m.handle);
                        if (hw != pendingHostWrites_.end()) {
                            pendingHostWrites_.erase(hw);
                            readmittedHostWrite = true;
                        }
                    }
                    kept.push_back(m);
                    continue;
                }
                const bool existed = std::any_of(members_.begin(), members_.end(), [&](const SetMember &e) {
                    return e.handle == m.handle && e.va == m.va;
                });
                if (existed)
                    ++droppedExisting;
                if (m.always) {
                    const bool wasOutside = std::any_of(outside_.begin(), outside_.end(), [&](const SetMember &o) {
                        return o.handle == m.handle && o.va == m.va;
                    });
                    if (!wasOutside)
                        os_log_error(
                            setLog(),
                            "SwitchMetal: the kernel keeps BO %llu (%llu KiB at 0x%llx), which every job uses, "
                            "out of resource set %u: a use of every job from now on",
                            (unsigned long long)m.handle, (unsigned long long)(m.bytes >> 10), (unsigned long long)m.va,
                            set);
                    insertMemberInto(nextOutside, m);
                } else {
                    insertMemberInto(nextExcluded, m);
                }
            }
            removals_ += droppedExisting;
            members_.swap(kept);
            excluded_.swap(nextExcluded);
            outside_.swap(nextOutside);
            set_ = set;
            generation_ = generation;
            mirror_ = mirror;
            version_.fetch_add(1, std::memory_order_release);
            if (readmittedHostWrite)
                hostWriteGen_.fetch_add(1, std::memory_order_release);
            if (again)
                rebuilds_.fetch_add(1, std::memory_order_relaxed);
            refusal_.clear();
            if (leftRegistered) {
                pruneLeft(trial);
                if (trial.empty()) {
                    clearEmpty();
                    return true;
                }
                continue;
            }
            if (members_.empty() && excluded_.empty() && outside_.empty())
                clearEmpty();
            return true;
        }
        if (kr != kIOReturnBadArgument) {
            refusal_ = "the resource set was not made " + std::string(when) + " (" + k.error() + ")";
            os_log_error(setLog(), "SwitchMetal: %{public}s", refusal_.c_str());
            break;
        }
        const auto named = std::find_if(uses.begin(), uses.end(), [](const TegraGM20BAbiSurfaceUse &u) {
            return u.reserved != 0;
        });
        if (named != uses.end() &&
            std::find(leftDuringSync_.begin(), leftDuringSync_.end(), named->handle) != leftDuringSync_.end()) {
            pruneLeft(trial);
            if (trial.empty()) {
                clearEmpty();
                return true;
            }
            continue;
        }
        const bool wasNamed = refusedLocked(uses, trial, when, again);
        if (again || (!wasNamed && !set_))
            break;
        if (!wasNamed) {
            const uint32_t oldSet = set_;
            set_ = 0;
            l.unlock();
            k.releaseSet(oldSet);
            l.lock();
        }
        pruneLeft(trial);
        if (trial.empty()) {
            clearEmpty();
            return true;
        }
        again = true;
    }
    if (!set_)
        leaveAllLocked(trial);
    return false;
}

bool ResourceSet::add(Kernel &k, std::initializer_list<Candidate> candidates, bool always)
{
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_, std::try_to_lock);
    std::unique_lock<gm20b::Mutex> l(lock_);
    if (!own.owns_lock() && !set_) {
        // no set for a job to name: what joined would be an unnamed job's use when the registration makes it a member
        l.unlock();
        own.lock();
        l.lock();
    }
    if (!own.owns_lock()) {
        joinLocked(candidates.begin(), candidates.end(), always);
        l.unlock();
        // the owner may have ended before the join: then its last round is this thread's
        if (!own.try_lock())
            return true;
        l.lock();
        SyncGuard guard(*this, own, l, k);
        return true;
    }
    SyncGuard guard(*this, own, l, k);
    return addSyncLocked(l, k, candidates.begin(), candidates.end(), always, "for a new member");
}

bool ResourceSet::addAlias(Kernel &k, const Bo &bo, uint32_t access)
{
    if (bo.handle) {
        std::lock_guard<gm20b::Mutex> l(lock_);
        if (set_ && !syncing_) {
            uint32_t haveAccess = 0;
            bool found = false;
            for (const SetMember &m : members_)
                if (m.handle == bo.handle) {
                    found = true;
                    haveAccess |= m.access;
                }
            if (found && (haveAccess & access) == access) {
                insertInto(members_, bo, access, false);
                version_.fetch_add(1, std::memory_order_release);
                return true;
            }
        }
        const bool inMembersOrJoined = std::any_of(members_.begin(), members_.end(),
                                                   [&](const SetMember &m) {
                                                       return m.handle == bo.handle;
                                                   }) ||
                                       std::any_of(joined_.begin(), joined_.end(), [&](const SetMember &m) {
                                           return m.handle == bo.handle;
                                       });
        if (!inMembersOrJoined && std::any_of(pending_.begin(), pending_.end(), [&](const std::pair<Bo, uint32_t> &p) {
                return p.first.handle == bo.handle;
            })) {
            pending_.push_back({bo, access});
            hasPending_.store(true, std::memory_order_release);
            return true;
        }
    }
    return add(k, bo, access);
}

void ResourceSet::addLater(const Candidate *first, const Candidate *last)
{
    if (first == last)
        return;
    std::lock_guard<gm20b::Mutex> l(lock_);
    for (const Candidate *c = first; c != last; ++c)
        pending_.push_back({*c->bo, c->access});
    hasPending_.store(true, std::memory_order_release);
}

void ResourceSet::addLater(std::initializer_list<Candidate> candidates)
{
    addLater(candidates.begin(), candidates.end());
}

void ResourceSet::addPending(Kernel &k)
{
    if (!hasPending_.load(std::memory_order_acquire))
        return;
    // another's registration: they stay named per job by address, for the next begin
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_, std::try_to_lock);
    if (!own.owns_lock())
        return;
    std::unique_lock<gm20b::Mutex> l(lock_);
    std::vector<std::pair<Bo, uint32_t>> batch;
    batch.swap(pending_);
    hasPending_.store(false, std::memory_order_relaxed);
    if (batch.empty())
        return;
    std::vector<Candidate> candidates;
    candidates.reserve(batch.size());
    for (const auto &[bo, access] : batch)
        candidates.push_back({&bo, access});
    SyncGuard guard(*this, own, l, k);
    addSyncLocked(l, k, candidates.data(), candidates.data() + candidates.size(), false, "for an unparked member");
}

// A BO that leaves before the next begin is not added then
void ResourceSet::dropPendingLocked(uint64_t handle)
{
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [handle](const std::pair<Bo, uint32_t> &p) {
                                      return p.first.handle == handle;
                                  }),
                   pending_.end());
    if (pending_.empty())
        hasPending_.store(false, std::memory_order_relaxed);
}

bool ResourceSet::addSyncLocked(std::unique_lock<gm20b::Mutex> &l, Kernel &k, const Candidate *first,
                                const Candidate *last, bool always, const char *when)
{
    std::vector<uint64_t> joining;
    for (const Candidate *c = first; c != last; ++c)
        if (std::none_of(members_.begin(), members_.end(), [&](const SetMember &m) {
                return m.handle == c->bo->handle;
            }))
            joining.push_back(c->bo->handle);
    std::vector<SetMember> trial = members_;
    appendExcludedLocked(trial);
    for (const Candidate *c = first; c != last; ++c)
        insertInto(trial, *c->bo, c->access, always);
    if (!syncLocked(l, k, trial, when)) {
        if (set_) {
            // A candidate of a BO that was a member already (an arena's view alias) stays: the kernel's set still
            // holds that BO, at every VA, until a free or a refusal takes it out.
            bool keptAlias = false;
            for (const Candidate *c = first; c != last; ++c) {
                if (std::find(joining.begin(), joining.end(), c->bo->handle) != joining.end())
                    continue;
                if (std::none_of(members_.begin(), members_.end(), [&](const SetMember &m) {
                        return m.handle == c->bo->handle;
                    }))
                    continue;
                insertInto(members_, *c->bo, c->access, always);
                keptAlias = true;
            }
            if (keptAlias)
                version_.fetch_add(1, std::memory_order_release);
        }
        return false;
    }
    for (const Candidate *c = first; c != last; ++c)
        if (std::none_of(members_.begin(), members_.end(), [&](const SetMember &m) {
                return m.handle == c->bo->handle;
            }))
            return false;
    return true;
}

void ResourceSet::promote(Kernel &k, uint64_t handle)
{
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_);
    std::unique_lock<gm20b::Mutex> l(lock_);
    bool changed = false;
    std::vector<SetMember> trial = members_;
    appendExcludedLocked(trial);
    for (SetMember &m : trial)
        if (m.handle == handle && !(m.access & TegraGM20BSurfaceWrite)) {
            m.access |= TegraGM20BSurfaceWrite;
            changed = true;
        }
    if (!changed)
        return;
    for (SetMember &m : excluded_)
        if (m.handle == handle)
            m.access |= TegraGM20BSurfaceWrite;
    for (SetMember &m : outside_)
        if (m.handle == handle)
            m.access |= TegraGM20BSurfaceWrite;
    SyncGuard guard(*this, own, l, k);
    syncLocked(l, k, trial, "for a written member");
}

void ResourceSet::remove(Kernel &k, const std::vector<uint64_t> &handles)
{
    if (handles.empty())
        return;
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_);
    std::unique_lock<gm20b::Mutex> l(lock_);
    bool changed = false;
    for (uint64_t handle : handles) {
        dropPendingLocked(handle);
        if (eraseLocked(handle)) {
            ++removals_;
            changed = true;
        }
    }
    if (!changed)
        return;
    version_.fetch_add(1, std::memory_order_release);
    SyncGuard guard(*this, own, l, k);
    if (members_.empty()) {
        if (const uint32_t oldSet = set_) {
            set_ = 0;
            generation_ = 0;
            mirror_ = nullptr;
            l.unlock();
            k.releaseSet(oldSet);
            l.lock();
        }
        return;
    }
    std::vector<SetMember> trial = members_;
    syncLocked(l, k, trial, "before parking");
}

bool ResourceSet::leaving(uint64_t handle)
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (syncing_)
        leftDuringSync_.push_back(handle);
    dropPendingLocked(handle);
    if (!eraseLocked(handle))
        return false;
    ++removals_;
    version_.fetch_add(1, std::memory_order_release);
    return true;
}

// Another owner's registration in flight takes the member out (leaving() listed it in leftDuringSync_); one not yet
// registering, or past its last round, is asked for a round. Should it have passed that too, the kernel has taken the
// freed member out itself and ended the generation, which the next job's renew answers.
void ResourceSet::left(Kernel &k)
{
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_, std::try_to_lock);
    std::unique_lock<gm20b::Mutex> l(lock_);
    if (!own.owns_lock()) {
        if (syncing_)
            return;
        leftPending_ = true;
        l.unlock();
        if (!own.try_lock())
            return;
        l.lock();
        SyncGuard guard(*this, own, l, k);
        return;
    }
    if (members_.empty() && excluded_.empty() && outside_.empty() && joined_.empty()) {
        if (const uint32_t oldSet = set_) {
            SyncGuard guard(*this, own, l, k);
            set_ = 0;
            generation_ = 0;
            mirror_ = nullptr;
            version_.fetch_add(1, std::memory_order_release);
            l.unlock();
            k.releaseSet(oldSet);
            l.lock();
        }
        return;
    }
    leftPending_ = false;
    SyncGuard guard(*this, own, l, k);
    std::vector<SetMember> trial = members_;
    appendExcludedLocked(trial);
    syncLocked(l, k, trial, "after a member's free");
}

ResourceSet::Renewal ResourceSet::renew(Kernel &k, uint32_t generation)
{
    std::unique_lock<gm20b::UnfairMutex> own(syncLock_);
    std::unique_lock<gm20b::Mutex> l(lock_);
    if (generation != generation_)
        return Renewal::renewed;
    if (!mirror_ || __atomic_load_n(mirror_, __ATOMIC_ACQUIRE) == generation_)
        return Renewal::current;
    SyncGuard guard(*this, own, l, k);
    std::vector<SetMember> trial = members_;
    appendExcludedLocked(trial);
    return syncLocked(l, k, trial, "for an ended generation") ? Renewal::renewed : Renewal::refused;
}

void ResourceSet::view(SetView &v) const
{
    if (v.version == version_.load(std::memory_order_acquire))
        return;
    SWITCH_METAL_ENCODE_LOCK(l, lock_);
    v.set = members_.empty() ? 0 : set_;
    v.generation = generation_;
    v.removals = removals_;
    v.members = members_;
    v.outside = outside_;
    for (const SetMember &m : joined_)
        if (m.always)
            v.outside.push_back(m);
    v.joining = !joined_.empty();
    v.version = version_.load(std::memory_order_relaxed);
}

std::string ResourceSet::refusal() const
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    return refusal_;
}

std::string ResourceSet::lastRefusal() const
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    return lastRefusal_;
}

namespace {
const SetMember *memberForUse(const SetView &view, const TegraGM20BAbiSurfaceUse &use)
{
    if (use.access & TegraGM20BSurfaceGpuAddress) {
        const uint64_t bytes = (use.access & TegraGM20BSurfaceRange) && use.reserved ? uint64_t(use.reserved) : 1u;
        return view.find(use.handle, bytes);
    }
    return view.findHandle(use.handle);
}

void appendUse(SurfaceList &list, const TegraGM20BAbiSurfaceUse &use)
{
    if (use.access & TegraGM20BSurfaceGpuAddress) {
        const uint64_t bytes = (use.access & TegraGM20BSurfaceRange) && use.reserved ? uint64_t(use.reserved) : 1u;
        const uint32_t meta =
            use.access & ~(TegraGM20BSurfaceGpuAddress | TegraGM20BSurfaceRead | TegraGM20BSurfaceWrite);
        list.addAddress(use.handle, bytes, (use.access & TegraGM20BSurfaceWrite) != 0, meta);
    } else {
        list.addAccess(use.handle, use.access);
    }
}
}  // namespace

bool submitInSet(Kernel &k, ResourceSet &set, SetView &view, bool named, KernelJob job, uint32_t &seqno, int *result,
                 SurfaceList *uses, const std::vector<SetUse> *recorded, uint32_t removals)
{
    set.view(view);
    view.refused.clear();
    const bool isCancel = (job.admissionFlags & TegraGM20BJobAdmissionCancel) != 0;
    const bool admitted = (job.admissionFlags & (TegraGM20BJobAdmissionBegin | TegraGM20BJobAdmissionContinue)) != 0;
    const bool baseNamed = named;
    bool baseHostWritten = job.hostWritten;
    std::vector<TegraGM20BAbiSurfaceUse> baseUses;
    bool hasBaseUses = false;
    bool retriedSameUses = false;
    for (;;) {
        bool attemptNamed = baseNamed;
        bool attemptHostWritten = baseHostWritten;
        if (uses) {
            const auto &source = hasBaseUses ? baseUses : uses->uses();
            bool hasMemberUse = false;
            uint64_t promoteHandle = 0;
            for (const TegraGM20BAbiSurfaceUse &u : source) {
                const SetMember *m = memberForUse(view, u);
                if (!m)
                    continue;
                hasMemberUse = true;
                if ((u.access & TegraGM20BSurfaceWrite) && !(view.handleAccess(m->handle) & TegraGM20BSurfaceWrite)) {
                    promoteHandle = m->handle;
                    break;
                }
            }
            if (promoteHandle) {
                const uint32_t verBefore = view.version;
                set.promote(k, promoteHandle);
                set.view(view);
                if (view.version != verBefore)
                    continue;
                view.refused = set.refusal();
                if (result)
                    *result = kIOReturnBadArgument;
                return false;
            }
            const bool needsRebuild =
                hasBaseUses || hasMemberUse || !view.outside.empty() || (recorded && view.removals != removals);
            if (needsRebuild) {
                if (!hasBaseUses) {
                    if (!uses->valid()) {
                        if (result)
                            *result = kIOReturnBadArgument;
                        return false;
                    }
                    baseUses = uses->uses();
                    hasBaseUses = true;
                }
                uses->clear();
                for (const TegraGM20BAbiSurfaceUse &u : baseUses) {
                    if (memberForUse(view, u)) {
                        attemptNamed = true;
                        if (u.access & TegraGM20BSurfaceHostWritten)
                            attemptHostWritten = true;
                        continue;
                    }
                    appendUse(*uses, u);
                }
                for (const SetMember &m : view.outside)
                    if (!view.named(m.handle))
                        uses->addAccess(m.handle, m.access);
                if (recorded && view.removals != removals)
                    for (const SetUse &u : *recorded)
                        if (!view.named(u.handle))
                            uses->addAccess(u.handle, u.access);
            }
            if (!uses->valid()) {
                if (result)
                    *result = kIOReturnBadArgument;
                return false;
            }
            job.uses = uses->uses().data();
            job.useCount = uint32_t(uses->uses().size());
        }
        attemptNamed = attemptNamed || (view.joining && view.set);
        job.set = attemptNamed ? view.set : 0;
        job.generation = job.set ? view.generation : 0;
        job.hostWritten = attemptHostWritten;
        const bool canSameUses = !isCancel && !retriedSameUses && k.supportsSameUses() && job.useCount > 0 &&
                                 job.uses != nullptr &&
                                 view.useCache.matches(job.channel, job.set, admitted, job.uses, job.useCount);
        KernelJob attempt = job;
        if (canSameUses) {
            attempt.sameUses = true;
            attempt.uses = nullptr;
            attempt.useCount = 0;
        }
        int kr = KERN_SUCCESS;
        const bool submitted = k.submitJob(attempt, seqno, &kr);
        if (result)
            *result = kr;
        if (submitted) {
            if (!isCancel && !canSameUses) {
                if (k.supportsSameUses() && job.useCount > 0 && job.uses != nullptr)
                    view.useCache.save(job.channel, job.set, admitted, job.uses, job.useCount);
                else
                    view.useCache.clear();
            }
            return true;
        }
        if (canSameUses && kr == kIOReturnNotReady) {
            view.useCache.clear();
            retriedSameUses = true;
            if (job.set) {
                const uint64_t hostWriteBefore = set.hostWriteGen();
                switch (set.renew(k, job.generation)) {
                case ResourceSet::Renewal::renewed:
                    if (set.hostWriteGen() != hostWriteBefore)
                        baseHostWritten = true;
                    set.view(view);
                    break;
                case ResourceSet::Renewal::current:
                    break;
                case ResourceSet::Renewal::refused:
                    view.refused = set.refusal();
                    if (result)
                        *result = kIOReturnBadArgument;
                    return false;
                }
            }
            continue;
        }
        if (!isCancel)
            view.useCache.clear();
        if (kr != kIOReturnNotReady || !job.set)
            return false;
        const uint64_t hostWriteBefore = set.hostWriteGen();
        switch (set.renew(k, job.generation)) {
        case ResourceSet::Renewal::renewed:
            if (set.hostWriteGen() != hostWriteBefore)
                baseHostWritten = true;
            break;
        case ResourceSet::Renewal::current:
            return false;
        case ResourceSet::Renewal::refused:
            view.refused = set.refusal();
            if (result)
                *result = kIOReturnBadArgument;
            return false;
        }
        set.view(view);
    }
}

}  // namespace gm20b
