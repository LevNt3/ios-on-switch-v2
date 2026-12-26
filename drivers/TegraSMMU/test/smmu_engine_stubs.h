// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_SMMU_ENGINE_STUBS_H
#define SWITCH_TEST_SMMU_ENGINE_STUBS_H

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define SWITCH_TEST_UNCHECKED_LOCKS   1
#define SWITCH_TEST_CUSTOM_LOCK_SLEEP 1
#define IONew(type, count)            static_cast<type *>(calloc(count, sizeof(type)))
#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

class IOBufferMemoryDescriptor;

inline void IOSleep(unsigned)
{}

inline void IODelay(unsigned)
{}

inline void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void IOLog(const char *format, ...)
{
    char line[256];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
}

inline void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *result)
{
    *result = 0;
}

inline uint64_t mach_absolute_time()
{
    return 0;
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
