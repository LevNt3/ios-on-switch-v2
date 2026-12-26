// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
// LegacyDisplayProbe.cpp of UniXNU-sheng; the late probe starts sheng's key store and HID probes and this board's
// VirtIO input, but no longer sheng's CPU frequency, GPU power and touch panel probes, which drive sheng hardware and
// are not part of this board's archive.
#include <IOKit/IOPlatformExpert.h>
#define NATIVE_SCANOUT_MODE_ONLY 1
#include "../../drivers/NativeMobileDisplay/NativeScanout.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include "OriginalLegacyFramebufferABI.h"
#include "../SwitchDT/SwitchDTProperty.h"
extern "C" OSReturn switch_kernel_classes(void (*initialize)());
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);

static void native_legacy_static_init()
{
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
}

static IOService *pendingLegacyDisplay;
static IOService *activeGOPNub;
// GPU hand-off presenter: never attached, so the display driver copies every frame itself.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *, void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width,
                                     uint32_t height);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
#if DEVELOPMENT || DEBUG
extern "C" {
volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
}
#endif
static IOService *activeLegacyDisplay;
static bool legacyDisplayProbed;
#if DEVELOPMENT || DEBUG
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t, uint64_t, unsigned, unsigned, unsigned)
    __attribute__((weak_import));
#endif
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded, unitRotationAdded;

static void finishUnitScalePolicy(bool keep)
{
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded)
            unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded)
            unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added)
{
    const OSObject *previous = entry->getProperty(key);
    if (previous) {
        uint32_t word = 0;
        return switch_osdata_value(previous, &word) && word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    const bool result = (data != nullptr) && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

extern "C" {
volatile uint64_t native_legacy_object;
#if DEVELOPMENT || DEBUG
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_nub, native_legacy_workloop;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls, native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls, native_legacy_chosen_scale, native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result,
    native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls, native_legacy_retired_generation, native_legacy_presented_generation,
    native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current, native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
char native_legacy_client_class[64];
#endif
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);

extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
#if DEVELOPMENT || DEBUG
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls, native_legacy_prepare_reason, native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures, native_legacy_prepare_retried, native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;

static uint64_t probeNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}
#endif

bool native_legacy_prepare_scanout(void)
{
#if DEVELOPMENT || DEBUG
    native_legacy_prepare_calls = native_legacy_prepare_calls + 1;
    native_legacy_prepare_reason = 0;
    native_legacy_prepare_attempts = 0;
#endif
    if (!boot_progress_prepare_scanout)
        return true;
    if (ml_at_interrupt_context()) {
#if DEVELOPMENT || DEBUG
        native_legacy_prepare_reason = 1;
#endif
        return false;
    }
    if (!ml_get_interrupts_enabled()) {
#if DEVELOPMENT || DEBUG
        native_legacy_prepare_reason = 2;
#endif
        return false;
    }
#if DEVELOPMENT || DEBUG
    native_legacy_prepare_attempts = 1;
#endif
    if (boot_progress_prepare_scanout())
        return true;
#if DEVELOPMENT || DEBUG
    native_legacy_prepare_failures = native_legacy_prepare_failures + 1;
    native_legacy_prepare_reason = 3;
#endif
    return false;
}

#if DEVELOPMENT || DEBUG
__attribute__((noinline)) void native_legacy_display_checkpoint(void)
{
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void)
{
    __asm__ volatile("" ::: "memory");
}

__attribute__((noinline)) void native_legacy_client_checkpoint(void)
{
    __asm__ volatile("" ::: "memory");
}
#endif

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal)
{
#if DEVELOPMENT || DEBUG
    native_legacy_pm_stage = stage;
    native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    native_legacy_pm_calls = native_legacy_pm_calls + 1;
    if (stage == 3)
        native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
#else
    (void)stage, (void)status, (void)ordinal;
#endif
}

#if DEVELOPMENT || DEBUG
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool, unsigned, const void *, const void *)
{
    __asm__ volatile("" ::: "memory");
}

// Last rejected swap request, at the request offsets validateSwap reads. Observation only; it changes no verdict.
using Legacy = IOMobileFramebufferLegacy;
volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count, native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3], native_legacy_rej_options[3], native_legacy_rej_size[2],
    native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];  // width, height, format, planes, stride, allocation, descriptor bytes
