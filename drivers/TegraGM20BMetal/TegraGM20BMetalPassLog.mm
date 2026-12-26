// SPDX-License-Identifier: MIT
// DEVELOPMENT: how Core Animation's per-pass log (ca_pass_log.h) is asked for. From the Mac, for the compositor:
// `idevicenotificationproxy -u <udid> post com.brunostjohn.switch.debug.ca-passes.backboardd`. QuartzCore then writes a
// line for every pass it prepares for kCAPassLogMs, and one for every backdrop it captures; a log hook keeps those lines
// and, once the window has closed, they are logged as "SwitchMetal: ca-pass" lines, which tools/devicerun/ca_passes.py
// reads from the pulled log archive.
// Two things a reader of the capture must know: switching an option makes the render server redraw the whole display
// once (CA::WindowServer::Server::debug_changed invalidates it), so the first frame is the switch's own; and the hook
// and the lines cost the render thread time, so a frame's passes and reasons are true and its timings are not.
// libsystem_trace cannot take a hook out again (os_log_set_hook with no hook is a crash), so after the first ask ours
// stays for the life of the process: outside a window it passes each message on and does nothing else.
// Beside it, com.brunostjohn.switch.debug.ca-compute-on.<process> and ...ca-compute-off.<process> switch Core
// Animation's compute blur chain with Apple's own option (ca_pass_log.h caComputeBlur), to try it on a screen and
// measure that screen both ways in one boot: the same redraw follows each switch. The kernel's environment holds the
// chain off (kern_exec.c): no device has seen its kernels store an extended-range surface, and the pack holds no
// line for one.
#import "TegraGM20BMetalInternal.h"

#include <atomic>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string>
#include <utility>
#include <vector>
#include "ca_pass_log.h"
#include "kernel_texture.h"

#if SWITCH_METAL_DIAGNOSTICS
std::atomic<bool> gm20bCAPassLogOpen{false};

namespace {

std::atomic<bool> &gOpen = gm20bCAPassLogOpen;

// libsystem_trace's hook (os/log_private.h): every message the process logs at or above a level, with its private
// arguments, on the thread that logs it
using LogMessage = struct os_log_message_s *;
using LogHook = void (^)(os_log_type_t, LogMessage);
using SetLogHook = LogHook (*)(os_log_type_t, LogHook);
using CopyLogMessage = char *(*)(LogMessage);

const uint64_t kCAPassLogMs = 250;
// A quarter second of 140-pass frames at 60 Hz is about 2,100 lines
const size_t kCAPassLogLines = 4096;

struct Kept {
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    std::vector<std::pair<uint64_t, std::string>> lines;
    size_t dropped = 0;
};

Kept gKept;
CopyLogMessage gCopyLogMessage;
LogHook gBefore;  // the hook that was in place, which ours passes every message on to

uint64_t nowNs()
{
    static mach_timebase_info_data_t base;
    if (!base.denom)
        mach_timebase_info(&base);
    return mach_absolute_time() * base.numer / base.denom;
}

// `line` kept at `at`, where the window is still open: asked under the lock, so a line that arrives as the window
// closes is not left for the next capture
void keepLine(uint64_t at, const char *line)
{
    os_unfair_lock_lock(&gKept.lock);
    if (gOpen.load(std::memory_order_relaxed)) {
        if (gKept.lines.size() < kCAPassLogLines)
            gKept.lines.emplace_back(at, line);
        else
            ++gKept.dropped;
    }
    os_unfair_lock_unlock(&gKept.lock);
}

void keep(LogMessage message)
{
    char *text = gCopyLogMessage(message);
    if (!text)
        return;
    if (gm20b::caPassLine(text) || gm20b::caBackdropLine(text))
        keepLine(nowNs(), text);
    free(text);
}

void hookOnce(SetLogHook setHook)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        gBefore = setHook(OS_LOG_TYPE_DEFAULT, ^(os_log_type_t type, LogMessage message) {
            if (gOpen.load(std::memory_order_relaxed))
                keep(message);
            if (gBefore)
                gBefore(type, message);
        });
    });
}

// QuartzCore may load after the device is made: looked up at each ask
gm20b::CADebugOptions debugOptions()
{
    return {
        (const char *(*)(unsigned))dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"),
        (void (*)(unsigned, bool))dlsym(RTLD_DEFAULT, "CASetDebugOption"),
    };
}

