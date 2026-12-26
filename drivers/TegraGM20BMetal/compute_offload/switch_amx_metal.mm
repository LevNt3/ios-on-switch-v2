// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <mach/vm_page_size.h>
#include <os/lock.h>
#include <os/log.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>

#include "switch_amx_abi.h"
#include "switch_amx_metal.h"

#if defined(SWITCH_AMX_HOST_METALLIB)
#include "drivers/TegraGM20BMetal/compute_offload/switch_amx_kernels_macos.h"
#else
#include "drivers/TegraGM20BMetal/compute_offload/switch_amx_kernels_ios.h"
#endif

#define SWITCH_AMX_EXPORT __attribute__((visibility("default")))

namespace {

os_log_t amxLog()
{
    static os_log_t log = os_log_create("com.brunostjohn.switch.amx", "compute");
    return log;
}

bool computeBatchedMatrixSpanBytes(uint32_t physBatch, uint32_t batchStride, uint32_t rows, uint32_t cols, uint32_t ld,
                                   size_t elemBytes, size_t &spanBytesOut, size_t &packedBytesOut)
{
    if (physBatch == 0 || rows == 0 || cols == 0 || ld < cols || elemBytes == 0)
        return false;
    const uint64_t sliceSpan = static_cast<uint64_t>(rows - 1u) * ld + cols;
    if (physBatch > 1u && batchStride < sliceSpan)
        return false;
    const uint64_t maxElemIndex =
        (physBatch > 1u ? static_cast<uint64_t>(physBatch - 1u) * batchStride : 0ull) + (sliceSpan - 1u);
    if (maxElemIndex >= UINT32_MAX)
        return false;
    const uint64_t elemSpan = maxElemIndex + 1u;
    const uint64_t packedSlice = static_cast<uint64_t>(rows) * cols;
    if (packedSlice > UINT32_MAX)
        return false;
    const uint64_t packedElems = static_cast<uint64_t>(physBatch) * packedSlice;
    if (packedElems > UINT32_MAX)
        return false;
    size_t spanBytes = 0;
    size_t packedBytes = 0;
    if (__builtin_mul_overflow(static_cast<size_t>(elemSpan), elemBytes, &spanBytes) ||
        __builtin_mul_overflow(static_cast<size_t>(packedElems), elemBytes, &packedBytes))
        return false;
    spanBytesOut = spanBytes;
    packedBytesOut = packedBytes;
    return true;
}

bool computeMatrixSpanBytes(uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes, size_t &spanBytesOut,
                            size_t &packedBytesOut)
{
    return computeBatchedMatrixSpanBytes(1u, 0u, rows, cols, ld, elemBytes, spanBytesOut, packedBytesOut);
}

bool byteRangesOverlap(const void *a, size_t aBytes, const void *b, size_t bBytes)
{
    if (!a || !b || aBytes == 0 || bBytes == 0)
        return false;
    const uintptr_t aLo = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bLo = reinterpret_cast<uintptr_t>(b);
    if (aLo > UINTPTR_MAX - aBytes || bLo > UINTPTR_MAX - bBytes)
        return true;
    return aLo < bLo + bBytes && bLo < aLo + aBytes;
}

bool pageRangesOverlap(const void *a, size_t aBytes, const void *b, size_t bBytes, size_t page)
{
    if (!a || !b || aBytes == 0 || bBytes == 0)
        return false;
    const uintptr_t mask = static_cast<uintptr_t>(page - 1u);
    const uintptr_t aAddr = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bAddr = reinterpret_cast<uintptr_t>(b);
    if (aAddr > UINTPTR_MAX - aBytes || bAddr > UINTPTR_MAX - bBytes)
        return true;
    const uintptr_t aLast = aAddr + aBytes;
    const uintptr_t bLast = bAddr + bBytes;
    if (aLast > UINTPTR_MAX - mask || bLast > UINTPTR_MAX - mask)
        return true;
    const uintptr_t aLo = aAddr & ~mask;
    const uintptr_t bLo = bAddr & ~mask;
    const uintptr_t aHi = (aLast + mask) & ~mask;
    const uintptr_t bHi = (bLast + mask) & ~mask;
    return aLo < bHi && bLo < aHi;
}

struct alignas(16) SwitchGemmParams {
    uint32_t M, N, K;
    uint32_t lda, ldb, ldc;
    float alpha, beta;
    uint32_t flags, strideA, strideB, strideC;
};

struct alignas(16) SwitchBlurParams {
    uint32_t src_w, src_h, src_stride;
    uint32_t dst_w, dst_h, dst_stride;
    uint32_t off_x, off_y;
    uint32_t kw, kh, y_min, inter_h;
    uint32_t mode, edge_mode, flags, bg_pixel;
};

constexpr size_t kMaxPoolTotalBytes = 16ull << 20;
constexpr size_t kMaxPooledBuffers = 4;
constexpr uint32_t kMaxInitAttempts = 4;
constexpr uint64_t kBaseRetryNs = 2'000'000'000ull;
constexpr uint64_t kIdleTrimNs = 5'000'000'000ull;
constexpr uint64_t kIdleTrimLeewayNs = 1'000'000'000ull;

struct PooledBuffer {
    id<MTLBuffer> buf = nil;
    size_t capacity = 0;
    bool inUse = false;
};

struct SwitchAmxRuntime {
    std::atomic<int> state{0};  // 0 = uninit/retryable, 1 = ready, -1 = permanently unavailable
    std::atomic<bool> forceDisabled{false};
    std::atomic<uint64_t> nextRetryNs{0};
    uint32_t initFailures = 0;
    os_unfair_lock initLock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock poolLock = OS_UNFAIR_LOCK_INIT;

    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> library = nil;
    id<MTLComputePipelineState> psoSgemm = nil;
    id<MTLComputePipelineState> psoHgemm = nil;
    id<MTLComputePipelineState> psoHgemmF32Out = nil;
    id<MTLComputePipelineState> psoBlurH = nil;
    id<MTLComputePipelineState> psoBlurV = nil;
    id<MTLBuffer> dummyBias = nil;
    size_t maxBufLen = 0;
    PooledBuffer pool[kMaxPooledBuffers];
    size_t poolTotalBytes = 0;
    uint32_t poolInUseCount = 0;
    bool idleTimerArmed = false;
    dispatch_source_t memPressureSource = nil;
    dispatch_source_t idleTimer = nil;

