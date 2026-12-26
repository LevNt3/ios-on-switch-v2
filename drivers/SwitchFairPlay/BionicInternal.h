#pragma once

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#ifndef SWITCH_DEBUG
#define SWITCH_DEBUG 0
#endif

#define SWITCH_BIONIC_EXPORT __attribute__((visibility("default")))

struct linux_aarch64_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t pad2;
    int64_t st_blocks;
    int64_t st_atime_sec;
    int64_t st_atime_nsec;
    int64_t st_mtime_sec;
    int64_t st_mtime_nsec;
    int64_t st_ctime_sec;
    int64_t st_ctime_nsec;
    int32_t unused_pad[2];
};

_Static_assert(sizeof(struct linux_aarch64_stat) == 128, "Linux AArch64 stat ABI");

static inline void switch_bionic_log(const char *format, ...)
{
#if SWITCH_DEBUG
    va_list arguments;
    va_start(arguments, format);
    fputs("[bionic] ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
#else
    (void)format;
#endif
}

void switch_bionic_sync_errno(void);
void *switch_bionic_adi_symbol(const char *name);
void *switch_bionic_adi_dlopen(const char *path);
void *switch_bionic_adi_dlsym(const char *name);
uint64_t switch_bionic_adi_read64(uint64_t address);
void switch_bionic_convert_stat(const struct stat *source, struct linux_aarch64_stat *destination);
uint64_t switch_bionic_stack_guard(void);
