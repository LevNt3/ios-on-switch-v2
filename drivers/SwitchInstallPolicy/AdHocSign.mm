// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "AdHocSign.h"
#import "MachOSignature.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static constexpr uint32_t kSwitchMaxFatArches = 64u;
static constexpr uint32_t kSwitchMaxFatAlign = 20u;

struct SwitchFatSlice {
    cpu_type_t cputype = 0;
    cpu_subtype_t cpusubtype = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t align = 0;
    uint32_t reserved = 0;
    bool needsSign = false;
    uint64_t newOffset = 0;
    uint64_t newSize = 0;
    SwitchSlicePlan plan;
};

struct SwitchDirEntry {
    std::string name;
    unsigned char type;
};

static int switch_create_temp_at(int dirfd, std::string &tmpName, NSError **error)
{
    pid_t pid = getpid();
    for (int attempt = 0; attempt < 32; ++attempt) {
        char candidate[64];
        snprintf(candidate, sizeof(candidate), ".SwitchSign.%d.%08x", (int)pid, arc4random());
        int fd = openat(dirfd, candidate, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            tmpName = candidate;
            return fd;
        }
        if (errno != EEXIST) {
            switch_sign_posix(error, errno);
            return -1;
        }
    }
    switch_sign_posix(error, EEXIST);
    return -1;
}

static BOOL switch_commit_temp_at(int dirfd, const char *targetName, const std::string &tmpName, int srcFd, int &tmpFd,
                                  const struct stat &status, NSError **error)
{
    int failure = 0;
    if (fchmod(tmpFd, status.st_mode & 0777) != 0)
        failure = errno;
    if (!failure && fchown(tmpFd, status.st_uid, status.st_gid) != 0 && errno != EPERM)
        failure = errno;
#ifdef F_GETPROTECTIONCLASS
    if (!failure) {
        int protection = fcntl(srcFd, F_GETPROTECTIONCLASS);
        if (protection >= 0)
            (void)fcntl(tmpFd, F_SETPROTECTIONCLASS, protection);
    }
#endif
    if (close(tmpFd) != 0 && !failure)
        failure = errno;
    tmpFd = -1;
    if (!failure && renameat(dirfd, tmpName.c_str(), dirfd, targetName) != 0)
        failure = errno;
    if (failure) {
        unlinkat(dirfd, tmpName.c_str(), 0);
        return switch_sign_posix(error, failure);
    }
    return YES;
}

static std::string switch_sanitize_identifier(NSString *candidate, const char *fallbackName)
{
    if ([candidate isKindOfClass:NSString.class] && candidate.length > 0) {
        NSData *utf8 = [candidate dataUsingEncoding:NSUTF8StringEncoding];
        if (utf8.length > 0 && utf8.length <= 4096 && memchr(utf8.bytes, 0, utf8.length) == nullptr)
            return std::string((const char *)utf8.bytes, utf8.length);
    }
    return std::string(fallbackName);
}

static SwitchAdHocSignResult switch_sign_thin(int dirfd, const char *name, int srcFd, const struct stat &status,
                                              NSString * (^resolveIdentifier)(void), NSError **error)
{
    SwitchSlicePlan plan;
    SwitchSliceStatus inspected = switch_inspect_slice(srcFd, 0, (uint64_t)status.st_size, plan, error);
    if (inspected == SwitchSliceStatus::Skip)
        return SwitchAdHocSignSkipped;
    if (inspected == SwitchSliceStatus::Failed)
        return SwitchAdHocSignFailed;

    std::string identifier = switch_sanitize_identifier(resolveIdentifier(), name);
    if (!switch_prepare_slice_signature(plan, (uint64_t)status.st_size, identifier, error))
        return SwitchAdHocSignFailed;

    std::string tmpName;
    int tmpFd = switch_create_temp_at(dirfd, tmpName, error);
    if (tmpFd < 0)
        return SwitchAdHocSignFailed;

    if (!switch_write_signed_slice(srcFd, 0, (uint64_t)status.st_size, tmpFd, plan, identifier, error)) {
        close(tmpFd);
        unlinkat(dirfd, tmpName.c_str(), 0);
        return SwitchAdHocSignFailed;
    }
    return switch_commit_temp_at(dirfd, name, tmpName, srcFd, tmpFd, status, error) ? SwitchAdHocSignSigned
                                                                                    : SwitchAdHocSignFailed;
}

