// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_DECMPFS_NATIVE_H
#define SWITCH_DECMPFS_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/cdefs.h>
#include <sys/errno.h>

__BEGIN_DECLS

#define SWITCH_DECMPFS_MAGIC          0x636d7066u
#define SWITCH_DECMPFS_DISK_HDR_SIZE  16u
#define SWITCH_DECMPFS_MAX_XATTR_SIZE 3802u

#define SWITCH_DECMPFS_TYPE_ZLIB_XATTR  3u
#define SWITCH_DECMPFS_TYPE_ZLIB_RSRC   4u
#define SWITCH_DECMPFS_TYPE_LZVN_XATTR  7u
#define SWITCH_DECMPFS_TYPE_LZVN_RSRC   8u
#define SWITCH_DECMPFS_TYPE_LZFSE_XATTR 11u
#define SWITCH_DECMPFS_TYPE_LZFSE_RSRC  12u

#define SWITCH_DECMPFS_CHUNK_SHIFT    16u
#define SWITCH_DECMPFS_CHUNK_SIZE     (1u << SWITCH_DECMPFS_CHUNK_SHIFT)
#define SWITCH_DECMPFS_CHUNK_MASK     (SWITCH_DECMPFS_CHUNK_SIZE - 1u)
#define SWITCH_DECMPFS_MAX_CHUNKS     0x00FFFFFFu
#define SWITCH_DECMPFS_MAX_CHUNK_COMP (128u * 1024u)
#define SWITCH_DECMPFS_SCRATCH_BYTES  (64u * 1024u)

#define SWITCH_DECMPFS_LZFSE_MAGIC_RAW  0x2d787662u /* bvx- */
#define SWITCH_DECMPFS_LZFSE_MAGIC_V1   0x31787662u /* bvx1 */
#define SWITCH_DECMPFS_LZFSE_MAGIC_V2   0x32787662u /* bvx2 */
#define SWITCH_DECMPFS_LZFSE_MAGIC_LZVN 0x6e787662u /* bvxn */
#define SWITCH_DECMPFS_LZFSE_MAGIC_EOS  0x24787662u /* bvx$ */

#define SWITCH_DECMPFS_RSRC_HDR_SIZE    16u
#define SWITCH_DECMPFS_TYPE4_ENTRY_SIZE 8u

struct switch_decmpfs_iovec {
    uint8_t *buf;
    size_t size;
};

struct switch_decmpfs_codecs {
    size_t (*lzfse_decode)(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                           size_t scratch_size);
    size_t (*lzvn_decode)(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size);
};

struct switch_decmpfs_chunk_desc {
    uint64_t rsrc_offset;
    uint32_t comp_size;
    uint32_t uncomp_size;
};

struct switch_decmpfs_rsrc_header {
    uint32_t compression_type;
    uint32_t num_chunks;
    uint64_t table_base;
    uint64_t data_base;
    uint64_t data_limit;
    uint64_t rsrc_size;
    uint64_t uncompressed_size;
};

struct switch_decmpfs_rsrc_view {
    uint32_t compression_type;
    uint64_t uncompressed_size;
    const uint8_t *data;
    size_t size;
};

typedef int (*switch_decmpfs_rsrc_read_fn)(void *ctx, uint64_t offset, void *dst, size_t len, size_t *out_read);

struct switch_decmpfs_xattr_req {
    uint32_t compression_type;
    uint64_t uncompressed_size;
    const uint8_t *payload;
    size_t payload_len;
    uint64_t offset;
    size_t size;
    const struct switch_decmpfs_iovec *vec;
    int nvec;
    const struct switch_decmpfs_codecs *codecs;
};

struct switch_decmpfs_rsrc_req {
    uint32_t compression_type;
    uint64_t uncompressed_size;
    uint64_t rsrc_size;
    switch_decmpfs_rsrc_read_fn read_fn;
    void *read_ctx;
    uint64_t offset;
    size_t size;
    const struct switch_decmpfs_iovec *vec;
    int nvec;
    const struct switch_decmpfs_codecs *codecs;
};

/* Tasks in one batch must write disjoint output byte ranges in vec/direct_dst. */
struct switch_decmpfs_chunk_task {
    const uint8_t *comp;
    size_t comp_len;
    const struct switch_decmpfs_iovec *vec;
    int nvec;
    uint8_t *direct_dst;
    size_t out_off;
    size_t slice_off;
    size_t slice_len;
    uint32_t compression_type;
    uint32_t uncomp_len;
};

