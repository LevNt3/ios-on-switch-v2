// SPDX-License-Identifier: BSD-2-Clause-Patent
// J3: the AppleJPEGDriver service. CMPhoto (ImageIO's JPEG decodes, UIKit's eager decompression, Photos and its
// thumbnails) and JPEGH1.videodecoder (VideoToolbox 'jpeg') open IOServiceMatching("AppleJPEGDriver") and talk to its
// AppleJPEGDriverUserClient; this puts NVJPG behind that pair. The contract (drivers/TegraNVJPG/CONTRACT.md) was read
// from 21H461: the callers in the dyld cache and Apple's com.apple.driver.AppleJPEGDriver 6.6.2 in the kernelcache.
//
// The classes are ours and carry Apple's names: com.apple.driver.AppleJPEGDriver is not in this kernel's prelinked set
// (nothing among its roots depends on it, and no prelinked kext's OSBundleLibraries names it), so the names are free.
// Matching (IOServiceMatching is by class) and the sandbox (iokit-open filters by user-client class) go by them, so
// every process Apple's own profiles let open the client gets it, and no other. The service's registry name stays
// TegraNVJPG rather than its class name: JPEGH1.videoencoder registers VideoToolbox's hardware 'jpeg'/'sjpg' encoders
// when IOServiceNameMatching("AppleJPEGDriver") matches, and its selector-3 0..9 quality-index contract and software
// fallback on refusal are not verified here.
//
//   sel 1  decode (0x58 bytes in and out), sel 5 decode with Apple's codec extensions (0x1000), sel 7 the 2024 decode
//          (0xda0; every decode on 24B119): the JPEG file in the
//          source IOSurface (looked up in the caller's task, like Apple's driver), the picture into the destination
//          IOSurface in its pixel format ('420f', 'yuvf', 'BGRA', 'RGBA', 32ARGB; '422f' and '444f' through VIC), at the
//          request's DCT scale and offset. The kernel parses the file (TegraNVJPGJpeg.h; Apple's hardware parses the
//          stream itself, so userland sends no tables) and plans the decode (TegraNVJPGRequest.h) in the calling
//          thread: a refusal is the call's own
//          result, kIOReturnUnsupported for what NVJPG does not do (TegraNVJPGTraits) and
//          kIOReturnBadArgument for a request that contradicts the file or the surfaces; CMPhoto then decodes that
//          image on the CPU, JPEGH1 that frame in software. Accepted requests are queued for the engine thread in
//          order. Without a callback (+0x30) the call sleeps until its decode is done and returns its status; with one
//          it returns once queued and the result comes back as an IOKit async completion on the port registered with
//          IOConnectSetNotificationPort: callback(refcon +0x38, status, context +0x40).
//   sel 0, 2  no-ops (Apple's). sel 3, 4, 6 encode (0x58, 0x1000, 0xda0): sync or async via the notification port
//          (same callback(refcon, status, context) contract as decode); sync calls return the compressed byte count at
//          out+0x10 and CMPhoto falls back to software on refusal. sel 8, 9 power on/off: Apple's
//          entitlement com.apple.applejpegdriver.poweron, else kIOReturnError, as Apple's; with it a no-op.
//
// Per decode, in the calling thread: the source wired (IOSurface::prepare), its headers read and parsed, its scan
// copied into a queue slot's buffer (the only CPU work proportional to the file: compressed bytes, a few per cent of
// the picture's). The engine thread maps a destination at its first decode only, cleans and invalidates it, runs the
// decode (host1x OP_DONE syncpoint, by interrupt) and cleans and invalidates it again for CPU readers.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <os/log.h>
#include <sys/proc.h>
#include <string.h>
#include "../TegraVIC/TegraVICSurface.h"
#include "TegraNVJPG.h"
#include "TegraNVJPGEncode.h"
#include "TegraNVJPGMapping.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "../../kits/SwitchDMA/SwitchHwPage.h"
#include "../../kits/SwitchEngineIO/SwitchEngineUserClient.h"
#include "../../kits/SwitchMath/SwitchMath.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "TegraNVJPGRepack.h"
#include "TegraNVJPGRequest.h"
#include "TegraNVJPGRoute.h"
#include "TegraNVJPGStats.h"
#include "TegraNVJPGJobs.h"
#include "../TegraVIC/SwitchVICDecodeOutput.h"
#include "../TegraGM20B/TegraGM20BLayout.h"

// TegraGM20B: a surface the GPU left block-linear after its last import (TegraGM20BRecord.h) has its texels moved back
// to rows first, as that import's release did before the move was deferred: NVJPG reads and writes the pages as rows
extern "C" void tegra_gm20b_surface_engine_rows(OSObject *surface) __attribute__((weak));

using namespace tegra_nvjpg;

