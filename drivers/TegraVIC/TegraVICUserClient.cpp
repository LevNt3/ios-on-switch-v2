// SPDX-License-Identifier: BSD-2-Clause-Patent
// V3: the IOSurfaceAccelerator service. IOSurfaceAccelerator.framework (Core Animation's display clone for Screen
// Recording and AirPlay, VideoToolbox's pixel transfers, ImageIO, WebKit, ...) opens IOServiceMatching(
// "AppleM2ScalerCSCDriver") and talks to its IOSurfaceAcceleratorClient; this puts VIC behind that pair. The contract
// (drivers/TegraVIC/CONTRACT.md) was read from 21H461: the framework's request builder, Apple's driver (sizes, sync and
// async model, rectangles, completion) and its callers.
//
// Apple's classes, not look-alikes: com.apple.driver.AppleM2ScalerCSCDriver is prelinked here (IOMobileGraphicsFamily
// links against it, so it loads with the display), and its classes own the names AppleM2ScalerCSCDriver and
// IOSurfaceAcceleratorClient: a second class of either name would make that kext, and the display family with it, fail
// to load. Matching and the sandbox go by those names, so the service is an instance of Apple's AppleM2ScalerCSCDriver
// and each connection an instance of Apple's IOSurfaceAcceleratorClient (OSMetaClass::allocClassWithName), each
// pointed at a copy of its class's vtable in which the slots that would reach Apple's scaler hardware are ours or the
// IOService/IOUserClient defaults (never start/probe/stop/setPowerState/setProperties of the real driver; never its
// client's method table, port, close or free). Nothing of Apple's driver runs but its constructors and getMetaClass.
// The slots are found by the IOService/IOUserClient functions they hold in the kernel's own vtables; that each one the
// copy replaces holds an override of Apple's is kits/SwitchABI's AppleM2ScalerCSCDriver and IOSurfaceAcceleratorClient
// tables, checked against each IPSW kind's kernelcache by //kits/SwitchABI:verify.
//
//   sel 1  transform (0x1b0 bytes in): surfaces looked up by ID in the caller's task, the request translated and every
//          job checked before the call returns (TegraVICRequest.h, TegraVICConfig.h); a refusal is the call's result
//          (kIOReturnUnsupported for what VIC does not do, kIOReturnBadArgument for a bad request), so callers fall
//          back at once. Accepted requests are queued for the engine thread in order. With no callback the call
//          sleeps until its jobs are done and returns their status; with one it returns at once and the result comes
//          back as an IOKit async completion on the port registered with IOConnectSetNotificationPort, with one
//          argument, the request's third completion word (Core Animation's msr_transfer_complete reads it), unless
//          SkipAsyncCallback is set.
//   sel 5  GetID; sel 10 client properties (priority, duty cycle: kept, unused); sel 4 custom filter (accepted, VIC
//          scales with its own 2-tap filter); sel 0, 2, 3, 7, 8, 9 kIOReturnUnsupported as on Apple's hardware or for
//          features VIC lacks (histogram, diagnostics, estimation); sel 6 not permitted.
//
// Per job (engine thread, one at a time): both surfaces wired (IOSurface::prepare) and mapped page by page into VIC's
// two SMMU windows (the source read-only), the source's lines cleaned and the destination's cleaned and invalidated,
// the jobs run (each completed by its syncpoint interrupt), the destination invalidated again for CPU readers, the
// windows emptied and the surfaces completed and released. The cache maintenance is the only CPU cost (about 80 us
// per MiB) and it is paid by the scaler's callers only: nothing on the normal display path uses this service.
//
// Present (TegraVICPresent.cpp): TegraNVDEC's decoders hand each decoded picture to VIC on their own thread, under the
// same engine lock.
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <os/log.h>
#include <string.h>
#include "TegraVIC.h"
#include "../../kits/SwitchEngineIO/SwitchEngineErrno.h"
#include "../../kits/SwitchEntitlement/SwitchEntitlement.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "TegraVICBounce.h"
#include "SwitchVICBounceSubmit.h"
#include "TegraVICPresent.h"
#include "TegraVICSurface.h"
#include "SwitchVICSurfaceAccess.h"
#include "SwitchVICTransform.h"
#include "SwitchVICUserSubmit.h"
#include "SwitchVICMapping.h"
#include "SwitchVICJobs.h"
#include "SwitchVICEvents.h"
#include "SwitchVICRequests.h"
#include "SwitchVICSlotPool.h"
#include "../NativeMobileDisplay/DisplayWindowProbeABI.h"
#include "SwitchVICStats.h"
#include "SwitchVICTurn.h"
#include "SwitchVICTurnRun.h"
#include "SwitchVICGate.h"
#include "SwitchVICGateABI.h"
#include "../NativeMobileDisplay/SwitchLandscapeRunABI.h"
#include "../TegraGM20B/TegraGM20BLayout.h"
#include "../TegraGM20B/TegraGM20BPathsABI.h"

// The kernel's IOService/IOUserClient implementations, called directly (they are the defaults the vtable copies
// keep or fall back to), and their vtables, where the slots are found.
extern "C" {
extern const uintptr_t tegra_vic_ioservice_vtable[] __asm__("__ZTV9IOService");
extern const uintptr_t tegra_vic_iouserclient_vtable[] __asm__("__ZTV12IOUserClient");
IOReturn
ios_new_user_client(IOService *, task_t, void *, UInt32, OSDictionary *,
                    IOUserClient **) __asm__("__ZN9IOService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient");
bool ios_start(IOService *, IOService *) __asm__("__ZN9IOService5startEPS_");
void ios_stop(IOService *, IOService *) __asm__("__ZN9IOService4stopEPS_");
void ios_free(IOService *) __asm__("__ZN9IOService4freeEv");
IOService *ios_probe(IOService *, IOService *, SInt32 *) __asm__("__ZN9IOService5probeEPS_Pi");
IOReturn ios_set_power_state(IOService *, unsigned long, IOService *) __asm__("__ZN9IOService13setPowerStateEmPS_");
IOReturn ire_set_properties(IORegistryEntry *, OSObject *) __asm__("__ZN15IORegistryEntry13setPropertiesEP8OSObject");
void iouc_free(IOUserClient *) __asm__("__ZN12IOUserClient4freeEv");
IOReturn iouc_client_close(IOUserClient *) __asm__("__ZN12IOUserClient11clientCloseEv");
IOReturn iouc_external_method(IOUserClient *, uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
                              OSObject *, void *) __asm__("__"
                                                          "ZN12IOUserClient14externalMethodEjP25IOExternalMethodArgumen"
                                                          "tsP24IOExternalMethodDispatchP8OSObjectPv");
IOReturn iouc_register_port(IOUserClient *, mach_port_t, UInt32,
                            UInt32) __asm__("__ZN12IOUserClient24registerNotificationPortEP8ipc_portjj");
IOReturn
iouc_client_memory(IOUserClient *, UInt32, IOOptionBits *,
                   IOMemoryDescriptor **) __asm__("__ZN12IOUserClient19clientMemoryForTypeEjPjPP18IOMemoryDescriptor");
IOExternalMethod *
iouc_target_and_method(IOUserClient *, IOService **,
                       UInt32) __asm__("__ZN12IOUserClient26getTargetAndMethodForIndexEPP9IOServicej");
IOReturn iouc_send_async_result64(OSAsyncReference64, IOReturn, io_user_reference_t *,
                                  UInt32) __asm__("__ZN12IOUserClient17sendAsyncResult64EPyiS0_j");
void iouc_set_async_reference64(OSAsyncReference64, mach_port_t, mach_vm_address_t, io_user_reference_t,
                                task_t) __asm__("__ZN12IOUserClient19setAsyncReference64EPyP8ipc_portyyP4task");
void iouc_release_port(mach_port_t) __asm__("__ZN12IOUserClient23releaseNotificationPortEP8ipc_port");
}

