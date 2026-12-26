// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <objc/runtime.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool switch_objc_is_qualifier(char c)
{
    return c == 'r' || c == 'n' || c == 'N' || c == 'o' || c == 'O' || c == 'R' || c == 'V' || c == 'A';
}

static inline const char *switch_objc_skip_digits(const char *p)
{
    if (*p == '-' || *p == '+')
        ++p;
    while (*p >= '0' && *p <= '9')
        ++p;
    return p;
}

static inline const char *switch_objc_skip_quoted(const char *p)
{
    if (*p != '"')
        return p;
    ++p;
    while (*p && *p != '"')
        ++p;
    return *p == '"' ? p + 1 : p;
}

static inline const char *switch_objc_skip_balanced(const char *p, char open, char close)
{
    if (*p != open)
        return p;
    unsigned depth = 0;
    while (*p) {
        if (*p == '"') {
            p = switch_objc_skip_quoted(p);
            continue;
        }
        if (*p == open) {
            ++depth;
        } else if (*p == close) {
            if (--depth == 0)
                return p + 1;
        }
        ++p;
    }
    return p;
}

static inline const char *switch_objc_skip_type(const char *p)
{
    while (switch_objc_is_qualifier(*p))
        ++p;
    switch (*p) {
    case '\0':
        return p;
    case '@':
        ++p;
        if (*p == '?') {
            ++p;
            if (*p == '<')
                p = switch_objc_skip_balanced(p, '<', '>');
        } else if (*p == '"') {
            p = switch_objc_skip_quoted(p);
        }
        return p;
    case '^':
        return switch_objc_skip_type(p + 1);
    case '{':
        return switch_objc_skip_balanced(p, '{', '}');
    case '(':
        return switch_objc_skip_balanced(p, '(', ')');
    case '[':
        return switch_objc_skip_balanced(p, '[', ']');
    case 'b':
        return switch_objc_skip_digits(p + 1);
    default:
        return p + 1;
    }
}

static inline bool switch_objc_next_type(const char **cursor, const char **startOut, size_t *lenOut)
{
    const char *p = switch_objc_skip_digits(*cursor);
    if (!*p) {
        *cursor = p;
        return false;
    }
    const char *end = switch_objc_skip_type(p);
    if (end == p)
        return false;
    *startOut = p;
    *lenOut = (size_t)(end - p);
    *cursor = switch_objc_skip_digits(end);
    return true;
}

static inline bool switch_objc_type_matches(const char *actual, size_t actualLen, const char *expected)
{
    if (!actual || !actualLen || !expected)
        return false;
    while (actualLen && switch_objc_is_qualifier(*actual)) {
        ++actual;
        --actualLen;
    }
    if (!actualLen)
        return false;
    if (!strcmp(expected, "BOOL"))
        return actualLen == 1 && (*actual == 'B' || *actual == 'c');
    if (!strcmp(expected, "INT"))
        return actualLen == 1 && (*actual == 'q' || *actual == 'Q' || *actual == 'l' || *actual == 'L' ||
                                  *actual == 'i' || *actual == 'I');
    if (!strcmp(expected, "BLOCK") || !strcmp(expected, "@"))
        return *actual == '@';
    if (!strcmp(expected, "CFOBJ")) {
        if (*actual == '@')
            return true;
        if (*actual != '^')
            return false;
        const char *pointee = actual + 1;
        size_t rem = actualLen - 1;
        while (rem && switch_objc_is_qualifier(*pointee)) {
            ++pointee;
            --rem;
        }
        return (rem == 1 && *pointee == 'v') || (rem >= 5 && !memcmp(pointee, "{__CF", 5));
    }
    if (!strcmp(expected, "^@")) {
        if (*actual != '^')
            return false;
        const char *pointee = actual + 1;
        size_t rem = actualLen - 1;
        while (rem && switch_objc_is_qualifier(*pointee)) {
            ++pointee;
            --rem;
        }
        return rem > 0 && *pointee == '@';
    }
    return strlen(expected) == actualLen && !memcmp(actual, expected, actualLen);
}

static inline bool switch_objc_encoding_matches(const char *encoding, const char *expectedRet,
                                                const char *const *expectedArgs, unsigned expectedArgCount,
                                                const char **failureOut, unsigned *failureIndexOut)
{
    if (!encoding || !*encoding) {
        if (failureOut)
            *failureOut = "encoding";
        if (failureIndexOut)
            *failureIndexOut = 0;
        return false;
    }
    const char *cursor = encoding;
    const char *tok = NULL;
    size_t tokLen = 0;
    if (!switch_objc_next_type(&cursor, &tok, &tokLen) || !switch_objc_type_matches(tok, tokLen, expectedRet)) {
        if (failureOut)
            *failureOut = "return-type";
        if (failureIndexOut)
            *failureIndexOut = 0;
        return false;
    }
    for (unsigned i = 0; i < expectedArgCount; ++i) {
        if (!switch_objc_next_type(&cursor, &tok, &tokLen)) {
            if (failureOut)
                *failureOut = "arg-count";
            if (failureIndexOut)
                *failureIndexOut = i;
            return false;
        }
        if (!switch_objc_type_matches(tok, tokLen, expectedArgs[i])) {
            if (failureOut)
                *failureOut = "arg-type";
            if (failureIndexOut)
                *failureIndexOut = i;
            return false;
        }
    }
    if (switch_objc_next_type(&cursor, &tok, &tokLen)) {
        if (failureOut)
            *failureOut = "arg-count";
        if (failureIndexOut)
            *failureIndexOut = expectedArgCount;
        return false;
    }
    return true;
}

static inline bool switch_objc_method_matches(Method method, const char *expectedRet, const char *const *expectedArgs,
                                              unsigned expectedArgCount, const char **failureOut,
                                              unsigned *failureIndexOut)
{
    if (!method)
        return false;
    return switch_objc_encoding_matches(method_getTypeEncoding(method), expectedRet, expectedArgs, expectedArgCount,
                                        failureOut, failureIndexOut);
}