namespace {
constexpr uint32_t kMaxConnections = 1000;    // Apple's limit (newUserClient: opens minus closes >= 1001 refused)
constexpr uint64_t kSinkBytes = 1ULL << 20;   // MCU padding a plan may write past a destination (15 rows of 64 KiB)
constexpr uint32_t kHeaderChunk = 128 << 10;  // headers read first (APP segments: EXIF, ICC, XMP)
constexpr uint32_t kHeaderMax = 4 << 20;      // ... and at most this far, if the first chunk ends before SOS
constexpr uint64_t kScanMax = 64ULL << 20;    // the longest scan a slot takes: its buffer stays wired for the boot

volatile uint32_t gConnections;

#if TEGRA_NVJPG_PROBES
// HW Test's image.jpeg_* route: a selector 7 call with kRouteMagic at +0xcac and no source surface answers the
// caller's TegraNVJPGRouteCounts, through the selector CMPhoto's own decodes use, which the app's sandbox admits where
// it may deny a registry or sysctl read.
constexpr uint32_t kRouteMagic = 0x5050;  // 'PP', as TegraGM20BMethodPaths
static_assert(sizeof(TegraNVJPGRouteCounts::routes) / sizeof(uint64_t) == TEGRA_NVJPG_ROUTE_COUNT,
              "a route count for every route");
// A selector 7 decode with this at +0xcac, the tile mode at +0xcb0 and the block height code at +0xcb4: HW Test's
// image.nvjpg_tile_probe (TegraNVJPGRoute.h tegra_nvjpg_route_tile_probe)
constexpr uint32_t kTileProbeMagic = 0x5054;
// A selector 7 decode with this at +0xcac: HW Test's image.nvjpg_copy_guard, whose copy-engine re-pack launches with its
// guard 0 (TegraNVJPGRepack.cpp), as a cancelled decode's does: the destination must stay as it was
constexpr uint32_t kGuardProbeMagic = 0x5047;
#endif

enum RequestKind {
    kSelector1,
    kSelector5,
    kSelector7
};

enum EncodeKind {
    kEncodeSelector3,
    kEncodeSelector4,
    kEncodeSelector6
};

IOReturn encodePlanReturn(uint32_t planKind)
{
    if (planKind == TEGRA_NVJPG_PLAN_UNSUPPORTED)
        return kIOReturnUnsupported;
    if (planKind == TEGRA_NVJPG_PLAN_OVERRUN)
        return kIOReturnOverrun;
    return kIOReturnBadArgument;
}

IOReturn lookupEncodeSurfaces(const TegraNVJPGEncodeRequest &r, TegraVICSurface *src, TegraVICSurface *dst,
                              const char **why)
{
    if (r.src_id == r.dst_id) {
        *why = "source and destination surface match";
        return kIOReturnBadArgument;
    }
    if (tegra_vic_surface_lookup(r.src_id, current_task(), src) ||
        tegra_vic_surface_lookup(r.dst_id, current_task(), dst)) {
        *why = "surface ID not found for this task";
        return kIOReturnBadArgument;
    }
    if (tegra_gm20b_surface_engine_rows) {
        tegra_gm20b_surface_engine_rows(src->surface);
        tegra_gm20b_surface_engine_rows(dst->surface);
    }
    if (src->desc.protection) {
        *why = "protected source";
        return kIOReturnNotPermitted;
    }
    if (src->desc.length > kTegraNVJPGOutputBytes - kSinkBytes || dst->desc.length > kTegraNVJPGOutputBytes) {
        *why = "encode surface larger than the 256 MiB window";
        return kIOReturnUnsupported;
    }
    return kIOReturnSuccess;
}

void encodeCustomQuant(const void *in, EncodeKind kind, const uint8_t **luma, const uint8_t **chroma)
{
    if (kind == kEncodeSelector4) {
        const auto *ext = static_cast<const TegraNVJPGEncodeRequestExt *>(in);
        *luma = ext->quant_luma;
        *chroma = ext->quant_chroma;
    } else if (kind == kEncodeSelector6) {
        const auto *v2024 = static_cast<const TegraNVJPGEncodeRequest2024 *>(in);
        *luma = v2024->quant_luma;
        *chroma = v2024->quant_chroma;
    }
}

void writeEncodeOutput(const void *in, uint32_t inSize, void *out, uint32_t *outSize, EncodeKind kind, IOReturn ret,
                       const Job *job)
{
    if (!out || *outSize < inSize)
        return;
    memcpy(out, in, inSize);
    uint32_t *words = static_cast<uint32_t *>(out);
    words[0x10 / 4] = ret == kIOReturnSuccess ? job->bytesUsed : 0u;
    if (kind == kEncodeSelector6)
        words[0xc94 / 4] = static_cast<uint32_t>(job->engineUs);
    *outSize = inSize;
}

// The source: wired for the copy, its headers parsed directly from a queue slot's buffer, and the scan shifted into
// place with any remaining bytes read once (EOI appended when the file has none).
const char *readSource(TegraVICSurface *src, uint64_t size, TegraNVJPGImage *img, Job *job, IOReturn *ret)
{
    *ret = kIOReturnBadArgument;
    if (!src->memory || size < 4 || size > src->desc.length)
        return "source size";
    const uint64_t memLength = src->memory->getLength();
    if (src->baseOffset > memLength || size > memLength - src->baseOffset)
        return "source bounds";
    const uint64_t baseOffset = src->baseOffset;
    uint64_t firstPage = 0;
    uint32_t count = 0;
    *ret = tegra_vic_surface_prepare(src, 1, &firstPage, 1, &count);
    if (*ret == kIOReturnNotAligned)
        *ret = kIOReturnUnsupported;  // never NotAligned: CMPhoto would copy and retry
    if (*ret)
        return "source not wired";
    switch_gpu_backing *srcBacking = switch_vic_surface_backing(src);
    uint64_t srcBackingBytes = 0;
    if (srcBacking) {
        switch_gpu_backing_info info = {};
        switch_gpu_backing_describe(srcBacking, &info);
        srcBackingBytes = static_cast<uint64_t>(info.page_count) << SWITCH_HW_PAGE_SHIFT;
        if (srcBackingBytes &&
            switch_gpu_backing_cpu_acquire(srcBacking, 0, srcBackingBytes, SWITCH_GPU_BACKING_READ)) {
            switch_gpu_backing_release(srcBacking);
            tegra_vic_surface_complete(src);
            *ret = kIOReturnUnsupported;
            return "source backing busy";
        }
    }
    const auto finishSource = [&] {
        if (srcBacking) {
            if (srcBackingBytes)
                (void)switch_gpu_backing_cpu_release(srcBacking, 0, srcBackingBytes, SWITCH_GPU_BACKING_READ);
            switch_gpu_backing_release(srcBacking);
            srcBacking = nullptr;
        }
        tegra_vic_surface_complete(src);
    };
    const auto fitScan = [&](uint64_t bytes) -> int {
        if (bytes > job->scan->buffer.size)
            trimScans(kSwitchNVJPGScanBudget, bytes - job->scan->buffer.size);
        return switch_nvjpg_scan_fit(job->scan, bytes);
    };
    const uint64_t initial = size < kHeaderChunk ? size : kHeaderChunk;
    const uint64_t want = size + 2 <= kScanMax ? size + 2 : kHeaderMax;
    if (!job->scan)
        job->scan = takeScan(want, job->async);
    if (!job->scan) {
        finishSource();
        *ret = kIOReturnNoResources;
        return "scan slots busy";
    }
    int fit = fitScan(want);
    if (fit) {
        finishSource();
        *ret = fit == -28 ? kIOReturnUnsupported : kIOReturnNoMemory;
        return fit == -28 ? "input window full" : "scan copy";
    }
    uint64_t have = initial;
    if (src->memory->readBytes(baseOffset, job->scan->buffer.va, have) != have) {
        finishSource();
        *ret = kIOReturnNoMemory;
        return "source read";
    }
    const char *why = tegra_nvjpg_parse_headers(job->scan->buffer.va, have, img);
    if (why && have < size && have < kHeaderMax) {
        const uint64_t nextHave = size < kHeaderMax ? size : kHeaderMax;
        if (nextHave <= job->scan->buffer.size) {
            if (src->memory->readBytes(baseOffset + have, job->scan->buffer.va + have, nextHave - have) !=
                nextHave - have) {
                finishSource();
                *ret = kIOReturnNoMemory;
                return "source read";
            }
        } else {
            fit = fitScan(nextHave);
            if (fit || src->memory->readBytes(baseOffset, job->scan->buffer.va, nextHave) != nextHave) {
                finishSource();
                *ret = fit == -28 ? kIOReturnUnsupported : kIOReturnNoMemory;
                return fit == -28 ? "input window full" : "source read";
            }
        }
        have = nextHave;
        why = tegra_nvjpg_parse_headers(job->scan->buffer.va, have, img);
    }
    if (why) {
        *ret = kIOReturnUnsupported;
        finishSource();
        return why;
    }
    const uint64_t scan = size - img->scanOffset;
    if (scan + 2 > kScanMax) {
        finishSource();
        *ret = kIOReturnUnsupported;
        return "scan larger than 64 MiB";
    }
    uint8_t *bytes = job->scan->buffer.va;
    if (scan + 2 <= job->scan->buffer.size) {
        const uint64_t already = have - img->scanOffset;
        if (already && img->scanOffset)
            memmove(bytes, bytes + img->scanOffset, already);
        if (size > have && src->memory->readBytes(baseOffset + have, bytes + already, size - have) != size - have) {
            finishSource();
            *ret = kIOReturnNoMemory;
            return "scan copy";
        }
    } else {
        fit = fitScan(scan + 2);
        if (fit || src->memory->readBytes(baseOffset + img->scanOffset, job->scan->buffer.va, scan) != scan) {
            finishSource();
            *ret = fit == -28 ? kIOReturnUnsupported : kIOReturnNoMemory;
            return fit == -28 ? "input window full" : "scan copy";
        }
        bytes = job->scan->buffer.va;
    }
    finishSource();
    TegraNVJPGImage scanned = *img;
    scanned.scanOffset = 0;
    why = tegra_nvjpg_scan_end(bytes, scan, &scanned);
    if (why) {
        *ret = kIOReturnUnsupported;
        return why;
    }
    uint32_t used = scanned.scanEnd;
    if (!scanned.eoi)
        bytes[used++] = 0xff, bytes[used++] = 0xd9;
    switch_dcache_clean(bytes, used);
    img->scanEnd = img->scanOffset + scanned.scanEnd;
    img->eoi = scanned.eoi;
    job->engine.setup.bitstream_size = static_cast<int>(used);
    *ret = kIOReturnSuccess;
    return nullptr;
}

TegraNVJPGAbility ability()
{
    const TegraNVJPGTraits *t = tegra_nvjpg_traits();
    uint32_t formats = t->formats;
    if (!switch_vic_decode_output_ready())
        formats &= ~(1u << TEGRA_NVJPG_OUT_NV16 | 1u << TEGRA_NVJPG_OUT_NV24);
    return TegraNVJPGAbility{formats, t->chroma, t->scales, t->clipped ? 1u : 0u, t->greyRgb ? 1u : 0u};
}
}  // namespace