static BOOL switch_is_macho_slice_magic(const uint8_t bytes[4])
{
    uint32_t raw = 0;
    memcpy(&raw, bytes, sizeof(raw));
    return raw == MH_MAGIC || raw == MH_CIGAM || raw == MH_MAGIC_64 || raw == MH_CIGAM_64;
}

static SwitchAdHocSignResult switch_sign_fat(int dirfd, const char *name, int srcFd, const struct stat &status,
                                             uint32_t fatMagic, NSString * (^resolveIdentifier)(void), NSError **error)
{
    uint64_t fileSize = (uint64_t)status.st_size;
    if (fileSize < 8)
        return SwitchAdHocSignSkipped;
    uint8_t header[8] = {};
    if (!switch_pread_full(srcFd, header, sizeof(header), 0, error))
        return SwitchAdHocSignFailed;

    const bool wide = (fatMagic == FAT_MAGIC_64);
    const uint32_t count = switch_get_be32(header + 4);
    if (count == 0 || count > kSwitchMaxFatArches)
        return SwitchAdHocSignSkipped;
    const size_t stride = wide ? sizeof(fat_arch_64) : sizeof(fat_arch);
    const uint64_t fatHdrSize = 8ull + (uint64_t)count * stride;
    if (fatHdrSize > fileSize)
        return SwitchAdHocSignSkipped;

    std::vector<uint8_t> table((size_t)fatHdrSize);
    if (!switch_pread_full(srcFd, table.data(), table.size(), 0, error))
        return SwitchAdHocSignFailed;

    std::vector<SwitchFatSlice> slices(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = table.data() + 8 + i * stride;
        auto &slice = slices[i];
        slice.cputype = (cpu_type_t)switch_get_be32(entry + 0);
        slice.cpusubtype = (cpu_subtype_t)switch_get_be32(entry + 4);
        if (wide) {
            slice.offset = switch_get_be64(entry + 8);
            slice.size = switch_get_be64(entry + 16);
            slice.align = switch_get_be32(entry + 24);
            slice.reserved = switch_get_be32(entry + 28);
        } else {
            slice.offset = switch_get_be32(entry + 8);
            slice.size = switch_get_be32(entry + 12);
            slice.align = switch_get_be32(entry + 16);
        }
        if (slice.offset < fatHdrSize || slice.size < 4 || slice.offset > fileSize ||
            slice.size > fileSize - slice.offset || slice.align > kSwitchMaxFatAlign)
            return SwitchAdHocSignSkipped;
        for (uint32_t j = 0; j < i; ++j) {
            if (slice.offset < slices[j].offset + slices[j].size && slices[j].offset < slice.offset + slice.size)
                return SwitchAdHocSignSkipped;
        }
        uint8_t sliceMagic[4] = {};
        if (!switch_pread_full(srcFd, sliceMagic, sizeof(sliceMagic), slice.offset, error))
            return SwitchAdHocSignFailed;
        if (!switch_is_macho_slice_magic(sliceMagic))
            return SwitchAdHocSignSkipped;
    }

    bool anyNeedsSign = false;
    for (auto &slice : slices) {
        SwitchSliceStatus inspected = switch_inspect_slice(srcFd, slice.offset, slice.size, slice.plan, error);
        if (inspected == SwitchSliceStatus::Failed)
            return SwitchAdHocSignFailed;
        if (inspected == SwitchSliceStatus::NeedsSign) {
            slice.needsSign = true;
            anyNeedsSign = true;
        }
    }
    if (!anyNeedsSign)
        return SwitchAdHocSignSkipped;

    std::string identifier = switch_sanitize_identifier(resolveIdentifier(), name);
    uint64_t cursor = fatHdrSize;
    for (auto &slice : slices) {
        if (slice.needsSign && !switch_prepare_slice_signature(slice.plan, slice.size, identifier, error))
            return SwitchAdHocSignFailed;
        uint64_t step = std::max<uint64_t>(16ull, 1ull << slice.align);
        uint64_t alignedOffset = 0;
        if (!switch_align_up(cursor, step, &alignedOffset)) {
            switch_sign_fail(error, @"Fat Mach-O slice offset overflow");
            return SwitchAdHocSignFailed;
        }
        uint64_t outSize = slice.needsSign ? slice.plan.newSliceSize : slice.size;
        if (alignedOffset > UINT64_MAX - outSize) {
            switch_sign_fail(error, @"Fat Mach-O size overflow");
            return SwitchAdHocSignFailed;
        }
        if (!wide && (alignedOffset > UINT32_MAX || outSize > UINT32_MAX || alignedOffset > UINT32_MAX - outSize)) {
            switch_sign_fail(error, @"Fat Mach-O exceeds 32-bit offset range");
            return SwitchAdHocSignFailed;
        }
        slice.newOffset = alignedOffset;
        slice.newSize = outSize;
        cursor = alignedOffset + outSize;
    }

    std::string tmpName;
    int tmpFd = switch_create_temp_at(dirfd, tmpName, error);
    if (tmpFd < 0)
        return SwitchAdHocSignFailed;

    BOOL ok = switch_write_zeros(tmpFd, fatHdrSize, error);
    uint64_t written = fatHdrSize;
    for (size_t i = 0; ok && i < slices.size(); ++i) {
        const auto &slice = slices[i];
        ok = switch_write_zeros(tmpFd, slice.newOffset - written, error);
        if (ok) {
            ok = slice.needsSign
                     ? switch_write_signed_slice(srcFd, slice.offset, slice.size, tmpFd, slice.plan, identifier, error)
                     : switch_copy_range(srcFd, slice.offset, slice.size, tmpFd, error);
        }
        written = slice.newOffset + slice.newSize;
    }
    if (ok) {
        switch_put_be32(table.data() + 0, fatMagic);
        switch_put_be32(table.data() + 4, count);
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t *entry = table.data() + 8 + i * stride;
            const auto &slice = slices[i];
            switch_put_be32(entry + 0, (uint32_t)slice.cputype);
            switch_put_be32(entry + 4, (uint32_t)slice.cpusubtype);
            if (wide) {
                switch_put_be64(entry + 8, slice.newOffset);
                switch_put_be64(entry + 16, slice.newSize);
                switch_put_be32(entry + 24, slice.align);
                switch_put_be32(entry + 28, slice.reserved);
            } else {
                switch_put_be32(entry + 8, (uint32_t)slice.newOffset);
                switch_put_be32(entry + 12, (uint32_t)slice.newSize);
                switch_put_be32(entry + 16, slice.align);
            }
        }
        ok = switch_pwrite_full(tmpFd, table.data(), table.size(), 0, error);
    }
    if (!ok) {
        close(tmpFd);
        unlinkat(dirfd, tmpName.c_str(), 0);
        return SwitchAdHocSignFailed;
    }
    return switch_commit_temp_at(dirfd, name, tmpName, srcFd, tmpFd, status, error) ? SwitchAdHocSignSigned
                                                                                    : SwitchAdHocSignFailed;
}

