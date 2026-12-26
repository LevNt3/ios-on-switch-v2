// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

#include "bootstrap/ctl/ctl_system.h"

#include <dlfcn.h>
#include <limits.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <string>
#include <vector>

#include "bootstrap/ctl/ctl_codec.h"
#include "bootstrap/ctl/ctl_display.h"
#include "bootstrap/ctl/ctl_hid.h"

extern "C" int proc_listallpids(void *, int);
extern "C" int proc_pidpath(int, void *, uint32_t);

@protocol SwitchCtlFBSOptions <NSObject>
+ (instancetype)optionsWithDictionary:(NSDictionary *)dictionary;
@end

@protocol SwitchCtlFBSOpenService <NSObject>
+ (instancetype)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString *)bundleID
            withOptions:(id)options
             completion:(void (^)(id process, NSError *error))completion;
@end

@protocol SwitchCtlLSWorkspace <NSObject>
+ (instancetype)defaultWorkspace;
- (BOOL)openApplicationWithBundleID:(NSString *)bundleID;
@end

namespace {
bool readSysctlString(const char *name, std::string *out)
{
    size_t size = 0;
    if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size == 0)
        return false;
    std::string buf(size, '\0');
    if (sysctlbyname(name, buf.data(), &size, nullptr, 0) != 0)
        return false;
    while (!buf.empty() && buf.back() == '\0')
        buf.pop_back();
    *out = std::move(buf);
    return true;
}

bool readSysctlInt(const char *name, int64_t *out)
{
    int64_t val = 0;
    size_t size = sizeof(val);
    if (sysctlbyname(name, &val, &size, nullptr, 0) != 0)
        return false;
    if (size == sizeof(int32_t)) {
        int32_t v32 = 0;
        memcpy(&v32, &val, sizeof(v32));
        *out = v32;
    } else {
        *out = val;
    }
    return true;
}

std::string queryForegroundApp()
{
    void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
    if (!sbs)
        return {};
    using FrontmostFn = CFStringRef (*)(void);
    const auto fn = reinterpret_cast<FrontmostFn>(dlsym(sbs, "SBSCopyFrontmostApplicationDisplayIdentifier"));
    if (!fn)
        return {};
    CFStringRef cf = fn();
    if (!cf)
        return {};
    NSString *ns = CFBridgingRelease(cf);
    return ns.UTF8String ? std::string(ns.UTF8String) : std::string();
}

struct ProcEntry {
    pid_t pid;
    std::string name;
    std::string path;
};

std::vector<ProcEntry> collectInterestingProcesses()
{
    std::vector<ProcEntry> result;
    const int count = proc_listallpids(nullptr, 0);
    if (count <= 0 || count > INT_MAX / static_cast<int>(sizeof(pid_t)) - 32)
        return result;
    std::vector<pid_t> pids(static_cast<size_t>(count) + 32u);
    const int found = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (found <= 0)
        return result;
    for (int i = 0; i < found && static_cast<size_t>(i) < pids.size(); ++i) {
        const pid_t pid = pids[static_cast<size_t>(i)];
        if (pid <= 0)
            continue;
        char pathBuf[PATH_MAX] = {};
        if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) <= 0)
            continue;
        const std::string path(pathBuf);
        const size_t slash = path.rfind('/');
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        const bool keep = name == "SpringBoard" || name == "backboardd" ||
                          path.find("/Applications/") != std::string::npos ||
                          path.find("/Containers/Bundle/Application/") != std::string::npos;
        if (keep)
            result.push_back({pid, name, path});
    }
    return result;
}
}  // namespace

