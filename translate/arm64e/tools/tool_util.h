// SPDX-License-Identifier: GPL-2.0-only
#ifndef ARM64E_TOOLS_TOOL_UTIL_H
#define ARM64E_TOOLS_TOOL_UTIL_H

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static inline const uint8_t *a64x_mapfile(const char *path, uint64_t *sz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror(path);
        exit(1);
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror(path);
        close(fd);
        exit(1);
    }
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        perror(path);
        exit(1);
    }
    *sz = (uint64_t)st.st_size;
    return (const uint8_t *)p;
}

static inline void a64x_dsc_subcache_path(char *dst, size_t dstsz, const char *mainpath, const uint8_t *main_hdr,
                                          uint32_t sub_off, uint32_t idx)
{
    if (idx == 0)
        snprintf(dst, dstsz, "%s", mainpath);
    else
        snprintf(dst, dstsz, "%s%.32s", mainpath, (const char *)(main_hdr + sub_off + 56 * (idx - 1) + 24));
}

#endif