#endif

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format, uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes)
{
#if DEVELOPMENT || DEBUG
    native_legacy_rej_surface[0] = width;
    native_legacy_rej_surface[1] = height;
    native_legacy_rej_surface[2] = format;
    native_legacy_rej_surface[3] = planes;
    native_legacy_rej_surface[4] = stride;
    native_legacy_rej_surface[5] = allocation;
    native_legacy_rej_surface[6] = bytes;
#else
    (void)width, (void)height, (void)format, (void)planes, (void)stride, (void)allocation, (void)bytes;
#endif
}

#if DEVELOPMENT || DEBUG
static void recordRejectedSwap(unsigned reason, const void *request, const void *surface)
{
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(request);
    if (!bytes)
        return;
    native_legacy_rej_reason = reason;
    uint64_t surfaces[4] = {};
    memcpy(surfaces, bytes + Legacy::swapSurfaces, sizeof(surfaces));
    for (unsigned i = 0; i < 4; ++i)
        native_legacy_rej_surfaces[i] = surfaces[i];
    const unsigned long state = Legacy::swapUpdated;
    const unsigned long options = Legacy::swapOptions;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t a = 0;
        uint32_t b = 0;
        memcpy(&a, bytes + state + static_cast<size_t>(4) * i, 4);
        memcpy(&b, bytes + options + static_cast<size_t>(4) * i, 4);
        native_legacy_rej_state[i] = a;
        native_legacy_rej_options[i] = b;
    }
    uint32_t w = 0;
    uint32_t h = 0;
    memcpy(&w, bytes + Legacy::swapSize, 4);
    memcpy(&h, bytes + Legacy::swapSize + 4, 4);
    native_legacy_rej_size[0] = w;
    native_legacy_rej_size[1] = h;
    const unsigned rectOffsets[2] = {Legacy::swapSourceRects, Legacy::swapDestinationRects};
    for (unsigned r = 0; r < 2; ++r) {
        uint32_t rect[4] = {};
        memcpy(rect, bytes + rectOffsets[r], sizeof(rect));
        for (unsigned i = 0; i < 4; ++i)
            native_legacy_rej_rects[r][i] = rect[i];
    }
    char name[32] = {};
    if (surface) {
        const OSObject *object = reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta = object->getMetaClass();
        const char *cls = meta ? meta->getClassName() : nullptr;
        if (cls)
            strlcpy(name, cls, sizeof(name));
    }
    memcpy(native_legacy_rej_class, name, sizeof(name));
}

// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
#endif

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx,
                                  uint64_t maxy)
{
#if DEVELOPMENT || DEBUG
    const uint32_t n = native_legacy_frame_count;
    // NOLINTBEGIN(misc-const-correctness): written by the asm below
    uint64_t now = 0;
    uint64_t frequency = 0;
    // NOLINTEND(misc-const-correctness)
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frameEpoch)
        frameEpoch = now;
    if (n < NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n] = kind;
        native_legacy_frame_time[n] = frequency ? (uint32_t)((now - frameEpoch) / frequency) : 0;
        native_legacy_frame_stats[n][0] = count;
        native_legacy_frame_stats[n][1] = minx;
        native_legacy_frame_stats[n][2] = miny;
        native_legacy_frame_stats[n][3] = maxx;
        native_legacy_frame_stats[n][4] = maxy;
    }
    native_legacy_frame_count = n + 1;
#else
    (void)kind, (void)count, (void)minx, (void)miny, (void)maxx, (void)maxy;
#endif
}

#if DEVELOPMENT || DEBUG
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4], native_legacy_frame_color_other[8];
#endif

// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other)
{
#if DEVELOPMENT || DEBUG
    uint32_t n = native_legacy_frame_count;
    if (!n || n > 8)
        return;  // dominant colours are kept for the first eight frames only
    n -= 1;
    for (unsigned i = 0; i < 4; ++i) {
        native_legacy_frame_colors[n][i] = colors[i];
        native_legacy_frame_color_counts[n][i] = counts[i];
    }
    native_legacy_frame_color_other[n] = other;
#else
    (void)colors, (void)counts, (void)other;
#endif
}