int switch_ctl_cmd_open(int argc, char **argv)
{
    if (argc != 1 || !argv[0] || !argv[0][0]) {
        fprintf(stderr, "usage: switch-ctl open <bundle_id>\n");
        return 2;
    }
    @autoreleasepool {
        NSString *bundleID = [NSString stringWithUTF8String:argv[0]];
        if (!bundleID) {
            fprintf(stderr, "switch-ctl open: invalid UTF-8 bundle id\n");
            return 2;
        }

        if (dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW)) {
            Class<SwitchCtlFBSOpenService> svcClass = objc_getClass("FBSOpenApplicationService");
            Class<SwitchCtlFBSOptions> optClass = objc_getClass("FBSOpenApplicationOptions");
            if ([svcClass respondsToSelector:@selector(serviceWithDefaultShellEndpoint)]) {
                id<SwitchCtlFBSOpenService> svc = [svcClass serviceWithDefaultShellEndpoint];
                if (svc && [svc respondsToSelector:@selector(openApplication:withOptions:completion:)]) {
                    id options = nil;
                    if ([optClass respondsToSelector:@selector(optionsWithDictionary:)]) {
                        options = [optClass optionsWithDictionary:@{
                            @"__UnlockDevice" : @YES,
                            @"__PromptUnlockDevice" : @YES
                        }];
                    }
                    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                    __block NSError *openError = nil;
                    [svc openApplication:bundleID
                             withOptions:options
                              completion:^(id, NSError *error) {
                                  openError = error;
                                  dispatch_semaphore_signal(sem);
                              }];
                    const dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC);
                    if (dispatch_semaphore_wait(sem, timeout) != 0) {
                        fprintf(stderr, "switch-ctl open: timed out waiting for %s\n", argv[0]);
                        return 1;
                    }
                    if (!openError)
                        return 0;
                    fprintf(stderr, "switch-ctl open: FrontBoard failed for %s: %s\n", argv[0],
                            openError.localizedDescription.UTF8String ?: "unknown error");
                }
            }
        }

        if (dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW)) {
            Class<SwitchCtlLSWorkspace> wsClass = objc_getClass("LSApplicationWorkspace");
            if ([wsClass respondsToSelector:@selector(defaultWorkspace)]) {
                id<SwitchCtlLSWorkspace> ws = [wsClass defaultWorkspace];
                if (ws && [ws respondsToSelector:@selector(openApplicationWithBundleID:)] &&
                    [ws openApplicationWithBundleID:bundleID]) {
                    return 0;
                }
            }
        }
        fprintf(stderr, "switch-ctl open: could not launch %s\n", argv[0]);
        return 1;
    }
}

int switch_ctl_cmd_container(int argc, char **argv)
{
    if (argc != 1 || !argv[0] || !argv[0][0]) {
        fprintf(stderr, "usage: switch-ctl container <bundle_id>\n");
        return 2;
    }
    @autoreleasepool {
        NSString *want = [NSString stringWithUTF8String:argv[0]];
        NSString *root = @"/private/var/mobile/Containers/Data/Application";
        NSArray<NSString *> *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:nil];
        for (NSString *entry in [entries sortedArrayUsingSelector:@selector(compare:)]) {
            NSString *dir = [root stringByAppendingPathComponent:entry];
            NSString *meta = [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"];
            NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:meta];
            NSString *ident = plist[@"MCMMetadataIdentifier"];
            if ([ident isKindOfClass:NSString.class] && [ident isEqualToString:want]) {
                printf("%s\n", dir.UTF8String);
                return 0;
            }
        }
        fprintf(stderr, "switch-ctl container: no Data container found for %s\n", argv[0]);
        return 1;
    }
}

