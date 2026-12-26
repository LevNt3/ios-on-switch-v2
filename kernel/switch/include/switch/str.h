// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_STR_H
#define SWITCH_STR_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline bool switch_streq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static inline const char *switch_path_basename(const char *path)
{
    if (path == NULL) {
        return NULL;
    }
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    return base;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_STR_H */
