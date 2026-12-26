// SPDX-License-Identifier: BSD-2-Clause-Patent
// Async completion waiter and ordered HEVC tile pipeline for AVE. Driven by NVENCListener's serial completion queue
// (Mach notification port or single-Wait fallback); never holds Encoder::lock across waits or VideoToolbox callbacks.
#ifndef AVE_EMITTER_H
#define AVE_EMITTER_H
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <stdint.h>
#include "VTEncoderSPI.h"

enum {
    AVE_TILE_SLOTS = 4,
    AVE_SLOT_RECOVERY = -2,
};

typedef struct AVEEmitter AVEEmitter;
typedef struct NVENCClient NVENCClient;

typedef struct {
    int result;
    uint32_t error_status;
    uint32_t ucode_error_status;
    uint32_t total_bit_count;
} AVEJobStatus;

typedef struct {
    uint32_t inputHandle, bitstreamHandle, auxHandle;
    uint8_t *inputVA, *bitstreamVA, *auxVA;
} AVETileSlot;

typedef struct {
    uint32_t reconHandle, refHandle;
    uint32_t frameNum, idrPicId, pocCount, sinceKey;
    CMTime lastKeyTime;
    bool haveRef, keyPending;
} AVEFrameState;

typedef struct {
    VTVideoEncoderFrame frame;
    CVPixelBufferRef source;
    CMTime pts, duration;
    uint64_t began, copied;
    uint32_t fence;
    int slotIndex;  // -1: no NVENC job (immediate error)
    OSStatus immediateError;
    bool key, reference, depended, forceKey, hadSubmitError;
    AVEFrameState preState;
    AVEJobStatus jobStatus;
} AVEFrameWork;

typedef void (*AVETileStats)(void *context, OSStatus status, size_t bytes, uint64_t copyTicks, uint64_t encodeTicks);
typedef void (*AVEFrameStats)(void *context, OSStatus status, bool key, size_t bytes, uint64_t copyTicks,
                              uint64_t encodeTicks);

AVEEmitter *ave_emitter_create(NVENCClient *client);
void ave_emitter_set_wait_timeout_ms(AVEEmitter *emitter, uint32_t timeoutMs);
void ave_emitter_close(AVEEmitter *emitter);
void ave_emitter_destroy(AVEEmitter *emitter);
dispatch_queue_t ave_emitter_queue(const AVEEmitter *emitter);

void ave_emitter_completed(void *emitter, uint32_t fence, int result, uint32_t error_status,
                           uint32_t ucode_error_status, uint32_t total_bit_count);
bool ave_emitter_await(AVEEmitter *emitter, uint32_t fence, uint32_t auxHandle, const uint8_t *auxVA,
                       uint32_t bitsHandle, uint32_t bitsLimit, AVEJobStatus *out);

bool ave_emitter_configure_tiles(AVEEmitter *emitter, VTTileEncoderSession session, CMVideoFormatDescriptionRef format,
                                 const AVETileSlot *slots, uint32_t slotCount, uint32_t bitstreamBytes,
                                 AVETileStats stats, void *statsContext);
int ave_emitter_acquire_tile_slot(AVEEmitter *emitter);
void ave_emitter_release_tile_slot(AVEEmitter *emitter, int slotIndex);
void ave_emitter_push_tile(AVEEmitter *emitter, VTEncoderTile tile, CVPixelBufferRef source, int slotIndex,
                           uint32_t fence, uint64_t began, uint64_t copied, OSStatus immediateError);
void ave_emitter_flush_tiles(AVEEmitter *emitter);

bool ave_emitter_configure_frames(AVEEmitter *emitter, VTVideoEncoderSession session,
                                  CMVideoFormatDescriptionRef format, const AVETileSlot *slots, uint32_t slotCount,
                                  uint32_t bitstreamBytes, AVEFrameStats stats, void *statsContext);
int ave_emitter_acquire_frame_slot(AVEEmitter *emitter);
void ave_emitter_release_frame_slot(AVEEmitter *emitter, int slotIndex);
void ave_emitter_push_frame(AVEEmitter *emitter, const AVEFrameWork *work);
bool ave_emitter_flush_frames(AVEEmitter *emitter);
uint32_t ave_emitter_take_recovery_frames(AVEEmitter *emitter, AVEFrameWork **out);

#endif
