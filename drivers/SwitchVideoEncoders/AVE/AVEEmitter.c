// SPDX-License-Identifier: BSD-2-Clause-Patent
// See AVEEmitter.h.
#include "AVEEmitter.h"
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
#include <mach/mach_time.h>
#endif
#include <errno.h>
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "H264NVENC.h"
#include "NVENCClient.h"
#include "../../TegraNVENC/nvidia/nvenc_drv.h"

extern os_log_t gLog;

enum {
    kCompletedRing = 16,
    kItemPool = 16,
    kDefaultWaitTimeoutMs = 2000,
    kFallbackWaitUs = 1000000,
};

typedef struct {
    uint32_t fence;
    bool valid;
    AVEJobStatus status;
} CompletedJob;

typedef struct PendingItem {
    struct PendingItem *next;
    VTEncoderTile tile;
    VTVideoEncoderFrame frame;
    CVPixelBufferRef source;
    CMTime pts, duration;
    uint64_t sequence;
    uint64_t began, copied;
    uint32_t fence;
    int slotIndex;  // -1: no NVENC job (immediate error)
    bool done;
    bool key, reference, depended, forceKey, hadSubmitError;
    OSStatus immediateError;
    AVEFrameState preState;
    AVEJobStatus jobStatus;
} PendingItem;

struct AVEEmitter {
    NVENCClient *client;
    uint32_t waitTimeoutMs;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    dispatch_queue_t queue;
    uint32_t references;  // under lock: the encoder's plus any active drain
    bool closed;
    bool frameMode;
    bool recoveryNeeded;
    CompletedJob completed[kCompletedRing];
    uint32_t completedCursor;
    VTTileEncoderSession tileSession;
    VTVideoEncoderSession frameSession;
    CMVideoFormatDescriptionRef format;
    AVETileSlot slots[AVE_TILE_SLOTS];
    bool slotBusy[AVE_TILE_SLOTS];
    uint32_t slotCount, bitstreamBytes;
    uint8_t *avcc;
    size_t avccCap;
    AVETileStats tileStats;
    AVEFrameStats frameStats;
    void *statsContext;
    PendingItem *head, *tail;
    PendingItem itemPool[kItemPool];
    PendingItem *freeItems;
    uint64_t pushed, emittedThrough;
    pthread_t drainer;
    uint32_t draining;
};

static bool isPooledItem(const AVEEmitter *e, const PendingItem *t)
{
    return t >= &e->itemPool[0] && t < &e->itemPool[kItemPool];
}

static PendingItem *allocItemLocked(AVEEmitter *e)
{
    PendingItem *t = e->freeItems;
    if (t) {
        e->freeItems = t->next;
        memset(t, 0, sizeof(*t));
        return t;
    }
    return calloc(1, sizeof(*t));
}

static void freeItemLocked(AVEEmitter *e, PendingItem *t)
{
    if (isPooledItem(e, t)) {
        t->next = e->freeItems;
        e->freeItems = t;
        return;
    }
    free(t);
}

static CompletedJob *findCompletedLocked(AVEEmitter *e, uint32_t fence)
{
    for (uint32_t i = 0; i < kCompletedRing; i++) {
        if (e->completed[i].valid && e->completed[i].fence == fence)
            return &e->completed[i];
    }
    return NULL;
}

static void recordCompletedLocked(AVEEmitter *e, uint32_t fence, AVEJobStatus status)
{
    CompletedJob *slot = &e->completed[e->completedCursor % kCompletedRing];
    e->completedCursor++;
    *slot = (CompletedJob){.fence = fence, .valid = true, .status = status};
}

static bool allItemsDoneLocked(const AVEEmitter *e)
{
    for (const PendingItem *t = e->head; t; t = t->next) {
        if (!t->done)
            return false;
    }
    return true;
}

static int waitCondTimedLocked(AVEEmitter *e)
{
    const uint32_t ms = e->waitTimeoutMs ? e->waitTimeoutMs : kDefaultWaitTimeoutMs;
    const struct timespec rel = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    return pthread_cond_timedwait_relative_np(&e->cond, &e->lock, &rel);
}