class AppleJPEGDriverUserClient : public IOUserClient {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(AppleJPEGDriverUserClient)

        IOLock *lock_ = nullptr;
    task_t task_ = nullptr;
    mach_port_t port_ = MACH_PORT_NULL;
    uint32_t pending_ = 0;
    uint32_t closeWaiters_ = 0;
    bool counted_ = false, powerEntitled_ = false, closing_ = false;

    void leavePending();
    IOReturn decode(const void *in, uint32_t inSize, void *out, uint32_t *outSize, RequestKind kind);
    IOReturn encode(const void *in, uint32_t inSize, void *out, uint32_t *outSize, EncodeKind kind);

public:
    bool setUp(task_t task);
    void finished(Job *job);
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleJPEGDriverUserClient, IOUserClient)

    namespace tegra_nvjpg
{
    void finish(Job * job)
    {
        job->client->finished(job);
    }
}  // namespace tegra_nvjpg

bool AppleJPEGDriverUserClient::setUp(task_t task)
{
    task_ = task;
    counted_ = true;
    // Apple's client (init 0x52d1c) reads this entitlement for selectors 8 and 9 only.
    const OSObject *entitled = IOUserClient::copyClientEntitlement(task, "com.apple.applejpegdriver.poweron");
    powerEntitled_ = entitled == kOSBooleanTrue;
    OSSafeReleaseNULL(entitled);
    return (lock_ = IOLockAlloc()) != nullptr;
}

