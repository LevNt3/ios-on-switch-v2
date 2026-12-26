// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_DECMPFS_CODEC_H
#define SWITCH_DECMPFS_CODEC_H

#include <switch/decmpfs_native.h>

#ifdef KERNEL
#include <kern/kalloc.h>
#include <libkern/zlib.h>
#else
#include <stdlib.h>
#include <zlib.h>
#endif

#if defined(SWITCH_DECMPFS_HAS_LZFSE) && SWITCH_DECMPFS_HAS_LZFSE
#if defined(SWITCH_DECMPFS_LZFSE_EXTERN) && SWITCH_DECMPFS_LZFSE_EXTERN
extern size_t switch_lzfse_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size,
                                         void *scratch, size_t scratch_size);
extern size_t switch_lzvn_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size);
#else
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
#include "lzfse_internal.h"
#include "lzvn_decode_base.h"
#pragma clang diagnostic pop
_Static_assert(sizeof(lzfse_decoder_state) <= SWITCH_DECMPFS_SCRATCH_BYTES,
               "lzfse_decoder_state exceeds decmpfs scratch slot");
#endif
#endif

#define SWITCH_DECMPFS_POOL_SLOTS     8u
#define SWITCH_DECMPFS_CHUNK_IN_BYTES (68u * 1024u)
#define SWITCH_DECMPFS_ZALLOC_SLOTS   4u

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
static uint64_t g_decmpfs_chunks_zlib;
static uint64_t g_decmpfs_chunks_lzvn;
static uint64_t g_decmpfs_chunks_lzfse;
static uint64_t g_decmpfs_chunks_raw;
#ifdef KERNEL
static uint64_t g_decmpfs_parallel_batches;
#endif
#define SWITCH_DECMPFS_STAT_INC(v) __atomic_fetch_add(&(v), 1ULL, __ATOMIC_RELAXED)
#else
#define SWITCH_DECMPFS_STAT_INC(v) ((void)0)
#endif

struct switch_decmpfs_zalloc_ent {
    uint32_t off;
    uint32_t len;
};

struct switch_decmpfs_slot {
    uint8_t codec_scratch[SWITCH_DECMPFS_SCRATCH_BYTES] __attribute__((aligned(16)));
    uint8_t chunk_out[SWITCH_DECMPFS_CHUNK_SIZE];
    uint8_t chunk_in[SWITCH_DECMPFS_CHUNK_IN_BYTES];
    z_stream zstrm;
    struct switch_decmpfs_zalloc_ent zallocs[SWITCH_DECMPFS_ZALLOC_SLOTS];
    bool zstrm_ready;
    int pool_idx;
};

static struct switch_decmpfs_slot *g_pool_slots[SWITCH_DECMPFS_POOL_SLOTS];
static uint32_t g_pool_busy;

static inline void *switch_decmpfs_alloc(size_t bytes)
{
#ifdef KERNEL
    return kalloc_data(bytes, Z_WAITOK | Z_ZERO);
#else
    return calloc(1u, bytes);
#endif
}

static inline void switch_decmpfs_free(void *ptr, size_t bytes)
{
    if (ptr == NULL) {
        return;
    }
#ifdef KERNEL
    kfree_data(ptr, bytes);
#else
    (void)bytes;
    free(ptr);
#endif
}