    std::atomic<uint64_t> gpuDispatches{0};
    std::atomic<uint64_t> cpuFallbacks{0};
    std::atomic<uint64_t> zeroCopyBinds{0};
    std::atomic<uint64_t> stagingBinds{0};
    std::atomic<bool> loggedDispatchError{false};

    void installPoolMaintenanceLocked()
    {
        dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
        if (!memPressureSource) {
            dispatch_source_t mp =
                dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                       DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, q);
            if (mp) {
                dispatch_source_set_event_handler(mp, ^{
                    this->trimPool();
                });
                dispatch_resume(mp);
                memPressureSource = mp;
            }
        }
        if (!idleTimer) {
            dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
            if (t) {
                dispatch_source_set_timer(t, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, kIdleTrimLeewayNs);
                dispatch_source_set_event_handler(t, ^{
                    this->trimPool();
                });
                dispatch_resume(t);
                idleTimer = t;
            }
        }
    }

    void trimPool()
    {
        id<MTLBuffer> drop[kMaxPooledBuffers] = {};
        size_t dropCount = 0;
        os_unfair_lock_lock(&poolLock);
        for (size_t i = 0; i < kMaxPooledBuffers; ++i) {
            if (!pool[i].inUse && pool[i].buf) {
                drop[dropCount++] = pool[i].buf;
                pool[i].buf = nil;
                poolTotalBytes -= pool[i].capacity;
                pool[i].capacity = 0;
            }
        }
        if (idleTimer && idleTimerArmed && poolTotalBytes == 0) {
            dispatch_source_set_timer(idleTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, kIdleTrimLeewayNs);
            idleTimerArmed = false;
        }
        os_unfair_lock_unlock(&poolLock);
        for (size_t i = 0; i < dropCount; ++i)
            drop[i] = nil;
    }

    void logDispatchErrorOnce(const char *op, id<MTLCommandBuffer> cb)
    {
        if (loggedDispatchError.exchange(true, std::memory_order_relaxed))
            return;
        NSError *err = cb.error;
        os_log_error(amxLog(),
                     "SwitchAMX: %{public}s command buffer failed "
                     "(status=%lu, domain=%{public}s, code=%ld, err=%{public}s)",
                     op, static_cast<unsigned long>(cb.status), err ? err.domain.UTF8String : "none",
                     err ? static_cast<long>(err.code) : 0L, err ? err.localizedDescription.UTF8String : "none");
    }