namespace {
constexpr uint32_t kMaxConnections = 64;
constexpr uint32_t kVtableSlots = 200;  // both classes have under 192; copying a little more reads only data
constexpr uint32_t kCloseDrainMs = 35000;

// One connection's state, beside Apple's IOSurfaceAcceleratorClient object it belongs to.
struct Conn {
    IOUserClient *client;  // not retained: set in newUserClient, cleared in its free
    task_t task;
    mach_port_t port;  // registered with IOConnectSetNotificationPort; queued replies carry it without a right of
                       // their own, so it is not replaced while a job is pending
    IOLock *lock;
    uint32_t pending;  // jobs queued or running
    uint32_t waiting;  // queued jobs whose events have not fired, under gQueueLock
    bool closing;
#if TEGRA_VIC_PROBES
    bool isBackboardd;
#endif
};

Conn gConns[kMaxConnections];
IOLock *gConnLock;

uint32_t connBucket(const IOUserClient *client)
{
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(client) >> 6) & (kMaxConnections - 1);
}

Conn *connOf(const IOUserClient *client)
{
    if (!client)
        return nullptr;
    const uint32_t start = connBucket(client);
    for (uint32_t i = 0; i < kMaxConnections; ++i) {
        Conn &c = gConns[(start + i) & (kMaxConnections - 1)];
        if (__atomic_load_n(&c.client, __ATOMIC_ACQUIRE) == client)
            return &c;
    }
    return nullptr;
}

// The vtable copies (their address point is index 2 of each array).
uintptr_t gServiceVtable[kVtableSlots], gClientVtable[kVtableSlots];

int slotOf(const uintptr_t *vtable, const void *function)
{
    for (int i = 0; i < 192; i++) {
        if (vtable[2 + i] == reinterpret_cast<uintptr_t>(function))
            return i;
    }
    return -1;
}

IOReturn ioreturn(int err)
{
    if (err == SWITCH_GPU_BACKING_WRITER_GONE || err == SWITCH_GPU_BACKING_WRITER_FAILED ||
        err == SWITCH_GPU_BACKING_WRITE_REFUSED)
        return kIOReturnAborted;
    return switch_errno_to_ioreturn(err, kIOReturnIOError);
}

struct Job;
IOLock *gQueueLock;
SwitchVICRequests<Job> gRequests;
bool gEngineStop;
thread_t gEngineThread;

#if TEGRA_VIC_STATS
// `pitch`: refusals for a row pitch VIC cannot address, which CoreVideo's buffers sized by the display pipe's stride
// requirement never have.
SwitchVICStats gStats;
#endif

char fourccChar(uint32_t fourcc, unsigned shift)
{
    const char c = static_cast<char>(fourcc >> shift);
    return c >= ' ' && c <= '~' ? c : '?';
}

// `why` is a literal: the refusal's key as well as its text. Each pair of formats is a reason of its own, so every
// pairing the callers try is named once.
void refused(IOReturn ret, const char *why, const TegraVICSurfaceDesc &src, const TegraVICSurfaceDesc &dst)
{
#if TEGRA_VIC_STATS
    gStats.add(gStats.refused, 1);
    if (!strncmp(why, "row pitch", 9))
        gStats.add(gStats.pitch, 1);
#endif
    const char *kind = "surface lookup";
    if (ret == kIOReturnUnsupported) {
        kind = "not on VIC";
    } else if (ret == kIOReturnBadArgument) {
        kind = "bad request";
    }
    const uint64_t key =
        switch_refusal_key_with(switch_refusal_key("TegraVIC", why), (uint64_t(src.fourcc) << 32) | dst.fourcc);
    switch_refusal_k(key, "TegraVIC", why,
                     "IOSurfaceAccelerator transform refused (%s), the caller falls back: '%c%c%c%c' %ux%u to "
                     "'%c%c%c%c' %ux%u",
                     kind, fourccChar(src.fourcc, 24), fourccChar(src.fourcc, 16), fourccChar(src.fourcc, 8),
                     fourccChar(src.fourcc, 0), src.width, src.height, fourccChar(dst.fourcc, 24),
                     fourccChar(dst.fourcc, 16), fourccChar(dst.fourcc, 8), fourccChar(dst.fourcc, 0), dst.width,
                     dst.height);
}

extern "C" int proc_selfpid(void);

#if TEGRA_VIC_STATS
extern "C" void proc_selfname(char *buf, int size);

