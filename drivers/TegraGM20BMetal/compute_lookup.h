// SPDX-License-Identifier: MIT
#pragma once
#include "lock.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include "compute_key.h"
#include "variant.h"
#include "word_wait.h"
#include "dispatch_regions.h"

namespace gm20b {

inline bool operator==(const BoundTexture &a, const BoundTexture &b)
{
    uint32_t swA, swB;
    memcpy(&swA, a.swizzle, sizeof swA);
    memcpy(&swB, b.swizzle, sizeof swB);
    return a.slot == b.slot && a.pixelFormat == b.pixelFormat && a.levels == b.levels &&
           a.textureType == b.textureType && a.arrayLength == b.arrayLength && swA == swB && a.planes == b.planes &&
           a.addressMap == b.addressMap;
}

inline bool operator<(const BoundTexture &a, const BoundTexture &b)
{
    return std::tie(a.slot, a.pixelFormat, a.textureType, a.levels, a.arrayLength, a.swizzle[0], a.swizzle[1],
                    a.swizzle[2], a.swizzle[3], a.planes, a.addressMap) <
           std::tie(b.slot, b.pixelFormat, b.textureType, b.levels, b.arrayLength, b.swizzle[0], b.swizzle[1],
                    b.swizzle[2], b.swizzle[3], b.planes, b.addressMap);
}

inline uint32_t computeLodBits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

inline bool operator==(const BoundSampler &a, const BoundSampler &b)
{
    return a.slot == b.slot && a.minFilter == b.minFilter && a.magFilter == b.magFilter && a.mipFilter == b.mipFilter &&
           a.sAddress == b.sAddress && a.tAddress == b.tAddress && a.rAddress == b.rAddress &&
           a.maxAnisotropy == b.maxAnisotropy && a.compare == b.compare && a.border == b.border &&
           computeLodBits(a.lodMin) == computeLodBits(b.lodMin) &&
           computeLodBits(a.lodMax) == computeLodBits(b.lodMax) && a.normalized == b.normalized &&
           a.lodAverage == b.lodAverage;
}

inline bool operator<(const BoundSampler &a, const BoundSampler &b)
{
    return std::make_tuple(a.slot, a.minFilter, a.magFilter, a.mipFilter, a.sAddress, a.tAddress, a.rAddress,
                           a.maxAnisotropy, a.compare, a.border, computeLodBits(a.lodMin), computeLodBits(a.lodMax),
                           a.normalized, a.lodAverage) <
           std::make_tuple(b.slot, b.minFilter, b.magFilter, b.mipFilter, b.sAddress, b.tAddress, b.rAddress,
                           b.maxAnisotropy, b.compare, b.border, computeLodBits(b.lodMin), computeLodBits(b.lodMax),
                           b.normalized, b.lodAverage);
}

struct ComputeBindingText {
    std::string memory, textures, samplers, imageblock;
};

template <typename T, size_t InlineN> class SmallBindings {
    static_assert(std::is_trivially_destructible_v<T>);
    T inline_[InlineN];
    uint32_t count_ = 0;
    bool spilled_ = false;
    std::vector<T> heap_;

    void spill()
    {
        if (!spilled_) {
            heap_.assign(inline_, inline_ + count_);
            spilled_ = true;
            count_ = 0;
        }
    }

public:
    using value_type = T;
    using iterator = T *;
    using const_iterator = const T *;

    SmallBindings() = default;

    SmallBindings(const SmallBindings &other)
        : count_(other.count_), spilled_(other.spilled_), heap_(other.spilled_ ? other.heap_ : std::vector<T>{})
    {
        if (!spilled_ && count_)
            std::copy(other.inline_, other.inline_ + count_, inline_);
    }

    SmallBindings &operator=(const SmallBindings &other)
    {
        if (this == &other)
            return *this;
        spilled_ = other.spilled_;
        count_ = other.count_;
        if (spilled_) {
            heap_ = other.heap_;
        } else {
            if (!heap_.empty())
                heap_.clear();
            if (count_)
                std::copy(other.inline_, other.inline_ + count_, inline_);
        }
        return *this;
    }

    SmallBindings(SmallBindings &&other) noexcept
        : count_(other.count_), spilled_(other.spilled_), heap_(std::move(other.heap_))
    {
        if (!spilled_ && count_)
            std::copy(other.inline_, other.inline_ + count_, inline_);
        other.count_ = 0;
        other.spilled_ = false;
    }

    SmallBindings &operator=(SmallBindings &&other) noexcept
    {
        if (this == &other)
            return *this;
        spilled_ = other.spilled_;
        count_ = other.count_;
        if (spilled_) {
            heap_ = std::move(other.heap_);
        } else {
            if (!heap_.empty())
                heap_.clear();
            if (count_)
                std::copy(other.inline_, other.inline_ + count_, inline_);
        }
        other.count_ = 0;
        other.spilled_ = false;
        return *this;
    }

    T *data()
    {
        return spilled_ ? heap_.data() : inline_;
    }

    const T *data() const
    {
        return spilled_ ? heap_.data() : inline_;
    }

    size_t size() const
    {
        return spilled_ ? heap_.size() : count_;
    }

    bool empty() const
    {
        return size() == 0;
    }

    T *begin()
    {
        return data();
    }

    const T *begin() const
    {
        return data();
    }

    T *end()
    {
        return data() + size();
    }

    const T *end() const
    {
        return data() + size();
    }

    T &operator[](size_t i)
    {
        return data()[i];
    }

    const T &operator[](size_t i) const
    {
        return data()[i];
    }

    T &back()
    {
        return data()[size() - 1];
    }

    const T &back() const
    {
        return data()[size() - 1];
    }

    void clear()
    {
        count_ = 0;
        if (__builtin_expect(spilled_, 0)) {
            heap_.clear();
            spilled_ = false;
        }
    }

    template <typename It> void assign(It first, It last)
    {
        clear();
        for (; first != last; ++first)
            push_back(*first);
    }

    void push_back(const T &v)
    {
        if (__builtin_expect(!spilled_ && count_ < InlineN, 1)) {
            inline_[count_++] = v;
            return;
        }
        spill();
        heap_.push_back(v);
    }

    template <typename... Args> T &emplace_back(Args &&...args)
    {
        if (__builtin_expect(!spilled_ && count_ < InlineN, 1)) {
            inline_[count_] = T(std::forward<Args>(args)...);
            return inline_[count_++];
        }
        spill();
        return heap_.emplace_back(std::forward<Args>(args)...);
    }

    T *insert(const T *pos, const T &v)
    {
        const size_t idx = size_t(pos - data());
        if (__builtin_expect(!spilled_ && count_ < InlineN, 1)) {
            if (idx < count_)
                std::copy_backward(inline_ + idx, inline_ + count_, inline_ + count_ + 1);
            inline_[idx] = v;
            ++count_;
            return inline_ + idx;
        }
        spill();
        const auto it = heap_.insert(heap_.begin() + ptrdiff_t(idx), v);
        return heap_.data() + (it - heap_.begin());
    }

    T *erase(const T *pos)
    {
        const size_t idx = size_t(pos - data());
        if (__builtin_expect(!spilled_, 1)) {
            if (idx + 1 < count_)
                std::copy(inline_ + idx + 1, inline_ + count_, inline_ + idx);
            --count_;
            return inline_ + idx;
        }
        const auto it = heap_.erase(heap_.begin() + ptrdiff_t(idx));
        return heap_.data() + (it - heap_.begin());
    }

    bool operator==(const SmallBindings &o) const
    {
        return size() == o.size() && std::equal(begin(), end(), o.begin());
    }

    bool operator<(const SmallBindings &o) const
    {
        return std::lexicographical_compare(begin(), end(), o.begin(), o.end());
    }
};

struct ComputeSpecialization {
    std::array<uint32_t, 3> threads = {};
    uint8_t regionMode = kComputeRegionNone;
    std::array<uint32_t, 2> imageblock = {};  // setImageblockWidth:height:
    SmallBindings<std::pair<uint32_t, uint32_t>, 2> memory;
    SmallBindings<BoundTexture, 8> textures;
    SmallBindings<BoundSampler, 4> samplers;

