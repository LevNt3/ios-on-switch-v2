// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_TIME_H
#define SWITCH_TEST_STUBS_TIME_H

#include <cstdint>

inline uint64_t gNow = 0;
inline uint64_t gDelayedUS = 0;
inline uint64_t gSleptMS = 0;

inline uint64_t mach_absolute_time()
{
    return gNow;
}

inline void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns)
{
    *ns = abs;
}

inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs)
{
    *abs = ns;
}

inline void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result)
{
    *result = static_cast<uint64_t>(interval) * static_cast<uint64_t>(scale);
}

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = gNow + static_cast<uint64_t>(interval) * static_cast<uint64_t>(scale);
}

using clock_sec_t = unsigned long;
using clock_usec_t = unsigned int;

inline void clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *microsecs)
{
    *secs = 1795564800ul + static_cast<clock_sec_t>(gNow / 1000000000ull);
    *microsecs = static_cast<clock_usec_t>(gNow / 1000ull % 1000000ull);
}

#ifndef SWITCH_TEST_CUSTOM_DELAY
inline void IODelay(unsigned us)
{
    gNow += static_cast<uint64_t>(us) * 1000ull;
    gDelayedUS += us;
}

inline void IOSleep(unsigned ms)
{
    gNow += static_cast<uint64_t>(ms) * 1000000ull;
    gSleptMS += ms;
}
#endif

#endif  // SWITCH_TEST_STUBS_TIME_H