// Who allocates surfaces VIC cannot address, once a boot: each one costs the copy engine two copies a job, and the
// fix is that allocator's row or plane alignment.
void firstBounce(const TegraVICSurfaceDesc *d, bool source)
{
    static int logged;
    if (__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        return;
    char name[32];
    proc_selfname(name, sizeof(name));
    os_log(OS_LOG_DEFAULT,
           "TegraVIC: first bounce this boot: %s[%d] %s '%c%c%c%c' %ux%u, row pitch %llu, chroma at %llu (VIC takes "
           "rows on multiples of %u, planes on 256)",
           name, proc_selfpid(), source ? "source" : "destination", static_cast<char>(d->fourcc >> 24),
           static_cast<char>(d->fourcc >> 16), static_cast<char>(d->fourcc >> 8), static_cast<char>(d->fourcc),
           d->width, d->height, static_cast<unsigned long long>(d->planeBytesPerRow[0]),
           static_cast<unsigned long long>(d->planeOffset[1]), tegra_vic_pitch_align(tegra_vic_traits(), source));
}
#endif

struct Job {
    Job *next;
    SwitchVICEvents *events;
    bool eventReady, listed;
    int eventStatus;
    const void *touched[2];  // SwitchVICRequests.h
    bool reserving, reserveWhenRun;
    IOUserClient *client;  // retained
    struct Conn *conn;
    TegraVICSurface src, dst;
    SwitchVICWriteReservation dstReserve;
    TegraVICPlan plan;
    uint32_t chromaSite;
    bool bounceSrc, bounceDst;  // through the copy engine's scratch (TegraVICBounce.h)
    bool async, reply;
    OSAsyncReference64 ref;
    uint64_t info;
    IOReturn status;
    bool done, detached;  // detached: its synchronous caller was interrupted and finishJob frees it
    int caller;           // its event records are counted as this process's (switch_gpu_events_charge)
#if TEGRA_VIC_STATS
    uint64_t submittedUs;
    int pid;  // the transform caller's (the job runs on the engine thread)
#endif
#if TEGRA_VIC_PROBES
    uint8_t origin;
#endif
};

SwitchVICSlotPool<Job, 32> gJobPool;

// How VIC will see a surface: as it is, or (rows or planes it cannot address) as its bounce scratch.
const char *staged(const TegraVICSurfaceDesc *d, bool source, TegraVICSurfaceDesc *stage,
                   const TegraVICSurfaceDesc **as, bool *bounced)
{
    const uint32_t align = tegra_vic_pitch_align(tegra_vic_traits(), source);
    const int needed = tegra_vic_bounce_needed(d, align);
    *bounced = needed == 0;
    if (needed < 0)
        return tegra_vic_format(d->fourcc) ? "plane offset the copy engine cannot take" : nullptr;
    if (*bounced) {
        tegra_vic_bounce_desc(d, align, stage);
        *as = stage;
    }
    return nullptr;
}

void finishJob(Job *job, IOReturn status);

#if TEGRA_VIC_STATS
void firstFailure(const Job *job, const char *stage, int status)
{
    char line[160];
    if (gStats.firstFailure(stage, status, job->src.desc.fourcc, job->dst.desc.fourcc, job->pid, line, sizeof(line))) {
        const char *refusal = status < 0 ? switch_vic_last_refusal() : nullptr;
        os_log(OS_LOG_DEFAULT, "%s%s%s", line, refusal ? ", refused at " : "", refusal ? refusal : "");
    }
}
#endif

void transformed(void *context, int status)
{
    auto *job = static_cast<Job *>(context);
#if TEGRA_VIC_STATS
    firstFailure(job, "completion", status);
#endif
    finishJob(job, ioreturn(status));
}

bool runJob(Job *job, IOReturn *status)
{
    // Checked before touching job->dstReserve: a cancelled job may still be inside eventsReady(), which finishJob
    // drains via switch_vic_events_fail() before releasing job->dstReserve.
    const int prepared = job->eventStatus ? job->eventStatus : switch_vic_events_prepare(job->events);
    if (prepared) {
#if TEGRA_VIC_STATS
        firstFailure(job, "events", prepared);
#endif
        *status = ioreturn(prepared);
        return true;
    }

    // Move to the stack before submission: finishJob may free `job` before the submit call returns.
    struct WriteReservationGuard {
        SwitchVICWriteReservation reservation;

        ~WriteReservationGuard()
        {
            switch_vic_surface_release_write(&reservation);
        }
    };

    WriteReservationGuard dstReserve{job->dstReserve};
    job->dstReserve = {};
    if (job->reserveWhenRun)
        switch_vic_surface_reserve_write(&job->dst, &dstReserve.reservation);
#if TEGRA_VIC_PROBES
    const uint64_t entered = mach_absolute_time();
    const bool eventTurn = job->events && job->plan.count == 1 && (job->plan.op[0].transform & TEGRA_VIC_ROT90);
    const uint8_t origin = job->origin;
#endif
    // A quarter turn of a decoder's picture window A scans itself: recorded on the destination, nothing to submit.
    SwitchDisplayTraits traits = switch_display_traits();
    traits.columnScanYuv = traits.columnScanYuv && switch_display_landscape_ready();
    if (!job->bounceDst && switch_vic_turn_defer(&job->src, &job->dst, &job->plan, job->chromaSite, &job->events,
                                                 traits, &dstReserve.reservation)) {
#if TEGRA_VIC_PROBES
        switch_vic_turn_count(origin, false, true, eventTurn, mach_absolute_time() - entered);
#endif
        *status = kIOReturnSuccess;
        return true;
    }
    int submitted = 0;
#if TEGRA_VIC_STATS
    // Read before submitting: the job may complete and be freed before the submission returns.
    const uint64_t began = switch_now_us();
    job->submittedUs = began;
    const uint32_t operations = job->plan.count;
    const uint64_t addressed = tegra_vic_surface_extent(&job->dst.desc) +
                               (job->plan.readsSource ? tegra_vic_surface_extent(&job->src.desc) : 0);
#endif
    const TegraVICFormat *srcFormat = job->plan.readsSource ? tegra_vic_format(job->src.desc.fourcc) : nullptr;
    const TegraVICFormat *dstFormat = tegra_vic_format(job->dst.desc.fourcc);
    const bool tryDirect = (!job->bounceSrc || (srcFormat && srcFormat->kind != TEGRA_VIC_KIND_RGB)) &&
                           (!job->bounceDst || (dstFormat && dstFormat->planes == 1));
    if (tryDirect)
        submitted = switch_vic_transform(&job->src, &job->dst, &job->plan, job->chromaSite, transformed, job,
                                         job->events, nullptr, &dstReserve.reservation);
    const bool bounced = !submitted;
    if (bounced)
        submitted = switch_vic_bounce_submit(&job->src, &job->dst, &job->plan, job->chromaSite, transformed, job,
                                             job->events, &dstReserve.reservation);
    if (submitted <= 0) {
#if TEGRA_VIC_STATS
        firstFailure(job, bounced ? "bounce submission" : "direct submission", submitted);
#endif
        *status = ioreturn(submitted);
        return true;
    }
#if TEGRA_VIC_STATS
    gStats.submission(operations, bounced, switch_now_us() - began, addressed);
#endif
#if TEGRA_VIC_PROBES
    switch_vic_turn_count(origin, true, false, eventTurn, mach_absolute_time() - entered);
#endif
    return false;
}

#if TEGRA_VIC_STATS
void statsLine()
{
    char line[240];
    gStats.add(gStats.maps, switch_vic_mapping_take_made());
    if (gStats.line(switch_now_us(), line, sizeof(line)))
        os_log(OS_LOG_DEFAULT, "%s", line);
}
#endif

void eventsReady(void *context, int status)
{
    auto *job = static_cast<Job *>(context);
    IOLockLock(gQueueLock);
    const bool reserves = job->listed && !status && !job->eventStatus && !job->dstReserve.lease &&
                          !__atomic_load_n(&job->conn->closing, __ATOMIC_ACQUIRE);
    const bool reserve = reserves && gRequests.alone(job->dst.memory, job);
    if (reserve)
        job->reserving = true;
    else if (reserves)
        job->reserveWhenRun = true;
    gRequests.ready(job, status);
    IOLockWakeup(gQueueLock, &gRequests, false);
    IOLockUnlock(gQueueLock);
    if (reserve) {
        switch_vic_surface_reserve_write(&job->dst, &job->dstReserve);
        IOLockLock(gQueueLock);
        gRequests.reserved(job);
        IOLockWakeup(gQueueLock, &gRequests, false);
        IOLockUnlock(gQueueLock);
    }
}

void engineThread(void *, wait_result_t)
{
    for (;;) {
        IOLockLock(gQueueLock);
        Job *job = nullptr;
        while (!gEngineStop && !(job = gRequests.pop()))
            IOLockSleep(gQueueLock, &gRequests, THREAD_UNINT);
        if (!job) {
            IOLockUnlock(gQueueLock);
            return;
        }
        IOLockWakeup(gQueueLock, &gRequests, false);
        IOLockUnlock(gQueueLock);
        IOReturn status = kIOReturnSuccess;
        switch_gpu_events_charge(job->caller);
        const bool finished = runJob(job, &status);
        switch_gpu_events_charge(0);
        IOLockLock(gQueueLock);
        gRequests.finished();
        IOLockUnlock(gQueueLock);
        if (finished)
            finishJob(job, status);
    }
}

// The caller hears back: the destination's seed moves first (r18-planes: VIC wrote it, or may have in part), then the
// reply or the waiting caller's wakeup. On the engine thread, or a copy back's completion.
void finishJob(Job *job, IOReturn status)
{
#if TEGRA_VIC_STATS
    gStats.finished(status, job->submittedUs ? switch_now_us() - job->submittedUs : 0);
    statsLine();
#endif
    if (status == kIOReturnSuccess)
        switch_vic_events_release(&job->events);
    else
        switch_vic_events_fail(&job->events, status == kIOReturnAborted ? -125 : -5);
    switch_vic_surface_release_write(&job->dstReserve);
    tegra_vic_surface_written(&job->dst);
    tegra_vic_surface_release(&job->src);
    tegra_vic_surface_release(&job->dst);
    const IOUserClient *client = job->client;
    Conn *conn = job->conn;
    if (job->async) {
        if (job->reply) {
            io_user_reference_t argument = job->info;
            iouc_send_async_result64(job->ref, status, &argument, 1);
        }
        gJobPool.release(job);
        IOLockLock(conn->lock);
        const bool wakeClose = --conn->pending == 0 && __atomic_load_n(&conn->closing, __ATOMIC_ACQUIRE);
        if (wakeClose)
            IOLockWakeup(conn->lock, &conn->pending, false);
        IOLockUnlock(conn->lock);
    } else {
        IOLockLock(conn->lock);
        job->status = status;
        job->done = true;
        const bool detached = job->detached;
        IOLockWakeup(conn->lock, job, false);
        const bool wakeClose = --conn->pending == 0 && __atomic_load_n(&conn->closing, __ATOMIC_ACQUIRE);
        if (wakeClose)
            IOLockWakeup(conn->lock, &conn->pending, false);
        IOLockUnlock(conn->lock);
        if (detached)
            gJobPool.release(job);
    }
    client->release();
}

}  // namespace

