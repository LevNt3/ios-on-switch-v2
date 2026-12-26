#include "BionicInternal.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static _Thread_local int linux_errno;

static int darwin_to_linux_errno(int error)
{
    switch (error) {
    case 0:
        return 0;
    case EAGAIN:
        return 11;
    case EDEADLK:
        return 35;
    case ENAMETOOLONG:
        return 36;
    case ENOLCK:
        return 37;
    case ENOSYS:
        return 38;
    case ENOTEMPTY:
        return 39;
    case ELOOP:
        return 40;
    case EOPNOTSUPP:
        return 95;
    case EADDRINUSE:
        return 98;
    case EADDRNOTAVAIL:
        return 99;
    case ECONNRESET:
        return 104;
    case ENOTCONN:
        return 107;
    case ETIMEDOUT:
        return 110;
    case ECONNREFUSED:
        return 111;
    default:
        return error;
    }
}

void switch_bionic_sync_errno(void)
{
    linux_errno = darwin_to_linux_errno(errno);
}

SWITCH_BIONIC_EXPORT int *switch_bionic___errno(void)
{
    switch_bionic_log("__errno");
    switch_bionic_sync_errno();
    return &linux_errno;
}

void switch_bionic_convert_stat(const struct stat *source, struct linux_aarch64_stat *destination)
{
    memset(destination, 0, sizeof(*destination));
    destination->st_dev = (uint64_t)source->st_dev;
    destination->st_ino = (uint64_t)source->st_ino;
    destination->st_mode = (uint32_t)source->st_mode;
    destination->st_nlink = (uint32_t)source->st_nlink;
    destination->st_uid = (uint32_t)source->st_uid;
    destination->st_gid = (uint32_t)source->st_gid;
    destination->st_rdev = (uint64_t)source->st_rdev;
    destination->st_size = source->st_size;
    destination->st_blksize = (int32_t)source->st_blksize;
    destination->st_blocks = source->st_blocks;
    destination->st_atime_sec = source->st_atimespec.tv_sec;
    destination->st_atime_nsec = source->st_atimespec.tv_nsec;
    destination->st_mtime_sec = source->st_mtimespec.tv_sec;
    destination->st_mtime_nsec = source->st_mtimespec.tv_nsec;
    destination->st_ctime_sec = source->st_ctimespec.tv_sec;
    destination->st_ctime_nsec = source->st_ctimespec.tv_nsec;
}

SWITCH_BIONIC_EXPORT int switch_bionic___cxa_atexit(void (*function)(void *), void *argument, void *dso)
{
    (void)function;
    (void)argument;
    (void)dso;
    return 0;
}

SWITCH_BIONIC_EXPORT void switch_bionic___cxa_finalize(void *dso)
{
    (void)dso;
}

SWITCH_BIONIC_EXPORT void *switch_bionic_malloc(size_t size)
{
    return malloc(size);
}

SWITCH_BIONIC_EXPORT void switch_bionic_free(void *pointer)
{
    free(pointer);
}

SWITCH_BIONIC_EXPORT char *switch_bionic_strncpy(char *destination, const char *source, size_t size)
{
    return strncpy(destination, source, size);
}

SWITCH_BIONIC_EXPORT uint32_t switch_bionic_arc4random(void)
{
    return arc4random();
}