void watchComputePaths(dispatch_queue_t queue)
{
    for (const bool on : {false, true}) {
        char name[192];
        snprintf(name, sizeof name, "com.brunostjohn.switch.debug.ca-compute-%s.%s", on ? "on" : "off", getprogname());
        int token;
        notify_register_dispatch(name, &token, queue, ^(int) {
            const gm20b::CADebugOptions ca = debugOptions();
            if (!ca.name || !ca.set || !gm20b::caComputeBlur(ca, on)) {
                os_log_error(gm20bLog(), "SwitchMetal: ca-compute: this QuartzCore has no switch for its compute blur");
                return;
            }
            os_log(gm20bLog(), "SwitchMetal: ca-compute %{public}s (debug notification)", on ? "on" : "off");
        });
    }
}

}  // namespace

void gm20bCAPassTexture(MTLTextureDescriptor *d)
{
    if (d.mipmapLevelCount < 2 || !gm20b::kernelMayStore(d.usage))
        return;
    char line[160];
    gm20b::caPassTextureFact(line, sizeof line, (unsigned long)d.pixelFormat, (unsigned long)d.mipmapLevelCount,
                             (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.usage);
    keepLine(nowNs(), line);
}

void gm20bCAPassDispatch(NSString *kernel, MTLTextureDescriptor *source, MTLTextureDescriptor *pyramid)
{
    if (pyramid.mipmapLevelCount < 2)
        return;
    char line[256];
    gm20b::caPassDispatchFact(line, sizeof line, kernel.UTF8String ?: "-", (unsigned long)source.pixelFormat,
                              (unsigned long)source.mipmapLevelCount, (unsigned long)pyramid.pixelFormat,
                              (unsigned long)pyramid.mipmapLevelCount);
    keepLine(nowNs(), line);
}

std::vector<std::string> gm20bCAPassKept()
{
    std::vector<std::string> lines;
    os_unfair_lock_lock(&gKept.lock);
    for (const auto &line : gKept.lines)
        lines.push_back(line.second);
    os_unfair_lock_unlock(&gKept.lock);
    return lines;
}

void gm20bCAPassFresh(size_t waiting, size_t named)
{
    char line[96];
    gm20b::caPassFreshFact(line, sizeof line, waiting, named);
    keepLine(nowNs(), line);
}

void watchCompositorPassLog()
{
    char name[192];
    snprintf(name, sizeof name, "com.brunostjohn.switch.debug.ca-passes.%s", getprogname());
    int token;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    watchComputePaths(queue);
    notify_register_dispatch(name, &token, queue, ^(int) {
        const gm20b::CADebugOptions ca = debugOptions();
        const SetLogHook setHook = (SetLogHook)dlsym(RTLD_DEFAULT, "os_log_set_hook");
        gCopyLogMessage = (CopyLogMessage)dlsym(RTLD_DEFAULT, "os_log_copy_message_string");
        if (!ca.name || !ca.set || !setHook || !gCopyLogMessage) {
            os_log_error(gm20bLog(), "SwitchMetal: ca-passes: no debug options or no log hook in this process");
            return;
        }
        if (gOpen.exchange(true))
            return;
        hookOnce(setHook);
        if (!gm20b::caPassLog(ca, true)) {
            gOpen.store(false);
            os_log_error(gm20bLog(), "SwitchMetal: ca-passes: this QuartzCore has no per-pass log to switch on");
            return;
        }
        os_log(gm20bLog(), "SwitchMetal: ca-passes on for %llu ms (debug notification)", kCAPassLogMs);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(kCAPassLogMs * NSEC_PER_MSEC)), queue, ^{
            gm20b::caPassLog(ca, false);
            gOpen.store(false);
            os_unfair_lock_lock(&gKept.lock);
            std::vector<std::pair<uint64_t, std::string>> lines;
            lines.swap(gKept.lines);
            const size_t dropped = gKept.dropped;
            gKept.dropped = 0;
            os_unfair_lock_unlock(&gKept.lock);
            for (size_t i = 0; i < lines.size(); ++i)
                os_log(gm20bLog(), "SwitchMetal: ca-pass %zu %llu %{public}s", i, lines[i].first,
                       lines[i].second.c_str());
            os_log(gm20bLog(), "SwitchMetal: ca-passes off: %zu lines, %zu dropped", lines.size(), dropped);
        });
    });
}
#endif