    void clear()
    {
        threads = {};
        regionMode = kComputeRegionNone;
        imageblock = {};
        memory.clear();
        textures.clear();
        samplers.clear();
    }

    bool operator<(const ComputeSpecialization &b) const
    {
        return std::tie(threads, regionMode, imageblock, memory, textures, samplers) <
               std::tie(b.threads, b.regionMode, b.imageblock, b.memory, b.textures, b.samplers);
    }

    bool operator==(const ComputeSpecialization &b) const
    {
        return threads == b.threads && regionMode == b.regionMode && imageblock == b.imageblock && memory == b.memory &&
               textures == b.textures && samplers == b.samplers;
    }

    bool equalsWith(const ComputeSpecialization &base, const std::array<uint32_t, 3> &t, uint8_t rm) const
    {
        return threads == t && regionMode == rm && imageblock == base.imageblock &&
               textures.size() == base.textures.size() && samplers.size() == base.samplers.size() &&
               memory.size() == base.memory.size() && textures == base.textures &&
               (samplers.empty() || samplers == base.samplers) && (memory.empty() || memory == base.memory);
    }

    uint64_t baseHash() const
    {
        uint64_t h = 0xcbf29ce484222325ull;
        const auto mix = [&](uint64_t v) {
            h ^= v;
            h *= 0x100000001b3ull;
        };
        mix(uint64_t(imageblock[0]) | uint64_t(imageblock[1]) << 32);
        mix(memory.size());
        if (__builtin_expect(!memory.empty(), 0)) {
            for (const auto &[slot, bytes] : memory)
                mix(uint64_t(slot) | uint64_t(bytes) << 32);
        }
        mix(textures.size());
        for (const BoundTexture &x : textures) {
            uint32_t sw;
            memcpy(&sw, x.swizzle, sizeof sw);
            mix(uint64_t(x.slot) | uint64_t(x.textureType) << 32);
            mix(x.pixelFormat);
            mix(x.levels ^ (x.arrayLength << 16));
            mix(uint64_t(sw) | uint64_t(x.planes ? 1u : 0u) << 32 | uint64_t(x.addressMap) << 40);
        }
        mix(samplers.size());
        if (__builtin_expect(!samplers.empty(), 0)) {
            for (const BoundSampler &s : samplers) {
                mix(uint64_t(s.slot) | uint64_t(s.minFilter) << 16 | uint64_t(s.magFilter) << 24 |
                    uint64_t(s.mipFilter) << 32);
                mix(uint64_t(s.sAddress) | uint64_t(s.tAddress) << 8 | uint64_t(s.rAddress) << 16 |
                    uint64_t(s.maxAnisotropy) << 24 | uint64_t(s.compare) << 40 | uint64_t(s.border) << 48);
                mix(uint64_t(computeLodBits(s.lodMin)) | uint64_t(computeLodBits(s.lodMax)) << 32);
                mix(uint64_t(s.normalized ? 1u : 0u) | uint64_t(s.lodAverage ? 2u : 0u));
            }
        }
        return h;
    }