    bool ensureReady()
    {
        if (forceDisabled.load(std::memory_order_acquire))
            return false;
        const int s = state.load(std::memory_order_acquire);
        if (s != 0)
            return s == 1;
        const uint64_t retryAt = nextRetryNs.load(std::memory_order_relaxed);
        if (retryAt != 0 && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < retryAt)
            return false;

        os_unfair_lock_lock(&initLock);
        const int lockedState = state.load(std::memory_order_relaxed);
        if (lockedState != 0) {
            os_unfair_lock_unlock(&initLock);
            return lockedState == 1;
        }
        const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (nextRetryNs.load(std::memory_order_relaxed) > nowNs) {
            os_unfair_lock_unlock(&initLock);
            return false;
        }

        bool ok = false;
        @autoreleasepool {
            const char *failStage = nullptr;
            NSString *failKernel = nil;
            NSError *failErr = nil;

            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            if (!dev)
                failStage = "MTLCreateSystemDefaultDevice";

            id<MTLCommandQueue> q = dev ? [dev newCommandQueue] : nil;
            if (dev && !q)
                failStage = "newCommandQueue";

            dispatch_data_t data = (dev && q) ? dispatch_data_create(kSwitchAmxMetallib, sizeof(kSwitchAmxMetallib),
                                                                     nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                              : nil;
            if (dev && q && !data)
                failStage = "dispatch_data_create";

            NSError *err = nil;
            id<MTLLibrary> lib = (dev && q && data) ? [dev newLibraryWithData:data error:&err] : nil;
            if (dev && q && data && !lib) {
                failStage = "newLibraryWithData";
                failErr = err;
            }

            if (lib) {
                auto makePso = [&](NSString *name) -> id<MTLComputePipelineState> {
                    id<MTLFunction> fn = [lib newFunctionWithName:name];
                    if (!fn) {
                        if (!failStage) {
                            failStage = "newFunctionWithName";
                            failKernel = name;
                        }
                        return nil;
                    }
                    NSError *perr = nil;
                    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&perr];
                    if (!pso && !failStage) {
                        failStage = "newComputePipelineState";
                        failKernel = name;
                        failErr = perr;
                    }
                    return pso;
                };
                id<MTLComputePipelineState> sgemm = makePso(@"switch_sgemm_tiled");
                id<MTLComputePipelineState> hgemm = makePso(@"switch_hgemm_tiled");
                id<MTLComputePipelineState> hgemmF32 = makePso(@"switch_hgemm_f32out_tiled");
                id<MTLComputePipelineState> blurH = makePso(@"switch_blur_h_argb8888");
                id<MTLComputePipelineState> blurV = makePso(@"switch_blur_v_argb8888");
                id<MTLBuffer> dummy = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                if (!dummy && !failStage)
                    failStage = "dummyBias";
                if (sgemm && hgemm && hgemmF32 && blurH && blurV && dummy) {
                    device = dev;
                    queue = q;
                    library = lib;
                    psoSgemm = sgemm;
                    psoHgemm = hgemm;
                    psoHgemmF32Out = hgemmF32;
                    psoBlurH = blurH;
                    psoBlurV = blurV;
                    dummyBias = dummy;
                    maxBufLen = static_cast<size_t>([dev maxBufferLength]);
                    installPoolMaintenanceLocked();
                    ok = true;
                }
            }

            if (ok) {
                os_log(amxLog(), "SwitchAMX: ready on %{public}s (maxBuffer=%zu MiB)",
                       device.name ? device.name.UTF8String : "unknown", maxBufLen >> 20);
            } else {
                ++initFailures;
                if (initFailures == 1u || initFailures >= kMaxInitAttempts) {
                    const char *kernelName = failKernel ? failKernel.UTF8String : "";
                    os_log_error(amxLog(),
                                 "SwitchAMX: unavailable (attempt %u/%u) at %{public}s%{public}s%{public}s "
                                 "(domain=%{public}s, code=%ld, err=%{public}s)",
                                 initFailures, kMaxInitAttempts, failStage ? failStage : "unknown",
                                 failKernel ? ":" : "", kernelName, failErr ? failErr.domain.UTF8String : "none",
                                 failErr ? static_cast<long>(failErr.code) : 0L,
                                 failErr ? failErr.localizedDescription.UTF8String : "none");
                }
            }
        }
        if (ok) {
            nextRetryNs.store(0, std::memory_order_relaxed);
            state.store(1, std::memory_order_release);
        } else if (initFailures >= kMaxInitAttempts) {
            state.store(-1, std::memory_order_release);
        } else {
            const uint64_t backoff = kBaseRetryNs << (initFailures - 1u);
            nextRetryNs.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + backoff, std::memory_order_relaxed);
        }
        os_unfair_lock_unlock(&initLock);
        return ok;
    }

    id<MTLBuffer> acquireStaging(size_t bytes, int &slotOut)
    {
        slotOut = -1;
        if (bytes == 0)
            bytes = 64;
        if (bytes > SIZE_MAX - 4095u)
            return nil;

        const size_t rounded = (bytes + 4095u) & ~size_t(4095u);
        if (maxBufLen && rounded > maxBufLen)
            return nil;
        if (rounded <= kMaxPoolTotalBytes) {
            id<MTLBuffer> evicted[kMaxPooledBuffers] = {};
            size_t evictedCount = 0;
            os_unfair_lock_lock(&poolLock);
            if (idleTimer && idleTimerArmed) {
                dispatch_source_set_timer(idleTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, kIdleTrimLeewayNs);
                idleTimerArmed = false;
            }
            int freeEmpty = -1;
            int bestFit = -1;
            for (int i = 0; i < static_cast<int>(kMaxPooledBuffers); ++i) {
                if (pool[i].inUse)
                    continue;
                if (pool[i].buf && pool[i].capacity >= rounded) {
                    if (bestFit < 0 || pool[i].capacity < pool[bestFit].capacity)
                        bestFit = i;
                } else if (freeEmpty < 0 && !pool[i].buf) {
                    freeEmpty = i;
                }
            }
            if (bestFit >= 0) {
                pool[bestFit].inUse = true;
                ++poolInUseCount;
                id<MTLBuffer> b = pool[bestFit].buf;
                os_unfair_lock_unlock(&poolLock);
                slotOut = bestFit;
                stagingBinds.fetch_add(1, std::memory_order_relaxed);
                return b;
            }
            for (int i = 0; i < static_cast<int>(kMaxPooledBuffers) &&
                            (freeEmpty < 0 || poolTotalBytes + rounded > kMaxPoolTotalBytes);
                 ++i) {
                if (!pool[i].inUse && pool[i].buf) {
                    evicted[evictedCount++] = pool[i].buf;
                    pool[i].buf = nil;
                    poolTotalBytes -= pool[i].capacity;
                    pool[i].capacity = 0;
                    if (freeEmpty < 0)
                        freeEmpty = i;
                }
            }
            if (freeEmpty >= 0 && poolTotalBytes + rounded <= kMaxPoolTotalBytes) {
                pool[freeEmpty].inUse = true;
                ++poolInUseCount;
                poolTotalBytes += rounded;
                pool[freeEmpty].capacity = rounded;
                os_unfair_lock_unlock(&poolLock);
                for (size_t i = 0; i < evictedCount; ++i)
                    evicted[i] = nil;

                id<MTLBuffer> b = [device newBufferWithLength:rounded options:MTLResourceStorageModeShared];
                if (!b) {
                    os_unfair_lock_lock(&poolLock);
                    pool[freeEmpty].inUse = false;
                    --poolInUseCount;
                    poolTotalBytes -= rounded;
                    pool[freeEmpty].capacity = 0;
                    os_unfair_lock_unlock(&poolLock);
                    return nil;
                }
                os_unfair_lock_lock(&poolLock);
                pool[freeEmpty].buf = b;
                os_unfair_lock_unlock(&poolLock);
                slotOut = freeEmpty;
                stagingBinds.fetch_add(1, std::memory_order_relaxed);
                return b;
            }
            os_unfair_lock_unlock(&poolLock);
            for (size_t i = 0; i < evictedCount; ++i)
                evicted[i] = nil;
        }

        id<MTLBuffer> b = [device newBufferWithLength:rounded options:MTLResourceStorageModeShared];
        if (b)
            stagingBinds.fetch_add(1, std::memory_order_relaxed);
        return b;
    }

    void releaseStaging(int slot)
    {
        if (slot < 0 || slot >= static_cast<int>(kMaxPooledBuffers))
            return;
        os_unfair_lock_lock(&poolLock);
        pool[slot].inUse = false;
        if (poolInUseCount > 0)
            --poolInUseCount;
        if (poolInUseCount == 0 && poolTotalBytes > 0 && idleTimer && !idleTimerArmed) {
            dispatch_source_set_timer(idleTimer, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(kIdleTrimNs)),
                                      DISPATCH_TIME_FOREVER, kIdleTrimLeewayNs);
            idleTimerArmed = true;
        }
        os_unfair_lock_unlock(&poolLock);
    }

    id<MTLBuffer> tryZeroCopy(const void *ptr, size_t bytes)
    {
        const size_t page = vm_page_size;
        // Require both base and span to be page-aligned so BoImport never pins or cleans adjacent heap allocations.
        if (!ptr || !bytes || (reinterpret_cast<uintptr_t>(ptr) & (page - 1u)) != 0 || (bytes & (page - 1u)) != 0)
            return nil;
        if (maxBufLen && bytes > maxBufLen)
            return nil;
        id<MTLBuffer> buf = [device newBufferWithBytesNoCopy:const_cast<void *>(ptr)
                                                      length:bytes
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:nil];
        if (buf)
            zeroCopyBinds.fetch_add(1, std::memory_order_relaxed);
        return buf;
    }
};

