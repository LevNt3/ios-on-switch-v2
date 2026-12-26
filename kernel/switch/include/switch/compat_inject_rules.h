// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_COMPAT_INJECT_RULES_H
#define SWITCH_COMPAT_INJECT_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SWITCH_P_LCOMPAT                   0x02000000u
#define SWITCH_COMPAT_LOCATION_LIBRARY     "/usr/lib/libSwitchLocation.dylib"
#define SWITCH_COMPAT_ACTIVATION_LIBRARY   "/usr/lib/libSwitchActivation.dylib"
#define SWITCH_COMPAT_APPLEID_LIBRARY      "/usr/lib/libSwitchAppleID.dylib"
#define SWITCH_COMPAT_PRETRANSLATED_PREFIX "/private/var/Switch/pretranslated"
#define SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES \
    SWITCH_COMPAT_APPLEID_LIBRARY ":" SWITCH_COMPAT_ACTIVATION_LIBRARY

static inline bool switch_compat_path_clean(const char *path)
{
    if (!path || path[0] != '/' || !path[1])
        return false;
    for (const char *part = path + 1; *part;) {
        const char *slash = strchr(part, '/');
        const size_t len = slash ? (size_t)(slash - part) : strlen(part);
        if (!len || (len == 1 && part[0] == '.') || (len == 2 && part[0] == '.' && part[1] == '.'))
            return false;
        part += len;
        if (*part) {
            ++part;
            if (!*part)
                return false;
        }
    }
    return true;
}

static inline bool switch_compat_has_suffix(const char *str, size_t len, const char *suffix)
{
    const size_t suffix_len = strlen(suffix);
    return len > suffix_len && !memcmp(str + len - suffix_len, suffix, suffix_len);
}

static inline bool switch_compat_is_app_executable(const char *rel)
{
    const char *slash = strchr(rel, '/');
    if (!slash || slash == rel || slash[1] == '\0' || strchr(slash + 1, '/') != NULL)
        return false;
    const size_t bundle_len = (size_t)(slash - rel);
    if (!switch_compat_has_suffix(rel, bundle_len, ".app"))
        return false;
    static const char *const excluded_apps[] = {
        "SwitchHWTest.app", "SwitchHWTest27e.app",        "SwitchInstaller.app",
        "Spotlight.app",    "WidgetRenderer_Default.app", "PencilPairingAngel.app",
    };
    for (size_t i = 0; i < sizeof(excluded_apps) / sizeof(excluded_apps[0]); ++i) {
        const size_t excluded_len = strlen(excluded_apps[i]);
        if (bundle_len == excluded_len && !memcmp(rel, excluded_apps[i], bundle_len))
            return false;
    }
    return true;
}

static inline bool switch_compat_is_appleid_app(const char *path)
{
    static const char *const app_roots[] = {
        "/Applications/",
        "/System/Applications/",
    };
    for (size_t i = 0; i < sizeof(app_roots) / sizeof(app_roots[0]); ++i) {
        const size_t len = strlen(app_roots[i]);
        if (!strncmp(path, app_roots[i], len))
            return switch_compat_is_app_executable(path + len);
    }

    static const char *const container_roots[] = {
        "/private/var/containers/Bundle/Application/",
        "/var/containers/Bundle/Application/",
    };
    for (size_t i = 0; i < sizeof(container_roots) / sizeof(container_roots[0]); ++i) {
        const size_t len = strlen(container_roots[i]);
        if (strncmp(path, container_roots[i], len))
            continue;
        const char *uuid = path + len;
        const char *slash = strchr(uuid, '/');
        if (!slash || slash == uuid || slash[1] == '\0')
            return false;
        return switch_compat_is_app_executable(slash + 1);
    }
    return false;
}

static inline bool switch_compat_is_appleid_libexec(const char *path)
{
    static const char prefix[] = "/usr/libexec/";
    const size_t prefix_len = sizeof(prefix) - 1;
    if (strncmp(path, prefix, prefix_len))
        return false;
    const char *name = path + prefix_len;
    if (!name[0] || strchr(name, '/') != NULL)
        return false;

    static const char *const allowed_libexec[] = {
        "adid",
        "appleaccountd",
        "promotedcontentd",
        "akd",
        "accountsd",
        "amsaccountsd",
        "amsengagementd",
        "amsondevicestoraged",
        "appstored",
        "itunesstored",
        "itunescloudd",
        "storekitd",
        "cloudd",
        "cloudphotod",
        "cdpd",
        "followupd",
        "bookassetd",
        "bookdatastored",
        "gamed",
        "familycircled",
        "familynotificationd",
        "devicecheckd",
        "fairplaydeviceidentityd",
        "videosubscriptionsd",
        "AppSSODaemon",
        "AuthenticationServicesAgent",
        "ind",
        "passd",
        "icloudmailagent",
    };
    for (size_t i = 0; i < sizeof(allowed_libexec) / sizeof(allowed_libexec[0]); ++i) {
        if (!strcmp(name, allowed_libexec[i]))
            return true;
    }
    return false;
}