#if DEVELOPMENT || DEBUG
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {
    uint64_t submitted, offered, done;
    uint32_t number;
};

static SwapEvent swapEvents[64];
static uint32_t swapEventCount;
#endif

extern "C" void native_legacy_swap_stage(unsigned stage)
{
#if DEVELOPMENT || DEBUG
    const uint64_t now = probeNowUs();
    const uint32_t total = swapEventCount;
    if (stage == 0) {
        SwapEvent &e = swapEvents[total % 64];
        e = {now, 0, 0, total + 1};
        swapEventCount = total + 1;
        return;
    }
    const uint32_t first = total > 64 ? total - 64 : 0;
    for (uint32_t i = first; i < total; ++i) {
        SwapEvent &e = swapEvents[i % 64];
        if (stage == 1 && !e.offered && !e.done) {
            e.offered = now;
            return;
        }
        if (stage == 2 && !e.done) {
            e.done = now;
            if (!e.offered)
                e.offered = now;
            return;
        }
    }
#else
    (void)stage;
#endif
}

#if DEVELOPMENT || DEBUG
// A few one-time lines answer "is the compositor presenting?" without flooding the console.
static unsigned displayLogAccepted, displayLogRejected, displayLogShown, displayLogFailed, displayLogClients;
#endif

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface)
{
#if DEVELOPMENT || DEBUG
    if (accepted && !displayLogAccepted++)
        IOLog("SwitchDisplay: first frame accepted\n");
    if (!accepted && displayLogRejected++ < 4)
        IOLog("SwitchDisplay: frame rejected (reason %u)\n", reason);
    if (accepted) {
        native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
    } else {
        native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
        recordRejectedSwap(reason, request, surface);
    }
    native_legacy_swap_validation_calls = native_legacy_swap_validation_calls + 1;
    native_legacy_swap_validation_result = static_cast<uint32_t>(accepted);
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted, reason, request, surface);
#else
    (void)accepted, (void)reason, (void)request, (void)surface;
#endif
}

#if DEVELOPMENT || DEBUG
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_sum,
    native_legacy_copy_bytes_last, native_legacy_copy_bytes_sum;
#endif

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes)
{
#if DEVELOPMENT || DEBUG
    native_legacy_copy_bytes_last = bytes;
    native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_last = ticks;
    native_legacy_copy_sum = native_legacy_copy_sum + ticks;
    if (ticks > native_legacy_copy_max)
        native_legacy_copy_max = ticks;
#else
    (void)ticks, (void)bytes;
#endif
}

__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes)
{
#if DEVELOPMENT || DEBUG
    native_legacy_transfer_calls = native_legacy_transfer_calls + 1;
    if (status == kIOReturnSuccess)
        native_legacy_swap_stage(2);
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (status == kIOReturnSuccess && !displayLogShown++)
        IOLog("SwitchDisplay: first frame on screen (%llu bytes)\n", bytes);
    if (status != kIOReturnSuccess && displayLogFailed++ < 4) {
        IOLog("SwitchDisplay: frame copy failed status=%08x prepare=%u\n", (unsigned)status,
              native_legacy_prepare_reason);
    }
    // Only before the first frame: once a client frame was on screen, re-acquiring the console would clear and redraw the
    // boot framebuffer at 0xf5a00000, which is double-buffer surface 0, a live scanout buffer.
    if (status != kIOReturnSuccess && boot_progress_stage && !displayLogShown) {
        if (boot_progress_cancel_scanout)
            boot_progress_cancel_scanout();
        IOLog("Switch: display copy failed status=%08x prepare=%u tries=%u\n", (unsigned)status,
              native_legacy_prepare_reason, native_legacy_prepare_attempts);
        char message[120];
        snprintf(message, sizeof(message), "DISPLAY COPY FAILED status=%08x prepare=%u tries=%u", (unsigned)status,
                 native_legacy_prepare_reason, native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
#else
    (void)status, (void)request, (void)bytes;
#endif
}

// Display refresh tick (NativeLegacyDisplay): armed, sent, idle, late, started, refresh reported.
#if DEVELOPMENT || DEBUG
static volatile uint64_t vsyncEvents[6];
#endif

extern "C" void native_legacy_vsync_observed(unsigned event, unsigned hz)
{
#if DEVELOPMENT || DEBUG
    if (event < 6)
        vsyncEvents[event] = vsyncEvents[event] + 1;
    if (event == 4)
        IOLog("SwitchDisplay: vsync timer at %u Hz\n", hz);
#else
    (void)event, (void)hz;
#endif
}

bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width,
                             uint32_t height)
{
    return (gpuHandoffPresenter != nullptr) &&
           native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height);
}

