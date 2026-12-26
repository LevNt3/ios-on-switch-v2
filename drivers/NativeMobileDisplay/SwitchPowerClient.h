// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace switch_display {

static constexpr uint32_t kRequestPowerChangeSelector = 12;
static constexpr unsigned kInvalidVirtualSlot = ~0u;

// Decodes a single-inheritance C++ virtual member-function pointer to its zero-based vtable slot index
// (ARM C++ ABI on AArch64: ptr is the byte offset, adj bit 0 marks virtual; Itanium ABI elsewhere: ptr bit 0 marks
// virtual and ptr - 1 is the byte offset).
template <class MemberFn> inline unsigned virtualSlotIndex(MemberFn fn)
{
    struct RawMemberFn {
        uintptr_t ptr;
        uintptr_t adj;
    };

    static_assert(sizeof(MemberFn) == sizeof(RawMemberFn), "unexpected member function pointer size");
    RawMemberFn raw = {};
    memcpy(&raw, &fn, sizeof(raw));
#ifdef __aarch64__
    if ((raw.adj & 1u) == 0u || (raw.adj >> 1) != 0u || (raw.ptr % sizeof(uintptr_t)) != 0u)
        return kInvalidVirtualSlot;
    return static_cast<unsigned>(raw.ptr / sizeof(uintptr_t));
#else
    if ((raw.ptr & 1u) == 0u || raw.adj != 0u || ((raw.ptr - 1u) % sizeof(uintptr_t)) != 0u)
        return kInvalidVirtualSlot;
    return static_cast<unsigned>((raw.ptr - 1u) / sizeof(uintptr_t));
#endif
}

template <class Args, class SleepEnabledFn, class RequestFn>
inline bool handlePowerRequest(uint32_t selector, const Args *args, SleepEnabledFn &&sleepEnabled,
                               RequestFn &&requestPower)
{
    if (selector != kRequestPowerChangeSelector || !args || !args->scalarInput)
        return false;
    if (args->scalarInputCount != 1u || args->structureInputSize != 0u || args->structureInputDescriptor != nullptr ||
        args->scalarOutputCount != 0u || args->structureOutputSize != 0u || args->structureOutputDescriptor != nullptr)
        return false;
    if (!sleepEnabled())
        return false;
    return requestPower(args->scalarInput[0] != 0u);
}

// Copies exactly Slots vtable entries (avoiding reads past the real client vtable) and stashes the wrapped
// ExternalSlot entry at index Slots so the wrapper can forward without a lookup table.
template <unsigned Slots, unsigned ExternalSlot, unsigned MaxTables = 4> struct PatchedClientVtablePool {
    static_assert(ExternalSlot < Slots, "externalMethod slot must lie within copied vtable");

    static constexpr unsigned kSlots = Slots;
    static constexpr unsigned kExternalSlot = ExternalSlot;
    static constexpr unsigned kMaxTables = MaxTables;

    struct Entry {
        const uintptr_t *original;
        uintptr_t table[Slots + 1];
    };

    Entry entries[MaxTables] = {};
    unsigned count = 0;

    uintptr_t *findOrInstallLocked(const uintptr_t *table, uintptr_t wrapper)
    {
        if (!table)
            return nullptr;
        for (unsigned i = 0; i < count; ++i) {
            if (entries[i].table == table || entries[i].original == table)
                return entries[i].table;
        }
        if (count >= MaxTables)
            return nullptr;
        Entry &slot = entries[count];
        memcpy(slot.table, table, Slots * sizeof(uintptr_t));
        slot.table[Slots] = slot.table[ExternalSlot];
        slot.table[ExternalSlot] = wrapper;
        slot.original = table;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ++count;
        return slot.table;
    }

    static uintptr_t originalExternal(const void *client)
    {
        return (*reinterpret_cast<const uintptr_t *const *>(client))[Slots];
    }
};

}  // namespace switch_display