static void settleFenceUnlocked(NVENCClient *client, uint32_t fence, uint32_t auxHandle, const uint8_t *auxVA,
                                uint32_t bitsHandle, uint32_t bitsLimit, AVEJobStatus *out)
{
    memset(out, 0, sizeof(*out));
    TegraNVENCWait wait = {.fence = fence, .timeout_us = kFallbackWaitUs};
    if (auxHandle) {
        wait.invalidate_count = 1;
        wait.invalidate[0] = (TegraNVENCRange){auxHandle, 0, sizeof(nvenc_pic_stat_s), 0};
    }
    if (nvenc_wait(client, &wait)) {
        out->result = -5;
        return;
    }
    if (!auxVA)
        return;
    const nvenc_pic_stat_s *stat = (const nvenc_pic_stat_s *)auxVA;
    out->error_status = stat->error_status;
    out->ucode_error_status = stat->ucode_error_status;
    out->total_bit_count = stat->total_bit_count;
    const uint32_t produced = (stat->total_bit_count + 7) / 8;
    if (bitsHandle && !stat->ucode_error_status && produced && produced <= bitsLimit) {
        TegraNVENCWait bits = {.fence = fence, .timeout_us = kFallbackWaitUs, .invalidate_count = 1};
        bits.invalidate[0] = (TegraNVENCRange){bitsHandle, 0, produced, 0};
        if (nvenc_wait(client, &bits))
            out->result = -5;
    }
}

// Under e->lock, which it drops while the kernel waits. Settles the oldest pending item via nvenc_wait when a Mach
// completion notification is delayed or dropped.
static bool settleFirstPendingLocked(AVEEmitter *e)
{
    if (!e->client)
        return false;
    PendingItem *pending = NULL;
    for (PendingItem *t = e->head; t; t = t->next) {
        if (t->slotIndex >= 0 && !t->done) {
            pending = t;
            break;
        }
    }
    if (!pending)
        return false;
    const uint32_t fence = pending->fence;
    const int slotIndex = pending->slotIndex;
    const uint32_t auxHandle = (uint32_t)slotIndex < e->slotCount ? e->slots[slotIndex].auxHandle : 0;
    const uint8_t *auxVA = (uint32_t)slotIndex < e->slotCount ? e->slots[slotIndex].auxVA : NULL;
    const uint32_t bitsHandle = (uint32_t)slotIndex < e->slotCount ? e->slots[slotIndex].bitstreamHandle : 0;
    const uint32_t bitsLimit = e->bitstreamBytes;
    NVENCClient *client = e->client;
    pthread_mutex_unlock(&e->lock);
    AVEJobStatus settled = {0};
    settleFenceUnlocked(client, fence, auxHandle, auxVA, bitsHandle, bitsLimit, &settled);
    pthread_mutex_lock(&e->lock);
    for (PendingItem *t = e->head; t; t = t->next) {
        if (t->slotIndex >= 0 && t->fence == fence && !t->done) {
            t->done = true;
            t->jobStatus = settled;
            pthread_cond_broadcast(&e->cond);
            return true;
        }
    }
    return false;
}

static void dropUnlocked(AVEEmitter *e)
{
    pthread_mutex_lock(&e->lock);
    const bool last = --e->references == 0;
    pthread_mutex_unlock(&e->lock);
    if (!last)
        return;
    while (e->head) {
        PendingItem *t = e->head;
        e->head = t->next;
        if (t->source)
            CVPixelBufferRelease(t->source);
        if (!isPooledItem(e, t))
            free(t);
    }
    free(e->avcc);
    if (e->format)
        CFRelease(e->format);
    dispatch_release(e->queue);
    pthread_cond_destroy(&e->cond);
    pthread_mutex_destroy(&e->lock);
    free(e);
}

static OSStatus buildTileSample(const AVEEmitter *e, const PendingItem *t, size_t *outSize, CMSampleBufferRef *out)
{
    *outSize = 0;
    *out = NULL;
    if (t->immediateError)
        return t->immediateError;
    const AVEJobStatus *s = &t->jobStatus;
    if (s->result)
        return kVTVideoEncoderMalfunctionErr;
    const uint32_t produced = (s->total_bit_count + 7) / 8;
    if (s->ucode_error_status || !produced || produced > e->bitstreamBytes) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            os_log_error(gLog, "AVE: NVENC tile picture failed: error_status %u ucode %#x, %u bits", s->error_status,
                         s->ucode_error_status, s->total_bit_count);
        return kVTVideoEncoderMalfunctionErr;
    }
    const uint8_t *bs = e->slots[t->slotIndex].bitstreamVA;
    const size_t size = h264enc_annexb_to_avcc(bs, produced, e->avcc, e->avccCap);
    if (!size)
        return kVTVideoEncoderMalfunctionErr;
    CMBlockBufferRef block = NULL;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, size, kCFAllocatorDefault, NULL, 0,
                                                         size, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (!status)
        status = CMBlockBufferReplaceDataBytes(e->avcc, block, 0, size);
    if (!status)
        status = CMSampleBufferCreateReady(kCFAllocatorDefault, block, e->format, 1, 0, NULL, 1, &size, out);
    if (block)
        CFRelease(block);
    if (!status)
        *outSize = size;
    return status;
}