namespace {
// Interruptible, so a client stalled behind its own events that never fire can still be killed; its close then fails
// those jobs. A job without events reserves its destination for writing (so the external display does not latch it
// before VIC writes it) from now if no other job touches it, else when it runs. The reservation is taken outside the
// queue's lock: it can register the surface's backing.
bool queueJob(Job *job)
{
    IOLockLock(gQueueLock);
    bool interrupted = false;
    while (!__atomic_load_n(&job->conn->closing, __ATOMIC_ACQUIRE) && !gRequests.admits(*job) && !interrupted)
        interrupted = IOLockSleep(gQueueLock, &gRequests, THREAD_ABORTSAFE) == THREAD_INTERRUPTED;
    bool reserve = false;
    if (!interrupted) {
        if (__atomic_load_n(&job->conn->closing, __ATOMIC_ACQUIRE))
            gRequests.fail(job, -125);
        const bool reserves = job->eventReady && !job->eventStatus;
        reserve = reserves && gRequests.alone(job->dst.memory);
        job->reserving = reserve;
        job->reserveWhenRun = reserves && !reserve;
        gRequests.push(job);
        IOLockWakeup(gQueueLock, &gRequests, false);
    }
    IOLockUnlock(gQueueLock);
    if (reserve) {
        switch_vic_surface_reserve_write(&job->dst, &job->dstReserve);
        IOLockLock(gQueueLock);
        gRequests.reserved(job);
        IOLockWakeup(gQueueLock, &gRequests, false);
        IOLockUnlock(gQueueLock);
    }
    return !interrupted;
}

void abandonUnqueued(Job *job)
{
    switch_vic_events_release(&job->events);
    switch_vic_surface_release_write(&job->dstReserve);
    tegra_vic_surface_release(&job->src);
    tegra_vic_surface_release(&job->dst);
    IOLockLock(job->conn->lock);
    job->conn->pending--;
    IOLockWakeup(job->conn->lock, &job->conn->pending, false);
    IOLockUnlock(job->conn->lock);
    job->client->release();
    gJobPool.release(job);
}

IOReturn awaitJob(Conn *conn, Job *job)
{
    IOLockLock(conn->lock);
    bool interrupted = false;
    while (!job->done && !interrupted)
        interrupted = IOLockSleep(conn->lock, job, THREAD_ABORTSAFE) == THREAD_INTERRUPTED;
    IOLockUnlock(conn->lock);
    if (interrupted) {
        IOLockLock(gQueueLock);
        if (job->listed) {
            gRequests.fail(job, -125);
            IOLockWakeup(gQueueLock, &gRequests, false);
        }
        IOLockUnlock(gQueueLock);
        IOLockLock(conn->lock);
        job->detached = !job->done;
        const bool detached = job->detached;
        IOLockUnlock(conn->lock);
        if (detached)
            return kIOReturnAborted;
    }
    const IOReturn status = job->status;
    gJobPool.release(job);
    return status;
}

IOReturn transform(Conn *conn, const void *in, uint32_t size)
{
#if TEGRA_VIC_PROBES
    struct Charge {
        uint64_t at = mach_absolute_time();

        void stop()
        {
            if (at)
                switch_vic_turn_count(SWITCH_DISPLAY_LANDSCAPE_ORIGIN_OTHER, false, false, false,
                                      mach_absolute_time() - at);
            at = 0;
        }

        ~Charge()
        {
            stop();
        }
    } charge;
#endif
    if (size != sizeof(TegraVICRequest))
        return kIOReturnBadArgument;
    if (!tegra_vic_ready())
        return kIOReturnNotReady;
    TegraVICRequest r;
    memcpy(&r, in, sizeof(r));
    Job *job = gJobPool.acquire();
    if (!job)
        return kIOReturnNoMemory;
    job->caller = proc_selfpid();
#if TEGRA_VIC_STATS
    job->pid = proc_selfpid();
#endif
#if TEGRA_VIC_PROBES
    job->origin = switch_vic_turn_origin_cached(conn->isBackboardd, job->caller);
#endif
    // Surfaces in the caller's task, as Apple's driver looks them up (not the task that opened the connection).
    IOReturn ret = tegra_vic_surface_lookup(r.dst_id, current_task(), &job->dst);
    const bool writeOnly = (r.flags & TEGRA_VIC_REQ_WRITE_ONLY) != 0;
    if (!ret && !writeOnly)
        ret = tegra_vic_surface_lookup(r.src_id, current_task(), &job->src);
    uint32_t kind = TEGRA_VIC_PLAN_BAD;
    const char *why = ret ? "surface ID not found for this task" : nullptr;
    if (!ret) {
        why = tegra_vic_plan(&r, &job->src.desc, &job->dst.desc, &job->plan, &kind);
        if (why)
            ret = kind == TEGRA_VIC_PLAN_UNSUPPORTED ? kIOReturnUnsupported : kIOReturnBadArgument;
#if TEGRA_VIC_PROBES
        else
            switch_vic_turn_request_seen(r, job->src.desc, job->dst.desc, job->caller);
#endif
    }
    // Every job checked now, against the surfaces as they will be mapped (window addresses are page-aligned, like the
    // real ones), so a refusal is this call's result and the caller can fall back at once.
    if (!ret) {
        TegraVICImage src = {};
        TegraVICImage dst = {};
        TegraVICSurfaceDesc srcStage;
        TegraVICSurfaceDesc dstStage;
        const TegraVICSurfaceDesc *srcAs = &job->src.desc;
        const TegraVICSurfaceDesc *dstAs = &job->dst.desc;
        why = staged(&job->dst.desc, false, &dstStage, &dstAs, &job->bounceDst);
        if (!why && job->plan.readsSource)
            why = staged(&job->src.desc, true, &srcStage, &srcAs, &job->bounceSrc);
#if TEGRA_VIC_STATS
        if (!why && (job->bounceSrc || job->bounceDst))
            firstBounce(job->bounceSrc ? &job->src.desc : &job->dst.desc, job->bounceSrc);
#endif
        if (!why)
            why = tegra_vic_image_from(dstAs, kTegraVICWindowBase + TEGRA_VIC_WINDOW_DST * kTegraVICWindowBytes, &dst);
        if (!why && job->plan.readsSource)
            why = tegra_vic_image_from(srcAs, kTegraVICWindowBase, &src);
        if (!why && (tegra_vic_surface_extent(dstAs) > kTegraVICWindowBytes ||
                     (job->plan.readsSource && tegra_vic_surface_extent(srcAs) > kTegraVICWindowBytes)))
            why = "surface larger than a 128 MiB window";
        if (TEGRA_VIC_REQ_CHROMA_SITE(r.flags))
            dst.chromaSite = TEGRA_VIC_REQ_CHROMA_SITE(r.flags);
        for (uint32_t i = 0; !why && i < job->plan.count; i++) {
            why = tegra_vic_validate(job->plan.op[i].fill ? nullptr : &src, &dst, &job->plan.op[i], tegra_vic_traits(),
                                     tegra_vic_config_address(), tegra_vic_filter_address());
        }
        if (why)
            ret = kIOReturnUnsupported;  // a shape VIC does not do (kTegraVICTraits)
    }

    if (!ret)
        ret = ioreturn(switch_vic_events_create(current_task(), r, eventsReady, job, &job->events));
    if (ret) {
        switch_vic_events_release(&job->events);
        refused(ret, why ? why : "surface lookup", job->src.desc, job->dst.desc);
        tegra_vic_surface_release(&job->src);
        tegra_vic_surface_release(&job->dst);
        gJobPool.release(job);
        return ret;
    }
    job->chromaSite = TEGRA_VIC_REQ_CHROMA_SITE(r.flags);
    // Apple's driver: a callback makes the call asynchronous; setAsyncReference64(port, callback, refcon) from the
    // request and one reply argument, cb_info. SkipAsyncCallback, or no registered port, runs it without a reply.
    job->async = r.cb_fn != 0;
    job->info = r.cb_info;
    conn->client->retain();
    job->client = conn->client;
    job->conn = conn;
    IOLockLock(conn->lock);
    if (__atomic_load_n(&conn->closing, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(conn->lock);
        switch_vic_events_release(&job->events);
        tegra_vic_surface_release(&job->src);
        tegra_vic_surface_release(&job->dst);
        job->client->release();
        gJobPool.release(job);
        return kIOReturnAborted;
    }
    conn->pending++;
    // The reply holds no right of its own: the port is read with the job counted, and tegra_vic_register_port keeps
    // the right while a job is pending
    const mach_port_t port = conn->port;
    job->reply = job->async && (job->plan.callback != 0u) && port != MACH_PORT_NULL;
    if (job->reply)
        iouc_set_async_reference64(job->ref, port, r.cb_fn, r.cb_refcon, conn->task);
    IOLockUnlock(conn->lock);
    job->eventReady = job->events == nullptr;
    job->touched[0] = job->dst.memory;
    job->touched[1] = job->plan.readsSource ? job->src.memory : nullptr;
    const bool async = job->async;
    switch_vic_events_arm(job->events);
    if (!queueJob(job)) {
        abandonUnqueued(job);
        return kIOReturnAborted;
    }
#if TEGRA_VIC_PROBES
    charge.stop();
#endif
    return async ? kIOReturnSuccess : awaitJob(conn, job);
}

#if TEGRA_VIC_PROBES
// The display's window probes come through here too: the app's sandbox admits this client, not the display's.
extern "C" IOReturn switch_display_window_probe_call(const IOExternalMethodArguments *) __attribute__((weak));

// Every request writes hardware or kernel state no client's job may reach, so only HW Test may make one.
static IOReturn kernelTest(const Conn *conn, const IOExternalMethodArguments *a)
{
    if (!switch_task_entitled(conn->task, SWITCH_GPU_PROBES_ENTITLEMENT))
        return kIOReturnNotPrivileged;
    uint32_t magic = 0;
    if (a->structureInput && a->structureInputSize >= sizeof(magic))
        memcpy(&magic, a->structureInput, sizeof(magic));
    if (magic == SWITCH_DISPLAY_LANDSCAPE_RUN_MAGIC)
        return switch_vic_landscape_call(conn, a);
    if (magic == SWITCH_VIC_GATE_MAGIC)
        return switch_vic_gate_call(conn, a);
    if (magic == SWITCH_DISPLAY_WINDOW_PROBE_MAGIC)
        return switch_display_window_probe_call ? switch_display_window_probe_call(a) : kIOReturnUnsupported;
    if (!switch_vic_probes_entitled(conn->task))
        return kIOReturnNotPrivileged;
    return switch_vic_kernel_test_call(a);
}
#endif

struct PendingGuard {
    Conn *conn = nullptr;
    bool active = false;

    explicit PendingGuard(Conn *c) : conn(c)
    {
        IOLockLock(conn->lock);
        if (!__atomic_load_n(&conn->closing, __ATOMIC_ACQUIRE)) {
            ++conn->pending;
            active = true;
        }
        IOLockUnlock(conn->lock);
    }

    PendingGuard(const PendingGuard &) = delete;
    PendingGuard &operator=(const PendingGuard &) = delete;

    ~PendingGuard()
    {
        if (!active)
            return;
        IOLockLock(conn->lock);
        if (--conn->pending == 0 && __atomic_load_n(&conn->closing, __ATOMIC_ACQUIRE))
            IOLockWakeup(conn->lock, &conn->pending, false);
        IOLockUnlock(conn->lock);
    }
};

IOReturn userTransform(Conn *conn, const void *in, uint32_t size)
{
    if (size != sizeof(SwitchVICUserTransformRequest))
        return kIOReturnBadArgument;
    PendingGuard guard(conn);
    if (!guard.active)
        return kIOReturnAborted;
    SwitchVICUserTransformRequest req;
    memcpy(&req, in, sizeof(req));
    return switch_vic_user_transform(&req, current_task());
}

IOReturn userCompose(Conn *conn, const void *in, uint32_t size)
{
    if (size != sizeof(SwitchVICUserComposeRequest))
        return kIOReturnBadArgument;
    PendingGuard guard(conn);
    if (!guard.active)
        return kIOReturnAborted;
    auto *req = IONew(SwitchVICUserComposeRequest, 1);
    if (!req)
        return kIOReturnNoMemory;
    memcpy(req, in, sizeof(*req));
    const IOReturn ret = switch_vic_user_compose(req, current_task());
    IODelete(req, SwitchVICUserComposeRequest, 1);
    return ret;
}

// --- The client's vtable slots ------------------------------------------------------------------------------------
IOReturn tegra_vic_external_method(const IOUserClient *self, uint32_t selector, const IOExternalMethodArguments *a,
                                   const IOExternalMethodDispatch *dispatch, const OSObject *target,
                                   const void *reference)
{
    (void)dispatch, (void)target, (void)reference;
    if (!self || self->isInactive())
        return kIOReturnNotAttached;
    Conn *conn = connOf(self);
    if (!conn)
        return kIOReturnNotAttached;
    if (!a || a->structureInputDescriptor || a->structureOutputDescriptor)
        return kIOReturnBadArgument;
    IOLockLock(conn->lock);
    const bool closing = conn->closing;
    IOLockUnlock(conn->lock);
    if (closing)
        return kIOReturnAborted;
    switch (selector) {
    case 1:  // transform
        if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize || !a->structureInput)
            return kIOReturnBadArgument;
        return transform(conn, a->structureInput, a->structureInputSize);
    case 5:  // GetID
        if (a->scalarInputCount || a->scalarOutputCount != 1 || !a->scalarOutput || a->structureInputSize ||
            a->structureOutputSize)
            return kIOReturnBadArgument;
        a->scalarOutput[0] = 0x5d;  // host1x class of VIC; constant, as Apple's is per driver
        return kIOReturnSuccess;
    case 10:  // client properties {s32 PriorityBand; s64 DutyCycleDuration; s64 HistogramDuration}: kept by Apple's
              // driver for its power management, nothing to do on VIC
        if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize || !a->structureInput ||
            a->structureInputSize != 0x18)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    case 4:  // custom filter coefficients: accepted, VIC uses its own filter
        if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize || !a->structureInput ||
            a->structureInputSize != 0x20)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    case 6:  // kernel tests (Apple's: release kernels refuse)
#if TEGRA_VIC_PROBES
        return kernelTest(conn, a);
#else
        return kIOReturnNotPermitted;
#endif
    case 0:  // capture
    case 2:  // abort transfers
    case 3:  // abort captures
    case 7:  // histogram
    case 8:  // diagnostics
    case 9:  // transform estimation
        return kIOReturnUnsupported;
    case SWITCH_VIC_SEL_USER_TRANSFORM:
        if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize || !a->structureInput)
            return kIOReturnBadArgument;
        return userTransform(conn, a->structureInput, a->structureInputSize);
    case SWITCH_VIC_SEL_USER_COMPOSE:
        if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize || !a->structureInput)
            return kIOReturnBadArgument;
        return userCompose(conn, a->structureInput, a->structureInputSize);
    default:
        return kIOReturnBadArgument;
    }
}