SwitchAmxRuntime &runtime()
{
    static SwitchAmxRuntime *rt = new SwitchAmxRuntime();
    return *rt;
}

struct ScopedStaging {
    SwitchAmxRuntime *rt = nullptr;
    id<MTLBuffer> buf = nil;
    int slot = -1;
    bool zeroCopy = false;

    ~ScopedStaging()
    {
        if (rt && slot >= 0)
            rt->releaseStaging(slot);
    }
};

void copyRows(uint8_t *dst, size_t dstStride, const uint8_t *src, size_t srcStride, uint32_t rows, size_t rowBytes)
{
    if (dstStride == rowBytes && srcStride == rowBytes) {
        std::memcpy(dst, src, static_cast<size_t>(rows) * rowBytes);
        return;
    }
    for (uint32_t r = 0; r < rows; ++r)
        std::memcpy(dst + static_cast<size_t>(r) * dstStride, src + static_cast<size_t>(r) * srcStride, rowBytes);
}

bool bindBatchedMatrix(SwitchAmxRuntime &rt, const void *ptr, uint32_t physBatch, uint32_t batchStride, uint32_t rows,
                       uint32_t cols, uint32_t ld, size_t elemBytes, size_t fullSpanBytes, size_t packedBytes,
                       bool allowZeroCopy, bool copyIn, ScopedStaging &out, uint32_t &effectiveLd,
                       uint32_t &effectiveStride)
{
    if (!ptr || physBatch == 0 || rows == 0 || cols == 0 || ld < cols)
        return false;
    if (allowZeroCopy) {
        if (id<MTLBuffer> zc = rt.tryZeroCopy(ptr, fullSpanBytes)) {
            out.rt = &rt;
            out.buf = zc;
            out.zeroCopy = true;
            effectiveLd = ld;
            effectiveStride = (physBatch > 1u) ? batchStride : 0u;
            return true;
        }
    }

    const size_t rowBytes = static_cast<size_t>(cols) * elemBytes;
    const size_t slicePackedElems = static_cast<size_t>(rows) * cols;
    const size_t slicePackedBytes = slicePackedElems * elemBytes;
    out.rt = &rt;
    out.buf = rt.acquireStaging(packedBytes, out.slot);
    if (!out.buf)
        return false;
    uint8_t *dst = static_cast<uint8_t *>([out.buf contents]);
    if (!dst)
        return false;
    if (copyIn) {
        const auto *src = static_cast<const uint8_t *>(ptr);
        const size_t srcBatchBytes = static_cast<size_t>(batchStride) * elemBytes;
        const size_t srcRowBytes = static_cast<size_t>(ld) * elemBytes;
        for (uint32_t b = 0; b < physBatch; ++b) {
            copyRows(dst + static_cast<size_t>(b) * slicePackedBytes, rowBytes,
                     src + static_cast<size_t>(b) * srcBatchBytes, srcRowBytes, rows, rowBytes);
        }
    }
    effectiveLd = cols;
    effectiveStride = (physBatch > 1u) ? static_cast<uint32_t>(slicePackedElems) : 0u;
    return true;
}

