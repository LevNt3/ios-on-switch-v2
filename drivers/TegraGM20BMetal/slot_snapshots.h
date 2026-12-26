// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>
#include "grow_list.h"
#include "slot_mask.h"

namespace gm20b {

// The captured values of a table of N slots, as StateSnapshots keeps them, each held as its chunks of K slots in an
// append-only arena: a capture copies only the chunks with a slot edited since the capture before, and names the earlier
// capture's chunks for the rest. A draw's setBytes edit a few slots of a 31-slot table: a capture copies one chunk.
template <typename Slot, size_t N, size_t K = 4> class SlotSnapshots {
public:
    using Table = std::array<Slot, N>;
    using Chunk = std::array<Slot, K>;
    using Mask = SlotMask<N>;
    static constexpr Mask kAllSlots = firstSlots<Mask>(N);
    static constexpr size_t kChunks = (N + K - 1) / K;
    static_assert(kChunks <= 32 && 32 % K == 0, "a capture's chunks are one word, a mask word's slots whole chunks");
    using Header = std::array<uint32_t, kChunks>;

    struct Entry {
        Header header;
        Mask changed;
        Mask bound;
    };

    class View {
    public:
        View(const Chunk *chunks, const Header &header) : chunks_(chunks), header_(&header)
        {}

        const Slot &operator[](size_t slot) const
        {
            return chunks_[(*header_)[slot / K]][slot % K];
        }

        static constexpr size_t size()
        {
            return N;
        }

        class Iterator {
        public:
            Iterator(const View &view, size_t slot) : view_(&view), slot_(slot)
            {}

            const Slot &operator*() const
            {
                return (*view_)[slot_];
            }

            Iterator &operator++()
            {
                ++slot_;
                return *this;
            }

            bool operator!=(const Iterator &other) const
            {
                return slot_ != other.slot_;
            }

        private:
            const View *view_;
            size_t slot_;
        };

        Iterator begin() const
        {
            return Iterator(*this, 0);
        }

        Iterator end() const
        {
            return Iterator(*this, N);
        }

    private:
        const Chunk *chunks_;
        const Header *header_;
    };

    const Table &current() const
    {
        return current_;
    }

    Mask edited() const
    {
        return edited_;
    }

    View operator[](uint32_t index) const
    {
        return View(chunks_.data(), entries_[index].header);
    }

    const Chunk *chunksData(bool own) const
    {
        return own ? chunks_.ownData() : chunks_.data();
    }

    const Entry *entriesData(bool own) const
    {
        return own ? entries_.ownData() : entries_.data();
    }

    bool hasEdits() const
    {
        return anySlot(edited_);
    }

    uint64_t generation() const
    {
        return generation_;
    }

    size_t size() const
    {
        return entries_.size();
    }

    size_t storageBytes() const
    {
        return entries_.capacity() * sizeof(Entry) + chunks_.capacity() * sizeof(Chunk);
    }

    template <typename Edit> bool update(Edit edit)
    {
        if (!edit(current_))
            return false;
        ++generation_;
        pending_ = edited_ = kAllSlots;
        return true;
    }

    // An edit of slot `slot` alone
    template <typename Edit> bool update(uint32_t slot, Edit edit)
    {
        if (slot >= N || !edit(current_))
            return false;
        ++generation_;
        addSlot(pending_, slot);
        addSlot(edited_, slot);
        return true;
    }

    template <typename Edit> void setUnchecked(uint32_t slot, Edit edit)
    {
        if (slot >= N)
            return;
        edit(current_[slot]);
        ++generation_;
        addSlot(pending_, slot);
        addSlot(edited_, slot);
    }

    template <typename Edit> void setSlotFast(uint32_t slot, Edit edit)
    {
        edit(current_[slot]);
        ++generation_;
        addSlot(pending_, slot);
        addSlot(edited_, slot);
    }

    uint32_t capture()
    {
        if (captured_ == generation_)
            return index_;
        Entry *entry = entries_.emplaceUninit();
        uint32_t chunks;
        if (entries_.size() == 1) {
            chunks_.emplace_back();
            entry->header.fill(0);
            chunks = editedChunks(edited_);
        } else {
            entry->header = entries_.own(entries_.size() - 2).header;
            chunks = editedChunks(pending_);
        }
        for (; chunks; chunks &= chunks - 1) {
            const size_t c = size_t(__builtin_ctz(chunks));
            entry->header[c] = static_cast<uint32_t>(chunks_.size());
            Chunk *chunk = chunks_.emplaceUninit();
            const size_t base = c * K;
            if constexpr (N % K == 0) {
                std::memcpy(static_cast<void *>(chunk->data()), current_.data() + base, K * sizeof(Slot));
            } else if (__builtin_expect(c < N / K, 1)) {
                std::memcpy(static_cast<void *>(chunk->data()), current_.data() + base, K * sizeof(Slot));
            } else {
                constexpr size_t tail = N % K;
                std::memcpy(static_cast<void *>(chunk->data()), current_.data() + base, tail * sizeof(Slot));
                for (size_t k = tail; k < K; ++k)
                    (*chunk)[k] = Slot{};
            }
        }
        entry->changed = pending_ & kAllSlots;
        entry->bound = edited_ & kAllSlots;
        index_ = static_cast<uint32_t>(entries_.size() - 1);
        pending_ = Mask{};
        captured_ = generation_;
        return index_;
    }

    // The slots in which value `index` may differ from value `from`: exactly the edited ones where `index` was captured
    // next after `from`, every slot otherwise
    Mask changedFrom(uint32_t from, uint32_t index, bool own = false) const
    {
        return index == from + 1 ? (own ? entries_.own(index).changed : entries_[index].changed) : kAllSlots;
    }

    Mask boundAt(uint32_t index, bool own = false) const
    {
        return own ? entries_.own(index).bound : entries_[index].bound;
    }

    // Only the slots edited since the last reset differ from the empty table
    bool resetCurrent()
    {
        const Mask edited = edited_ & kAllSlots;
        if (!anySlot(edited))
            return false;
        forEachSlot(edited, [&](uint32_t slot) {
            if (slot < N)
                current_[slot] = Slot{};
        });
        ++generation_;
        pending_ = (pending_ | edited) & kAllSlots;
        edited_ = Mask{};
        return true;
    }

    void clear()
    {
        entries_.clear();
        chunks_.clear();
        pending_ = kAllSlots;
        edited_ = Mask{};
        if (generation_)
            current_ = {};
        generation_ = 0;
        captured_ = std::numeric_limits<uint64_t>::max();
        index_ = std::numeric_limits<uint32_t>::max();
    }

    // Both snapshots must be freshly constructed or cleared (generation_ == 0, current_ zeroed).
    void swapClean(SlotSnapshots &other) noexcept
    {
        entries_.swap(other.entries_);
        chunks_.swap(other.chunks_);
    }

private:
    static constexpr uint32_t kAllChunks = kChunks >= 32 ? ~0u : (1u << kChunks) - 1;

    static constexpr uint32_t chunkSlots(size_t chunk)
    {
        return chunk * K >= 32 ? ~0u : uint32_t(((uint64_t(1) << K) - 1) << (chunk * K));
    }

    // the chunks of one mask word holding a slot of `slots`, visited by the set slots alone
    static constexpr uint32_t wordChunks(uint32_t slots)
    {
        uint32_t chunks = 0;
        while (slots) {
            const size_t c = size_t(__builtin_ctz(slots)) / K;
            chunks |= 1u << c;
            slots &= ~chunkSlots(c);
        }
        return chunks;
    }

    static constexpr uint32_t editedChunks(uint32_t slots)
    {
        return wordChunks(slots) & kAllChunks;
    }

    template <size_t Words> static constexpr uint32_t editedChunks(const WideSlotMask<Words> &slots)
    {
        uint32_t chunks = 0;
        for (size_t w = 0; w < Words; ++w)
            if (const uint32_t bits = slots.words[w])
                chunks |= wordChunks(bits) << (w * 32 / K);
        return chunks & kAllChunks;
    }

    Table current_{};
    uint64_t generation_ = 0;
    uint64_t captured_ = std::numeric_limits<uint64_t>::max();
    uint32_t index_ = std::numeric_limits<uint32_t>::max();
    GrowList<Entry> entries_;
    GrowList<Chunk> chunks_;
    Mask pending_ = kAllSlots;
    Mask edited_{};
};

// A table of N object slots (textures, samplers) kept as SlotSnapshots keeps a buffer table, each capture with its mask of
// the slots bound (to an object or to nil): a draw that binds one texture copies one chunk of four, not the table (of
// eight in a table past 32 slots, whose chunk list stays one word)
template <size_t N> class ObjectSnapshots {
    using Objects = SlotSnapshots<void *, N, (N <= 32 ? 4 : 8)>;

public:
    using Mask = SlotMask<N>;
    using Entry = typename Objects::Entry;

    struct View {
        typename Objects::View objects;
        Mask set;
    };

    struct Current {
        const typename Objects::Table &objects;
        Mask set;
    };

    Current current() const
    {
        return {objects_.current(), objects_.edited()};
    }

    View operator[](uint32_t index) const
    {
        return {objects_[index], objects_.boundAt(index)};
    }

    const typename Objects::Chunk *chunksData(bool own) const
    {
        return objects_.chunksData(own);
    }

    const Entry *entriesData(bool own) const
    {
        return objects_.entriesData(own);
    }

    uint64_t generation() const
    {
        return objects_.generation();
    }

    size_t size() const
    {
        return objects_.size();
    }

    size_t storageBytes() const
    {
        return objects_.storageBytes();
    }

    // `object` at `slot`; false where the slot held it bound already or there is no such slot
    bool bind(uint32_t slot, void *object)
    {
        if (slot >= N)
            return false;
        if (hasSlot(objects_.edited(), slot) && objects_.current()[slot] == object)
            return false;
        return objects_.update(slot, [&](typename Objects::Table &table) {
            table[slot] = object;
            return true;
        });
    }

    uint32_t capture()
    {
        return objects_.capture();
    }

    Mask changedFrom(uint32_t from, uint32_t index, bool own = false) const
    {
        return objects_.changedFrom(from, index, own);
    }

    bool resetCurrent()
    {
        return objects_.resetCurrent();
    }

    void clear()
    {
        objects_.clear();
    }

    void swapClean(ObjectSnapshots &other) noexcept
    {
        objects_.swapClean(other.objects_);
    }

private:
    Objects objects_;
};

}  // namespace gm20b