static SwitchAdHocSignResult switch_sign_open_file(int dirfd, const char *name, int srcFd, const struct stat &status,
                                                   NSString * (^resolveIdentifier)(void), NSError **error)
{
    if (!S_ISREG(status.st_mode) || status.st_size < 8)
        return SwitchAdHocSignSkipped;
    uint8_t magicBytes[4] = {};
    if (!switch_pread_full(srcFd, magicBytes, sizeof(magicBytes), 0, error))
        return SwitchAdHocSignFailed;
    uint32_t rawMagic = 0;
    memcpy(&rawMagic, magicBytes, sizeof(rawMagic));
    if (rawMagic == MH_MAGIC_64)
        return switch_sign_thin(dirfd, name, srcFd, status, resolveIdentifier, error);
    uint32_t beMagic = switch_get_be32(magicBytes);
    if (beMagic == FAT_MAGIC || beMagic == FAT_MAGIC_64)
        return switch_sign_fat(dirfd, name, srcFd, status, beMagic, resolveIdentifier, error);
    return SwitchAdHocSignSkipped;
}

static BOOL switch_skip_asset_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1])
        return NO;
    const char *ext = dot + 1;
    char lower[24];
    size_t len = 0;
    for (; ext[len]; ++len) {
        if (len >= sizeof(lower) - 1)
            return NO;
        lower[len] = (char)tolower((unsigned char)ext[len]);
    }
    lower[len] = '\0';
    static const char *const ignored[] = {
        "aac",     "aif",       "aiff",        "air",      "bmp",
        "bz2",     "caf",       "car",         "cer",      "crt",
        "css",     "csv",       "db",          "der",      "entitlements",
        "flac",    "gif",       "gz",          "h",        "heic",
        "heif",    "htm",       "html",        "icns",     "ico",
        "jpeg",    "jpg",       "js",          "json",     "m4a",
        "m4v",     "md",        "metal",       "metallib", "mobileprovision",
        "mom",     "mov",       "mp3",         "mp4",      "nib",
        "ogg",     "omo",       "otf",         "pdf",      "pem",
        "plist",   "png",       "sh",          "sql",      "sqlite",
        "sqlite3", "strings",   "stringsdict", "svg",      "switchentitlements",
        "tar",     "tif",       "tiff",        "ttc",      "ttf",
        "txt",     "wav",       "webm",        "webp",     "woff",
        "woff2",   "xcprivacy", "xml",         "xz",       "yaml",
        "yml",     "zip",
    };
    return std::binary_search(std::begin(ignored), std::end(ignored), lower, [](const char *a, const char *b) {
        return strcmp(a, b) < 0;
    });
}