bool bindMatrix(SwitchAmxRuntime &rt, const void *ptr, uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes,
                size_t fullSpanBytes, size_t packedBytes, bool allowZeroCopy, bool copyIn, ScopedStaging &out,
                uint32_t &effectiveLd)
{
    uint32_t unusedStride = 0;
    return bindBatchedMatrix(rt, ptr, 1u, 0u, rows, cols, ld, elemBytes, fullSpanBytes, packedBytes, allowZeroCopy,
                             copyIn, out, effectiveLd, unusedStride);
}

void finishOutputBatchedMatrix(const ScopedStaging &out, void *ptr, uint32_t physBatch, uint32_t batchStride,
                               uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes)
{
    // Reading [buf contents] after GPU completion invalidates CPU dcache on Tegra X1's non-coherent SMMU path.
    const uint8_t *src = static_cast<const uint8_t *>([out.buf contents]);
    if (out.zeroCopy || !src)
        return;
    const size_t rowBytes = static_cast<size_t>(cols) * elemBytes;
    const size_t slicePackedBytes = static_cast<size_t>(rows) * rowBytes;
    const size_t dstRowBytes = static_cast<size_t>(ld) * elemBytes;
    const size_t dstBatchBytes = static_cast<size_t>(batchStride) * elemBytes;
    auto *dst = static_cast<uint8_t *>(ptr);
    for (uint32_t b = 0; b < physBatch; ++b) {
        copyRows(dst + static_cast<size_t>(b) * dstBatchBytes, dstRowBytes,
                 src + static_cast<size_t>(b) * slicePackedBytes, rowBytes, rows, rowBytes);
    }
}

void finishOutputMatrix(const ScopedStaging &out, void *ptr, uint32_t rows, uint32_t cols, uint32_t ld,
                        size_t elemBytes)
{
    finishOutputBatchedMatrix(out, ptr, 1u, 0u, rows, cols, ld, elemBytes);
}

