// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_SWITCH_WLAN_COMMON_STUBS_H
#define SWITCH_TEST_SWITCH_WLAN_COMMON_STUBS_H

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "kits/SwitchTestStubs/SwitchTestTypes.h"

using errno_t = int;
using caddr_t = char *;
using u_int = unsigned int;

class IOService;

class IOWorkLoop {};
class IONetworkMedium;
class OSData;

inline void bzero(void *p, size_t n)
{
    std::memset(p, 0, n);
}

inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns)
{
    *ns = t;
}

inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks)
{
    *ticks = ns;
}

inline void swlan_test_append_log(std::vector<std::string> &log, const char *format, va_list ap,
                                  bool stripTrailingNewline = false)
{
    char line[1024];
    vsnprintf(line, sizeof(line), format, ap);
    std::string text = line;
    if (stripTrailingNewline && !text.empty() && text.back() == '\n')
        text.pop_back();
    log.push_back(std::move(text));
}

#endif