SWITCH_BIONIC_EXPORT int switch_bionic_gettimeofday(struct timeval *timeval, void *timezone)
{
    int result = gettimeofday(timeval, timezone);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_clock_gettime(int linux_clock, struct timespec *timespec)
{
    clockid_t clock;
    switch (linux_clock) {
    case 0:
        clock = CLOCK_REALTIME;
        break;
    case 4:
        clock = CLOCK_MONOTONIC_RAW;
        break;
    case 7:
        clock = CLOCK_UPTIME_RAW;
        break;
    case 1:
    default:
        clock = CLOCK_MONOTONIC;
        break;
    }
    int result = clock_gettime(clock, timespec);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT unsigned int switch_bionic_sleep(unsigned int seconds)
{
    return sleep(seconds);
}

SWITCH_BIONIC_EXPORT int switch_bionic_open(const char *path, int linux_flags, uint32_t mode)
{
    int flags = linux_flags & 3;
    if (linux_flags & 00000100)
        flags |= O_CREAT;
    if (linux_flags & 00000200)
        flags |= O_EXCL;
    if (linux_flags & 00001000)
        flags |= O_TRUNC;
    if (linux_flags & 00002000)
        flags |= O_APPEND;
    if (linux_flags & 00004000)
        flags |= O_NONBLOCK;
    if (linux_flags & 02000000)
        flags |= O_CLOEXEC;
    if (path && path[0] != '/') {
        static char translated[4096];
        const char *directory = getenv("SWITCH_ADI_LIBRARY_DIRECTORY");
        if (directory) {
            int length = snprintf(translated, sizeof(translated), "%s/%s", directory, path);
            if (length >= 0 && length < (int)sizeof(translated))
                path = translated;
        }
    }
    int fd = flags & O_CREAT ? open(path, flags, (mode_t)(mode ? mode : 0644)) : open(path, flags);
    int saved = errno;
    switch_bionic_log("open(%s, 0x%x) = %d", path, linux_flags, fd);
    errno = saved;
    if (fd < 0)
        switch_bionic_sync_errno();
    return fd;
}

SWITCH_BIONIC_EXPORT int switch_bionic_lstat(const char *path, struct linux_aarch64_stat *buffer)
{
    struct stat metadata;
    int result = lstat(path, &metadata);
    if (!result && buffer)
        switch_bionic_convert_stat(&metadata, buffer);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_fstat(int fd, struct linux_aarch64_stat *buffer)
{
    struct stat metadata;
    int result = fstat(fd, &metadata);
    if (!result && buffer)
        switch_bionic_convert_stat(&metadata, buffer);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_close(int fd)
{
    int result = close(fd);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT ssize_t switch_bionic_read(int fd, void *buffer, size_t size)
{
    ssize_t result = read(fd, buffer, size);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT ssize_t switch_bionic_write(int fd, const void *buffer, size_t size)
{
    ssize_t result = write(fd, buffer, size);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_unlink(const char *path)
{
    int result = unlink(path);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_mkdir(const char *path, mode_t mode)
{
    int result = mkdir(path, mode);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_chmod(const char *path, mode_t mode)
{
    int result = chmod(path, mode);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_ftruncate(int fd, off_t length)
{
    int result = ftruncate(fd, length);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT mode_t switch_bionic_umask(mode_t mode)
{
    return umask(mode);
}

SWITCH_BIONIC_EXPORT int switch_bionic_flock(int fd, int operation)
{
    int result = flock(fd, operation);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

struct linux_sockaddr {
    uint16_t family;
    char data[14];
};

struct linux_ifreq {
    char name[16];

    union {
        struct linux_sockaddr address;
        struct linux_sockaddr hardware;
        int16_t flags;
        char padding[24];
    };
};

_Static_assert(sizeof(struct linux_ifreq) == 40, "Linux AArch64 ifreq ABI");

struct linux_ifconf {
    int32_t length;
    int32_t padding;

    union {
        char *buffer;
        struct linux_ifreq *requests;
    };
};

static bool primary_mac(uint8_t mac[6])
{
    struct ifaddrs *interfaces = NULL;
    if (getifaddrs(&interfaces))
        return false;
    bool found = false;
    for (struct ifaddrs *interface = interfaces; interface; interface = interface->ifa_next) {
        if (!interface->ifa_addr || interface->ifa_addr->sa_family != AF_LINK || interface->ifa_flags & IFF_LOOPBACK)
            continue;
        struct sockaddr_dl *link = (struct sockaddr_dl *)interface->ifa_addr;
        if (link->sdl_alen == 6 && !strncmp(interface->ifa_name, "en", 2)) {
            memcpy(mac, LLADDR(link), 6);
            found = true;
            break;
        }
    }
    freeifaddrs(interfaces);
    return found;
}

SWITCH_BIONIC_EXPORT int switch_bionic_socket(int domain, int type, int protocol)
{
    int result = socket(domain, type, protocol);
    if (result < 0)
        switch_bionic_sync_errno();
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_ioctl(int fd, unsigned long request, void *argument)
{
    (void)fd;
    if (request == 0x8912) {
        struct linux_ifconf *configuration = argument;
        if (configuration && configuration->buffer && configuration->length >= (int)sizeof(struct linux_ifreq)) {
            memset(configuration->requests, 0, sizeof(struct linux_ifreq));
            strncpy(configuration->requests[0].name, "wlan0", sizeof(configuration->requests[0].name));
            configuration->requests[0].address.family = AF_INET;
            configuration->length = sizeof(struct linux_ifreq);
        } else if (configuration) {
            configuration->length = sizeof(struct linux_ifreq);
        }
        return 0;
    }
    if (request == 0x8913) {
        struct linux_ifreq *interface = argument;
        if (interface)
            interface->flags = 0x1043;
        return 0;
    }
    if (request == 0x8927) {
        struct linux_ifreq *interface = argument;
        if (interface) {
            uint8_t mac[6] = {0x02, 0x48, 0x4b, 0x49, 0x4f, 0x53};
            primary_mac(mac);
            memset(&interface->hardware, 0, sizeof(interface->hardware));
            interface->hardware.family = 1;
            memcpy(interface->hardware.data, mac, 6);
        }
        return 0;
    }
    errno = ENOTTY;
    switch_bionic_sync_errno();
    return -1;
}