bool runGemmBatched(id<MTLComputePipelineState> pso, uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha,
                    const void *A, uint32_t lda, uint32_t strideA, size_t aElemBytes, const void *B, uint32_t ldb,
                    uint32_t strideB, size_t bElemBytes, float beta, void *C, uint32_t ldc, uint32_t strideC,
                    size_t cElemBytes, const void *bias, size_t biasElemBytes, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady() || !pso || batch == 0)
        return false;

    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;
    const uint32_t aRows = transA ? K : M;
    const uint32_t aCols = transA ? M : K;
    const uint32_t bRows = transB ? N : K;
    const uint32_t bCols = transB ? K : N;
    const bool hasBias = ((flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u && bias != nullptr);

    const uint32_t physBatchA = (batch > 1u && strideA > 0u) ? batch : 1u;
    const uint32_t physBatchB = (batch > 1u && strideB > 0u) ? batch : 1u;
    const uint32_t physBatchC = batch;

    size_t aSpanBytes = 0, aPackedBytes = 0;
    size_t bSpanBytes = 0, bPackedBytes = 0;
    size_t cSpanBytes = 0, cPackedBytes = 0;
    size_t biasSpanBytes = 0, biasPackedBytes = 0;
    if (!computeBatchedMatrixSpanBytes(physBatchA, strideA, aRows, aCols, lda, aElemBytes, aSpanBytes, aPackedBytes) ||
        !computeBatchedMatrixSpanBytes(physBatchB, strideB, bRows, bCols, ldb, bElemBytes, bSpanBytes, bPackedBytes) ||
        !computeBatchedMatrixSpanBytes(physBatchC, strideC, M, N, ldc, cElemBytes, cSpanBytes, cPackedBytes))
        return false;
    if (hasBias && !computeMatrixSpanBytes(1u, N, N, biasElemBytes, biasSpanBytes, biasPackedBytes))
        return false;

    if (byteRangesOverlap(C, cSpanBytes, A, aSpanBytes) || byteRangesOverlap(C, cSpanBytes, B, bSpanBytes) ||
        (hasBias && byteRangesOverlap(C, cSpanBytes, bias, biasSpanBytes)))
        return false;

    const size_t page = vm_page_size;
    const bool sameAB = (A == B && aSpanBytes == bSpanBytes && aElemBytes == bElemBytes && physBatchA == physBatchB &&
                         strideA == strideB);
    const bool abPageOverlap = !sameAB && pageRangesOverlap(A, aSpanBytes, B, bSpanBytes, page);
    const bool acPageOverlap = pageRangesOverlap(A, aSpanBytes, C, cSpanBytes, page);
    const bool bcPageOverlap = pageRangesOverlap(B, bSpanBytes, C, cSpanBytes, page);
    const bool aBiasOverlap = hasBias && pageRangesOverlap(A, aSpanBytes, bias, biasSpanBytes, page);
    const bool bBiasOverlap = hasBias && pageRangesOverlap(B, bSpanBytes, bias, biasSpanBytes, page);
    const bool cBiasOverlap = hasBias && pageRangesOverlap(C, cSpanBytes, bias, biasSpanBytes, page);

    // Avoid overlapping BoImport page ranges across distinct arguments in the same submission.
    const bool allowZcA = !abPageOverlap && !acPageOverlap && !aBiasOverlap;
    const bool allowZcB = !abPageOverlap && !bcPageOverlap && !bBiasOverlap;
    const bool allowZcC = !acPageOverlap && !bcPageOverlap && !cBiasOverlap;
    const bool allowZcBias = !aBiasOverlap && !bBiasOverlap && !cBiasOverlap;

    @autoreleasepool {
        ScopedStaging bufA, bufB, bufC, bufBias;
        uint32_t effLda = 0, effLdb = 0, effLdc = 0;
        uint32_t effStrideA = 0, effStrideB = 0, effStrideC = 0;
        if (!bindBatchedMatrix(rt, A, physBatchA, strideA, aRows, aCols, lda, aElemBytes, aSpanBytes, aPackedBytes,
                               allowZcA, true, bufA, effLda, effStrideA))
            return false;

        if (sameAB && (bufA.zeroCopy || (aRows == bRows && aCols == bCols && lda == ldb))) {
            bufB.buf = bufA.buf;
            bufB.zeroCopy = bufA.zeroCopy;
            effLdb = bufA.zeroCopy ? ldb : effLda;
            effStrideB = effStrideA;
        } else if (!bindBatchedMatrix(rt, B, physBatchB, strideB, bRows, bCols, ldb, bElemBytes, bSpanBytes,
                                      bPackedBytes, allowZcB, true, bufB, effLdb, effStrideB)) {
            return false;
        }

        if (!bindBatchedMatrix(rt, C, physBatchC, strideC, M, N, ldc, cElemBytes, cSpanBytes, cPackedBytes, allowZcC,
                               beta != 0.0f, bufC, effLdc, effStrideC))
            return false;

        id<MTLBuffer> biasMetal = rt.dummyBias;
        if (hasBias) {
            uint32_t biasLd = 0;
            if (!bindMatrix(rt, bias, 1u, N, N, biasElemBytes, biasSpanBytes, biasPackedBytes, allowZcBias, true,
                            bufBias, biasLd))
                return false;
            biasMetal = bufBias.buf;
        }

        const SwitchGemmParams params{M,     N,    K,     effLda,     effLdb,     effLdc,
                                      alpha, beta, flags, effStrideA, effStrideB, effStrideC};
        id<MTLCommandBuffer> cb = [rt.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
        if (!enc)
            return false;

        [enc setComputePipelineState:pso];
        [enc setBuffer:bufA.buf offset:0 atIndex:0];
        [enc setBuffer:bufB.buf offset:0 atIndex:1];
        [enc setBuffer:bufC.buf offset:0 atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:3];
        [enc setBuffer:biasMetal offset:0 atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake((N + 31u) / 32u, (M + 31u) / 32u, batch)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
            rt.logDispatchErrorOnce("gemm", cb);
            return false;
        }

        finishOutputBatchedMatrix(bufC, C, physBatchC, strideC, M, N, ldc, cElemBytes);
        rt.gpuDispatches.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
}

bool runGemm(id<MTLComputePipelineState> pso, uint32_t M, uint32_t N, uint32_t K, float alpha, const void *A,
             uint32_t lda, size_t aElemBytes, const void *B, uint32_t ldb, size_t bElemBytes, float beta, void *C,
             uint32_t ldc, size_t cElemBytes, const void *bias, size_t biasElemBytes, uint32_t flags)
{
    return runGemmBatched(pso, 1u, M, N, K, alpha, A, lda, 0u, aElemBytes, B, ldb, 0u, bElemBytes, beta, C, ldc, 0u,
                          cElemBytes, bias, biasElemBytes, flags);
}

}  // namespace

extern "C" {

bool switch_amx_metal_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                            const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                            uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoSgemm, M, N, K, alpha, A, lda, sizeof(float), B, ldb, sizeof(float), beta, C, ldc,
                   sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                            const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc,
                            const uint16_t *bias, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoHgemm, M, N, K, alpha, A, lda, sizeof(uint16_t), B, ldb, sizeof(uint16_t), beta, C, ldc,
                   sizeof(uint16_t), bias, sizeof(uint16_t), flags);
}