static NSDictionary *switch_read_info_plist(int directory)
{
    int file = openat(directory, "Info.plist", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (file < 0)
        return nil;
    struct stat status = {};
    NSMutableData *data = nil;
    if (fstat(file, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0 &&
        status.st_size <= 64 * 1024 * 1024) {
        data = [NSMutableData dataWithLength:(NSUInteger)status.st_size];
        if (!switch_pread_full(file, data.mutableBytes, data.length, 0, nil))
            data = nil;
    }
    close(file);
    id plist = data ? [NSPropertyListSerialization propertyListWithData:data
                                                                options:NSPropertyListImmutable
                                                                 format:nil
                                                                  error:nil]
                    : nil;
    return [plist isKindOfClass:NSDictionary.class] ? plist : nil;
}

struct SwitchDirPlist {
    BOOL loaded = NO;
    NSDictionary *plist = nil;
};

static NSString *switch_resolve_bundle_identifier(int directory, NSString *dirName, NSString *fileName,
                                                  NSUInteger depth, NSString *rootExecutableName,
                                                  NSString *rootIdentifier, SwitchDirPlist *cache)
{
    if (!cache->loaded) {
        cache->plist = switch_read_info_plist(directory);
        cache->loaded = YES;
    }
    id bundleId = cache->plist[@"CFBundleIdentifier"];
    if ([bundleId isKindOfClass:NSString.class] && [bundleId length] > 0) {
        id bundleExec = cache->plist[@"CFBundleExecutable"];
        if ([bundleExec isKindOfClass:NSString.class] && [bundleExec isEqualToString:fileName])
            return bundleId;
        if (!bundleExec && dirName.length &&
            ([dirName hasSuffix:@".app"] || [dirName hasSuffix:@".framework"] || [dirName hasSuffix:@".appex"]) &&
            [fileName isEqualToString:dirName.stringByDeletingPathExtension])
            return bundleId;
    }
    if (depth == 0 && rootIdentifier.length > 0 && rootExecutableName.length > 0 &&
        [fileName isEqualToString:rootExecutableName])
        return rootIdentifier;
    return fileName;
}

static BOOL switch_sign_directory(int directory, NSString *dirName, NSUInteger depth, NSUInteger *entries,
                                  NSString *rootExecutableName, NSString *rootIdentifier, NSError **error)
{
    if (depth > 128)
        return switch_sign_posix(error, E2BIG);
    int enumeration = dup(directory);
    if (enumeration < 0)
        return switch_sign_posix(error, errno);
    DIR *stream = fdopendir(enumeration);
    if (!stream) {
        close(enumeration);
        return switch_sign_posix(error, errno);
    }

    // Snapshot entries before mutating the directory with atomic renames.
    std::vector<SwitchDirEntry> items;
    BOOL success = YES;
    errno = 0;
    while (struct dirent *entry = readdir(stream)) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (++*entries > 1024 * 1024) {
            success = switch_sign_posix(error, E2BIG);
            break;
        }
        const unsigned char type = entry->d_type;
        if (type != DT_DIR && type != DT_REG && type != DT_UNKNOWN)
            continue;
        if (type == DT_REG && switch_skip_asset_extension(entry->d_name))
            continue;
        items.push_back({entry->d_name, type});
    }
    if (success && errno)
        success = switch_sign_posix(error, errno);
    closedir(stream);
    if (!success)
        return NO;

    SwitchDirPlist plistCache;
    SwitchDirPlist *plistPtr = &plistCache;
    for (const auto &item : items) {
        const char *name = item.name.c_str();
        if (item.type == DT_DIR) {
            int child = openat(directory, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) {
                if (errno != ENOTDIR && errno != ELOOP && errno != ENOENT)
                    return switch_sign_posix(error, errno);
                continue;
            }
            @autoreleasepool {
                NSString *childName =
                    [[NSFileManager defaultManager] stringWithFileSystemRepresentation:name length:item.name.size()];
                success = switch_sign_directory(child, childName, depth + 1, entries, rootExecutableName,
                                                rootIdentifier, error);
            }
            close(child);
            if (!success)
                return NO;
            continue;
        }

        int file = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (file < 0) {
            if (errno != ELOOP && errno != ENOENT && errno != ENXIO)
                return switch_sign_posix(error, errno);
            continue;
        }
        struct stat status = {};
        if (fstat(file, &status) != 0) {
            int err = errno;
            close(file);
            return switch_sign_posix(error, err);
        }
        if (item.type == DT_UNKNOWN && S_ISDIR(status.st_mode)) {
            @autoreleasepool {
                NSString *childName =
                    [[NSFileManager defaultManager] stringWithFileSystemRepresentation:name length:item.name.size()];
                success = switch_sign_directory(file, childName, depth + 1, entries, rootExecutableName, rootIdentifier,
                                                error);
            }
            close(file);
            if (!success)
                return NO;
            continue;
        }
        if (S_ISREG(status.st_mode) && !switch_skip_asset_extension(name)) {
            NSError *fileError = nil;
            SwitchAdHocSignResult result = SwitchAdHocSignSkipped;
            @autoreleasepool {
                NSString *fileName =
                    [[NSFileManager defaultManager] stringWithFileSystemRepresentation:name length:item.name.size()];
                result = switch_sign_open_file(
                    directory, name, file, status,
                    ^NSString * {
                        return switch_resolve_bundle_identifier(directory, dirName, fileName, depth, rootExecutableName,
                                                                rootIdentifier, plistPtr);
                    },
                    &fileError);
            }
            close(file);
            if (result == SwitchAdHocSignFailed) {
                if (error)
                    *error = fileError;
                return NO;
            }
        } else {
            close(file);
        }
    }
    return YES;
}

SwitchAdHocSignResult switch_ad_hoc_sign_file(NSURL *fileURL, NSString *identifier, NSError **error)
{
    if (!fileURL.isFileURL) {
        switch_sign_posix(error, EINVAL);
        return SwitchAdHocSignFailed;
    }
    NSString *path = fileURL.path;
    NSString *name = path.lastPathComponent;
    NSString *parent = path.stringByDeletingLastPathComponent;
    if (!name.length || [name isEqualToString:@"/"] || !parent.length) {
        switch_sign_posix(error, EINVAL);
        return SwitchAdHocSignFailed;
    }
    NSString *resolvedParent = [NSURL fileURLWithPath:parent isDirectory:YES].URLByResolvingSymlinksInPath.path;
    int dirfd = open(resolvedParent.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd < 0) {
        switch_sign_posix(error, errno);
        return SwitchAdHocSignFailed;
    }
    int srcFd = openat(dirfd, name.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (srcFd < 0) {
        int err = errno;
        close(dirfd);
        if (err == ELOOP)
            return SwitchAdHocSignSkipped;
        switch_sign_posix(error, err);
        return SwitchAdHocSignFailed;
    }
    struct stat status = {};
    if (fstat(srcFd, &status) != 0) {
        int err = errno;
        close(srcFd);
        close(dirfd);
        switch_sign_posix(error, err);
        return SwitchAdHocSignFailed;
    }
    SwitchAdHocSignResult result = switch_sign_open_file(
        dirfd, name.fileSystemRepresentation, srcFd, status,
        ^NSString * {
            return identifier.length ? identifier : name;
        },
        error);
    close(srcFd);
    close(dirfd);
    return result;
}

BOOL switch_ad_hoc_sign_bundle(NSURL *bundleRoot, NSString *rootExecutableName, NSString *rootIdentifier,
                               NSError **error)
{
    NSString *resolvedRoot = bundleRoot.isFileURL ? bundleRoot.URLByResolvingSymlinksInPath.path : nil;
    int directory = resolvedRoot.length
                        ? open(resolvedRoot.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
                        : -1;
    if (directory < 0)
        return switch_sign_posix(error, resolvedRoot.length ? errno : EINVAL);
    NSUInteger entries = 0;
    BOOL success = switch_sign_directory(directory, resolvedRoot.lastPathComponent, 0, &entries, rootExecutableName,
                                         rootIdentifier, error);
    close(directory);
    return success;
}