static inline uint32_t switch_decmpfs_le32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline uint32_t switch_decmpfs_be32(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static inline bool switch_decmpfs_is_xattr_type(uint32_t type)
{
    return type == SWITCH_DECMPFS_TYPE_ZLIB_XATTR || type == SWITCH_DECMPFS_TYPE_LZVN_XATTR ||
           type == SWITCH_DECMPFS_TYPE_LZFSE_XATTR;
}

static inline bool switch_decmpfs_is_rsrc_type(uint32_t type)
{
    return type == SWITCH_DECMPFS_TYPE_ZLIB_RSRC || type == SWITCH_DECMPFS_TYPE_LZVN_RSRC ||
           type == SWITCH_DECMPFS_TYPE_LZFSE_RSRC;
}

static inline bool switch_decmpfs_is_lzfse_magic(uint32_t magic)
{
    return magic == SWITCH_DECMPFS_LZFSE_MAGIC_RAW || magic == SWITCH_DECMPFS_LZFSE_MAGIC_V1 ||
           magic == SWITCH_DECMPFS_LZFSE_MAGIC_V2 || magic == SWITCH_DECMPFS_LZFSE_MAGIC_LZVN ||
           magic == SWITCH_DECMPFS_LZFSE_MAGIC_EOS;
}

static inline bool switch_decmpfs_is_raw_prefix(uint32_t type, uint8_t first_byte)
{
    if (type == SWITCH_DECMPFS_TYPE_ZLIB_XATTR || type == SWITCH_DECMPFS_TYPE_ZLIB_RSRC) {
        /* RFC 1950 deflate CM is 8; AppleFSCompression marks raw uncompressed data with low nibble 0xF (0xFF). */
        return (first_byte & 0x0Fu) == 0x0Fu;
    }
    if (type == SWITCH_DECMPFS_TYPE_LZVN_XATTR || type == SWITCH_DECMPFS_TYPE_LZVN_RSRC) {
        return first_byte == 0x06u;
    }
    if (type == SWITCH_DECMPFS_TYPE_LZFSE_XATTR || type == SWITCH_DECMPFS_TYPE_LZFSE_RSRC) {
        /* Valid LZFSE blocks begin with 'b' (0x62); stored uncompressed chunks use 0xFF or 0x06. */
        return first_byte == 0xFFu || first_byte == 0x06u;
    }
    return false;
}

static inline int switch_decmpfs_chunk_count(uint64_t uncompressed_size, uint32_t *out_chunks)
{
    if (!out_chunks) {
        return EINVAL;
    }
    if (uncompressed_size == 0ULL) {
        *out_chunks = 0u;
        return 0;
    }
    uint64_t chunks = ((uncompressed_size - 1ULL) >> SWITCH_DECMPFS_CHUNK_SHIFT) + 1ULL;
    if (chunks > (uint64_t)SWITCH_DECMPFS_MAX_CHUNKS) {
        return EINVAL;
    }
    *out_chunks = (uint32_t)chunks;
    return 0;
}

static inline uint32_t switch_decmpfs_chunk_uncomp_size(uint64_t uncompressed_size, uint32_t chunk_idx,
                                                        uint32_t num_chunks)
{
    if (chunk_idx + 1u < num_chunks) {
        return SWITCH_DECMPFS_CHUNK_SIZE;
    }
    uint64_t base = (uint64_t)chunk_idx << SWITCH_DECMPFS_CHUNK_SHIFT;
    return (uint32_t)(uncompressed_size - base);
}

static inline int switch_decmpfs_validate_xattr(uint32_t type, uint64_t uncompressed_size, const uint8_t *payload,
                                                size_t payload_len)
{
    if (!switch_decmpfs_is_xattr_type(type)) {
        return EINVAL;
    }
    if (uncompressed_size == 0ULL) {
        return 0;
    }
    if (!payload || payload_len == 0u) {
        return EINVAL;
    }
    if (switch_decmpfs_is_raw_prefix(type, payload[0])) {
        return (uint64_t)(payload_len - 1u) == uncompressed_size ? 0 : EINVAL;
    }
    if (type == SWITCH_DECMPFS_TYPE_ZLIB_XATTR) {
        if (payload_len < 2u || (payload[0] & 0x0Fu) != 0x08u) {
            return EINVAL;
        }
        uint32_t hdr16 = ((uint32_t)payload[0] << 8) | (uint32_t)payload[1];
        return (hdr16 % 31u) == 0u ? 0 : EINVAL;
    }
    if (type == SWITCH_DECMPFS_TYPE_LZFSE_XATTR) {
        if (payload_len < 4u) {
            return EINVAL;
        }
        return switch_decmpfs_is_lzfse_magic(switch_decmpfs_le32(payload)) ? 0 : EINVAL;
    }
    return 0;
}

static inline void switch_decmpfs_adjust_range(uint32_t type, uint64_t uncompressed_size, int64_t *offset,
                                               int64_t *size)
{
    if (!offset || !size || *offset < 0 || *size <= 0 || uncompressed_size == 0ULL ||
        uncompressed_size > (uint64_t)INT64_MAX) {
        return;
    }
    uint64_t start = (uint64_t)*offset;
    if (start >= uncompressed_size) {
        return;
    }
    uint64_t rem = uncompressed_size - start;
    uint64_t len = (uint64_t)*size < rem ? (uint64_t)*size : rem;

    if (switch_decmpfs_is_xattr_type(type)) {
        if (uncompressed_size <= (uint64_t)SWITCH_DECMPFS_CHUNK_SIZE) {
            *offset = 0;
            *size = (int64_t)uncompressed_size;
        }
        return;
    }
    if (!switch_decmpfs_is_rsrc_type(type)) {
        return;
    }
    uint64_t aligned_start = start & ~(uint64_t)SWITCH_DECMPFS_CHUNK_MASK;
    uint64_t end = start + len;
    uint64_t aligned_end = (end + (uint64_t)SWITCH_DECMPFS_CHUNK_MASK) & ~(uint64_t)SWITCH_DECMPFS_CHUNK_MASK;
    if (aligned_end > uncompressed_size || aligned_end < end) {
        aligned_end = uncompressed_size;
    }
    *offset = (int64_t)aligned_start;
    *size = (int64_t)(aligned_end - aligned_start);
}

static inline int switch_decmpfs_scatter_vecs(const struct switch_decmpfs_iovec *vec, int nvec, size_t out_off,
                                              const uint8_t *src, size_t len)
{
    size_t skip = out_off;
    size_t rem = len;
    size_t pos = 0u;
    for (int i = 0; i < nvec && rem > 0u; i++) {
        if (vec[i].size == 0u) {
            continue;
        }
        if (skip >= vec[i].size) {
            skip -= vec[i].size;
            continue;
        }
        if (!vec[i].buf) {
            return EINVAL;
        }
        size_t avail = vec[i].size - skip;
        size_t take = avail < rem ? avail : rem;
        memcpy(vec[i].buf + skip, src + pos, take);
        skip = 0u;
        pos += take;
        rem -= take;
    }
    return rem == 0u ? 0 : EIO;
}

static inline size_t switch_decmpfs_clamp_want(uint64_t uncompressed_size, uint64_t offset, size_t req_size,
                                               const struct switch_decmpfs_iovec *vec, int nvec)
{
    if (uncompressed_size == 0ULL || offset >= uncompressed_size || req_size == 0u) {
        return 0u;
    }
    uint64_t rem = uncompressed_size - offset;
    size_t want = (uint64_t)req_size < rem ? req_size : (size_t)rem;
    size_t cap = 0u;
    for (int i = 0; i < nvec; i++) {
        cap = (vec[i].size > SIZE_MAX - cap) ? SIZE_MAX : cap + vec[i].size;
    }
    return want < cap ? want : cap;
}

int switch_decmpfs_parse_rsrc_table(const struct switch_decmpfs_rsrc_view *view, uint32_t first_chunk,
                                    uint32_t chunk_count, struct switch_decmpfs_chunk_desc *out_chunks,
                                    uint32_t *out_total_chunks);
int switch_decmpfs_decompress_chunk(uint32_t compression_type, const uint8_t *src, size_t src_len, uint8_t *dst,
                                    size_t expected_len, const struct switch_decmpfs_codecs *codecs);
int switch_decmpfs_decompress_xattr(const struct switch_decmpfs_xattr_req *req, uint64_t *bytes_read);
int switch_decmpfs_parse_rsrc_header_io(uint32_t compression_type, uint64_t uncompressed_size, uint64_t rsrc_size,
                                        switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx,
                                        struct switch_decmpfs_rsrc_header *out_hdr);
int switch_decmpfs_read_rsrc_chunks_io(const struct switch_decmpfs_rsrc_header *hdr,
                                       switch_decmpfs_rsrc_read_fn read_fn, void *read_ctx, uint32_t first_chunk,
                                       uint32_t chunk_count, struct switch_decmpfs_chunk_desc *out_chunks);
int switch_decmpfs_decode_chunks(const struct switch_decmpfs_chunk_task *tasks, uint32_t count,
                                 const struct switch_decmpfs_codecs *codecs);
int switch_decmpfs_fetch_rsrc(const struct switch_decmpfs_rsrc_req *req, uint64_t *bytes_read);

#ifdef KERNEL
void switch_decmpfs_init(void);
bool switch_decmpfs_is_native_reg(const void *reg);
#endif

__END_DECLS

#endif /* SWITCH_DECMPFS_NATIVE_H */