IOReturn tegra_vic_register_port(const IOUserClient *self, mach_port_t port, UInt32 type, UInt32 refCon)
{
    (void)type, (void)refCon;  // Apple's driver keeps any type
    if (!self || self->isInactive())
        return kIOReturnNotAttached;
    Conn *conn = connOf(self);
    if (!conn)
        return kIOReturnNotAttached;
    IOLockLock(conn->lock);
    if (conn->closing) {
        IOLockUnlock(conn->lock);
        return kIOReturnAborted;
    }
    const mach_port_t old = conn->port;
    const bool busy = old != MACH_PORT_NULL && old != port && conn->pending;
    if (!busy)
        conn->port = port;
    IOLockUnlock(conn->lock);
    // A refused right is the MIG server's to release: it does so when this returns an error
    if (busy)
        return kIOReturnBusy;
    // The replaced port's right, or this call's second right to the port already kept
    if (old != MACH_PORT_NULL)
        iouc_release_port(old);
    return kIOReturnSuccess;
}

// Queued jobs hold the connection; closing waits for them (bounded), so no job outlives the task's lookup rights or
// the port it answers on, while avoiding an unbounded THREAD_UNINT hang if hardware stays wedged.
IOReturn tegra_vic_client_close(IOUserClient *self)
{
    if (Conn *conn = connOf(self)) {
#if TEGRA_VIC_PROBES
        switch_display_traits_release(conn);
        switch_vic_landscape_release(conn);
        switch_vic_gate_close(conn);
#endif
        IOLockLock(conn->lock);
        __atomic_store_n(&conn->closing, true, __ATOMIC_RELEASE);
        IOLockUnlock(conn->lock);
        IOLockLock(gQueueLock);
        gRequests.cancel(conn, -125);
        IOLockWakeup(gQueueLock, &gRequests, false);
        IOLockUnlock(gQueueLock);
        uint64_t deadline = 0;
        clock_interval_to_deadline(kCloseDrainMs, kMillisecondScale, &deadline);
        IOLockLock(conn->lock);
        while (conn->pending) {
            if (IOLockSleepDeadline(conn->lock, &conn->pending, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        const uint32_t remaining = conn->pending;
        IOLockUnlock(conn->lock);
        if (remaining)
            IOLog("TegraVIC: clientClose timed out after %u ms with %u pending job(s)\n", kCloseDrainMs, remaining);
    }
    self->terminate();
    return kIOReturnSuccess;
}

void tegra_vic_client_free(IOUserClient *self)
{
    if (Conn *conn = connOf(self)) {
        if (conn->port != MACH_PORT_NULL)
            iouc_release_port(conn->port);
        IOLock *lock = conn->lock;
        IOLockLock(gConnLock);
        __atomic_store_n(&conn->client, static_cast<IOUserClient *>(nullptr), __ATOMIC_RELEASE);
        bzero(conn, sizeof(*conn));
        conn->lock = lock;  // kept for the slot's next connection
        IOLockUnlock(gConnLock);
    }
    iouc_free(self);  // IOUserClient's: Apple's client's free would release state this connection never made
}

// --- The service's vtable slot ------------------------------------------------------------------------------------
// Apple's driver ignores `type` and checks no entitlement: any process the sandbox lets open it gets a client.
IOReturn tegra_vic_new_user_client(IOService *self, task_t task, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler)
{
    if (!tegra_vic_ready() || !gConnLock || !gQueueLock || __atomic_load_n(&gEngineStop, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    const OSObject *object = OSMetaClass::allocClassWithName("IOSurfaceAcceleratorClient");
    IOUserClient *client = OSDynamicCast(IOUserClient, object);
    if (!client) {
        OSSafeReleaseNULL(object);
        return kIOReturnNoMemory;
    }
    Conn *conn = nullptr;
    const uint32_t start = connBucket(client);
    IOLockLock(gConnLock);
    for (uint32_t i = 0; i < kMaxConnections && !conn; i++) {
        Conn &slot = gConns[(start + i) & (kMaxConnections - 1)];
        if (!slot.client && !slot.task)
            conn = &slot;
    }
    if (conn)
        conn->task = task;  // claimed
    IOLockUnlock(gConnLock);
    if (!conn) {
        *reinterpret_cast<const uintptr_t **>(client) = &gClientVtable[2];
        client->release();
        return kIOReturnNoResources;
    }
    if (!conn->lock)
        conn->lock = IOLockAlloc();
    if (!conn->lock) {
        IOLockLock(gConnLock);
        conn->task = nullptr;
        IOLockUnlock(gConnLock);
        *reinterpret_cast<const uintptr_t **>(client) = &gClientVtable[2];
        client->release();
        return kIOReturnNoMemory;
    }
    *reinterpret_cast<const uintptr_t **>(client) =
        &gClientVtable[2];  // Apple's client, our slots (see the top of this file)
#if TEGRA_VIC_PROBES
    const bool isBackboardd = switch_vic_is_backboardd();
#endif
    IOLockLock(gConnLock);
    conn->port = MACH_PORT_NULL;
    conn->pending = 0;
#if TEGRA_VIC_PROBES
    conn->isBackboardd = isBackboardd;
#endif
    __atomic_store_n(&conn->client, client, __ATOMIC_RELEASE);
    IOLockUnlock(gConnLock);
    if (!client->initWithTask(task, securityID, type, properties) || !client->attach(self)) {
        client->release();  // free() clears the connection
        return kIOReturnNoMemory;
    }
    if (!client->start(self)) {
        client->detach(self);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

void stopEngineThread()
{
    if (gQueueLock) {
        IOLockLock(gQueueLock);
        __atomic_store_n(&gEngineStop, true, __ATOMIC_RELEASE);
        IOLockWakeup(gQueueLock, &gRequests, false);
        IOLockUnlock(gQueueLock);
    }
    if (thread_t thread = __atomic_exchange_n(&gEngineThread, static_cast<thread_t>(nullptr), __ATOMIC_ACQ_REL))
        thread_deallocate(thread);
}

void tegra_vic_service_stop(IOService *self, IOService *provider)
{
    stopEngineThread();
    ios_stop(self, provider);
}

void tegra_vic_service_free(IOService *self)
{
    stopEngineThread();
    ios_free(self);
}

IOReturn tegra_vic_set_properties(const IORegistryEntry *self, const OSObject *properties)
{
    (void)self, (void)properties;
    return kIOReturnUnsupported;
}

// Copies the vtable of `object`'s class and replaces the slots of `fns` (base function -> ours); every replaced slot
// must hold an override of the class's own (inside its kext, not the base), else the class is not what was read.
bool swizzle(const OSObject *object, const uintptr_t *base, uintptr_t *copy, const void *const (*fns)[2],
             uint32_t count, char *line, size_t size)
{
    const uintptr_t *vtable = *reinterpret_cast<const uintptr_t *const *>(object);  // address point
    copy[0] = vtable[-2];
    copy[1] = vtable[-1];
    for (uint32_t i = 0; i < kVtableSlots - 2; i++)
        copy[2 + i] = vtable[i];
    for (uint32_t f = 0; f < count; f++) {
        const int slot = slotOf(base, fns[f][0]);
        if (slot < 0) {
            snprintf(line, size, "V3 FAIL no slot for a base method in %s's vtable",
                     object->getMetaClass()->getClassName());
            return false;
        }
        copy[2 + slot] = reinterpret_cast<uintptr_t>(fns[f][1]);
    }
    return true;
}

void putNumber(OSDictionary *d, const char *key, uint64_t value)
{
    const OSNumber *n = OSNumber::withNumber(value, 64);
    if (n) {
        d->setObject(key, n);
        n->release();
    }
}

// What Core Animation (ScalerLimits, scaler_has_capability) and VideoToolbox (scalerCapabilities) read. Every value is
// what VIC does (kTegraVICTraits); anything it lacks is 0, so those callers keep their own paths (HDR, film
// grain, colour management, histograms, compressed and 10-bit formats).
OSDictionary *capabilities(const TegraVICTraits *t)
{
    OSDictionary *d = OSDictionary::withCapacity(64);
    if (!d)
        return nullptr;
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMinSourceWidth", 4);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMinSourceHeight", 4);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMinDestWidth", 4);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMinDestHeight", 4);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxSourceWidth", TEGRA_VIC_MAX_DIM);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxSourceHeight", TEGRA_VIC_MAX_DIM);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxDestWidth", TEGRA_VIC_MAX_DIM);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxDestHeight", TEGRA_VIC_MAX_DIM);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxHUpscale", TEGRA_VIC_MAX_UPSCALE);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxVUpscale", TEGRA_VIC_MAX_UPSCALE);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxHDownscale", TEGRA_VIC_MAX_DOWNSCALE);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesMaxVDownscale", TEGRA_VIC_MAX_DOWNSCALE);
    // Apple's filter geometry, so Core Animation's custom-filter tables keep their shape (VIC ignores them).
    putNumber(d, "IOSurfaceAcceleratorFilterVerticalTapsCount", 9);
    putNumber(d, "IOSurfaceAcceleratorFilterHorizontalTapsCount", 15);
    putNumber(d, "IOSurfaceAcceleratorFilterVerticalPhasesCount", 32);
    putNumber(d, "IOSurfaceAcceleratorFilterHorizontalPhasesCount", 32);
    putNumber(d, "IOSurfaceAcceleratorFilterCoefficientsPrePointBits", 4);
    putNumber(d, "IOSurfaceAcceleratorFilterCoefficientsPostPointBits", 12);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesRotation", static_cast<uint64_t>(t->rotations == 0xff));
    // VideoToolbox gates 420f<->420v pairs on it: range conversion reads 4:2:0 through the slot matrix.
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesIdentityCSC", (t->yccIn & TEGRA_VIC_YCC_IN_RGB) ? 1 : 0);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesTiling", 0);
    // gpu.x1.vic_fractional (SwitchVICFractionProbe.h) judges both: quarter-pixel offsets and 24.75-pixel widths and
    // heights against the interpolation (tegra_vic_build hands 16.16 rectangles through).
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesFractionalXYOffsetsSupported", 1);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesFractionalDimensions", 1);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesDirectionalScaling", 0);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesHDR", 0);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesEnhancement", 0);
    putNumber(d, "IOSurfaceAcceleratorCapabilitiesFilmGrain", 0);
    // 0 although VIC takes three gamut changes (TegraVICColor.h). With it, VideoToolbox (both builds) offers the scaler
    // every colour-space change and rebuilds its chain to offer a refused one again on the next transfer, and Core
    // Animation (both builds, AppleDisplay::detachable_layer_impl) detaches BT.2020-tagged layers on every display
    // through a Display P3 copy that VIC cannot make.
    putNumber(d, "kSurfaceAcceleratorCapabilitiesColorManager", 0);
    putNumber(d, "kSurfaceAcceleratorCapabilitiesAccessibility", 0);
    putNumber(d, "kSurfaceAcceleratorCapabilitiesHistogram", 0);
    putNumber(d, "kSurfaceAcceleratorCapabilitiesHistogramValues", 0);
    putNumber(d, "kSurfaceAcceleratorCapabilitiesVERF", 0);

    // VIC 4.0 has no 10- or 16-bit YCbCr and no 8:10:10:10 layout (vic_ceb6_types.h adds them in VIC 5.1).
    const struct {
        const char *name;
        uint64_t on;
    } kFormats[] = {
        {"ARGB8888", 1},     {"RGBA8888", 1},     {"2Planes420", 1},   {"2Planes422", 1},
        {"2Planes444", 1},   {"LumaOnlyL008", 1}, {"ARGB2101010", 1},  {"Interleaved422", t->packedYcc},
        {"LumaOnlyL010", 0}, {"LumaOnlyL012", 0}, {"LumaOnlyL016", 0}, {"ARGB8101010", 0},
        {"2Planes42010", 0}, {"2Planes42210", 0}, {"2Planes44410", 0}, {"1PlaneYCBCR10444", 0},
    };

    char key[64];
    for (const auto &f : kFormats) {
        snprintf(key, sizeof(key), "IOSurfaceAcceleratorFormatIn%s", f.name);
        putNumber(d, key, f.on);
        snprintf(key, sizeof(key), "IOSurfaceAcceleratorFormatOut%s", f.name);
        putNumber(d, key, f.on);
    }
    return d;
}
}  // namespace

