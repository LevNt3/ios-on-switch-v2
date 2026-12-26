// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_DECMPFS_RSRC_H
#define SWITCH_DECMPFS_RSRC_H

#include "decmpfs_codec.h"

#define SWITCH_DECMPFS_BATCH_CHUNKS   8u
#define SWITCH_DECMPFS_MAX_XATTR_TEMP (1024u * 1024u)

static inline uint8_t *switch_decmpfs_direct_vec_ptr(const struct switch_decmpfs_iovec *vec, int nvec, size_t out_off,
                                                     size_t len)
{
    size_t skip = out_off;
    for (int i = 0; i < nvec; i++) {
        if (skip >= vec[i].size) {
            skip -= vec[i].size;
            continue;
        }
        return (vec[i].buf != NULL && vec[i].size - skip >= len) ? vec[i].buf + skip : NULL;
    }
    return NULL;
}

static inline void switch_decmpfs_fill_task(struct switch_decmpfs_chunk_task *task,
                                            const struct switch_decmpfs_rsrc_req *req, size_t want, uint32_t chunk_idx,
                                            const struct switch_decmpfs_chunk_desc *desc, const uint8_t *comp_ptr)
{
    uint64_t chunk_lo = (uint64_t)chunk_idx << SWITCH_DECMPFS_CHUNK_SHIFT;
    uint64_t chunk_hi = chunk_lo + (uint64_t)desc->uncomp_size;
    uint64_t req_end = req->offset + (uint64_t)want;
    uint64_t ov_lo = chunk_lo > req->offset ? chunk_lo : req->offset;
    uint64_t ov_hi = chunk_hi < req_end ? chunk_hi : req_end;
    size_t out_off = (size_t)(ov_lo - req->offset);
    size_t slice_off = (size_t)(ov_lo - chunk_lo);
    size_t slice_len = (size_t)(ov_hi - ov_lo);
    uint8_t *direct = (slice_off == 0u && slice_len == desc->uncomp_size)
                          ? switch_decmpfs_direct_vec_ptr(req->vec, req->nvec, out_off, desc->uncomp_size)
                          : NULL;
    *task = (struct switch_decmpfs_chunk_task){
        comp_ptr,  desc->comp_size,       req->vec,         req->nvec, direct, out_off, slice_off,
        slice_len, req->compression_type, desc->uncomp_size};
}

static inline bool switch_decmpfs_batch_coalesce_span(const struct switch_decmpfs_chunk_desc *descs, uint32_t count,
                                                      uint64_t max_span, uint64_t *out_lo, uint64_t *out_span)
{
    uint64_t lo_min = descs[0].rsrc_offset;
    uint64_t hi_max = lo_min + (uint64_t)descs[0].comp_size;
    uint64_t sum = (uint64_t)descs[0].comp_size;
    for (uint32_t i = 1u; i < count; i++) {
        uint64_t lo = descs[i].rsrc_offset;
        uint64_t hi = lo + (uint64_t)descs[i].comp_size;
        lo_min = lo < lo_min ? lo : lo_min;
        hi_max = hi > hi_max ? hi : hi_max;
        sum += (uint64_t)descs[i].comp_size;
    }
    uint64_t span = hi_max - lo_min;
    if (count <= 1u || span > max_span || span > sum + 4096ULL) {
        return false;
    }
    *out_lo = lo_min;
    *out_span = span;
    return true;
}

static inline int switch_decmpfs_read_exact(switch_decmpfs_rsrc_read_fn read_fn, void *ctx, uint64_t off, void *dst,
                                            size_t len)
{
    size_t got = 0u;
    int err = read_fn(ctx, off, dst, len, &got);
    return err != 0 ? err : (got == len ? 0 : EIO);
}