int switch_ctl_cmd_status(int argc, char **argv)
{
    (void)argv;
    if (argc != 0) {
        fprintf(stderr, "usage: switch-ctl status\n");
        return 2;
    }
    @autoreleasepool {
        std::string bootUuid;
        std::string osBuild;
        std::string osVersion;
        std::string kernel;
        readSysctlString("kern.bootsessionuuid", &bootUuid);
        readSysctlString("kern.osversion", &osBuild);
        readSysctlString("kern.version", &kernel);
        NSDictionary *sysVer =
            [NSDictionary dictionaryWithContentsOfFile:@"/System/Library/CoreServices/SystemVersion.plist"];
        NSString *prodVer = sysVer[@"ProductVersion"];
        if ([prodVer isKindOfClass:NSString.class] && prodVer.UTF8String)
            osVersion = prodVer.UTF8String;
        const uint64_t uptimeS = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000ULL;

        SwitchHIDInjectInfo info = {};
        const bool haveInfo = switch_ctl_query_info(&info);
        uint32_t panelW = haveInfo && info.reportWidth ? info.reportWidth : 720u;
        uint32_t panelH = haveInfo && info.reportHeight ? info.reportHeight : 1280u;
        (void)switch_ctl_query_display_size(&panelW, &panelH);
        const uint32_t logicalW = haveInfo && info.logicalWidth ? info.logicalWidth : SWITCH_HID_INJECT_LOGICAL_WIDTH;
        const uint32_t logicalH =
            haveInfo && info.logicalHeight ? info.logicalHeight : SWITCH_HID_INJECT_LOGICAL_HEIGHT;

        std::string deployedJson = "null";
        NSData *deployedData = [NSData dataWithContentsOfFile:@"/private/var/Switch/deployed.json"];
        if (deployedData) {
            id obj = [NSJSONSerialization JSONObjectWithData:deployedData options:0 error:nil];
            if ([obj isKindOfClass:NSDictionary.class]) {
                NSData *norm = [NSJSONSerialization dataWithJSONObject:obj options:NSJSONWritingSortedKeys error:nil];
                if (norm)
                    deployedJson.assign(static_cast<const char *>(norm.bytes), norm.length);
            }
        }

        const std::string fgApp = queryForegroundApp();
        const std::vector<ProcEntry> procs = collectInterestingProcesses();

        std::string powerLine;
        const bool havePower = readSysctlString("kern.switch_power_policy", &powerLine);
        int64_t gpuGpcKhz = -1;
        const bool haveGpc = readSysctlInt("debug.switch_gpu_gpc_khz", &gpuGpcKhz);

        std::string out = "{";
        out += "\"boot_uuid\":" + switch_ctl_json_escape(bootUuid) + ",";
        out += "\"os_build\":" + switch_ctl_json_escape(osBuild) + ",";
        out += "\"os_version\":" + switch_ctl_json_escape(osVersion) + ",";
        out += "\"kernel\":" + switch_ctl_json_escape(kernel) + ",";
        out += "\"uptime_s\":" + std::to_string(uptimeS) + ",";
        out += "\"deployed\":" + deployedJson + ",";
        out += "\"screen\":{";
        out += "\"width\":" + std::to_string(logicalW) + ",";
        out += "\"height\":" + std::to_string(logicalH) + ",";
        out += "\"panel_width\":" + std::to_string(panelW) + ",";
        out += "\"panel_height\":" + std::to_string(panelH) + ",";
        out += "\"portrait_native\":" + std::string((haveInfo ? info.portraitNative : 1) ? "true" : "false") + ",";
        out += "\"display_on\":" + std::string((haveInfo ? info.displayOn : 1) ? "true" : "false") + ",";
        out += "\"orientation\":" + std::to_string(haveInfo ? info.orientation : 0) + ",";
        out += "\"orientation_name\":" +
               switch_ctl_json_escape(switch_ctl_orientation_name(haveInfo ? info.orientation : 0)) + ",";
        out += "\"hid_inject\":" + std::string(haveInfo ? "true" : "false") + ",";
        out += "\"recorder_enabled\":" + std::string((haveInfo && info.recorderEnabled) ? "true" : "false");
        out += "},";
        out += "\"foreground_app\":" + (fgApp.empty() ? std::string("null") : switch_ctl_json_escape(fgApp)) + ",";
        out += "\"processes\":[";
        for (size_t i = 0; i < procs.size(); ++i) {
            if (i > 0)
                out += ",";
            out += "{\"pid\":" + std::to_string(procs[i].pid) + ",\"name\":" + switch_ctl_json_escape(procs[i].name) +
                   ",\"path\":" + switch_ctl_json_escape(procs[i].path) + "}";
        }
        out += "],\"power\":";
        if (havePower || haveGpc) {
            out += "{";
            const auto kvs =
                havePower ? switch_ctl_parse_kv_line(powerLine) : std::vector<std::pair<std::string, std::string>>{};
            bool first = true;
            for (const auto &kv : kvs) {
                if (!first)
                    out += ",";
                first = false;
                out += switch_ctl_json_escape(kv.first) + ":" + switch_ctl_format_json_scalar(kv.second);
            }
            if (haveGpc) {
                if (!first)
                    out += ",";
                out += "\"gpu_gpc_khz\":" + std::to_string(gpuGpcKhz);
            }
            out += "}";
        } else {
            out += "null";
        }
        out += "}\n";
        fwrite(out.data(), 1, out.size(), stdout);
        return 0;
    }
}