    static uint64_t combineHash(uint64_t base, const std::array<uint32_t, 3> &t, uint8_t rm)
    {
        uint64_t h = base ^ (uint64_t(t[0]) | uint64_t(t[1]) << 32);
        h *= 0x100000001b3ull;
        h ^= uint64_t(t[2]) | uint64_t(rm) << 32;
        h *= 0x100000001b3ull;
        return h;
    }

    uint64_t hashWith(const std::array<uint32_t, 3> &t, uint8_t rm) const
    {
        return combineHash(baseHash(), t, rm);
    }

    uint64_t hash() const
    {
        return hashWith(threads, regionMode);
    }

    bool bindTexture(uint32_t slot, const BoundTexture *value)
    {
        return bind(textures, slot, value);
    }

    bool bindSampler(uint32_t slot, const BoundSampler *value)
    {
        return bind(samplers, slot, value);
    }

    bool bindImageblock(uint32_t width, uint32_t height)
    {
        const std::array<uint32_t, 2> size = {width, height};
        if (imageblock == size)
            return false;
        imageblock = size;
        return true;
    }

    bool bindMemory(uint32_t slot, uint32_t bytes)
    {
        const auto at = std::lower_bound(memory.begin(), memory.end(), slot, [](const auto &v, uint32_t i) {
            return v.first < i;
        });
        if (at != memory.end() && at->first == slot) {
            if (at->second == bytes)
                return false;
            if (bytes)
                at->second = bytes;
            else
                memory.erase(at);
        } else {
            if (!bytes)
                return false;
            memory.insert(at, {slot, bytes});
        }
        return true;
    }