static inline int switch_decmpfs_parse_type4_hdr_io(uint64_t rsrc_size, uint32_t expected_chunks,
                                                    switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                                    struct switch_decmpfs_rsrc_header *out_hdr)
{
    uint8_t rh[SWITCH_DECMPFS_RSRC_HDR_SIZE];
    uint8_t bh[8];
    if (rsrc_size < 24ULL) {
        return EINVAL;
    }
    int err = switch_decmpfs_read_exact(read_fn, read_ctx, 0ULL, rh, sizeof(rh));
    if (err != 0) {
        return err;
    }
    uint64_t data_off = (uint64_t)switch_decmpfs_be32(rh + 0u);
    uint64_t map_off = (uint64_t)switch_decmpfs_be32(rh + 4u);
    uint64_t data_len = (uint64_t)switch_decmpfs_be32(rh + 8u);
    uint64_t map_len = (uint64_t)switch_decmpfs_be32(rh + 12u);
    if (data_off < SWITCH_DECMPFS_RSRC_HDR_SIZE || data_len < 8ULL || data_off > rsrc_size ||
        data_len > rsrc_size - data_off || map_off > rsrc_size || map_len > rsrc_size - map_off) {
        return EINVAL;
    }
    err = switch_decmpfs_read_exact(read_fn, read_ctx, data_off, bh, sizeof(bh));
    if (err != 0) {
        return err;
    }
    uint64_t res_len = (uint64_t)switch_decmpfs_be32(bh + 0u);
    uint32_t num_chunks = switch_decmpfs_le32(bh + 4u);
    uint64_t table_bytes = 4ULL + (uint64_t)num_chunks * (uint64_t)SWITCH_DECMPFS_TYPE4_ENTRY_SIZE;
    if (res_len < 4ULL || res_len > data_len - 4ULL || num_chunks != expected_chunks || table_bytes > res_len) {
        return EINVAL;
    }
    out_hdr->data_base = data_off + 4ULL;
    out_hdr->table_base = out_hdr->data_base + 4ULL;
    out_hdr->data_limit = res_len;
    return 0;
}

static inline int switch_decmpfs_parse_offset_hdr_io(uint64_t rsrc_size, uint32_t expected_chunks,
                                                     switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                                     struct switch_decmpfs_rsrc_header *out_hdr)
{
    uint64_t table_bytes = ((uint64_t)expected_chunks + 1ULL) * 4ULL;
    if (rsrc_size < table_bytes) {
        return EINVAL;
    }
    uint8_t bounds[8];
    int err = switch_decmpfs_read_exact(read_fn, read_ctx, 0ULL, bounds, 4u);
    if (err == 0) {
        err = switch_decmpfs_read_exact(read_fn, read_ctx, (uint64_t)expected_chunks * 4ULL, bounds + 4u, 4u);
    }
    if (err != 0) {
        return err;
    }
    uint64_t off0 = (uint64_t)switch_decmpfs_le32(bounds);
    uint64_t end_off = (uint64_t)switch_decmpfs_le32(bounds + 4u);
    if (off0 != table_bytes || end_off < table_bytes || end_off > rsrc_size) {
        return EINVAL;
    }
    out_hdr->table_base = 0ULL;
    out_hdr->data_base = table_bytes;
    out_hdr->data_limit = rsrc_size;
    return 0;
}