void native_legacy_gpu_fallback_observed(int status)
{
#if DEVELOPMENT || DEBUG
    native_legacy_gpu_last_status = (uint32_t)status;
    native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
#else
    (void)status;
#endif
}

__attribute__((noinline)) void native_legacy_retirement_observed(const IOService *display)
{
#if DEVELOPMENT || DEBUG
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(display);
    uint64_t current = 0;
    uint64_t pending = 0;
    uint32_t completed = 0;
    uint32_t presented = 0;
    uint32_t frames = 0;
    memcpy(&current, bytes + Legacy::swapQueueCurrent, 8);
    memcpy(&pending, bytes + Legacy::swapQueueHead, 8);
    memcpy(&completed, bytes + Legacy::swapsCompleted, 4);
    memcpy(&presented, bytes + Legacy::swapsPresented, 4);
    memcpy(&frames, bytes + Legacy::framesCompleted, 4);
    native_legacy_retired_current = current;
    native_legacy_retired_pending = pending;
    native_legacy_retired_generation = completed;
    native_legacy_presented_generation = presented;
    native_legacy_retired_frames = frames;
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
#else
    (void)display;
#endif
}

void native_legacy_registration_observed(const IOService *display)
{
#if DEVELOPMENT || DEBUG
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
    OSSerialize *xml = OSSerialize::withCapacity(2048);
    if (xml && display->serializeProperties(xml)) {
        unsigned size = xml->getLength();
        if (size >= sizeof(native_legacy_properties))
            size = sizeof(native_legacy_properties) - 1;
        memcpy(native_legacy_properties, xml->text(), size);
        native_legacy_properties[size] = 0;
        native_legacy_properties_length = size;
    }
    OSSafeReleaseNULL(xml);
#else
    (void)display;
#endif
}

void native_legacy_client_enter(task_t task, uint32_t type)
{
#if DEVELOPMENT || DEBUG
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
#else
    (void)task, (void)type;
#endif
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
#if DEVELOPMENT || DEBUG
    if (displayLogClients++ < 4) {
        IOLog("SwitchDisplay: client pid %d opened the display: %08x\n", native_legacy_client_pid, (unsigned)status);
    }
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (client)
        strlcpy(native_legacy_client_class, client->getMetaClass()->getClassName(), sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
#else
    (void)status, (void)client;
#endif
}

__attribute__((noinline)) bool native_legacy_gop_mapping_observed(const IOService *object, IOMemoryMap *mapping,
                                                                  uint32_t width, uint32_t height)
{
    if ((uintptr_t)object != native_legacy_object)
        panic("NativeLegacyDisplay: wrong mapping owner");
#if DEVELOPMENT || DEBUG
    native_legacy_gop_map = (uintptr_t)mapping;
    native_legacy_gop_virtual = mapping->getVirtualAddress();
    native_legacy_gop_physical = mapping->getPhysicalAddress();
    native_legacy_gop_bytes = mapping->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    if (boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo = {};
        if (!PE_current_console(&anchorVideo) && anchorVideo.v_depth == 32 && anchorVideo.v_rowBytes <= 65536 &&
            anchorVideo.v_width == width && anchorVideo.v_height == height &&
            anchorVideo.v_baseAddr == mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if (boot_progress_pulse_anchor(mapping->getVirtualAddress(), mapping->getLength(), width, height,
                                           (unsigned)anchorVideo.v_rowBytes)) {
                diagnosticAnchorMapping = mapping;
            } else {
                mapping->release();
            }
        }
    }
    native_legacy_gop_mapping_checkpoint();
#endif
    // The published display-scale: logical points = actual scanout pixels / scale. The UI's own scale comes from
    // FrontBoardServices' override; the scanout copy still moves one actual pixel per pixel.
    constexpr uint32_t enabled = 1;
#if DEVELOPMENT || DEBUG
    native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
    native_legacy_unit_scale_status = 1;
#endif
    PE_Video video = {};
    if (unitScaleChosen || PE_current_console(&video) || !native_legacy_video_mode(video) ||
        native_legacy_video_width(video) != width || native_legacy_video_height(video) != height ||
        mapping->getPhysicalAddress() != video.v_baseAddr)
        return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!unitScaleChosen || !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
        !publishOrMatchWord(unitScaleChosen, "display-rotation", 0, unitRotationAdded)) {
        finishUnitScalePolicy(false);
        return false;
    }
    uint32_t actualScale = 0;
    uint32_t actualRotation = 0;
    if (!switch_dt_value(unitScaleChosen, "display-scale", &actualScale) ||
        !switch_dt_value(unitScaleChosen, "display-rotation", &actualRotation)) {
        finishUnitScalePolicy(false);
        return false;
    }
    const bool ok = actualScale == enabled && actualRotation == 0;
#if DEVELOPMENT || DEBUG
    native_legacy_chosen_scale = actualScale;
    native_legacy_chosen_rotation = actualRotation;
    native_legacy_unit_scale_status = ok ? 0 : 2;
#endif
    if (!ok) {
        finishUnitScalePolicy(false);
        return false;
    }
    return true;
}

