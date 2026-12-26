// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_LOG_H
#define SWITCH_TEST_STUBS_LOG_H

#include <cstdarg>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

struct Panic : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] __attribute__((format(printf, 1, 2))) inline void panic(const char *format, ...)
{
    char line[2048];
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, format);
    std::vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    throw Panic(line);
}

inline std::vector<std::string> gLog;

inline void stubLog(const char *channel, const char *format, va_list ap)
{
    char line[2048];
    std::vsnprintf(line, sizeof(line), format, ap);
    std::string text = std::string(channel) + line;
    if (!text.empty() && text.back() == '\n')
        text.pop_back();
    gLog.push_back(std::move(text));
}

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, format);
    stubLog("IOLog: ", format, ap);
    va_end(ap);
}

__attribute__((format(printf, 1, 2))) inline void stubOsLog(const char *format, ...)
{
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, format);
    stubLog("os_log: ", format, ap);
    va_end(ap);
}

#ifndef OS_LOG_DEFAULT
#define OS_LOG_DEFAULT nullptr
#endif
#ifndef os_log
#define os_log(log, ...) stubOsLog(__VA_ARGS__)
#endif

#endif  // SWITCH_TEST_STUBS_LOG_H