bool switch_amx_metal_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                   const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                   const float *bias, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoHgemmF32Out, M, N, K, alpha, A, lda, sizeof(uint16_t), B, ldb, sizeof(uint16_t), beta, C, ldc,
                   sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_sgemm_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A,
                                    uint32_t lda, uint32_t strideA, const float *B, uint32_t ldb, uint32_t strideB,
                                    float beta, float *C, uint32_t ldc, uint32_t strideC, const float *bias,
                                    uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemmBatched(rt.psoSgemm, batch, M, N, K, alpha, A, lda, strideA, sizeof(float), B, ldb, strideB,
                          sizeof(float), beta, C, ldc, strideC, sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_hgemm_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A,
                                    uint32_t lda, uint32_t strideA, const uint16_t *B, uint32_t ldb, uint32_t strideB,
                                    float beta, uint16_t *C, uint32_t ldc, uint32_t strideC, const uint16_t *bias,
                                    uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemmBatched(rt.psoHgemm, batch, M, N, K, alpha, A, lda, strideA, sizeof(uint16_t), B, ldb, strideB,
                          sizeof(uint16_t), beta, C, ldc, strideC, sizeof(uint16_t), bias, sizeof(uint16_t), flags);
}

bool switch_amx_metal_hgemm_f32out_batched(uint32_t batch, uint32_t M, uint32_t N, uint32_t K, float alpha,
                                           const uint16_t *A, uint32_t lda, uint32_t strideA, const uint16_t *B,
                                           uint32_t ldb, uint32_t strideB, float beta, float *C, uint32_t ldc,
                                           uint32_t strideC, const float *bias, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemmBatched(rt.psoHgemmF32Out, batch, M, N, K, alpha, A, lda, strideA, sizeof(uint16_t), B, ldb, strideB,
                          sizeof(uint16_t), beta, C, ldc, strideC, sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                    uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                    uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                    uint32_t flags, uint32_t bg_pixel)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady() || !src || !dst || !src_w || !src_h || !dst_w || !dst_h || (kw & 1u) == 0u || (kh & 1u) == 0u)
        return false;

    const int64_t rx = static_cast<int64_t>(kw >> 1u);
    const int64_t ry = static_cast<int64_t>(kh >> 1u);
    if (static_cast<int64_t>(off_x) + dst_w + rx > INT_MAX || static_cast<int64_t>(off_y) + dst_h + ry > INT_MAX ||
        src_w > static_cast<uint32_t>(INT_MAX) || src_h > static_cast<uint32_t>(INT_MAX))
        return false;

    size_t srcSpanBytes = 0, srcPackedBytes = 0;
    size_t dstSpanBytes = 0, dstPackedBytes = 0;
    if (!computeMatrixSpanBytes(src_h, src_w, src_stride, sizeof(uint32_t), srcSpanBytes, srcPackedBytes) ||
        !computeMatrixSpanBytes(dst_h, dst_w, dst_stride, sizeof(uint32_t), dstSpanBytes, dstPackedBytes))
        return false;

    const int64_t y_min = std::max<int64_t>(0, static_cast<int64_t>(off_y) - ry);
    const int64_t y_max =
        std::min<int64_t>(static_cast<int64_t>(src_h) - 1, static_cast<int64_t>(off_y) + dst_h - 1 + ry);
    if (y_max < y_min)
        return false;
    const uint32_t inter_h = static_cast<uint32_t>(y_max - y_min + 1);
    const uint64_t interPixels = static_cast<uint64_t>(inter_h) * dst_w;
    size_t interBytes = 0;
    if (interPixels > UINT32_MAX ||
        __builtin_mul_overflow(static_cast<size_t>(interPixels), 4u * sizeof(float), &interBytes))
        return false;

    @autoreleasepool {
        ScopedStaging bufSrc, bufDst, bufInter;
        uint32_t effSrcStride = 0;
        uint32_t effDstStride = 0;

        // Staging src whenever src and dst share any page prevents both overlapping BoImports and
        // pass-2 LEAVE_ALPHA reads racing against pass-2 output writes on partial or in-place overlap.
        const bool allowSrcZc = !pageRangesOverlap(src, srcSpanBytes, dst, dstSpanBytes, vm_page_size);

        if (!bindMatrix(rt, src, src_h, src_w, src_stride, sizeof(uint32_t), srcSpanBytes, srcPackedBytes, allowSrcZc,
                        true, bufSrc, effSrcStride) ||
            !bindMatrix(rt, dst, dst_h, dst_w, dst_stride, sizeof(uint32_t), dstSpanBytes, dstPackedBytes, true, false,
                        bufDst, effDstStride))
            return false;

        bufInter.rt = &rt;
        bufInter.buf = rt.acquireStaging(interBytes, bufInter.slot);
        if (!bufInter.buf)
            return false;

        const SwitchBlurParams params{src_w,
                                      src_h,
                                      effSrcStride,
                                      dst_w,
                                      dst_h,
                                      effDstStride,
                                      off_x,
                                      off_y,
                                      kw,
                                      kh,
                                      static_cast<uint32_t>(y_min),
                                      inter_h,
                                      mode,
                                      edge_mode,
                                      flags,
                                      bg_pixel};
        id<MTLCommandBuffer> cb = [rt.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
        if (!enc)
            return false;

        [enc setComputePipelineState:rt.psoBlurH];
        [enc setBuffer:bufSrc.buf offset:0 atIndex:0];
        [enc setBuffer:bufInter.buf offset:0 atIndex:1];
        [enc setBytes:&params length:sizeof(params) atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake((dst_w + 127u) / 128u, inter_h, 1)
            threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];

        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];

        [enc setComputePipelineState:rt.psoBlurV];
        [enc setBuffer:bufInter.buf offset:0 atIndex:0];
        [enc setBuffer:bufSrc.buf offset:0 atIndex:1];
        [enc setBuffer:bufDst.buf offset:0 atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake((dst_w + 15u) / 16u, (dst_h + 15u) / 16u, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
            rt.logDispatchErrorOnce("blur", cb);
            return false;
        }

        finishOutputMatrix(bufDst, dst, dst_h, dst_w, dst_stride, sizeof(uint32_t));
        rt.gpuDispatches.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
}

void switch_amx_metal_record_cpu_fallback(void)
{
    runtime().cpuFallbacks.fetch_add(1, std::memory_order_relaxed);
}

SWITCH_AMX_EXPORT void switch_amx_set_gpu_disabled(bool disabled)
{
    runtime().forceDisabled.store(disabled, std::memory_order_release);
}

SWITCH_AMX_EXPORT bool switch_amx_gpu_available(void)
{
    return runtime().ensureReady();
}

SWITCH_AMX_EXPORT void switch_amx_trim_pool(void)
{
    runtime().trimPool();
}

SWITCH_AMX_EXPORT void switch_amx_get_stats(struct SwitchAmxStats *out)
{
    if (!out)
        return;
    SwitchAmxRuntime &rt = runtime();
    out->gpu_dispatches = rt.gpuDispatches.load(std::memory_order_relaxed);
    out->cpu_fallbacks = rt.cpuFallbacks.load(std::memory_order_relaxed);
    out->zero_copy_binds = rt.zeroCopyBinds.load(std::memory_order_relaxed);
    out->staging_binds = rt.stagingBinds.load(std::memory_order_relaxed);
}

SWITCH_AMX_EXPORT void switch_amx_reset_stats(void)
{
    SwitchAmxRuntime &rt = runtime();
    rt.gpuDispatches.store(0, std::memory_order_relaxed);
    rt.cpuFallbacks.store(0, std::memory_order_relaxed);
    rt.zeroCopyBinds.store(0, std::memory_order_relaxed);
    rt.stagingBinds.store(0, std::memory_order_relaxed);
}

}  // extern "C"