static inline struct switch_decmpfs_slot *switch_decmpfs_slot_acquire(void)
{
    for (;;) {
        uint32_t mask = __atomic_load_n(&g_pool_busy, __ATOMIC_ACQUIRE);
        uint32_t avail = (~mask) & ((1u << SWITCH_DECMPFS_POOL_SLOTS) - 1u);
        if (avail == 0u) {
            break;
        }
        uint32_t idx = (uint32_t)__builtin_ctz(avail);
        uint32_t bit = 1u << idx;
        if (!__atomic_compare_exchange_n(&g_pool_busy, &mask, mask | bit, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            continue;
        }
        struct switch_decmpfs_slot *slot = g_pool_slots[idx];
        if (slot == NULL) {
            slot = (struct switch_decmpfs_slot *)switch_decmpfs_alloc(sizeof(*slot));
            if (slot == NULL) {
                __atomic_fetch_and(&g_pool_busy, ~bit, __ATOMIC_RELEASE);
                return NULL;
            }
            slot->pool_idx = (int)idx;
            g_pool_slots[idx] = slot;
        }
        return slot;
    }
    struct switch_decmpfs_slot *transient = (struct switch_decmpfs_slot *)switch_decmpfs_alloc(sizeof(*transient));
    if (transient != NULL) {
        transient->pool_idx = -1;
    }
    return transient;
}

static inline void switch_decmpfs_slot_release(struct switch_decmpfs_slot *slot)
{
    if (slot == NULL) {
        return;
    }
    if (slot->pool_idx < 0) {
        if (slot->zstrm_ready) {
            (void)inflateEnd(&slot->zstrm);
        }
        switch_decmpfs_free(slot, sizeof(*slot));
        return;
    }
    __atomic_fetch_and(&g_pool_busy, ~(1u << (uint32_t)slot->pool_idx), __ATOMIC_RELEASE);
}

static inline bool switch_decmpfs_zalloc_fits(const struct switch_decmpfs_slot *slot, uint32_t off, uint32_t len)
{
    if (off > SWITCH_DECMPFS_SCRATCH_BYTES || len > SWITCH_DECMPFS_SCRATCH_BYTES - off) {
        return false;
    }
    uint32_t end = off + len;
    for (uint32_t i = 0u; i < SWITCH_DECMPFS_ZALLOC_SLOTS; i++) {
        uint32_t elen = slot->zallocs[i].len;
        if (elen != 0u && off < slot->zallocs[i].off + elen && end > slot->zallocs[i].off) {
            return false;
        }
    }
    return true;
}

static voidpf switch_decmpfs_zalloc(voidpf opaque, uInt items, uInt size)
{
    struct switch_decmpfs_slot *slot = (struct switch_decmpfs_slot *)opaque;
    uint64_t raw = (uint64_t)items * (uint64_t)size;
    if (slot == NULL || raw == 0ULL || raw > (uint64_t)SWITCH_DECMPFS_SCRATCH_BYTES) {
        return Z_NULL;
    }
    uint32_t need = (uint32_t)((raw + 15ULL) & ~15ULL);
    uint32_t free_idx = SWITCH_DECMPFS_ZALLOC_SLOTS;
    uint32_t best = switch_decmpfs_zalloc_fits(slot, 0u, need) ? 0u : UINT32_MAX;
    for (uint32_t i = 0u; i < SWITCH_DECMPFS_ZALLOC_SLOTS; i++) {
        if (slot->zallocs[i].len == 0u) {
            free_idx = free_idx == SWITCH_DECMPFS_ZALLOC_SLOTS ? i : free_idx;
            continue;
        }
        uint32_t cand = slot->zallocs[i].off + slot->zallocs[i].len;
        if (cand < best && switch_decmpfs_zalloc_fits(slot, cand, need)) {
            best = cand;
        }
    }
    if (free_idx == SWITCH_DECMPFS_ZALLOC_SLOTS || best == UINT32_MAX) {
        return Z_NULL;
    }
    slot->zallocs[free_idx] = (struct switch_decmpfs_zalloc_ent){best, need};
    memset(slot->codec_scratch + best, 0, need);
    return slot->codec_scratch + best;
}

static void switch_decmpfs_zfree(voidpf opaque, voidpf address)
{
    struct switch_decmpfs_slot *slot = (struct switch_decmpfs_slot *)opaque;
    if (slot == NULL || address == Z_NULL) {
        return;
    }
    for (uint32_t i = 0u; i < SWITCH_DECMPFS_ZALLOC_SLOTS; i++) {
        if (slot->zallocs[i].len != 0u && slot->codec_scratch + slot->zallocs[i].off == address) {
            slot->zallocs[i].len = 0u;
            return;
        }
    }
}

static inline int switch_decmpfs_zlib_prepare(struct switch_decmpfs_slot *slot)
{
    if (slot->zstrm_ready) {
        if (inflateReset(&slot->zstrm) == Z_OK) {
            return 0;
        }
        (void)inflateEnd(&slot->zstrm);
        slot->zstrm_ready = false;
    }
    memset(slot->zallocs, 0, sizeof(slot->zallocs));
    memset(&slot->zstrm, 0, sizeof(slot->zstrm));
    slot->zstrm.zalloc = switch_decmpfs_zalloc;
    slot->zstrm.zfree = switch_decmpfs_zfree;
    slot->zstrm.opaque = slot;
    if (inflateInit2(&slot->zstrm, 15) != Z_OK) {
        return EIO;
    }
    slot->zstrm_ready = true;
    return 0;
}

static inline int switch_decmpfs_zlib_inflate_exact(struct switch_decmpfs_slot *slot, const uint8_t *src,
                                                    size_t src_len, uint8_t *dst, size_t expected_len)
{
    if (src_len > (size_t)UINT32_MAX || expected_len > (size_t)UINT32_MAX) {
        return EINVAL;
    }
    int err = switch_decmpfs_zlib_prepare(slot);
    if (err != 0) {
        return err;
    }
    slot->zstrm.next_in = (Bytef *)(uintptr_t)src;
    slot->zstrm.avail_in = (uInt)src_len;
    slot->zstrm.next_out = dst;
    slot->zstrm.avail_out = (uInt)expected_len;
    int zr = inflate(&slot->zstrm, Z_FINISH);
    return (zr == Z_STREAM_END && slot->zstrm.total_out == (uLong)expected_len) ? 0 : EIO;
}

static inline int switch_decmpfs_zlib_emit_window(const struct switch_decmpfs_xattr_req *req, uint64_t pos,
                                                  const uint8_t *buf, size_t got, size_t want, size_t *copied)
{
    if (pos > req->uncompressed_size || (uint64_t)got > req->uncompressed_size - pos) {
        return EIO;
    }
    uint64_t req_end = req->offset + (uint64_t)want;
    uint64_t ov_lo = pos > req->offset ? pos : req->offset;
    uint64_t ov_hi = pos + (uint64_t)got < req_end ? pos + (uint64_t)got : req_end;
    if (ov_lo >= ov_hi) {
        return 0;
    }
    size_t take = (size_t)(ov_hi - ov_lo);
    int err = switch_decmpfs_scatter_vecs(req->vec, req->nvec, (size_t)(ov_lo - req->offset),
                                          buf + (size_t)(ov_lo - pos), take);
    if (err == 0) {
        *copied += take;
    }
    return err;
}

static inline int switch_decmpfs_zlib_inflate_slice(struct switch_decmpfs_slot *slot,
                                                    const struct switch_decmpfs_xattr_req *req, size_t want)
{
    if (req->payload_len > (size_t)UINT32_MAX) {
        return EINVAL;
    }
    int err = switch_decmpfs_zlib_prepare(slot);
    if (err != 0) {
        return err;
    }
    slot->zstrm.next_in = (Bytef *)(uintptr_t)req->payload;
    slot->zstrm.avail_in = (uInt)req->payload_len;
    uint64_t pos = 0ULL;
    size_t copied = 0u;
    uint64_t req_end = req->offset + (uint64_t)want;
    for (;;) {
        slot->zstrm.next_out = slot->chunk_out;
        slot->zstrm.avail_out = SWITCH_DECMPFS_CHUNK_SIZE;
        int zr = inflate(&slot->zstrm, Z_NO_FLUSH);
        if (zr != Z_OK && zr != Z_STREAM_END) {
            return EIO;
        }
        size_t got = (size_t)(SWITCH_DECMPFS_CHUNK_SIZE - slot->zstrm.avail_out);
        if (got > 0u) {
            err = switch_decmpfs_zlib_emit_window(req, pos, slot->chunk_out, got, want, &copied);
            if (err != 0) {
                return err;
            }
            pos += (uint64_t)got;
        }
        if (zr == Z_STREAM_END) {
            return (pos == req->uncompressed_size && copied == want) ? 0 : EIO;
        }
        if (copied == want && req_end < req->uncompressed_size) {
            return 0;
        }
        if (got == 0u && slot->zstrm.avail_in == 0u) {
            return EIO;
        }
    }
}

#if defined(SWITCH_DECMPFS_HAS_LZFSE) && SWITCH_DECMPFS_HAS_LZFSE
static inline size_t switch_decmpfs_builtin_lzfse(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size,
                                                  void *scratch, size_t scratch_size)
{
#if defined(SWITCH_DECMPFS_LZFSE_EXTERN) && SWITCH_DECMPFS_LZFSE_EXTERN
    return switch_lzfse_kernel_decode(dst, dst_size, src, src_size, scratch, scratch_size);
#else
    if (scratch == NULL || scratch_size < sizeof(lzfse_decoder_state)) {
        return 0u;
    }
    lzfse_decoder_state *s = (lzfse_decoder_state *)scratch;
    memset(s, 0, sizeof(*s));
    s->src = src;
    s->src_begin = src;
    s->src_end = src + src_size;
    s->dst = dst;
    s->dst_begin = dst;
    s->dst_end = dst + dst_size;
    int ret = lzfse_decode(s);
    if (ret == LZFSE_STATUS_OK) {
        return (size_t)(s->dst - dst);
    }
    if (ret == LZFSE_STATUS_DST_FULL && s->dst == s->dst_end && s->src_end - s->src >= 4 &&
        switch_decmpfs_le32(s->src) == SWITCH_DECMPFS_LZFSE_MAGIC_EOS) {
        return dst_size;
    }
    return 0u;
#endif
}

static inline size_t switch_decmpfs_builtin_lzvn(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
#if defined(SWITCH_DECMPFS_LZFSE_EXTERN) && SWITCH_DECMPFS_LZFSE_EXTERN
    return switch_lzvn_kernel_decode(dst, dst_size, src, src_size);
#else
    lzvn_decoder_state dstate;
    memset(&dstate, 0, sizeof(dstate));
    dstate.src = src;
    dstate.src_end = src + src_size;
    dstate.dst = dst;
    dstate.dst_begin = dst;
    dstate.dst_end = dst + dst_size;
    lzvn_decode(&dstate);
    if (dstate.end_of_stream == 0 &&
        (dstate.dst != dstate.dst_end || dstate.src >= dstate.src_end || *dstate.src != 0x06u)) {
        return 0u;
    }
    return (size_t)(dstate.dst - dst);
#endif
}
#endif

static inline int switch_decmpfs_decode_lzvn(const uint8_t *src, size_t src_len, uint8_t *dst, size_t expected_len,
                                             const struct switch_decmpfs_codecs *codecs)
{
    size_t (*fn)(uint8_t *, size_t, const uint8_t *, size_t) = codecs != NULL ? codecs->lzvn_decode : NULL;
#if defined(SWITCH_DECMPFS_HAS_LZFSE) && SWITCH_DECMPFS_HAS_LZFSE
    fn = fn != NULL ? fn : switch_decmpfs_builtin_lzvn;
#endif
    if (fn == NULL) {
        return ENOTSUP;
    }
    SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_lzvn);
    return fn(dst, expected_len, src, src_len) == expected_len ? 0 : EIO;
}