extern "C" int tegra_vic_publish(void)
{
    char line[200];
    if (!tegra_vic_surface_start()) {
        IOLog("TegraVIC: V3 FAIL no IOCoreSurfaceRoot (IOSurface kext) to look surfaces up in\n");
        return -19;
    }
    // Apple's driver kext (normally already loaded as the display family's dependency).
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleM2ScalerCSCDriver");
    // On failure both objects stay allocated: Apple's free must not run on what its start never made.
    const OSObject *object = OSMetaClass::allocClassWithName("AppleM2ScalerCSCDriver");
    IOService *service = OSDynamicCast(IOService, object);  // NOLINT(clang-analyzer-osx.cocoa.RetainCount): kept
    OSObject *probe = OSMetaClass::allocClassWithName("IOSurfaceAcceleratorClient");
    if (!service || !OSDynamicCast(IOUserClient, probe)) {
        // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): kept, as above
        IOLog("TegraVIC: V3 FAIL Apple's AppleM2ScalerCSCDriver/IOSurfaceAcceleratorClient classes are not loaded "
              "(kext load %#x)\n",
              loaded);
        return -19;
    }
    const void *const serviceFns[][2] = {
        {(const void *)ios_new_user_client, (const void *)tegra_vic_new_user_client},
        {(const void *)ios_start, (const void *)ios_start},
        {(const void *)ios_stop, (const void *)tegra_vic_service_stop},
        {(const void *)ios_free, (const void *)tegra_vic_service_free},
        {(const void *)ios_probe, (const void *)ios_probe},
        {(const void *)ios_set_power_state, (const void *)ios_set_power_state},
        {(const void *)ire_set_properties, (const void *)tegra_vic_set_properties},
    };
    const void *const clientFns[][2] = {
        {(const void *)iouc_free, (const void *)tegra_vic_client_free},
        {(const void *)iouc_client_close, (const void *)tegra_vic_client_close},
        {(const void *)iouc_external_method, (const void *)tegra_vic_external_method},
        {(const void *)iouc_register_port, (const void *)tegra_vic_register_port},
        {(const void *)iouc_client_memory, (const void *)iouc_client_memory},
        {(const void *)iouc_target_and_method, (const void *)iouc_target_and_method},
    };
    const int s0 = slotOf(tegra_vic_ioservice_vtable, (const void *)ios_new_user_client);
    if (!swizzle(service, tegra_vic_ioservice_vtable, gServiceVtable, serviceFns,
                 static_cast<uint32_t>(sizeof(serviceFns) / sizeof(serviceFns[0])), line, sizeof(line)) ||
        !swizzle(probe, tegra_vic_iouserclient_vtable, gClientVtable, clientFns,
                 static_cast<uint32_t>(sizeof(clientFns) / sizeof(clientFns[0])), line, sizeof(line))) {
        IOLog("TegraVIC: %s\n", line);
        return -22;  // the two unused objects stay allocated: neither Apple free runs on what its start never made
    }
    *(const uintptr_t **)service = &gServiceVtable[2];
    *(const uintptr_t **)probe = &gClientVtable[2];
    probe->release();  // through the copy's free (IOUserClient's): Apple's would release state its start never made
    gConnLock = IOLockAlloc();
    gQueueLock = IOLockAlloc();
    OSDictionary *caps = capabilities(tegra_vic_traits());
    const auto cleanupPublish = [&](IOService *attachedTo, bool started) {
        if (started && attachedTo)
            service->stop(attachedTo);
        if (attachedTo)
            service->detach(attachedTo);
        service->release();
        if (gQueueLock) {
            IOLockFree(gQueueLock);
            gQueueLock = nullptr;
        }
        if (gConnLock) {
            IOLockFree(gConnLock);
            gConnLock = nullptr;
        }
    };
    if (!gConnLock || !gQueueLock || !caps || !service->init()) {
        OSSafeReleaseNULL(caps);
        cleanupPublish(nullptr, false);
        IOLog("TegraVIC: V3 FAIL no memory for the service\n");
        return -12;
    }
    service->setProperty("IOSurfaceAcceleratorCapabilitiesDict", caps);
    caps->release();
    service->setProperty("IOUserClientClass", "IOSurfaceAcceleratorClient");
    service->setProperty("NativeSandboxGrantProcess",
                         "backboardd,mediaserverd,replayd,videocodecd,mediaplaybackd,cameracaptured,com.apple.WebKit");
    service->setProperty("TegraVICTraitRotations", (unsigned long long)tegra_vic_traits()->rotations, 32);
    service->setProperty("TegraVICTraitSourcePitchAlign", (unsigned long long)tegra_vic_traits()->sourcePitchAlign, 32);
    service->setProperty("TegraVICTraitDestinationPitchAlign",
                         (unsigned long long)tegra_vic_traits()->destinationPitchAlign, 32);
    IOService *resources = IOService::getResourceService();
    if (!resources || !service->attach(resources)) {
        cleanupPublish(nullptr, false);
        IOLog("TegraVIC: V3 FAIL could not attach the service\n");
        return -12;
    }
    if (!service->start(resources)) {  // IOService::start (the copy's slot)
        cleanupPublish(resources, false);
        IOLog("TegraVIC: V3 FAIL could not start the service\n");
        return -12;
    }
    gEngineStop = false;
    thread_t thread = nullptr;
    if (kernel_thread_start(engineThread, nullptr, &thread) != KERN_SUCCESS) {
        cleanupPublish(resources, true);
        IOLog("TegraVIC: V3 FAIL could not start the engine thread\n");
        return -12;
    }
    __atomic_store_n(&gEngineThread, thread, __ATOMIC_RELEASE);
    service->registerService();
    tegra_vic_present_start();
    const char *present = "off (no 4:2:0 pass-through: NVDEC's pictures are copied by the CPU)";
    if (tegra_vic_present_ready()) {
        present = "on";
    } else if (tegra_vic_traits()->blockLinearIn) {
        present = "off (no memory for its page lists)";
    }
    IOLog("TegraVIC: V3 ok AppleM2ScalerCSCDriver published (Apple's classes, VIC's slots: newUserClient %d; "
          "IOSurfaceAcceleratorClient; BGRA, RGBA, 420v, 420f, 422v, 422f; transforms %#x; up to %ux%u, %ux up, %ux "
          "down); "
          "NVDEC present %s\n",
          s0, tegra_vic_traits()->rotations, TEGRA_VIC_MAX_DIM, TEGRA_VIC_MAX_DIM, TEGRA_VIC_MAX_UPSCALE,
          TEGRA_VIC_MAX_DOWNSCALE, present);
    return 0;  // the service stays: the attachment and the creation reference
}

#if TEGRA_VIC_STATS
extern "C" void switch_vic_stats_present(bool waited)
{
    gStats.present(waited);
}
#endif