void native_legacy_display_probe(void);

void native_legacy_display_probe(void)
{
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if (legacyDisplayProbed)
        return;
    legacyDisplayProbed = true;
#if DEVELOPMENT || DEBUG
    native_legacy_stage = 1;
#endif
    const OSReturn metaStatus = switch_kernel_classes(native_legacy_static_init);
#if DEVELOPMENT || DEBUG
    native_legacy_meta_status = metaStatus;
#endif
    if (metaStatus) {
#if DEVELOPMENT || DEBUG
        native_legacy_display_checkpoint();
#endif
        return;
    }
    PE_Video video = {};
#if DEVELOPMENT || DEBUG
    native_legacy_stage = 2;
#endif
    if (PE_current_console(&video) || !native_legacy_video_mode(video)) {
#if DEVELOPMENT || DEBUG
        native_legacy_display_checkpoint();
#endif
        return;
    }
    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) {
#if DEVELOPMENT || DEBUG
        native_legacy_display_checkpoint();
#endif
        return;
    }
#if DEVELOPMENT || DEBUG
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = static_cast<uint32_t>((display->metaCast("IOMobileFramebufferLegacy") != nullptr) &&
                                                       (display->metaCast("IOMobileFramebuffer") != nullptr) &&
                                                       (display->metaCast("IOService") != nullptr));
    native_legacy_stage = 3;
#endif
    const bool inited = display->init();
#if DEVELOPMENT || DEBUG
    native_legacy_init_result = static_cast<uint32_t>(inited);
#endif
    if (inited) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay = display;
        return;
    }
#if DEVELOPMENT || DEBUG
    native_legacy_stage = 7;
#endif
    display->release();
#if DEVELOPMENT || DEBUG
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
#endif
}

void native_legacy_display_late_probe(void);
extern void native_keystore_probe(void);
extern "C" int
switch_backlight_start(void);  // SwitchBrightness: CoreBrightness's backlight (an AppleARMBacklight by metaclass)
extern "C" bool switch_display_power_enabled(void);  // SwitchBrightness: display power on (no switch-no-sleep)