static inline bool switch_compat_is_appleid_framework(const char *path)
{
    static const char *const fw_roots[] = {
        "/System/Library/Frameworks/",
        "/System/Library/PrivateFrameworks/",
    };
    const char *rel = NULL;
    for (size_t i = 0; i < sizeof(fw_roots) / sizeof(fw_roots[0]); ++i) {
        const size_t len = strlen(fw_roots[i]);
        if (!strncmp(path, fw_roots[i], len)) {
            rel = path + len;
            break;
        }
    }
    if (!rel)
        return false;
    const char *slash = strchr(rel, '/');
    if (!slash || slash == rel || slash[1] == '\0')
        return false;
    const size_t fw_len = (size_t)(slash - rel);

    static const char *const allowed_frameworks[] = {
        "AuthKit.framework",
        "AuthKitUI.framework",
        "Accounts.framework",
        "AccountsDaemon.framework",
        "AppleAccount.framework",
        "AppleAccountUI.framework",
        "AppleMediaServices.framework",
        "AppleMediaServicesUI.framework",
        "AppleMediaServicesDynamic.framework",
        "AppStoreDaemon.framework",
        "AppStoreKit.framework",
        "AppStoreComponents.framework",
        "AppStoreOverlays.framework",
        "StoreKit.framework",
        "StoreServices.framework",
        "StoreBookkeeper.framework",
        "iTunesStore.framework",
        "iTunesCloud.framework",
        "HomeSharing.framework",
        "AuthenticationServices.framework",
        "AuthenticationServicesCore.framework",
        "CoreCDP.framework",
        "CoreCDPUI.framework",
        "CoreFollowUp.framework",
        "CloudKit.framework",
        "CloudKitDaemon.framework",
        "CloudServices.framework",
        "CloudPhotoLibrary.framework",
        "FamilyCircle.framework",
        "FamilyCircleUI.framework",
        "GameCenterFoundation.framework",
        "GameKitServices.framework",
        "PromotedContent.framework",
        "AdPlatforms.framework",
        "AdCore.framework",
        "AppleIDSSOAuthentication.framework",
        "AppleIDSetup.framework",
        "AppleIDSetupDaemon.framework",
        "SetupAssistant.framework",
        "SetupAssistantUI.framework",
        "BookLibraryCore.framework",
        "VideosUI.framework",
        "WatchListKit.framework",
        "PodcastsFoundation.framework",
        "FairPlayDeviceIdentity.framework",
        "DeviceCheckInternal.framework",
    };
    for (size_t i = 0; i < sizeof(allowed_frameworks) / sizeof(allowed_frameworks[0]); ++i) {
        const size_t name_len = strlen(allowed_frameworks[i]);
        if (fw_len == name_len && !memcmp(rel, allowed_frameworks[i], name_len))
            return true;
    }
    return false;
}

static inline bool switch_compat_is_appleid_target(const char *path)
{
    static const char *const cryptex_prefixes[] = {
        "/System/Cryptexes/OS",
        "/System/Cryptexes/App",
    };
    for (size_t i = 0; i < sizeof(cryptex_prefixes) / sizeof(cryptex_prefixes[0]); ++i) {
        const size_t len = strlen(cryptex_prefixes[i]);
        if (!strncmp(path, cryptex_prefixes[i], len) && path[len] == '/') {
            path += len;
            break;
        }
    }
    return switch_compat_is_appleid_app(path) || switch_compat_is_appleid_libexec(path) ||
           switch_compat_is_appleid_framework(path);
}

static inline const char *switch_compat_library_for_path(const char *path, bool location_disabled,
                                                         bool appleid_disabled)
{
    if (!switch_compat_path_clean(path))
        return NULL;
    const size_t pretranslated_len = sizeof(SWITCH_COMPAT_PRETRANSLATED_PREFIX) - 1;
    if (!strncmp(path, SWITCH_COMPAT_PRETRANSLATED_PREFIX, pretranslated_len) && path[pretranslated_len] == '/')
        path += pretranslated_len;
    if (!strcmp(path, "/usr/libexec/locationd"))
        return location_disabled ? NULL : SWITCH_COMPAT_LOCATION_LIBRARY;
    if (appleid_disabled)
        return NULL;
    if (!strcmp(path, "/usr/libexec/mobileactivationd"))
        return SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES;
    if (!switch_compat_is_appleid_target(path))
        return NULL;
    return SWITCH_COMPAT_APPLEID_LIBRARY;
}

#endif
