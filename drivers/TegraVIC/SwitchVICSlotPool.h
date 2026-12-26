// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <string.h>

// Lock-free fixed-slot pool for per-job work records; falls back to heap allocation only if burst concurrency exceeds
// Slots. Each translation unit instantiates its own plain static pool variable (no inline static template members).
template <class T, uint32_t Slots> class SwitchVICSlotPool {
    static_assert(Slots > 0 && Slots <= 64);
    static_assert(__is_trivially_copyable(T) && __is_trivially_destructible(T));

public:
    T *acquire()
    {
        uint64_t mask = __atomic_load_n(&busy_, __ATOMIC_ACQUIRE);
        const uint64_t all = Slots == 64 ? ~0ULL : (1ULL << Slots) - 1ULL;
        while (mask != all) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(~mask));
            if (__atomic_compare_exchange_n(&busy_, &mask, mask | (1ULL << bit), true, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                memset(static_cast<void *>(&slots_[bit]), 0, sizeof(T));
                return &slots_[bit];
            }
        }
        return IONewZero(T, 1);
    }

    void release(T *item)
    {
        if (!item)
            return;
        const uintptr_t addr = reinterpret_cast<uintptr_t>(item);
        const uintptr_t base = reinterpret_cast<uintptr_t>(slots_);
        if (addr >= base && addr < base + sizeof(slots_)) {
            const uint32_t bit = static_cast<uint32_t>(item - slots_);
            __atomic_fetch_and(&busy_, ~(1ULL << bit), __ATOMIC_RELEASE);
            return;
        }
        IODelete(item, T, 1);
    }

private:
    uint64_t busy_ = 0;
    T slots_[Slots] = {};
};