void AppleJPEGDriverUserClient::leavePending()
{
    const uint32_t left = __atomic_sub_fetch(&pending_, 1, __ATOMIC_SEQ_CST);
    if (!left && __atomic_load_n(&closeWaiters_, __ATOMIC_SEQ_CST)) {
        IOLockLock(lock_);
        IOLockWakeup(lock_, &pending_, false);
        IOLockUnlock(lock_);
    }
}

// Engine thread: a job is done. Async: the completion to the registered port; sync: wake the caller.
void AppleJPEGDriverUserClient::finished(Job *job)
{
    if (job->async) {
        io_user_reference_t argument = job->context;
        IOUserClient::sendAsyncResult64(job->ref, job->status, &argument, 1);
        dropJob(job);
        leavePending();
        release();
        return;
    }
    IOLockLock(lock_);
    job->done = true;
    IOLockWakeup(lock_, job, false);
    IOLockUnlock(lock_);
}

IOReturn AppleJPEGDriverUserClient::decode(const void *in, uint32_t inSize, void *out, uint32_t *outSize,
                                           RequestKind kind)
{
    const uint64_t began = switch_now_us();
    const auto *baseIn = static_cast<const TegraNVJPGDecodeRequest *>(in);
    const auto *extIn = static_cast<const TegraNVJPGDecodeRequestExt *>(in);
    const auto *v2024In = static_cast<const TegraNVJPGDecodeRequest2024 *>(in);
    const TegraNVJPGDecodeRequest r = *baseIn;
    const bool async = r.callback != 0;
    IOLockLock(lock_);
    const bool closed = closing_;
    const bool missingPort = async && port_ == MACH_PORT_NULL;
    IOLockUnlock(lock_);
    if (closed)
        return kIOReturnNotOpen;
    if (missingPort)
        return kIOReturnBadArgument;
    IOReturn ret = kIOReturnSuccess;
    const char *why = nullptr;
    TegraVICSurface src = {}, dst = {};
    TegraNVJPGImage img = {};
    if ((kind == kSelector5 && extIn->crop) || (kind == kSelector7 && v2024In->crop)) {
        ret = kIOReturnUnsupported;
        why = "cropped decode (crop rectangle)";
    }
    if (!ret && kind == kSelector7 && (v2024In->header_bytes || v2024In->strip_index || v2024In->strip_entropy_bytes)) {
        ret = kIOReturnUnsupported;
        why = "strip decode (the service publishes one core)";
    }
    // Surfaces in the caller's task, as Apple's driver looks them up (not the task that opened the connection).
    if (!ret && (tegra_vic_surface_lookup(r.src_id, current_task(), &src) ||
                 tegra_vic_surface_lookup(r.dst_id, current_task(), &dst))) {
        ret = kIOReturnBadArgument;
        why = "surface ID not found for this task";
    }
    if (!ret && tegra_gm20b_surface_engine_rows) {
        tegra_gm20b_surface_engine_rows(src.surface);
        tegra_gm20b_surface_engine_rows(dst.surface);
    }
    if (!ret && src.desc.protection) {
        ret = kIOReturnNotPermitted;  // Apple's 0xe00002e2 for a protected source
        why = "protected source";
    }
    uint64_t size = 0;
    if (!ret) {
        size = r.src_size < src.desc.length ? r.src_size : src.desc.length;
        if (size < 4 || size > src.desc.length) {
            ret = kIOReturnBadArgument;
            why = "source size";
        }
    }
    if (ret) {
        tegra_vic_surface_release(&src);
        if (why) {
            uint32_t planes = 0;
            refused(why, dst.surface ? tegra_nvjpg_format_of(dst.desc.fourcc, false, &planes) : TEGRA_NVJPG_OUT_COUNT);
        }
        tegra_vic_surface_release(&dst);
#if TEGRA_NVJPG_STATS
        tegra_nvjpg_stats_line();
#endif
        return ret;
    }
    const uint64_t scanWant = size + 2 <= kScanMax ? size + 2 : kHeaderMax;
    bool scanFull = false;
    Job *job = allocJob(scanWant, async, &scanFull);
    if (!job) {
        tegra_vic_surface_release(&src);
        tegra_vic_surface_release(&dst);
        return scanFull ? kIOReturnNoResources : kIOReturnNoMemory;
    }
    job->async = async;
    job->request.base = r;
    job->dst = dst;
#if TEGRA_NVJPG_PROBES
    if (kind == kSelector7 && v2024In->rsvdcac == kTileProbeMagic) {
        job->tileProbe = true;
        memcpy(&job->tileMode, v2024In->rsvd, sizeof(job->tileMode));
        memcpy(&job->tileGob, v2024In->rsvd + 4, sizeof(job->tileGob));
    }
    job->guardProbe = kind == kSelector7 && v2024In->rsvdcac == kGuardProbeMagic;
#endif
    why = readSource(&src, size, &img, job, &ret);
    tegra_vic_surface_release(&src);
    if (!ret && job->dst.desc.length + kSinkBytes > kTegraNVJPGOutputBytes) {
        ret = kIOReturnUnsupported;
        why = "destination larger than the 255 MiB output window";
    }
    if (!ret) {
        const TegraNVJPGSurface d = surfaceDesc(job->dst.desc);
        const TegraNVJPGAbility a = ability();
        uint32_t planKind = 0;
        why = tegra_nvjpg_plan(&r, &img, &d, &a, kSinkBytes, &job->plan, &planKind);
        if (why)
            ret = planKind == TEGRA_NVJPG_PLAN_UNSUPPORTED ? kIOReturnUnsupported : kIOReturnBadArgument;
    }
    if (!ret && job->plan.repack && job->plan.repackBytes > kTegraNVJPGOutputBytes) {
        ret = kIOReturnUnsupported;
        why = "re-packed planes larger than the 256 MiB output mapping";
    }
    if (!ret) {
        const int bytes = job->engine.setup.bitstream_size;
        tegra_nvjpg_setup_image(&img, static_cast<uint32_t>(bytes), &job->engine.setup);
        const char *outWhy = tegra_nvjpg_setup_output(&img, &job->plan.target, ability().clipped == 0,
                                                      &job->engine.setup, &job->plan.extent);
        if (outWhy) {
            ret = kIOReturnUnsupported;
            why = outWhy;
        }
        job->engine.planes = job->plan.planes;
        job->engine.pixels = static_cast<uint64_t>(img.mcusX) * img.mcuW * img.mcusY * img.mcuH;
        job->engine.selector = kind == kSelector1 ? 1 : kind == kSelector5 ? 5 : 7;
        job->engine.target = job->plan.target.format;
    }
    if (!ret && job->plan.repack != TEGRA_NVJPG_REPACK_VIC) {
        job->backing = switch_vic_surface_backing(&job->dst);
        if (!job->backing) {
            ret = kIOReturnNoMemory;
            why = "destination backing";
        }
    }
    if (ret) {
        if (why) {
            uint32_t planes = 0;
            refused(why, job->dst.surface ? tegra_nvjpg_format_of(job->dst.desc.fourcc, img.components == 1, &planes)
                                          : TEGRA_NVJPG_OUT_COUNT);
        }
#if TEGRA_NVJPG_STATS
        tegra_nvjpg_stats_line();
#endif
        dropJob(job);
        return ret;
    }
    job->cpuUs = switch_now_us() - began;
    job->pid = proc_selfpid();
    job->async = async;
    job->context = r.context;
    job->client = this;
    mach_port_t port = MACH_PORT_NULL;
    IOLockLock(lock_);
    if (closing_) {
        IOLockUnlock(lock_);
        dropJob(job);
        return kIOReturnNotOpen;
    }
    if (job->async) {
        port = port_;
        if (port == MACH_PORT_NULL) {
            IOLockUnlock(lock_);
            dropJob(job);
            return kIOReturnBadArgument;
        }
    }
    __atomic_add_fetch(&pending_, 1, __ATOMIC_SEQ_CST);
    IOLockUnlock(lock_);
    if (job->async) {
        IOUserClient::setAsyncReference64(job->ref, port, r.callback, r.refcon, task_);
        retain();  // the job holds the connection until its completion is sent
        queueJob(job);
        *outSize = 0;
        return kIOReturnSuccess;  // the job is the engine thread's now
    }
    if (!runSyncJob(job)) {
        IOLockLock(lock_);
        while (!job->done)
            IOLockSleep(lock_, job, THREAD_UNINT);
        IOLockUnlock(lock_);
    }
    leavePending();
    ret = job->status;
    // The output: the request back (CMPhoto reads Ext out+0x14/+0x18), with Apple's result words (startDecoder
    // 0x46330: +0x4c 0 for a decode, +0x50/+0x54 codec registers userland does not read); for selector 5 the engine's
    // time and cycles (startDecoderExt: +0x70 microseconds, +0x74 cycles); for selector 7 the region decoded at
    // +0x4c/+0x50 and the time at +0xc94 (startDecoder2024).
    if (out && *outSize >= inSize) {
        memcpy(out, in, inSize);
        uint32_t *words = static_cast<uint32_t *>(out);
        words[0x4c / 4] = kind == kSelector7 ? r.width : 0;
        words[0x50 / 4] = kind == kSelector7 ? r.height : 0;
        words[0x54 / 4] = 0;
        if (kind == kSelector5) {
            words[0x70 / 4] = static_cast<uint32_t>(job->engineUs);
            words[0x74 / 4] = job->cycles;
        } else if (kind == kSelector7) {
            words[0xc94 / 4] = static_cast<uint32_t>(job->engineUs);
        }
        *outSize = inSize;
    }
    dropJob(job);
    return ret;
}