static OSStatus buildFrameSample(const AVEEmitter *e, const PendingItem *t, size_t size, CMSampleBufferRef *out)
{
    *out = NULL;
    CMBlockBufferRef block = NULL;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, size, kCFAllocatorDefault, NULL, 0,
                                                         size, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (!status)
        status = CMBlockBufferReplaceDataBytes(e->avcc, block, 0, size);
    CMSampleBufferRef sample = NULL;
    const CMSampleTimingInfo timing = {t->duration, t->pts, t->pts};
    if (!status)
        status = CMSampleBufferCreateReady(kCFAllocatorDefault, block, e->format, 1, 1, &timing, 1, &size, &sample);
    if (block)
        CFRelease(block);
    if (status)
        return status;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    if (attachments && CFArrayGetCount(attachments)) {
        CFMutableDictionaryRef a = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, t->key ? kCFBooleanFalse : kCFBooleanTrue);
        CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, t->key ? kCFBooleanFalse : kCFBooleanTrue);
        CFDictionarySetValue(a, kCMSampleAttachmentKey_IsDependedOnByOthers,
                             t->depended ? kCFBooleanTrue : kCFBooleanFalse);
    }
    *out = sample;
    return noErr;
}

static void popAndReleaseSlotLocked(AVEEmitter *e, PendingItem *t)
{
    e->head = t->next;
    if (!e->head)
        e->tail = NULL;
    if (t->slotIndex >= 0 && (uint32_t)t->slotIndex < e->slotCount)
        e->slotBusy[t->slotIndex] = false;
    if (t->sequence > e->emittedThrough)
        e->emittedThrough = t->sequence;
    pthread_cond_broadcast(&e->cond);
    freeItemLocked(e, t);
}

