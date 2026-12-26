#include <gtest/gtest.h>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "../../bazel/testing/source_text.h"
#include "../switch/include/switch/bootstrap_rules.h"
#include "../switch/include/switch/compat_inject_rules.h"

namespace {
using user_addr_t = uintptr_t;
constexpr int Z_WAITOK = 1, Z_NOFAIL = 2, UIO_SYSSPACE = 0;
constexpr int VSUID = 04000, VSGID = 02000;
constexpr bool TRUE = true;
bool fail_kalloc_data = false;

char *kalloc_data(size_t size, int flags)
{
    EXPECT_FALSE((flags & Z_NOFAIL) && size > 16384u);
    if (fail_kalloc_data || ((flags & Z_NOFAIL) && size > 16384u))
        return nullptr;
    return static_cast<char *>(std::malloc(size));
}

void kfree_data(void *value, size_t)
{
    std::free(value);
}

struct vnode_attr {
    unsigned va_mode;
};

struct image_params {
    void *ip_vp = nullptr;
    char *ip_endargv = nullptr, *ip_strendp = nullptr;
    int ip_strspace = 0, ip_argspace = 0;
    unsigned ip_envc = 0;
    bool ip_switch_tweaks = false;
    const char *ip_switch_compat = nullptr;
    vnode_attr *ip_vattr = nullptr;
    vnode_attr *ip_origvattr = nullptr;
};

bool bootstrap_ready = false;
const char *compat_target_library = nullptr;

bool switch_bootstrap_target(void *vp)
{
    return vp && bootstrap_ready;
}

const char *switch_compat_target(void *vp)
{
    return vp ? compat_target_library : nullptr;
}

int exec_add_user_string(image_params *image, user_addr_t value, int, bool)
{
    const auto *text = reinterpret_cast<const char *>(value);
    const size_t length = std::strlen(text) + 1;
    if (length > static_cast<size_t>(image->ip_argspace) || length > static_cast<size_t>(image->ip_strspace))
        return E2BIG;
    std::memcpy(image->ip_strendp, text, length);
    image->ip_strendp += length;
    image->ip_strspace -= static_cast<int>(length);
    image->ip_argspace -= static_cast<int>(length);
    return 0;
}

#include "bootstrap_environment_17.h"
#include "bootstrap_environment_27.h"
#include "compat_environment_17.h"
#include "compat_environment_27.h"

TEST(CompatInjectRules, MatchesBroadAppleIDTargetsAndPretranslatedPaths)
{
    EXPECT_STREQ(switch_compat_library_for_path("/usr/libexec/locationd", false, false),
                 SWITCH_COMPAT_LOCATION_LIBRARY);
    EXPECT_STREQ(
        switch_compat_library_for_path("/private/var/Switch/pretranslated/usr/libexec/locationd", false, false),
        SWITCH_COMPAT_LOCATION_LIBRARY);
    EXPECT_STREQ(switch_compat_library_for_path("/usr/libexec/mobileactivationd", false, false),
                 SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES);
    EXPECT_STREQ(
        switch_compat_library_for_path("/private/var/Switch/pretranslated/usr/libexec/mobileactivationd", false, false),
        SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES);
    for (const char *path : {
             "/System/Library/PrivateFrameworks/AuthKit.framework/akd",
             "/System/Library/Frameworks/Accounts.framework/accountsd",
             "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored",
             "/System/Library/PrivateFrameworks/iTunesStore.framework/Support/itunesstored",
             "/System/Library/PrivateFrameworks/iTunesCloud.framework/Support/itunescloudd",
             "/System/Library/PrivateFrameworks/AppleMediaServices.framework/amsaccountsd",
             "/System/Library/PrivateFrameworks/AppleMediaServicesUI.framework/amsengagementd",
             "/System/Library/Frameworks/StoreKit.framework/Support/storekitd",
             "/System/Library/PrivateFrameworks/AppleAccountUI.framework/PlugIns/AAUIFollowUpExtension.appex/"
             "AAUIFollowUpExtension",
             "/System/Cryptexes/App/usr/libexec/AuthenticationServicesAgent",
             "/System/Cryptexes/OS/System/Library/PrivateFrameworks/AuthKit.framework/akd",
             "/Applications/AppStore.app/AppStore",
             "/Applications/Preferences.app/Preferences",
             "/Applications/Podcasts.app/Podcasts",
             "/Applications/Music.app/Music",
             "/System/Applications/AppStore.app/AppStore",
             "/private/var/Switch/pretranslated/Applications/AppStore.app/AppStore",
             "/usr/libexec/adid",
             "/usr/libexec/appleaccountd",
             "/usr/libexec/promotedcontentd",
             "/private/var/containers/Bundle/Application/11111111-2222-3333-4444-555555555555/AppStore.app/AppStore",
             "/var/containers/Bundle/Application/11111111-2222-3333-4444-555555555555/Music.app/Music",
         }) {
        EXPECT_STREQ(switch_compat_library_for_path(path, false, false), SWITCH_COMPAT_APPLEID_LIBRARY) << path;
    }
}

TEST(CompatInjectRules, RejectsDeniedSystemPathsTraversalAndRespectsFeatureKillSwitches)
{
    for (const char *path : {
             static_cast<const char *>(nullptr),
             "",
             "/",
             "usr/libexec/locationd",
             "/sbin/launchd",
             "/usr/bin/ssh",
             "/usr/sbin/fairplayd.A2",
             "/usr/sbin/cfprefsd",
             "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
             "/System/Library/CoreServices/ReportCrash",
             "/System/Library/ExtensionKit/Extensions/com.apple.fskit.exfat.appex/com.apple.fskit.exfat",
             "/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.WebContent.xpc/"
             "com.apple.WebKit.WebContent",
             "/System/Library/PrivateFrameworks/BlastDoor.framework/XPCServices/BlastDoorService.xpc/BlastDoorService",
             "/System/Library/Frameworks/CryptoTokenKit.framework/ctkd",
             "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd",
             "/System/Library/PrivateFrameworks/UserFS.framework/userfsd",
             "/System/Library/PrivateFrameworks/UVFSXPCService.framework/XPCServices/UVFSService.xpc/UVFSService",
             "/System/Library/PrivateFrameworks/TCC.framework/Support/tccd",
             "/System/Library/PrivateFrameworks/CoreAnalytics.framework/Support/analyticsd",
             "/System/Library/Frameworks/GSS.framework/Helpers/GSSCred",
             "/System/Library/DriverExtensions/Example.dext/Example",
             "/Applications/SwitchHWTest.app/SwitchHWTest",
             "/Applications/SwitchHWTest27e.app/SwitchHWTest27e",
             "/Applications/SwitchInstaller.app/SwitchInstaller",
             "/Applications/Spotlight.app/Spotlight",
             "/Applications/WidgetRenderer_Default.app/WidgetRenderer_Default",
             "/Applications/PencilPairingAngel.app/PencilPairingAngel",
             "/Applications/MobileTimer.app/PlugIns/WorldClockWidget.appex/WorldClockWidget",
             "/System/Applications/Photos.app/PlugIns/PhotosReliveWidget.appex/PhotosReliveWidget",
             "/private/var/containers/Bundle/Application/11111111-2222-3333-4444-555555555555/App.app/PlugIns/"
             "Widget.appex/Widget",
             "/System/Library/PrivateFrameworks/ChronoCore.framework/Support/chronod",
             "/System/Library/PrivateFrameworks/CrashReporterSupport.framework/ReportCrashService",
             "/System/Library/PrivateFrameworks/BiomeStorage.framework/Support/biomed",
             "/System/Library/PrivateFrameworks/AudioToolboxCore.framework/XPCServices/AudioConverterService.xpc/"
             "AudioConverterService",
             "/usr/libexec/seputil",
             "/usr/libexec/dirs_cleaner",
             "/usr/libexec/cc_fips_test",
             "/usr/libexec/mobile_obliterator",
             "/usr/libexec/MSUEarlyBootTask",
             "/usr/libexec/mobileassetd",
             "/usr/libexec/powerdatad",
             "/usr/libexec/backupd",
             "/usr/libexec/airplayd",
             "/usr/libexec/fitcored",
             "/usr/libexec/sapd",
             "/usr/libexec/modern-adi",
             "/usr/libexec/joyconpaird",
             "/usr/libexec/SwitchShaderCompiler",
             "/usr/libexec/switch-aotd",
             "/usr/libexec/switch-appregd",
             "/usr/libexec/securityd",
             "/usr/libexec/trustd",
             "/usr/libexec/keybagd",
             "/usr/libexec/amfid",
             "/usr/libexec/xpcproxy",
             "/usr/libexec/logd",
             "/usr/libexec/watchdogd",
             "/usr/libexec/runningboardd",
             "/usr/libexec/backboardd",
             "/usr/libexec/containermanagerd",
             "/usr/libexec/installd",
             "/private/var/containers/Bundle/Application/./AppStore.app/AppStore",
             "/private/var/containers/Bundle/Application/../AppStore.app/AppStore",
             "/private/var/containers/Bundle/Application//AppStore.app/AppStore",
             "/Applications/AppStore.app/",
             "/private/var/Switch/pretranslated_other/usr/libexec/locationd",
         }) {
        EXPECT_EQ(switch_compat_library_for_path(path, false, false), nullptr) << (path ? path : "(null)");
    }
    EXPECT_EQ(switch_compat_library_for_path("/usr/libexec/locationd", true, false), nullptr);
    EXPECT_STREQ(switch_compat_library_for_path("/usr/libexec/mobileactivationd", true, false),
                 SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES);
    EXPECT_STREQ(switch_compat_library_for_path("/usr/libexec/locationd", false, true), SWITCH_COMPAT_LOCATION_LIBRARY);
    EXPECT_EQ(switch_compat_library_for_path("/usr/libexec/mobileactivationd", false, true), nullptr);
    EXPECT_EQ(switch_compat_library_for_path("/System/Library/PrivateFrameworks/AuthKit.framework/akd", false, true),
              nullptr);
    EXPECT_EQ(switch_compat_library_for_path("/private/var/containers/Bundle/Application/UUID/AppStore.app/AppStore",
                                             false, true),
              nullptr);
}

TEST(CompatInjectEnvironment, ComposesWithCallerAndBootstrapLibrariesWithoutDuplicates)
{
    for (const auto &[compat, bootstrap] : {
             std::pair{switch_compat_environment_17, switch_bootstrap_environment_17},
             std::pair{switch_compat_environment_27, switch_bootstrap_environment_27},
         }) {
        std::array<char, 2048> storage{};
        image_params image{};
        image.ip_endargv = storage.data();
        image.ip_strendp = storage.data();
        image.ip_strspace = static_cast<int>(storage.size());
        image.ip_argspace = static_cast<int>(storage.size());
        image.ip_switch_compat = SWITCH_COMPAT_LOCATION_LIBRARY;
        image.ip_switch_tweaks = true;
        for (const auto *entry : {"A=one", "DYLD_INSERT_LIBRARIES=/caller/a.dylib", "B=two"}) {
            ASSERT_EQ(exec_add_user_string(&image, CAST_USER_ADDR_T(entry), 0, true), 0);
            image.ip_argspace -= sizeof(void *);
            ++image.ip_envc;
        }
        ASSERT_EQ(compat(&image, sizeof(void *)), 0);
        ASSERT_EQ(compat(&image, sizeof(void *)), 0);
        ASSERT_EQ(bootstrap(&image, sizeof(void *)), 0);
        std::vector<std::string> values;
        for (const char *entry = storage.data(); entry < image.ip_strendp; entry += std::strlen(entry) + 1)
            values.emplace_back(entry);
        EXPECT_EQ(image.ip_envc, 3u);
        EXPECT_EQ(values, (std::vector<std::string>{
                              "A=one",
                              "B=two",
                              "DYLD_INSERT_LIBRARIES=/caller/a.dylib:" SWITCH_COMPAT_LOCATION_LIBRARY
                              ":" SWITCH_BOOTSTRAP_INJECTOR,
                          }));
        EXPECT_EQ(image.ip_argspace, static_cast<int>(storage.size()) -
                                         static_cast<int>(image.ip_strendp - storage.data()) -
                                         static_cast<int>(image.ip_envc * sizeof(void *)));
    }
}

TEST(CompatInjectEnvironment, HandlesLargeEnvironmentAndAllocationFailure)
{
    for (auto compat : {switch_compat_environment_17, switch_compat_environment_27}) {
        std::vector<char> storage(64 * 1024, '\0');
        image_params image{};
        image.ip_endargv = storage.data();
        image.ip_strendp = storage.data();
        image.ip_strspace = static_cast<int>(storage.size());
        image.ip_argspace = static_cast<int>(storage.size());
        image.ip_switch_compat = SWITCH_COMPAT_APPLEID_LIBRARY;
        std::string large = "BIG=" + std::string(40 * 1024, 'x');
        ASSERT_EQ(exec_add_user_string(&image, CAST_USER_ADDR_T(large.c_str()), 0, true), 0);
        image.ip_argspace -= sizeof(void *);
        ++image.ip_envc;
        ASSERT_EQ(compat(&image, sizeof(void *)), 0);
        EXPECT_EQ(image.ip_envc, 2u);

        fail_kalloc_data = true;
        EXPECT_EQ(compat(&image, sizeof(void *)), ENOMEM);
        fail_kalloc_data = false;
    }
}

TEST(CompatInjectEnvironment, ExcludesSetIdImagesAndInactiveTargets)
{
    compat_target_library = SWITCH_COMPAT_APPLEID_LIBRARY;
    bootstrap_ready = true;
    for (const auto &[compat_snapshot, bootstrap_snapshot] : {
             std::pair{switch_compat_snapshot_17, switch_bootstrap_snapshot_17},
             std::pair{switch_compat_snapshot_27, switch_bootstrap_snapshot_27},
         }) {
        vnode_attr current{0755}, original{0755};
        image_params image{};
        image.ip_vp = &current;
        image.ip_vattr = &current;
        image.ip_origvattr = &original;
        compat_snapshot(&image);
        bootstrap_snapshot(&image);
        EXPECT_STREQ(image.ip_switch_compat, SWITCH_COMPAT_APPLEID_LIBRARY);
        EXPECT_TRUE(image.ip_switch_tweaks);
        for (const unsigned mode : {0755u | VSUID, 0755u | VSGID}) {
            current.va_mode = mode;
            original.va_mode = 0755;
            compat_snapshot(&image);
            bootstrap_snapshot(&image);
            EXPECT_EQ(image.ip_switch_compat, nullptr);
            EXPECT_FALSE(image.ip_switch_tweaks);
            current.va_mode = 0755;
            original.va_mode = mode;
            compat_snapshot(&image);
            bootstrap_snapshot(&image);
            EXPECT_EQ(image.ip_switch_compat, nullptr);
            EXPECT_FALSE(image.ip_switch_tweaks);
        }
    }
}

TEST(CompatInjectSource, BothKernelsGateCompatFlagOnPlatformBinaryAndNeverCopyOnFork)
{
    for (const char *version : {"10063.141.1", "12377.121.6"}) {
        const std::string base = std::string("../xnu-") + version + "/bsd/";
        const auto exec = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "kern/kern_exec.c"));
        EXPECT_TRUE(exec.before("switch_compat_environment(imgp, new_ptr_size)",
                                "switch_bootstrap_environment(imgp, new_ptr_size)"));
        EXPECT_TRUE(
            exec.has("switch_compat_exec(p, imgp->ip_switch_compat != NULL && csproc_get_platform_binary(p));"));
        const auto fields = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "sys/imgact.h"));
        EXPECT_TRUE(fields.has("const char *ip_switch_compat;"));
    }
}
}