IOReturn AppleJPEGDriverUserClient::encode(const void *in, uint32_t inSize, void *out, uint32_t *outSize,
                                           EncodeKind kind)
{
    const uint64_t began = switch_now_us();
    const TegraNVJPGEncodeRequest r = *static_cast<const TegraNVJPGEncodeRequest *>(in);
    const bool async = r.callback != 0;
    const uint8_t *customLuma = nullptr;
    const uint8_t *customChroma = nullptr;
    encodeCustomQuant(in, kind, &customLuma, &customChroma);
    IOLockLock(lock_);
    const bool closed = closing_;
    const bool missingPort = async && port_ == MACH_PORT_NULL;
    IOLockUnlock(lock_);
    if (closed)
        return kIOReturnNotOpen;
    if (missingPort)
        return kIOReturnBadArgument;
    TegraVICSurface src = {}, dst = {};
    const char *why = nullptr;
    IOReturn ret = lookupEncodeSurfaces(r, &src, &dst, &why);
    if (ret) {
        tegra_vic_surface_release(&src);
        tegra_vic_surface_release(&dst);
        if (why)
            encodeRefused(why);
        return ret;
    }
    bool poolFull = false;
    Job *job = allocJob(0, async, &poolFull);
    if (!job) {
        tegra_vic_surface_release(&src);
        tegra_vic_surface_release(&dst);
        return poolFull ? kIOReturnNoResources : kIOReturnNoMemory;
    }
    job->encode = true;
    job->async = async;
    job->context = r.context;
    job->src = src;
    job->dst = dst;
    const TegraNVJPGSurface srcDesc = surfaceDesc(job->src.desc);
    const TegraNVJPGSurface dstDesc = surfaceDesc(job->dst.desc);
    const TegraNVJPGEncodeArgs planArgs = {&r, &srcDesc, &dstDesc, customLuma, customChroma, kSinkBytes};
    uint32_t planKind = TEGRA_NVJPG_PLAN_BAD;
    why = tegra_nvjpg_encode_plan(&planArgs, &job->encodePlan, &job->engine.encSetup, &planKind);
    if (why)
        ret = encodePlanReturn(planKind);
    if (!ret) {
        job->srcBacking = switch_vic_surface_backing(&job->src);
        job->backing = switch_vic_surface_backing(&job->dst);
        if (!job->srcBacking || !job->backing) {
            ret = kIOReturnNoMemory;
            why = "encode surface backing";
        } else if (job->srcBacking == job->backing) {
            ret = kIOReturnBadArgument;
            why = "source and destination backing match";
        }
    }
    if (ret) {
        if (why)
            encodeRefused(why);
        dropJob(job);
        return ret;
    }
    job->engine.encode = true;
    job->engine.planes = job->encodePlan.planes;
    job->engine.pixels = static_cast<uint64_t>(job->encodePlan.jpegWidth) * job->encodePlan.jpegHeight;
    job->engine.selector = kind == kEncodeSelector3 ? 3u : (kind == kEncodeSelector4 ? 4u : 6u);
    job->engine.target = job->encodePlan.inputType;
    job->cpuUs = switch_now_us() - began;
    job->pid = proc_selfpid();
    job->client = this;
    mach_port_t port = MACH_PORT_NULL;
    IOLockLock(lock_);
    if (closing_) {
        IOLockUnlock(lock_);
        dropJob(job);
        return kIOReturnNotOpen;
    }
    if (job->async) {
        port = port_;
        if (port == MACH_PORT_NULL) {
            IOLockUnlock(lock_);
            dropJob(job);
            return kIOReturnBadArgument;
        }
    }
    __atomic_add_fetch(&pending_, 1, __ATOMIC_SEQ_CST);
    IOLockUnlock(lock_);
    if (job->async) {
        IOUserClient::setAsyncReference64(job->ref, port, r.callback, r.refcon, task_);
        retain();
        queueJob(job);
        *outSize = 0;
        return kIOReturnSuccess;
    }
    if (!runSyncJob(job)) {
        IOLockLock(lock_);
        while (!job->done)
            IOLockSleep(lock_, job, THREAD_UNINT);
        IOLockUnlock(lock_);
    }
    leavePending();
    ret = job->status;
    writeEncodeOutput(in, inSize, out, outSize, kind, ret, job);
    dropJob(job);
    return ret;
}