static inline int switch_decmpfs_decode_lzfse(struct switch_decmpfs_slot *slot, const uint8_t *src, size_t src_len,
                                              uint8_t *dst, size_t expected_len,
                                              const struct switch_decmpfs_codecs *codecs)
{
    if (src_len < 4u || !switch_decmpfs_is_lzfse_magic(switch_decmpfs_le32(src))) {
        return EINVAL;
    }
    size_t (*fn)(uint8_t *, size_t, const uint8_t *, size_t, void *, size_t) =
        codecs != NULL ? codecs->lzfse_decode : NULL;
#if defined(SWITCH_DECMPFS_HAS_LZFSE) && SWITCH_DECMPFS_HAS_LZFSE
    fn = fn != NULL ? fn : switch_decmpfs_builtin_lzfse;
#endif
    if (fn == NULL) {
        return ENOTSUP;
    }
    /* codec_scratch is shared with the zlib arena; force inflateInit2 on the next zlib call. */
    slot->zstrm_ready = false;
    SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_lzfse);
    return fn(dst, expected_len, src, src_len, slot->codec_scratch, sizeof(slot->codec_scratch)) == expected_len ? 0
                                                                                                                 : EIO;
}

static inline int switch_decmpfs_decode_with_slot(struct switch_decmpfs_slot *slot, uint32_t type, const uint8_t *src,
                                                  size_t src_len, uint8_t *dst, size_t expected_len,
                                                  const struct switch_decmpfs_codecs *codecs)
{
    if (expected_len == 0u) {
        return 0;
    }
    if (src == NULL || dst == NULL || src_len == 0u) {
        return EINVAL;
    }
    if (switch_decmpfs_is_raw_prefix(type, src[0])) {
        if (src_len - 1u != expected_len) {
            return EINVAL;
        }
        memcpy(dst, src + 1u, expected_len);
        SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_raw);
        return 0;
    }
    if (type == SWITCH_DECMPFS_TYPE_ZLIB_XATTR || type == SWITCH_DECMPFS_TYPE_ZLIB_RSRC) {
        SWITCH_DECMPFS_STAT_INC(g_decmpfs_chunks_zlib);
        return switch_decmpfs_zlib_inflate_exact(slot, src, src_len, dst, expected_len);
    }
    if (type == SWITCH_DECMPFS_TYPE_LZVN_XATTR || type == SWITCH_DECMPFS_TYPE_LZVN_RSRC) {
        return switch_decmpfs_decode_lzvn(src, src_len, dst, expected_len, codecs);
    }
    if (type == SWITCH_DECMPFS_TYPE_LZFSE_XATTR || type == SWITCH_DECMPFS_TYPE_LZFSE_RSRC) {
        return switch_decmpfs_decode_lzfse(slot, src, src_len, dst, expected_len, codecs);
    }
    return ENOTSUP;
}

static inline int switch_decmpfs_run_one_task(struct switch_decmpfs_slot *slot,
                                              const struct switch_decmpfs_chunk_task *t,
                                              const struct switch_decmpfs_codecs *codecs)
{
    uint8_t *dst = t->direct_dst != NULL ? t->direct_dst : slot->chunk_out;
    int err =
        switch_decmpfs_decode_with_slot(slot, t->compression_type, t->comp, t->comp_len, dst, t->uncomp_len, codecs);
    if (err != 0 || t->direct_dst != NULL) {
        return err;
    }
    return switch_decmpfs_scatter_vecs(t->vec, t->nvec, t->out_off, slot->chunk_out + t->slice_off, t->slice_len);
}

#endif /* SWITCH_DECMPFS_CODEC_H */