void native_legacy_display_late_probe(void)
{
    native_keystore_probe();
    // Native Switch display: no emulated MMIO, host window or host Metal transport.
    IOService *display = pendingLegacyDisplay;
    if (!display)
        return;
    pendingLegacyDisplay = nullptr;
    const kern_return_t surfaceStatus = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = IOService::nameMatching("IOCoreSurfaceRoot");
    const IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    const bool surfaceFound = surface != nullptr;
#if DEVELOPMENT || DEBUG
    native_legacy_surface_status = surfaceStatus;
    native_legacy_surface_found = static_cast<uint32_t>(surfaceFound);
#endif
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);
    PE_Video video = {};
    if (!surfaceStatus && surfaceFound && !PE_current_console(&video) && native_legacy_video_mode(video)) {
#if DEVELOPMENT || DEBUG
        native_legacy_video_base = video.v_baseAddr;
        native_legacy_video_bytes = video.v_rowBytes * video.v_height;
        native_legacy_stage = 4;
#endif
        IOPlatformDevice *nub = new IOPlatformDevice;
#if DEVELOPMENT || DEBUG
        native_legacy_nub = (uintptr_t)nub;
#endif
        bool nubAttached = false;
        bool nubStarted = false;
        bool attached = false;
        bool started = false;
        IORegistryEntry *displayTreeParent = nullptr;
        bool dtAttached = false;
        // An IOPlatformDevice calls its provider as an IOPlatformExpert (compareName, getResources), and this nub also
        // sits in the device-tree plane, where launchd's _LimitLoadToDeviceTree and IODTFindMatchingEntries compare
        // names against it: its provider must be the platform expert.
        IOService *parent = IOService::getPlatform();
        const IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
        OSArray *ranges = OSArray::withCapacity(1);
        if (nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);
            nub->setDeviceMemory(ranges);
            nub->setName("NativeGOPFramebuffer");
            nubAttached = nub->attach(parent);
            if (nubAttached)
                nubStarted = nub->start(parent);
            if (nubStarted) {
                // This is the actually implemented GOP display subsystem,
                // attached to its real IOPlatformDevice memory resource.
                // No Apple/vendor compatible or panel timing is supplied.
                displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                const char type[] = "display-subsystem";
                OSData *data = OSData::withBytes(type, sizeof(type));
                if (displayTreeParent && data && nub->setProperty("device_type", data)) {
                    constexpr uint32_t kDefaultDotPitch = 210;
                    uint32_t dotPitch = kDefaultDotPitch;
                    uint32_t dtDotPitch = 0;
                    if (switch_dt_value(displayTreeParent, "dot-pitch", &dtDotPitch) && dtDotPitch != 0)
                        dotPitch = dtDotPitch;
                    OSData *pitchData = OSData::withBytes(&dotPitch, sizeof(dotPitch));
                    if (pitchData) {
                        nub->setProperty("dot-pitch", pitchData);
                        pitchData->release();
                    }
                    nub->setName("gop-display", gIODTPlane);
                    dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
                }
                OSSafeReleaseNULL(data);
                SInt32 score = 0;
                const bool probeMatch = dtAttached && display->probe(nub, &score) == display;
#if DEVELOPMENT || DEBUG
                native_legacy_dt_attached = static_cast<uint32_t>(dtAttached);
                native_legacy_probe_match = static_cast<uint32_t>(probeMatch);
#endif
                if (probeMatch)
                    attached = display->attach(nub);
                if (attached) {
#if DEVELOPMENT || DEBUG
                    native_legacy_stage = 5;
#endif
                    started = display->start(nub);
#if DEVELOPMENT || DEBUG
                    native_legacy_start_result = static_cast<uint32_t>(started);
#endif
                }
                if (started) {
                    activeLegacyDisplay = display;
                    activeGOPNub = nub;
#if DEVELOPMENT || DEBUG
                    native_legacy_stage = 10;
#endif
                    finishUnitScalePolicy(true);
                    OSSafeReleaseNULL(ranges);
                    OSSafeReleaseNULL(memory);
                    OSSafeReleaseNULL(displayTreeParent);
                    OSSafeReleaseNULL(nub);
                    OSSafeReleaseNULL(display);
                    if (switch_backlight_start())
                        IOLog("Switch: SwitchBacklight did not start\n");
#if DEVELOPMENT || DEBUG
                    native_legacy_display_checkpoint();
#endif
                    return;
                }
            }
        }
#if DEVELOPMENT || DEBUG
        native_legacy_stage = 6;
#endif
        finishUnitScalePolicy(false);
        if (started)
            display->stop(nub);
        if (attached)
            display->detach(nub);
        if (dtAttached)
            nub->detachFromParent(displayTreeParent, gIODTPlane);
        if (nubStarted)
            nub->stop(parent);
        if (nubAttached)
            nub->detach(parent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
#if DEVELOPMENT || DEBUG
    native_legacy_stage = 7;
#endif
    display->release();
#if DEVELOPMENT || DEBUG
    native_legacy_released = 1;
    native_legacy_stage = 8;
    native_legacy_display_checkpoint();
#endif
}
}