// Called with e->lock held; returns with e->lock released.
static void drainItemsLocked(AVEEmitter *e)
{
    const pthread_t self = pthread_self();
    if ((e->draining && !pthread_equal(e->drainer, self)) || !e->head || !e->head->done || e->recoveryNeeded) {
        pthread_mutex_unlock(&e->lock);
        return;
    }
    e->draining++;
    e->drainer = self;
    e->references++;
    while (e->head && e->head->done && !e->recoveryNeeded) {
        PendingItem *t = e->head;
        if (!e->frameMode) {
            e->head = t->next;
            if (!e->head)
                e->tail = NULL;
            const VTTileEncoderSession session = e->closed ? NULL : e->tileSession;
            const AVETileStats stats = e->tileStats;
            void *statsContext = e->statsContext;
            pthread_mutex_unlock(&e->lock);

            CMSampleBufferRef sample = NULL;
            size_t size = 0;
            const OSStatus status = session ? buildTileSample(e, t, &size, &sample) : t->immediateError;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
            const uint64_t finished = mach_absolute_time();
            if (stats && t->slotIndex >= 0)
                stats(statsContext, status, size, t->copied - t->began, finished - t->copied);
#else
            if (stats && t->slotIndex >= 0)
                stats(statsContext, status, size, 0, 0);
#endif
            if (session)
                VTEncoderSessionEmitEncodedTile(session, t->tile, status, status ? kVTEncodeInfo_FrameDropped : 0,
                                                sample);
            if (sample)
                CFRelease(sample);
            if (t->source)
                CVPixelBufferRelease(t->source);

            pthread_mutex_lock(&e->lock);
            if (t->slotIndex >= 0 && (uint32_t)t->slotIndex < e->slotCount)
                e->slotBusy[t->slotIndex] = false;
            if (t->sequence > e->emittedThrough)
                e->emittedThrough = t->sequence;
            pthread_cond_broadcast(&e->cond);
            freeItemLocked(e, t);
            continue;
        }

        const VTVideoEncoderSession session = e->closed ? NULL : e->frameSession;
        const AVEFrameStats stats = e->frameStats;
        void *statsContext = e->statsContext;
        if (t->slotIndex >= 0 && session) {
            const AVEJobStatus *s = &t->jobStatus;
            const uint32_t produced = (s->total_bit_count + 7) / 8;
            if (s->result || s->ucode_error_status || !produced || produced > e->bitstreamBytes) {
                e->recoveryNeeded = true;
                pthread_cond_broadcast(&e->cond);
                break;
            }
            pthread_mutex_unlock(&e->lock);
            const uint8_t *bs = e->slots[t->slotIndex].bitstreamVA;
            const size_t size = h264enc_annexb_to_avcc(bs, produced, e->avcc, e->avccCap);
            if (!size) {
                pthread_mutex_lock(&e->lock);
                if (!e->closed) {
                    e->recoveryNeeded = true;
                    pthread_cond_broadcast(&e->cond);
                    break;
                }
                CVPixelBufferRef src = t->source;
                t->source = NULL;
                popAndReleaseSlotLocked(e, t);
                pthread_mutex_unlock(&e->lock);
                if (src)
                    CVPixelBufferRelease(src);
                pthread_mutex_lock(&e->lock);
                continue;
            }
            CMSampleBufferRef sample = NULL;
            const OSStatus status = buildFrameSample(e, t, size, &sample);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
            const uint64_t finished = mach_absolute_time();
            if (stats)
                stats(statsContext, status, t->key, status ? 0 : size, t->copied - t->began, finished - t->copied);
#else
            if (stats)
                stats(statsContext, status, t->key, status ? 0 : size, 0, 0);
#endif
            VTEncoderSessionEmitEncodedFrame(session, t->frame, status, status ? kVTEncodeInfo_FrameDropped : 0,
                                             sample);
            if (sample)
                CFRelease(sample);
            if (t->source) {
                CVPixelBufferRelease(t->source);
                t->source = NULL;
            }
            pthread_mutex_lock(&e->lock);
            popAndReleaseSlotLocked(e, t);
            continue;
        }

        e->head = t->next;
        if (!e->head)
            e->tail = NULL;
        CVPixelBufferRef src = t->source;
        t->source = NULL;
        pthread_mutex_unlock(&e->lock);
        if (session)
            VTEncoderSessionEmitEncodedFrame(session, t->frame, t->immediateError, kVTEncodeInfo_FrameDropped, NULL);
        if (src)
            CVPixelBufferRelease(src);
        pthread_mutex_lock(&e->lock);
        if (t->slotIndex >= 0 && (uint32_t)t->slotIndex < e->slotCount)
            e->slotBusy[t->slotIndex] = false;
        if (t->sequence > e->emittedThrough)
            e->emittedThrough = t->sequence;
        pthread_cond_broadcast(&e->cond);
        freeItemLocked(e, t);
    }
    e->draining--;
    pthread_cond_broadcast(&e->cond);
    pthread_mutex_unlock(&e->lock);
    dropUnlocked(e);
}

AVEEmitter *ave_emitter_create(NVENCClient *client)
{
    AVEEmitter *e = calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    e->client = client;
    e->waitTimeoutMs = kDefaultWaitTimeoutMs;
    e->queue = dispatch_queue_create("com.brunostjohn.switch.ave.completions", DISPATCH_QUEUE_SERIAL);
    if (!e->queue) {
        free(e);
        return NULL;
    }
    pthread_mutex_init(&e->lock, NULL);
    pthread_cond_init(&e->cond, NULL);
    e->references = 1;
    for (uint32_t i = 0; i < kItemPool; i++) {
        e->itemPool[i].next = e->freeItems;
        e->freeItems = &e->itemPool[i];
    }
    return e;
}

void ave_emitter_set_wait_timeout_ms(AVEEmitter *e, uint32_t timeoutMs)
{
    if (!e)
        return;
    pthread_mutex_lock(&e->lock);
    e->waitTimeoutMs = timeoutMs ? timeoutMs : kDefaultWaitTimeoutMs;
    pthread_mutex_unlock(&e->lock);
}

