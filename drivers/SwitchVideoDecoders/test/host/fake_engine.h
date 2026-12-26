// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraNVDEC's job queue for the decoders' host tests, with NVDEC as slow as it may be: a job ends only when the next
// Submit needs its place in the full queue (TegraNVDECABI.h, Queue room), or when the decoder waits for it. Counted:
// the decoder's waits, and every range a Submit hands over as written by the CPU (its clean ranges) in a buffer a
// queued job still uses, which the kernel would sleep on before queueing the job.
#ifndef FAKE_ENGINE_H
#define FAKE_ENGINE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../../TegraNVDEC/TegraNVDECABI.h"
#include "../../../TegraNVDEC/TegraNVDECCheck.h"

enum {
    FAKE_ENGINE_DEPTH = 8,  // SwitchNVDECQueue::kSlots
    FAKE_ENGINE_HANDLES = 65,
};

typedef struct {
    uint32_t submitted, completed;
    uint32_t user[FAKE_ENGINE_HANDLES];  // the newest job naming the buffer
    unsigned waits, busyWrites;
    uint8_t *va[FAKE_ENGINE_HANDLES];
    uint64_t size[FAKE_ENGINE_HANDLES];
    unsigned recycled, allocs, allocLimit;
} FakeEngine;

static inline bool fake_engine_pending(const FakeEngine *e, uint32_t fence)
{
    return (int32_t)(fence - e->completed) > 0;
}

static inline void fake_engine_allocated(FakeEngine *e, uint32_t handle)
{
    if (handle < FAKE_ENGINE_HANDLES)
        e->user[handle] = 0;
}

static inline int fake_engine_alloc_cb(void *ctx, uint64_t size, uint32_t *handle, void **va)
{
    FakeEngine *e = ctx;
    if (e->allocLimit && e->allocs >= e->allocLimit)
        return -1;
    for (uint32_t h = 1; h < FAKE_ENGINE_HANDLES; h++) {
        if (e->va[h])
            continue;
        if (!(e->va[h] = calloc(1, size)))
            return -1;
        e->size[h] = size;
        fake_engine_allocated(e, h);
        *handle = h;
        *va = e->va[h];
        e->allocs++;
        return 0;
    }
    return -1;
}

static inline int fake_engine_recycle_cb(void *ctx, uint32_t handle, uint64_t bytes, void **address)
{
    FakeEngine *e = ctx;
    if (!handle || handle >= FAKE_ENGINE_HANDLES || !e->va[handle] || bytes != e->size[handle])
        return -1;
    void *next = calloc(1, bytes);
    if (!next)
        return -1;
    free(e->va[handle]);
    e->va[handle] = next;
    *address = next;
    ++e->recycled;
    return 0;
}

static inline void fake_engine_free_cb(void *ctx, uint32_t handle)
{
    FakeEngine *e = ctx;
    free(e->va[handle]);
    e->va[handle] = NULL;
    e->size[handle] = 0;
}

static inline const char *fake_engine_check(const FakeEngine *e, const TegraNVDECSubmit *s, uint64_t *avail)
{
    uint64_t local[TEGRA_NVDEC_MAX_ENTRIES];
    uint64_t *room = avail ? avail : local;
    memset(room, 0, sizeof(uint64_t) * TEGRA_NVDEC_MAX_ENTRIES);
    for (uint32_t i = 0; i < s->entry_count; i++) {
        const TegraNVDECEntry *en = &s->entries[i];
        if (en->kind != TEGRA_NVDEC_ENTRY_RELOC)
            continue;
        if (en->value >= FAKE_ENGINE_HANDLES || !e->va[en->value] || en->offset > e->size[en->value])
            return "relocation outside a buffer";
        room[i] = e->size[en->value] - en->offset;
    }
    return tegra_nvdec_check(s, room);
}

static inline uint32_t fake_engine_submit(FakeEngine *e, const TegraNVDECSubmit *s)
{
    for (uint32_t i = 0; i < s->clean_count; i++) {
        const uint32_t h = s->clean[i].handle;
        if (h < FAKE_ENGINE_HANDLES && e->user[h] && fake_engine_pending(e, e->user[h]))
            e->busyWrites++;
    }
    if (e->submitted - e->completed >= FAKE_ENGINE_DEPTH)
        e->completed = e->submitted - FAKE_ENGINE_DEPTH + 1;
    const uint32_t fence = ++e->submitted;
    for (uint32_t i = 0; i < s->entry_count; i++)
        if (s->entries[i].kind == TEGRA_NVDEC_ENTRY_RELOC && s->entries[i].value < FAKE_ENGINE_HANDLES)
            e->user[s->entries[i].value] = fence;
    return fence;
}

static inline void fake_engine_wait(FakeEngine *e, uint32_t fence)
{
    e->waits++;
    if (fake_engine_pending(e, fence))
        e->completed = fence;
}

static inline int fake_engine_wait_cb(void *ctx, const TegraNVDECWait *w)
{
    fake_engine_wait(ctx, w->fence);
    return 0;
}

static inline uint32_t fake_submit_reloc(const TegraNVDECSubmit *s, uint16_t method, uint32_t *offset)
{
    for (uint32_t i = 0; i < s->entry_count; i++) {
        if (s->entries[i].method == method && s->entries[i].kind == TEGRA_NVDEC_ENTRY_RELOC) {
            if (offset)
                *offset = s->entries[i].offset;
            return s->entries[i].value;
        }
    }
    return 0;
}

static inline uint32_t fake_submit_value(const TegraNVDECSubmit *s, uint16_t method)
{
    for (uint32_t i = 0; i < s->entry_count; i++)
        if (s->entries[i].method == method && s->entries[i].kind == TEGRA_NVDEC_ENTRY_VALUE)
            return s->entries[i].value;
    return UINT32_MAX;
}

static inline uint32_t fake_submit_slot(const TegraNVDECSubmit *s, int i)
{
    return fake_submit_reloc(s, (uint16_t)(NVC5B0_SET_PICTURE_LUMA_OFFSET0 + 4 * i), NULL);
}

static inline int fake_submit_entry(const TegraNVDECSubmit *s, uint16_t method)
{
    for (uint32_t i = 0; i < s->entry_count; i++)
        if (s->entries[i].method == method)
            return (int)i;
    return -1;
}

#endif
