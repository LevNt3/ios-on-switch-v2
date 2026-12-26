// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "steady_state.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

static NSString *const kSteadyRegister = @"Register";
static NSString *const kSteadyUnregister = @"Unregister";
static NSString *const kSteadyIdentifier = @"BundleIdentifier";
static NSString *const kSteadyToken = @"Token";

static NSString *switch_os_build(NSString *overrideBuild)
{
    if (overrideBuild.length)
        return overrideBuild;
    char build[64] = {0};
    size_t size = sizeof(build);
    if (sysctlbyname("kern.osversion", build, &size, NULL, 0) || !build[0])
        return nil;
    build[sizeof(build) - 1] = '\0';
    return @(build);
}

static NSString *switch_file_mod_token(NSString *path, BOOL allowMissing)
{
    struct stat st;
    if (stat(path.fileSystemRepresentation, &st))
        return allowMissing && errno == ENOENT ? @"absent" : nil;
    if (!S_ISREG(st.st_mode))
        return nil;
    return [NSString stringWithFormat:@"%u:%llu:%lld:%ld.%09ld", (unsigned)st.st_dev, (unsigned long long)st.st_ino,
                                      (long long)st.st_size, st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec];
}

static NSString *switch_file_birth_mod_token(NSString *path, BOOL allowMissing)
{
    struct stat st;
    if (lstat(path.fileSystemRepresentation, &st))
        return allowMissing && errno == ENOENT ? @"absent" : nil;
    if (!S_ISREG(st.st_mode))
        return nil;
    return [NSString stringWithFormat:@"%u:%llu:%ld.%09ld:%ld.%09ld", (unsigned)st.st_dev,
                                      (unsigned long long)st.st_ino, st.st_birthtimespec.tv_sec,
                                      st.st_birthtimespec.tv_nsec, st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec];
}

static NSArray<NSString *> *switch_ls_store_anchors(NSString *internalDaemonRoot)
{
    DIR *root = opendir(internalDaemonRoot.fileSystemRepresentation);
    if (!root)
        return nil;
    NSMutableArray<NSString *> *anchors = [NSMutableArray new];
    struct dirent *entry = NULL;
    while ((entry = readdir(root)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        NSString *uuid = @(entry->d_name);
        if (!uuid.length)
            continue;
        NSString *caches =
            [[internalDaemonRoot stringByAppendingPathComponent:uuid] stringByAppendingPathComponent:@"Library/Caches"];
        DIR *dir = opendir(caches.fileSystemRepresentation);
        if (!dir)
            continue;
        struct dirent *cacheEntry = NULL;
        while ((cacheEntry = readdir(dir)) != NULL) {
            const char *name = cacheEntry->d_name;
            static const char prefix[] = "com.apple.LaunchServices-";
            static const char suffix[] = ".csstore";
            const size_t len = strlen(name);
            if (len < sizeof(prefix) - 1 + sizeof(suffix) - 1 || strncmp(name, prefix, sizeof(prefix) - 1) ||
                strcmp(name + len - (sizeof(suffix) - 1), suffix))
                continue;
            NSString *fileName = @(name);
            NSString *fullPath = [caches stringByAppendingPathComponent:fileName];
            struct stat st;
            if (!lstat(fullPath.fileSystemRepresentation, &st) && S_ISREG(st.st_mode)) {
                [anchors addObject:[NSString stringWithFormat:@"%@/%@|%u:%llu:%ld.%09ld", uuid, fileName,
                                                              (unsigned)st.st_dev, (unsigned long long)st.st_ino,
                                                              st.st_birthtimespec.tv_sec, st.st_birthtimespec.tv_nsec]];
            }
        }
        closedir(dir);
    }
    closedir(root);
    if (!anchors.count)
        return nil;
    [anchors sortUsingSelector:@selector(compare:)];
    return anchors;
}

static NSArray<NSString *> *switch_overlay_apps_fingerprint(NSString *overlayApplications, NSString *applications)
{
    DIR *dir = opendir(overlayApplications.fileSystemRepresentation);
    if (!dir)
        return errno == ENOENT ? @[] : nil;
    NSMutableArray<NSString *> *names = [NSMutableArray new];
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        NSString *name = @(entry->d_name);
        if (name.length && [name.pathExtension isEqualToString:@"app"])
            [names addObject:name];
    }
    closedir(dir);
    [names sortUsingSelector:@selector(compare:)];

    NSMutableArray<NSString *> *records = [NSMutableArray arrayWithCapacity:names.count];
    for (NSString *name in names) {
        NSString *infoPath =
            [[applications stringByAppendingPathComponent:name] stringByAppendingPathComponent:@"Info.plist"];
        NSString *token = switch_file_mod_token(infoPath, NO);
        if (!token)
            return nil;
        [records addObject:[NSString stringWithFormat:@"%@|%@", name, token]];
    }
    return records;
}