void ave_emitter_close(AVEEmitter *e)
{
    if (!e)
        return;
    const pthread_t self = pthread_self();
    pthread_mutex_lock(&e->lock);
    e->closed = true;
    e->tileSession = NULL;
    e->frameSession = NULL;
    pthread_cond_broadcast(&e->cond);
    while (e->draining && !pthread_equal(e->drainer, self))
        pthread_cond_wait(&e->cond, &e->lock);
    pthread_mutex_unlock(&e->lock);
}

void ave_emitter_destroy(AVEEmitter *e)
{
    if (!e)
        return;
    ave_emitter_close(e);
    dropUnlocked(e);
}

dispatch_queue_t ave_emitter_queue(const AVEEmitter *e)
{
    return e->queue;
}

void ave_emitter_completed(void *emitter, uint32_t fence, int result, uint32_t error_status,
                           uint32_t ucode_error_status, uint32_t total_bit_count)
{
    AVEEmitter *e = emitter;
    const AVEJobStatus status = {result, error_status, ucode_error_status, total_bit_count};
    bool matched = false;
    pthread_mutex_lock(&e->lock);
    for (PendingItem *t = e->head; t; t = t->next) {
        if (t->slotIndex >= 0 && t->fence == fence && !t->done) {
            t->done = true;
            t->jobStatus = status;
            matched = true;
            break;
        }
    }
    if (!matched)
        recordCompletedLocked(e, fence, status);
    pthread_cond_broadcast(&e->cond);
    if (matched && !e->recoveryNeeded) {
        drainItemsLocked(e);
        return;
    }
    pthread_mutex_unlock(&e->lock);
}

bool ave_emitter_await(AVEEmitter *e, uint32_t fence, uint32_t auxHandle, const uint8_t *auxVA, uint32_t bitsHandle,
                       uint32_t bitsLimit, AVEJobStatus *out)
{
    pthread_mutex_lock(&e->lock);
    CompletedJob *found = NULL;
    while (!(found = findCompletedLocked(e, fence)) && !e->closed) {
        if (waitCondTimedLocked(e) == ETIMEDOUT && e->client) {
            NVENCClient *client = e->client;
            pthread_mutex_unlock(&e->lock);
            AVEJobStatus settled = {0};
            settleFenceUnlocked(client, fence, auxHandle, auxVA, bitsHandle, bitsLimit, &settled);
            pthread_mutex_lock(&e->lock);
            if ((found = findCompletedLocked(e, fence)))
                break;
            *out = settled;
            pthread_mutex_unlock(&e->lock);
            return !e->closed;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&e->lock);
        return false;
    }
    *out = found->status;
    found->valid = false;
    pthread_mutex_unlock(&e->lock);
    return true;
}

static bool configureCommon(AVEEmitter *e, CMVideoFormatDescriptionRef format, const AVETileSlot *slots,
                            uint32_t slotCount, uint32_t bitstreamBytes, bool frameMode,
                            VTTileEncoderSession tileSession, VTVideoEncoderSession frameSession,
                            AVETileStats tileStats, AVEFrameStats frameStats, void *statsContext)
{
    if (!e || !slotCount || slotCount > AVE_TILE_SLOTS)
        return false;
    const size_t cap = (size_t)bitstreamBytes + 4096;
    uint8_t *avcc = malloc(cap);
    if (!avcc)
        return false;
    pthread_mutex_lock(&e->lock);
    free(e->avcc);
    e->avcc = avcc;
    e->avccCap = cap;
    e->frameMode = frameMode;
    e->recoveryNeeded = false;
    e->tileSession = tileSession;
    e->frameSession = frameSession;
    if (format)
        CFRetain(format);
    if (e->format)
        CFRelease(e->format);
    e->format = format;
    memcpy(e->slots, slots, slotCount * sizeof(slots[0]));
    memset(e->slotBusy, 0, sizeof(e->slotBusy));
    e->slotCount = slotCount;
    e->bitstreamBytes = bitstreamBytes;
    e->tileStats = tileStats;
    e->frameStats = frameStats;
    e->statsContext = statsContext;
    pthread_mutex_unlock(&e->lock);
    return true;
}