IOReturn AppleJPEGDriverUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                   IOExternalMethodDispatch *dispatch, OSObject *target,
                                                   void *reference)
{
    (void)dispatch, (void)target, (void)reference;
    if (isInactive())
        return kIOReturnNotAttached;
    if (!a || a->structureInputDescriptor || a->structureOutputDescriptor || a->scalarInputCount ||
        a->scalarOutputCount)
        return kIOReturnBadArgument;
    // Apple's IOExternalMethodDispatch2022 table: exact struct sizes, in == out.
    static const uint32_t kSize[10] = {0, 0x58, 0, 0x58, 0x1000, 0x1000, 0xda0, 0xda0, 0, 0};
    if (selector >= 10)
        return kIOReturnBadArgument;
    if (a->structureInputSize != kSize[selector] ||
        (a->structureOutputSize != kSize[selector] && a->structureOutputSize != 0))
        return kIOReturnBadArgument;
    IOLockLock(lock_);
    const bool closed = closing_;
    IOLockUnlock(lock_);
    if (closed)
        return kIOReturnNotOpen;
    switch (selector) {
    case 0:
    case 2:
        return kIOReturnSuccess;
    case 1:
    case 5:
    case 7: {
#if TEGRA_NVJPG_PROBES
        const auto *route = static_cast<const TegraNVJPGDecodeRequest2024 *>(a->structureInput);
        if (selector == 7 && route->rsvdcac == kRouteMagic && !route->base.src_id) {
            if (a->structureOutputSize != kSize[7])
                return kIOReturnBadArgument;
            auto *out = static_cast<uint64_t *>(a->structureOutput);
            bzero(out, kSize[7]);
            TegraNVJPGRouteCounts counts;
            tegra_nvjpg_counts_of(proc_selfpid(), &counts);
            static_assert(sizeof(counts) <= 0xda0, "route counts fit the reply");
            memcpy(out, &counts, sizeof(counts));
            return kIOReturnSuccess;
        }
#endif
        if (!tegra_nvjpg_ready())
            return kIOReturnNotReady;
        uint32_t outSize = a->structureOutputSize;
        const RequestKind kind = selector == 1 ? kSelector1 : selector == 5 ? kSelector5 : kSelector7;
        const IOReturn ret =
            decode(a->structureInput, a->structureInputSize, outSize ? a->structureOutput : nullptr, &outSize, kind);
        a->structureOutputSize = ret ? 0 : outSize;
        return ret;
    }
    case 3:
    case 4:
    case 6: {
        if (!tegra_nvjpg_ready())
            return kIOReturnNotReady;
        uint32_t outSize = a->structureOutputSize;
        const EncodeKind kind = selector == 3 ? kEncodeSelector3 : selector == 4 ? kEncodeSelector4 : kEncodeSelector6;
        const IOReturn ret =
            encode(a->structureInput, a->structureInputSize, outSize ? a->structureOutput : nullptr, &outSize, kind);
        a->structureOutputSize = ret ? 0 : outSize;
        return ret;
    }
    case 8:
    case 9:
        return powerEntitled_ ? kIOReturnSuccess : kIOReturnError;
    default:
        return kIOReturnUnsupported;
    }
}