    ComputeBindingText text() const
    {
        ComputeBindingText result;
        for (const auto &[slot, bytes] : memory)
            result.memory += (result.memory.empty() ? "" : ",") + std::to_string(slot) + ":" + std::to_string(bytes);
        result.textures = computeTextures(textures.data(), textures.size());
        result.samplers = computeSamplers(samplers.data(), samplers.size());
        result.imageblock = computeImageblock(imageblock.data());
        return result;
    }

private:
    template <typename Container, typename T> static bool bind(Container &values, uint32_t slot, const T *value)
    {
        const size_t n = values.size();
        if (__builtin_expect(slot < n && values[slot].slot == slot, 1)) {
            if (!value) {
                values.erase(values.begin() + ptrdiff_t(slot));
                return true;
            }
            if (values[slot] == *value)
                return false;
            values[slot] = *value;
            return true;
        }
        if (__builtin_expect(n == 0 || slot > values.back().slot, 1)) {
            if (!value)
                return false;
            values.push_back(*value);
            return true;
        }
        const auto at = std::lower_bound(values.begin(), values.end(), slot, [](const T &v, uint32_t i) {
            return v.slot < i;
        });
        if (at != values.end() && at->slot == slot) {
            if (!value)
                values.erase(at);
            else if (*at == *value)
                return false;
            else
                *at = *value;
        } else {
            if (!value)
                return false;
            values.insert(at, *value);
        }
        return true;
    }
};

template <typename Record, typename T> class ComputeKernelBuild {
public:
    // Gone: no compiler made it, and none will (the dispatches that need it fail)
    enum class Outcome {
        Made,
        Refused,
        Failed,
        Gone
    };

    // retry: this make failed (its compile could not run, or its placement found no room); the next make tries afresh
    struct Result {
        const T *state = nullptr;
        bool retry = false;
        bool gone = false;
    };

    template <typename Produce, typename Place> Result make(Produce produce, Place place)
    {
        if (state_ || refused_ || gone_)
            return {state_, false, gone_};
        if (!record_) {
            auto record = std::make_unique<Record>();
            const auto outcome = produce(*record);
            if (outcome == Outcome::Refused || outcome == Outcome::Gone) {
                (outcome == Outcome::Gone ? gone_ : refused_) = true;
                return {nullptr, false, gone_};
            }
            if (outcome == Outcome::Made)
                record_ = std::move(record);
        }
        if (record_ && (state_ = place(*record_)))
            return {state_, false};
        return {nullptr, true};
    }

private:
    // placeCompute keys placed programs by this record's address, the same record at every placement.
    std::unique_ptr<Record> record_;
    const T *state_ = nullptr;
    bool refused_ = false, gone_ = false;
};

// retry: this job failed, and so does the command buffer that needs it; the next dispatch of its key starts another job.
// gone: no compiler made it, and none will (the command buffers that need it fail)
template <typename T> struct ComputeKernelResult {
    const T *state = nullptr;
    bool retry = false;
    bool gone = false;
};

template <typename T> class ComputeKernelJob {
public:
    using State = typename Variant<const T>::State;

    State state() const
    {
        const auto *result = ready_.value();
        return !result                         ? State::Pending
               : result->state                 ? State::Ready
               : result->gone || result->retry ? State::Failed
                                               : State::Refused;
    }

    const T *value() const
    {
        const auto *result = ready_.value();
        return result ? result->state : nullptr;
    }

    bool retryable() const
    {
        const auto *result = ready_.value();
        return result && result->retry;
    }

    State observe(std::function<void()> observer)
    {
        ready_.observe(std::move(observer));
        return state();
    }

    void observeWait(std::function<void()> observer)
    {
        ready_.observeWait(std::move(observer));
    }

    bool waitPending()
    {
        return ready_.waitPending();
    }

    void setOwner(uint32_t owner)
    {
        owner_.setOwner(owner);
        if (owner) {
            ready_.setWait([this] {
                return owner_.waitOnce([this] {
                    return state() != State::Pending;
                });
            });
        }
    }

    void publish(ComputeKernelResult<T> result)
    {
        if (claimed_.test_and_set(std::memory_order_relaxed))
            return;
        result_ = result;
        ready_.publish(&result_);
        owner_.clear();
    }

    struct Run {
        std::shared_ptr<ComputeKernelJob> job;
        ComputeKernelResult<T> result{nullptr, true};

        explicit Run(std::shared_ptr<ComputeKernelJob> pending) : job(std::move(pending))
        {
            if (job)
                job->setOwner(OwnedWord::currentOwner());
        }

        ~Run()
        {
            if (job)
                job->publish(result);
        }
    };

private:
    ComputeKernelResult<T> result_;
    Variant<ComputeKernelResult<T>> ready_;
    OwnedWord owner_;
    std::atomic_flag claimed_ = ATOMIC_FLAG_INIT;
};

template <typename T> class ComputeKernelSet {
public:
    using Job = ComputeKernelJob<T>;
    using State = typename Job::State;
    std::array<std::shared_ptr<Job>, 8> jobs{};
    uint8_t count = 0;

    State state() const
    {
        bool pending = false, refused = false;
        for (uint8_t i = 0; i < count; ++i) {
            const auto result = jobs[i]->state();
            if (result == State::Failed)
                return result;
            refused |= result == State::Refused;
            pending |= result == State::Pending;
        }
        return refused ? State::Refused : pending ? State::Pending : State::Ready;
    }

    bool retryable() const
    {
        for (uint8_t i = 0; i < count; ++i)
            if (jobs[i]->retryable())
                return true;
        return false;
    }

    State observe(const std::function<void()> &observer)
    {
        if (observer)
            for (uint8_t i = 0; i < count; ++i)
                jobs[i]->observe(observer);
        return state();
    }

    void observeWait(const std::function<void()> &observer)
    {
        if (observer)
            for (uint8_t i = 0; i < count; ++i)
                jobs[i]->observeWait(observer);
    }

    bool waitPending() const
    {
        for (uint8_t i = 0; i < count; ++i)
            if (jobs[i]->state() == State::Pending && jobs[i]->waitPending())
                return true;
        return false;
    }
};

template <typename T> class ComputeKernelCache {
public:
    using Job = ComputeKernelJob<T>;
    using Set = ComputeKernelSet<T>;

    template <typename Start> std::shared_ptr<Job> request(const ComputeSpecialization &key, Start &&start)
    {
        const uint64_t h = key.hash();
        std::shared_ptr<Job> job;
        {
            std::lock_guard<gm20b::UnfairMutex> hold(lock_);
            for (size_t i = 0; i < hashes_.size(); ++i) {
                if (hashes_[i] == h && entries_[i].key == key) {
                    if (!entries_[i].job->retryable())
                        return entries_[i].job;
                    job = std::make_shared<Job>();
                    entries_[i].job = job;
                    entries_[i].singleSet.reset();
                    goto launch_job;
                }
            }
            job = std::make_shared<Job>();
            hashes_.push_back(h);
            entries_.push_back({key, job, nullptr});
        }

    launch_job:

        struct Launch {
            std::shared_ptr<Job> job;
            bool started = false;

            ~Launch()
            {
                if (!started)
                    job->publish({nullptr, true});
            }
        } launch{job};

        start(job);
        launch.started = true;
        return job;
    }

    template <typename Start>
    std::shared_ptr<Set> requestSingle(const ComputeSpecialization &base, const std::array<uint32_t, 3> &threads,
                                       uint8_t regionMode, Start &&start,
                                       const ComputeSpecialization **keyOut = nullptr,
                                       uint64_t precomputedHash = 0, bool hasHash = false)
    {
        const uint64_t h = hasHash ? precomputedHash : base.hashWith(threads, regionMode);
        std::shared_ptr<Job> job;
        std::shared_ptr<Set> set;
        const ComputeSpecialization *entryKey = nullptr;
        {
            std::lock_guard<gm20b::UnfairMutex> hold(lock_);
            for (size_t i = 0; i < hashes_.size(); ++i) {
                if (hashes_[i] == h && entries_[i].key.equalsWith(base, threads, regionMode)) {
                    entryKey = &entries_[i].key;
                    if (keyOut)
                        *keyOut = entryKey;
                    if (!entries_[i].job->retryable()) {
                        if (!entries_[i].singleSet) {
                            auto made = std::make_shared<Set>();
                            made->count = 1;
                            made->jobs[0] = entries_[i].job;
                            entries_[i].singleSet = std::move(made);
                        }
                        return entries_[i].singleSet;
                    }
                    job = std::make_shared<Job>();
                    set = std::make_shared<Set>();
                    set->count = 1;
                    set->jobs[0] = job;
                    entries_[i].job = job;
                    entries_[i].singleSet = set;
                    goto launch_single;
                }
            }
            ComputeSpecialization key = base;
            key.threads = threads;
            key.regionMode = regionMode;
            job = std::make_shared<Job>();
            set = std::make_shared<Set>();
            set->count = 1;
            set->jobs[0] = job;
            hashes_.push_back(h);
            entries_.push_back({std::move(key), job, set});
            entryKey = &entries_.back().key;
            if (keyOut)
                *keyOut = entryKey;
        }

    launch_single:

        struct Launch {
            std::shared_ptr<Job> job;
            bool started = false;

            ~Launch()
            {
                if (!started)
                    job->publish({nullptr, true});
            }
        } launch{job};

        start(*entryKey, job);
        launch.started = true;
        return set;
    }

private:
    struct Entry {
        ComputeSpecialization key;
        std::shared_ptr<Job> job;
        std::shared_ptr<Set> singleSet;
    };

    gm20b::UnfairMutex lock_;
    std::vector<uint64_t> hashes_;
    std::deque<Entry> entries_;
};

}  // namespace gm20b
