// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_SMMU_RAM_VIEW_STUBS_H
#define SWITCH_TEST_SMMU_RAM_VIEW_STUBS_H

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <stdexcept>
#include <string>

typedef uintptr_t vm_offset_t;
typedef uint32_t IOOptionBits;
class IOBufferMemoryDescriptor;

struct IOLock {
    bool held;
};

inline unsigned switch_test_locks_held;
inline unsigned switch_test_allocs_under_lock;
inline unsigned switch_test_frees_under_lock;
inline unsigned switch_test_heap_live;

inline IOLock *IOLockAlloc()
{
    return new IOLock{};
}

inline void IOLockFree(IOLock *lock)
{
    delete lock;
}

inline void IOLockLock(IOLock *lock)
{
    lock->held = true;
    ++switch_test_locks_held;
}

inline void IOLockUnlock(IOLock *lock)
{
    lock->held = false;
    --switch_test_locks_held;
}

inline void *switch_test_ionew(size_t count, size_t size)
{
    if (switch_test_locks_held)
        ++switch_test_allocs_under_lock;
    ++switch_test_heap_live;
    return calloc(count, size);
}

inline void switch_test_iodelete(void *ptr)
{
    if (!ptr)
        return;
    if (switch_test_locks_held)
        ++switch_test_frees_under_lock;
    --switch_test_heap_live;
    free(ptr);
}

#define IONew(type, count) static_cast<type *>(switch_test_ionew((count), sizeof(type)))
#define IODelete(ptr, type, count) \
    do {                           \
        (void)(count);             \
        switch_test_iodelete(ptr); \
    } while (0)

struct switch_test_panic : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] inline void panic(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void panic(const char *format, ...)
{
    char line[256];
    va_list args;  // NOLINT(cppcoreguidelines-init-variables): va_start initialises it
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    throw switch_test_panic(line);
}

#ifndef SWITCH_DCACHE_OP
#define SWITCH_DCACHE_OP(op, address) \
    do {                              \
        (void)(op);                   \
        (void)(address);              \
    } while (0)
#endif
#ifndef SWITCH_DCACHE_BARRIER
#define SWITCH_DCACHE_BARRIER() \
    do {                        \
    } while (0)
#endif

#endif