// Apple's (0x531f4): the port is kept whatever the type; a second, different port is refused.
IOReturn AppleJPEGDriverUserClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon)
{
    (void)type, (void)refCon;
    if (isInactive())
        return kIOReturnNotAttached;
    IOLockLock(lock_);
    if (closing_) {
        IOLockUnlock(lock_);
        return kIOReturnNotOpen;
    }
    const bool busy = port_ != MACH_PORT_NULL && port_ != port;
    const bool kept = port_ == port;
    if (!busy)
        port_ = port;
    IOLockUnlock(lock_);
    // A refused port's right is the MIG server's to destroy: it does so when this returns an error.
    if (busy)
        return kIOReturnError;
    // Each registration brings its own right: a second one to the port already kept is released here
    if (kept)
        IOUserClient::releaseNotificationPort(port);
    return kIOReturnSuccess;
}

// Queued decodes hold the connection; closing waits for them (each is bounded by the engine), so no completion
// outlives the port it answers on. Sync callers close right after their call returns.
IOReturn AppleJPEGDriverUserClient::clientClose()
{
    IOLockLock(lock_);
    closing_ = true;
    __atomic_add_fetch(&closeWaiters_, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&pending_, __ATOMIC_ACQUIRE))
        IOLockSleep(lock_, &pending_, THREAD_UNINT);
    __atomic_sub_fetch(&closeWaiters_, 1, __ATOMIC_RELAXED);
    const mach_port_t oldPort = port_;
    port_ = MACH_PORT_NULL;
    IOLockUnlock(lock_);
    if (oldPort != MACH_PORT_NULL)
        IOUserClient::releaseNotificationPort(oldPort);
    terminate();
    return kIOReturnSuccess;
}

