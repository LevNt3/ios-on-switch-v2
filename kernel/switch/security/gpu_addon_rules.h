// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_SECURITY_GPU_ADDON_RULES_H
#define SWITCH_SECURITY_GPU_ADDON_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SWITCH_GPU_ADDON_NONE   0u
#define SWITCH_GPU_ADDON_ROOT   1u
#define SWITCH_GPU_ADDON_BUNDLE 2u
#define SWITCH_GPU_ADDON_DATA   3u

static inline bool switch_gpu_addon_safe_relative(const char *relative)
{
    for (const char *part = relative; *part;) {
        const char *end = strchr(part, '/');
        const size_t length = end ? (size_t)(end - part) : strlen(part);
        if (!length || (length == 1 && *part == '.') || (length == 2 && !memcmp(part, "..", 2)))
            return false;
        part += length;
        if (*part)
            ++part;
    }
    return true;
}

static inline uint8_t switch_gpu_addon_name_kind(const char *name, size_t length)
{
    if (length == sizeof("TegraGM20BMetal.bundle") - 1 && !memcmp(name, "TegraGM20BMetal.bundle", length))
        return SWITCH_GPU_ADDON_BUNDLE;
    if ((length == sizeof("TegraGM20BMetal.pack") - 1 && !memcmp(name, "TegraGM20BMetal.pack", length)) ||
        (length == sizeof("TegraGM20BMetal.seed") - 1 && !memcmp(name, "TegraGM20BMetal.seed", length)))
        return SWITCH_GPU_ADDON_DATA;
    return SWITCH_GPU_ADDON_NONE;
}

static inline uint8_t switch_gpu_addon_path_kind(const char *path)
{
    static const char *const roots[] = {
        "/System/Library/Extensions/",
        "/private/var/ngpu/addons/",
        "/var/ngpu/addons/",
    };
    if (!path)
        return SWITCH_GPU_ADDON_NONE;
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
        const size_t root_len = strlen(roots[i]);
        if (strncmp(path, roots[i], root_len) != 0)
            continue;
        const char *tail = path + root_len;
        const char *slash = strchr(tail, '/');
        const size_t top_len = slash ? (size_t)(slash - tail) : strlen(tail);
        const uint8_t kind = switch_gpu_addon_name_kind(tail, top_len);
        if (kind == SWITCH_GPU_ADDON_NONE)
            return SWITCH_GPU_ADDON_NONE;
        if (!slash || !slash[1])
            return kind;
        return switch_gpu_addon_safe_relative(slash + 1) ? kind : SWITCH_GPU_ADDON_NONE;
    }
    return SWITCH_GPU_ADDON_NONE;
}

static inline bool switch_gpu_addon_preflight_absolute(const char *path)
{
    if (!path || path[0] != '/')
        return false;
    if (switch_gpu_addon_path_kind(path) != SWITCH_GPU_ADDON_NONE)
        return true;
    return !strcmp(path, "/System/Library/Extensions") || !strcmp(path, "/private/var/ngpu") ||
           !strcmp(path, "/private/var/ngpu/addons") || !strcmp(path, "/var/ngpu") || !strcmp(path, "/var/ngpu/addons");
}

static inline bool switch_gpu_addon_lookup_component_allowed(const char *dir_path, const char *name, size_t length)
{
    if (!dir_path || !name || !length || memchr(name, '/', length) || memchr(name, '\0', length) ||
        (length == 1 && name[0] == '.') || (length == 2 && !memcmp(name, "..", 2)))
        return false;
    if (switch_gpu_addon_path_kind(dir_path) != SWITCH_GPU_ADDON_NONE)
        return true;
    if (!strcmp(dir_path, "/System/Library/Extensions") || !strcmp(dir_path, "/private/var/ngpu/addons") ||
        !strcmp(dir_path, "/var/ngpu/addons"))
        return switch_gpu_addon_name_kind(name, length) != SWITCH_GPU_ADDON_NONE;
    if (!strcmp(dir_path, "/private/var") || !strcmp(dir_path, "/var"))
        return length == 4 && !memcmp(name, "ngpu", 4);
    if (!strcmp(dir_path, "/private/var/ngpu") || !strcmp(dir_path, "/var/ngpu"))
        return length == 6 && !memcmp(name, "addons", 6);
    if (!strcmp(dir_path, "/System/Library"))
        return length == 10 && !memcmp(name, "Extensions", 10);
    return false;
}

static inline bool switch_gpu_addon_sandbox_op_allowed(const char *operation, uint8_t kind)
{
    if (!operation || (kind != SWITCH_GPU_ADDON_BUNDLE && kind != SWITCH_GPU_ADDON_DATA))
        return false;
    if (!strcmp(operation, "file-read-data") || !strcmp(operation, "file-read-metadata") ||
        !strcmp(operation, "file-read*"))
        return true;
    return kind == SWITCH_GPU_ADDON_BUNDLE && !strcmp(operation, "file-map-executable");
}

static inline bool switch_gpu_addon_component_hint(const char *name, size_t length)
{
    if (switch_gpu_addon_name_kind(name, length) != SWITCH_GPU_ADDON_NONE)
        return true;
    return (length == 10 && !memcmp(name, "Extensions", 10)) || (length == 4 && !memcmp(name, "ngpu", 4)) ||
           (length == 6 && !memcmp(name, "addons", 6));
}

#endif