bool ave_emitter_configure_tiles(AVEEmitter *e, VTTileEncoderSession session, CMVideoFormatDescriptionRef format,
                                 const AVETileSlot *slots, uint32_t slotCount, uint32_t bitstreamBytes,
                                 AVETileStats stats, void *statsContext)
{
    return configureCommon(e, format, slots, slotCount, bitstreamBytes, false, session, NULL, stats, NULL,
                           statsContext);
}

bool ave_emitter_configure_frames(AVEEmitter *e, VTVideoEncoderSession session, CMVideoFormatDescriptionRef format,
                                  const AVETileSlot *slots, uint32_t slotCount, uint32_t bitstreamBytes,
                                  AVEFrameStats stats, void *statsContext)
{
    return configureCommon(e, format, slots, slotCount, bitstreamBytes, true, NULL, session, NULL, stats, statsContext);
}

static int acquireSlot(AVEEmitter *e, bool checkRecovery)
{
    const pthread_t self = pthread_self();
    pthread_mutex_lock(&e->lock);
    for (;;) {
        if (e->closed) {
            pthread_mutex_unlock(&e->lock);
            return -1;
        }
        if (checkRecovery && e->recoveryNeeded) {
            pthread_mutex_unlock(&e->lock);
            return AVE_SLOT_RECOVERY;
        }
        for (uint32_t i = 0; i < e->slotCount; i++) {
            if (!e->slotBusy[i]) {
                e->slotBusy[i] = true;
                pthread_mutex_unlock(&e->lock);
                return (int)i;
            }
        }
        if (e->head && e->head->done && !e->recoveryNeeded && (!e->draining || pthread_equal(e->drainer, self))) {
            drainItemsLocked(e);
            pthread_mutex_lock(&e->lock);
            continue;
        }
        if (waitCondTimedLocked(e) == ETIMEDOUT)
            (void)settleFirstPendingLocked(e);
    }
}

static void releaseSlot(AVEEmitter *e, int slotIndex)
{
    if (!e || slotIndex < 0)
        return;
    pthread_mutex_lock(&e->lock);
    if ((uint32_t)slotIndex < e->slotCount)
        e->slotBusy[slotIndex] = false;
    pthread_cond_broadcast(&e->cond);
    pthread_mutex_unlock(&e->lock);
}

int ave_emitter_acquire_tile_slot(AVEEmitter *e)
{
    return acquireSlot(e, false);
}

void ave_emitter_release_tile_slot(AVEEmitter *e, int slotIndex)
{
    releaseSlot(e, slotIndex);
}

int ave_emitter_acquire_frame_slot(AVEEmitter *e)
{
    return acquireSlot(e, true);
}

void ave_emitter_release_frame_slot(AVEEmitter *e, int slotIndex)
{
    releaseSlot(e, slotIndex);
}

static void enqueueItemLocked(AVEEmitter *e, PendingItem *t)
{
    t->done = t->slotIndex < 0;
    t->sequence = ++e->pushed;
    if (!t->done) {
        CompletedJob *early = findCompletedLocked(e, t->fence);
        if (early) {
            t->done = true;
            t->jobStatus = early->status;
            early->valid = false;
        }
    }
    if (e->tail)
        e->tail->next = t;
    else
        e->head = t;
    e->tail = t;
    if (!e->recoveryNeeded && e->head->done) {
        drainItemsLocked(e);
        return;
    }
    pthread_mutex_unlock(&e->lock);
}

void ave_emitter_push_tile(AVEEmitter *e, VTEncoderTile tile, CVPixelBufferRef source, int slotIndex, uint32_t fence,
                           uint64_t began, uint64_t copied, OSStatus immediateError)
{
    pthread_mutex_lock(&e->lock);
    PendingItem *t = e->closed ? NULL : allocItemLocked(e);
    if (!t) {
        if (slotIndex >= 0 && (uint32_t)slotIndex < e->slotCount) {
            e->slotBusy[slotIndex] = false;
            pthread_cond_broadcast(&e->cond);
        }
        pthread_mutex_unlock(&e->lock);
        if (source)
            CVPixelBufferRelease(source);
        return;
    }
    t->tile = tile;
    t->source = source;
    t->began = began;
    t->copied = copied;
    t->fence = fence;
    t->slotIndex = slotIndex;
    t->immediateError = immediateError;
    enqueueItemLocked(e, t);
}