void AppleJPEGDriverUserClient::free()
{
    if (port_ != MACH_PORT_NULL)
        IOUserClient::releaseNotificationPort(port_);
    port_ = MACH_PORT_NULL;
    if (lock_)
        IOLockFree(lock_);
    lock_ = nullptr;
    if (counted_)
        __atomic_sub_fetch(&gConnections, 1, __ATOMIC_SEQ_CST);
    IOUserClient::free();
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage (its kalloc type view)
class AppleJPEGDriver : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
OSDeclareDefaultStructors(AppleJPEGDriver)

    public : IOReturn newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
                                    IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE
    {
        (void)properties;
        return kIOReturnUnsupported;
    }
};

OSDefineMetaClassAndStructors(AppleJPEGDriver, IOService)

    // Apple's (0x43f08) ignores `type`, securityID and properties and checks no entitlement: any process the sandbox
    // lets open the client gets one, up to 1000 open at a time.
    IOReturn AppleJPEGDriver::newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
                                            IOUserClient **handler)
{
    if (!tegra_nvjpg_ready())
        return kIOReturnNotReady;
    return switch_engine_new_user_client<AppleJPEGDriverUserClient>(
        this, &gConnections, kMaxConnections, task, securityID, type, properties, handler,
        [task](AppleJPEGDriverUserClient *client) {
            return client->setUp(task);  // from setUp on, free() gives the slot back
        });
}

namespace {
void number(IOService *s, const char *key, uint32_t value)
{
    // 32-bit: JPEGH1 reads AppleJPEGNumCores with size 4
    s->setProperty(key, static_cast<unsigned long long>(value), 32);
}
}  // namespace

extern "C" int tegra_nvjpg_publish(void)
{
    const TegraNVJPGTraits *t = tegra_nvjpg_traits();
    gQueueLock = IOLockAlloc();
#if TEGRA_NVJPG_PROBES
    const bool stats = tegra_nvjpg_stats_start();
#else
    const bool stats = true;
#endif
    if (!gQueueLock || !stats || !tegra_vic_surface_start()) {
        IOLog("TegraNVJPG: J3 FAIL no memory for the service, or no IOCoreSurfaceRoot\n");
        return -12;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(engineThread, nullptr, &thread) != KERN_SUCCESS) {
        IOLog("TegraNVJPG: J3 FAIL could not start the engine thread\n");
        return -12;
    }
    thread_deallocate(thread);
    IOService *resources = IOService::getResourceService();
    AppleJPEGDriver *service = OSTypeAlloc(AppleJPEGDriver);
    if (!resources || !service || !service->init()) {
        OSSafeReleaseNULL(service);
        IOLog("TegraNVJPG: J3 FAIL could not create the service\n");
        return -12;
    }
    // Apple's properties (start 0x433b8), as NVJPG has them: one core (CMPhoto's two-core strip decode needs two and
    // RST logging), DCT scaling as NVJPG decodes it, missing EOI (the copy appends one), the "interchange" formats (BGRA, RGBA
    // and 4:2:2/4:4:4 input; CMPhoto's automatic mode, which ImageIO uses, takes the hardware only with them), no
    // 12-bit or compressed formats, no MCU alignment requirement (read by the encoder only).
    const bool rgb =
        ((t->formats >> TEGRA_NVJPG_OUT_BGRA & 1) != 0u) && ((t->formats >> TEGRA_NVJPG_OUT_RGBA & 1) != 0u);
    number(service, "AppleJPEGNumCores", 1);
    number(service, "AppleJPEGRequiresMCUAlignment", 0);
    number(service, "AppleJPEGSupportsDCTScaling", t->scales == 0xf ? 1 : 0);
    number(service, "AppleJPEGSupportsRSTLogging", 0);
    number(service, "AppleJPEGSupportsMissingEOI", 1);
    number(service, "AppleJPEGSupportsAppleInterchangeFormats", rgb ? 1 : 0);
    number(service, "AppleJPEGSupports12BitsFormat", 0);
    number(service, "AppleJPEGSupportsCompressedInterchangeFormats", 0);
    number(service, "TegraNVJPGFormats", t->formats);
    number(service, "TegraNVJPGSampling", t->chroma);
    number(service, "TegraNVJPGScales", t->scales);
    service->setProperty("TegraNVJPGWritesClipped", t->clipped);
    service->setProperty("IOUserClientClass", "AppleJPEGDriverUserClient");
    service->setName("TegraNVJPG");  // kept off "AppleJPEGDriver": JPEGH1.videoencoder name-matches it (see the top)
    if (!switch_engine_publish_service(service, resources, "TegraNVJPG", "J3"))
        return -12;
    tegra_nvjpg_set_idle_reclaim(idleReclaim);
    IOLog("TegraNVJPG: J3 ok AppleJPEGDriver published (user client AppleJPEGDriverUserClient; formats %#x, sampling "
          "%#x, scales %#x, interchange formats %u, writes %s)\n",
          t->formats, t->chroma, t->scales, rgb ? 1u : 0u, t->clipped ? "clipped" : "whole MCUs");
    service->release();  // the attachment keeps it
    return 0;
}