static inline int switch_decmpfs_read_type4_slice(const struct switch_decmpfs_rsrc_header *hdr,
                                                  switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx, uint32_t cur,
                                                  uint32_t n, struct switch_decmpfs_chunk_desc *out)
{
    uint8_t raw[SWITCH_DECMPFS_BATCH_CHUNKS * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE];
    uint64_t off = hdr->table_base + (uint64_t)cur * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE;
    int err = switch_decmpfs_read_exact(read_fn, read_ctx, off, raw, (size_t)n * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE);
    if (err != 0) {
        return err;
    }
    uint64_t min_rel = 4ULL + (uint64_t)hdr->num_chunks * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE;
    for (uint32_t i = 0u; i < n; i++) {
        const uint8_t *e = raw + (size_t)i * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE;
        uint64_t rel_off = (uint64_t)switch_decmpfs_le32(e);
        uint32_t csz = switch_decmpfs_le32(e + 4u);
        if (csz == 0u || csz > SWITCH_DECMPFS_MAX_CHUNK_COMP || rel_off < min_rel || rel_off > hdr->data_limit ||
            (uint64_t)csz > hdr->data_limit - rel_off) {
            return EINVAL;
        }
        out[i] = (struct switch_decmpfs_chunk_desc){
            hdr->data_base + rel_off, csz,
            switch_decmpfs_chunk_uncomp_size(hdr->uncompressed_size, cur + i, hdr->num_chunks)};
    }
    return 0;
}

static inline int switch_decmpfs_read_offset_slice(const struct switch_decmpfs_rsrc_header *hdr,
                                                   switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx, uint32_t cur,
                                                   uint32_t n, struct switch_decmpfs_chunk_desc *out)
{
    uint8_t raw[(SWITCH_DECMPFS_BATCH_CHUNKS + 1u) * 4u];
    int err = switch_decmpfs_read_exact(read_fn, read_ctx, (uint64_t)cur * 4ULL, raw, ((size_t)n + 1u) * 4u);
    if (err != 0) {
        return err;
    }
    for (uint32_t i = 0u; i < n; i++) {
        uint64_t o0 = (uint64_t)switch_decmpfs_le32(raw + (size_t)i * 4u);
        uint64_t o1 = (uint64_t)switch_decmpfs_le32(raw + ((size_t)i + 1u) * 4u);
        if (o0 < hdr->data_base || o1 <= o0 || o1 > hdr->data_limit ||
            o1 - o0 > (uint64_t)SWITCH_DECMPFS_MAX_CHUNK_COMP) {
            return EINVAL;
        }
        out[i] = (struct switch_decmpfs_chunk_desc){
            o0, (uint32_t)(o1 - o0),
            switch_decmpfs_chunk_uncomp_size(hdr->uncompressed_size, cur + i, hdr->num_chunks)};
    }
    return 0;
}

static inline int switch_decmpfs_parse_rsrc_hdr_impl(uint32_t type, uint64_t uncomp_size, uint64_t rsrc_size,
                                                     switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                                     struct switch_decmpfs_rsrc_header *out_hdr)
{
    if (out_hdr == NULL || read_fn == NULL || !switch_decmpfs_is_rsrc_type(type)) {
        return EINVAL;
    }
    uint32_t expected_chunks = 0u;
    int err = switch_decmpfs_chunk_count(uncomp_size, &expected_chunks);
    if (err != 0) {
        return err;
    }
    *out_hdr = (struct switch_decmpfs_rsrc_header){type, expected_chunks, 0ULL, 0ULL, 0ULL, rsrc_size, uncomp_size};
    if (expected_chunks == 0u) {
        return 0;
    }
    return type == SWITCH_DECMPFS_TYPE_ZLIB_RSRC
               ? switch_decmpfs_parse_type4_hdr_io(rsrc_size, expected_chunks, read_fn, read_ctx, out_hdr)
               : switch_decmpfs_parse_offset_hdr_io(rsrc_size, expected_chunks, read_fn, read_ctx, out_hdr);
}