static NSString *switch_installer_fingerprint(NSString *installerApp)
{
    struct stat dirSt;
    if (stat(installerApp.fileSystemRepresentation, &dirSt))
        return errno == ENOENT ? @"absent" : nil;
    if (!S_ISDIR(dirSt.st_mode))
        return nil;
    return switch_file_mod_token([installerApp stringByAppendingPathComponent:@"Info.plist"], NO);
}

NSDictionary *switch_steady_state_compute(const SwitchSteadyStatePaths *paths)
{
    if (!paths)
        return nil;
    struct stat sentinelSt;
    if (!lstat(paths->migrationSentinel.fileSystemRepresentation, &sentinelSt) || errno != ENOENT)
        return nil;

    NSString *osBuild = switch_os_build(paths->osBuild);
    NSArray<NSString *> *lsStores = switch_ls_store_anchors(paths->internalDaemonRoot);
    NSArray<NSString *> *overlayApps = switch_overlay_apps_fingerprint(paths->overlayApplications, paths->applications);
    NSString *installer = switch_installer_fingerprint(paths->installerApp);
    NSString *migrationMarker = switch_file_birth_mod_token(paths->migrationMarker, YES);
    NSString *migrationPrefs = switch_file_mod_token(paths->migrationPrefs, YES);
    if (!osBuild || !lsStores.count || !overlayApps || !installer || !migrationMarker || !migrationPrefs)
        return nil;

    return @{
        @"Version" : @1,
        @"OSBuild" : osBuild,
        @"LSStores" : lsStores,
        @"OverlayApps" : overlayApps,
        @"Installer" : installer,
        @"MigrationMarker" : migrationMarker,
        @"MigrationPrefs" : migrationPrefs,
    };
}

BOOL switch_steady_state_matches(const SwitchSteadyStatePaths *paths, NSArray<NSString *> **prunedApplied)
{
    if (prunedApplied)
        *prunedApplied = nil;
    if (!paths)
        return NO;

    NSArray *listed = [NSArray arrayWithContentsOfFile:paths->appliedPath];
    NSSet *applied = [NSSet setWithArray:listed ?: @[]];
    NSMutableSet<NSString *> *journalTokens = [NSMutableSet new];

    struct stat journalSt;
    if (!lstat(paths->journalPath.fileSystemRepresentation, &journalSt)) {
        NSDictionary *journal = [NSDictionary dictionaryWithContentsOfFile:paths->journalPath];
        if (![journal isKindOfClass:NSDictionary.class])
            return NO;
        for (NSString *stage in @[ kSteadyUnregister, kSteadyRegister ]) {
            id byPath = journal[stage];
            if (!byPath)
                continue;
            if (![byPath isKindOfClass:NSDictionary.class])
                return NO;
            for (NSString *path in byPath) {
                if (![path isKindOfClass:NSString.class])
                    return NO;
                NSDictionary *entry = byPath[path];
                const BOOL app = path.pathComponents.count == 3 && [path hasPrefix:@"/Applications/"] &&
                                 [path.pathExtension isEqualToString:@"app"];
                if (!app || ![entry isKindOfClass:NSDictionary.class] ||
                    ![entry[kSteadyToken] isKindOfClass:NSString.class] ||
                    ![entry[kSteadyIdentifier] isKindOfClass:NSString.class])
                    return NO;
                NSString *token = entry[kSteadyToken];
                if (![applied containsObject:token])
                    return NO;
                [journalTokens addObject:token];
            }
        }
    } else if (errno != ENOENT) {
        return NO;
    }

    NSDictionary *saved = [NSDictionary dictionaryWithContentsOfFile:paths->statePath];
    if (![saved isKindOfClass:NSDictionary.class])
        return NO;
    NSDictionary *current = switch_steady_state_compute(paths);
    if (!current || ![saved isEqualToDictionary:current])
        return NO;

    if (prunedApplied && ![journalTokens isEqualToSet:applied])
        *prunedApplied = [journalTokens.allObjects sortedArrayUsingSelector:@selector(compare:)];
    return YES;
}

BOOL switch_steady_state_save(const SwitchSteadyStatePaths *paths, NSError **error)
{
    NSDictionary *current = switch_steady_state_compute(paths);
    if (!current)
        return NO;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:current
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0
                                                               error:error];
    return data && [data writeToFile:paths->statePath
                             options:NSDataWritingAtomic | NSDataWritingFileProtectionNone
                               error:error];
}