void ave_emitter_push_frame(AVEEmitter *e, const AVEFrameWork *work)
{
    pthread_mutex_lock(&e->lock);
    PendingItem *t = e->closed ? NULL : allocItemLocked(e);
    if (!t) {
        if (work->slotIndex >= 0 && (uint32_t)work->slotIndex < e->slotCount) {
            e->slotBusy[work->slotIndex] = false;
            pthread_cond_broadcast(&e->cond);
        }
        pthread_mutex_unlock(&e->lock);
        if (work->source)
            CVPixelBufferRelease(work->source);
        return;
    }
    t->frame = work->frame;
    t->source = work->source;
    t->pts = work->pts;
    t->duration = work->duration;
    t->began = work->began;
    t->copied = work->copied;
    t->fence = work->fence;
    t->slotIndex = work->slotIndex;
    t->immediateError = work->immediateError;
    t->key = work->key;
    t->reference = work->reference;
    t->depended = work->depended;
    t->forceKey = work->forceKey;
    t->hadSubmitError = work->hadSubmitError;
    t->preState = work->preState;
    enqueueItemLocked(e, t);
}

void ave_emitter_flush_tiles(AVEEmitter *e)
{
    if (!e)
        return;
    const pthread_t self = pthread_self();
    pthread_mutex_lock(&e->lock);
    const uint64_t target = e->pushed;
    while (!e->closed && e->emittedThrough < target) {
        if (e->head && e->head->done && (!e->draining || pthread_equal(e->drainer, self))) {
            drainItemsLocked(e);
            pthread_mutex_lock(&e->lock);
            continue;
        }
        if (waitCondTimedLocked(e) == ETIMEDOUT)
            (void)settleFirstPendingLocked(e);
    }
    pthread_mutex_unlock(&e->lock);
}

bool ave_emitter_flush_frames(AVEEmitter *e)
{
    if (!e)
        return false;
    const pthread_t self = pthread_self();
    pthread_mutex_lock(&e->lock);
    const uint64_t target = e->pushed;
    while (!e->closed && !e->recoveryNeeded && e->emittedThrough < target) {
        if (e->head && e->head->done && (!e->draining || pthread_equal(e->drainer, self))) {
            drainItemsLocked(e);
            pthread_mutex_lock(&e->lock);
            continue;
        }
        if (waitCondTimedLocked(e) == ETIMEDOUT)
            (void)settleFirstPendingLocked(e);
    }
    const bool needsRecovery = !e->closed && e->recoveryNeeded;
    pthread_mutex_unlock(&e->lock);
    return needsRecovery;
}

uint32_t ave_emitter_take_recovery_frames(AVEEmitter *e, AVEFrameWork **out)
{
    *out = NULL;
    if (!e)
        return 0;
    pthread_mutex_lock(&e->lock);
    while (!e->closed && (e->draining || !allItemsDoneLocked(e))) {
        if (waitCondTimedLocked(e) == ETIMEDOUT && !e->draining)
            (void)settleFirstPendingLocked(e);
    }
    if (e->closed) {
        pthread_mutex_unlock(&e->lock);
        return 0;
    }
    uint32_t count = 0;
    for (const PendingItem *t = e->head; t; t = t->next)
        count++;
    AVEFrameWork *items = count ? calloc(count, sizeof(*items)) : NULL;
    uint32_t taken = 0;
    while (e->head) {
        PendingItem *t = e->head;
        e->head = t->next;
        if (items) {
            items[taken++] = (AVEFrameWork){
                .frame = t->frame,
                .source = t->source,
                .pts = t->pts,
                .duration = t->duration,
                .began = t->began,
                .copied = t->copied,
                .fence = t->fence,
                .slotIndex = t->slotIndex,
                .immediateError = t->immediateError,
                .key = t->key,
                .reference = t->reference,
                .depended = t->depended,
                .forceKey = t->forceKey,
                .hadSubmitError = t->hadSubmitError,
                .preState = t->preState,
                .jobStatus = t->jobStatus,
            };
            t->source = NULL;
        } else if (t->source) {
            CVPixelBufferRelease(t->source);
            t->source = NULL;
        }
        freeItemLocked(e, t);
    }
    e->tail = NULL;
    memset(e->slotBusy, 0, sizeof(e->slotBusy));
    e->recoveryNeeded = false;
    e->emittedThrough = e->pushed;
    pthread_cond_broadcast(&e->cond);
    pthread_mutex_unlock(&e->lock);
    *out = items;
    return taken;
}