static inline int switch_decmpfs_read_rsrc_chunks_impl(const struct switch_decmpfs_rsrc_header *hdr,
                                                       switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                                       uint32_t first_chunk, uint32_t chunk_count,
                                                       struct switch_decmpfs_chunk_desc *out_chunks)
{
    if (hdr == NULL || read_fn == NULL || first_chunk > hdr->num_chunks ||
        chunk_count > hdr->num_chunks - first_chunk || (chunk_count > 0u && out_chunks == NULL)) {
        return EINVAL;
    }
    for (uint32_t done = 0u; done < chunk_count;) {
        uint32_t n = chunk_count - done;
        n = n > SWITCH_DECMPFS_BATCH_CHUNKS ? SWITCH_DECMPFS_BATCH_CHUNKS : n;
        int err =
            hdr->compression_type == SWITCH_DECMPFS_TYPE_ZLIB_RSRC
                ? switch_decmpfs_read_type4_slice(hdr, read_fn, read_ctx, first_chunk + done, n, out_chunks + done)
                : switch_decmpfs_read_offset_slice(hdr, read_fn, read_ctx, first_chunk + done, n, out_chunks + done);
        if (err != 0) {
            return err;
        }
        done += n;
    }
    return 0;
}

static int switch_decmpfs_mem_read(void *ctx, uint64_t offset, void *dst, size_t len, size_t *out_read)
{
    const struct switch_decmpfs_rsrc_view *view = (const struct switch_decmpfs_rsrc_view *)ctx;
    if (view->data == NULL || offset > view->size || len > view->size - (size_t)offset) {
        *out_read = 0u;
        return EINVAL;
    }
    memcpy(dst, view->data + (size_t)offset, len);
    *out_read = len;
    return 0;
}

static inline int switch_decmpfs_xattr_decode_staged(struct switch_decmpfs_slot *slot,
                                                     const struct switch_decmpfs_xattr_req *req, size_t want)
{
    if (req->compression_type == SWITCH_DECMPFS_TYPE_ZLIB_XATTR) {
        return switch_decmpfs_zlib_inflate_slice(slot, req, want);
    }
    if (req->uncompressed_size > (uint64_t)SWITCH_DECMPFS_MAX_XATTR_TEMP) {
        return EINVAL;
    }
    size_t full = (size_t)req->uncompressed_size;
    uint8_t *buf = full <= SWITCH_DECMPFS_CHUNK_SIZE ? slot->chunk_out : (uint8_t *)switch_decmpfs_alloc(full);
    if (buf == NULL) {
        return ENOMEM;
    }
    int err = switch_decmpfs_decode_with_slot(slot, req->compression_type, req->payload, req->payload_len, buf, full,
                                              req->codecs);
    if (err == 0) {
        err = switch_decmpfs_scatter_vecs(req->vec, req->nvec, 0u, buf + (size_t)req->offset, want);
    }
    if (buf != slot->chunk_out) {
        switch_decmpfs_free(buf, full);
    }
    return err;
}

static inline int switch_decmpfs_fetch_batch_serial(const struct switch_decmpfs_rsrc_req *req, size_t want,
                                                    uint32_t first_chunk, uint32_t count,
                                                    const struct switch_decmpfs_chunk_desc *descs)
{
    struct switch_decmpfs_slot *slot = switch_decmpfs_slot_acquire();
    if (slot == NULL) {
        return ENOMEM;
    }
    int err = 0;
    for (uint32_t i = 0u; i < count && err == 0; i++) {
        uint8_t *buf = descs[i].comp_size <= SWITCH_DECMPFS_CHUNK_IN_BYTES
                           ? slot->chunk_in
                           : (uint8_t *)switch_decmpfs_alloc(descs[i].comp_size);
        if (buf == NULL) {
            err = ENOMEM;
            break;
        }
        err = switch_decmpfs_read_exact(req->read_fn, req->read_ctx, descs[i].rsrc_offset, buf, descs[i].comp_size);
        if (err == 0) {
            struct switch_decmpfs_chunk_task task;
            switch_decmpfs_fill_task(&task, req, want, first_chunk + i, &descs[i], buf);
            err = switch_decmpfs_run_one_task(slot, &task, req->codecs);
        }
        if (buf != slot->chunk_in) {
            switch_decmpfs_free(buf, descs[i].comp_size);
        }
    }
    switch_decmpfs_slot_release(slot);
    return err;
}

#endif /* SWITCH_DECMPFS_RSRC_H */
