// SPDX-License-Identifier: GPL-2.0-only
#include <compression.h>
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

#include "switch/decmpfs_native.h"

extern "C" {
size_t lzfse_encode_scratch_size();
size_t lzfse_encode_buffer(uint8_t *dst_buffer, size_t dst_size, const uint8_t *src_buffer, size_t src_size,
                           void *scratch_buffer);
size_t lzvn_encode_scratch_size();
size_t lzvn_encode_buffer(void *dst, size_t dst_size, const void *src, size_t src_size, void *work);
}

namespace {

using Bytes = std::vector<uint8_t>;

void AppendLe32(Bytes &out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void AppendBe32(Bytes &out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void WriteLe32At(Bytes &buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void WriteBe32At(Bytes &buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>(v & 0xFFu);
}

Bytes MakePattern(size_t n, uint32_t seed)
{
    Bytes out(n);
    for (size_t i = 0; i < n; i++) {
        const uint32_t run = static_cast<uint32_t>((i / 29u) + seed);
        out[i] = static_cast<uint8_t>((run * 37u + (i % 13u)) & 0xFFu);
    }
    return out;
}

Bytes MakeRandom(size_t n, uint64_t state)
{
    Bytes out(n);
    for (size_t i = 0; i < n; i++) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        out[i] = static_cast<uint8_t>(state >> 56);
    }
    return out;
}

Bytes MakeRaw(uint8_t prefix, const Bytes &src)
{
    Bytes out;
    out.reserve(src.size() + 1u);
    out.push_back(prefix);
    out.insert(out.end(), src.begin(), src.end());
    return out;
}

Bytes ZlibCompress(const Bytes &src, int level = Z_DEFAULT_COMPRESSION)
{
    uLongf dst_len = compressBound(static_cast<uLong>(src.size()));
    Bytes dst(dst_len);
    const int zr = compress2(dst.data(), &dst_len, src.data(), static_cast<uLong>(src.size()), level);
    EXPECT_EQ(zr, Z_OK);
    dst.resize(dst_len);
    return dst;
}

Bytes ZlibDecompressRef(const Bytes &comp, size_t expected_len)
{
    Bytes out(expected_len);
    uLongf out_len = static_cast<uLongf>(expected_len);
    const int zr = uncompress(out.data(), &out_len, comp.data(), static_cast<uLong>(comp.size()));
    EXPECT_EQ(zr, Z_OK);
    EXPECT_EQ(out_len, expected_len);
    return out;
}

Bytes LzvnCompress(const Bytes &src)
{
    Bytes scratch(lzvn_encode_scratch_size());
    Bytes dst(src.size() + 4096u);
    const size_t n = lzvn_encode_buffer(dst.data(), dst.size(), src.data(), src.size(), scratch.data());
    EXPECT_GT(n, 0u);
    dst.resize(n);
    return dst;
}

Bytes LzfseCompressApple(const Bytes &src)
{
    Bytes dst(src.size() + 4096u);
    const size_t n =
        compression_encode_buffer(dst.data(), dst.size(), src.data(), src.size(), nullptr, COMPRESSION_LZFSE);
    EXPECT_GT(n, 0u);
    dst.resize(n);
    return dst;
}

Bytes LzfseCompressOss(const Bytes &src)
{
    Bytes scratch(lzfse_encode_scratch_size());
    Bytes dst(src.size() + 4096u);
    const size_t n = lzfse_encode_buffer(dst.data(), dst.size(), src.data(), src.size(), scratch.data());
    EXPECT_GT(n, 0u);
    dst.resize(n);
    return dst;
}

Bytes BuildType4Rsrc(const std::vector<Bytes> &chunks, size_t inter_chunk_gap = 0u)
{
    const uint32_t data_off = 0x100u;
    const uint32_t num_chunks = static_cast<uint32_t>(chunks.size());
    const uint32_t table_bytes = 4u + num_chunks * SWITCH_DECMPFS_TYPE4_ENTRY_SIZE;

    Bytes payload;
    AppendLe32(payload, num_chunks);
    uint32_t cur_rel = table_bytes;
    for (const Bytes &c : chunks) {
        AppendLe32(payload, cur_rel);
        AppendLe32(payload, static_cast<uint32_t>(c.size()));
        cur_rel += static_cast<uint32_t>(c.size() + inter_chunk_gap);
    }
    for (const Bytes &c : chunks) {
        payload.insert(payload.end(), c.begin(), c.end());
        payload.insert(payload.end(), inter_chunk_gap, 0u);
    }

    const uint32_t res_len = static_cast<uint32_t>(payload.size());
    const uint32_t data_len = 4u + res_len;
    const uint32_t map_off = data_off + data_len;
    const uint32_t map_len = 30u;

    Bytes rsrc;
    AppendBe32(rsrc, data_off);
    AppendBe32(rsrc, map_off);
    AppendBe32(rsrc, data_len);
    AppendBe32(rsrc, map_len);
    rsrc.resize(data_off, 0u);
    AppendBe32(rsrc, res_len);
    rsrc.insert(rsrc.end(), payload.begin(), payload.end());
    rsrc.resize(map_off + map_len, 0u);
    return rsrc;
}

Bytes BuildOffsetRsrc(const std::vector<Bytes> &chunks)
{
    const uint32_t table_bytes = static_cast<uint32_t>((chunks.size() + 1u) * 4u);
    Bytes rsrc;
    uint32_t cur = table_bytes;
    AppendLe32(rsrc, cur);
    for (const Bytes &c : chunks) {
        cur += static_cast<uint32_t>(c.size());
        AppendLe32(rsrc, cur);
    }
    for (const Bytes &c : chunks) {
        rsrc.insert(rsrc.end(), c.begin(), c.end());
    }
    return rsrc;
}

struct MemReader {
    const Bytes *data = nullptr;
    std::vector<std::pair<uint64_t, uint64_t>> reads;
    int force_err = 0;
    bool force_short = false;
};

int MemReadCallback(void *ctx, uint64_t offset, void *dst, size_t len, size_t *out_read)
{
    auto *const r = static_cast<MemReader *>(ctx);
    if (r->force_err != 0) {
        *out_read = 0u;
        return r->force_err;
    }
    if (offset > r->data->size() || len > r->data->size() - static_cast<size_t>(offset)) {
        *out_read = 0u;
        return EIO;
    }
    r->reads.emplace_back(offset, offset + len);
    const size_t n = (r->force_short && len > 0u) ? len - 1u : len;
    if (n > 0u) {
        std::memcpy(dst, r->data->data() + static_cast<size_t>(offset), n);
    }
    *out_read = n;
    return 0;
}

bool AnyReadOverlaps(const MemReader &r, uint64_t lo, uint64_t hi)
{
    for (const auto &span : r.reads) {
        if (span.first < hi && span.second > lo) {
            return true;
        }
    }
    return false;
}

bool VerifyChunkDecode(uint32_t type, const Bytes &comp, const Bytes &expected)
{
    Bytes dst(expected.size());
    const int err = switch_decmpfs_decompress_chunk(type, comp.data(), comp.size(), dst.data(), dst.size(), nullptr);
    return err == 0 && dst == expected;
}

size_t FakeXorLzvnDecode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
    if (src_size != dst_size) {
        return 0u;
    }
    for (size_t i = 0; i < dst_size; i++) {
        dst[i] = static_cast<uint8_t>(src[i] ^ 0xA5u);
    }
    return dst_size;
}

TEST(SwitchDecmpfsNative, Type3RawAndZlibXattr)
{
    const Bytes plain = MakePattern(2457u, 11u);
    for (const uint8_t prefix : {uint8_t{0xFFu}, uint8_t{0x0Fu}}) {
        const Bytes raw = MakeRaw(prefix, plain);
        Bytes out(plain.size());
        const switch_decmpfs_iovec vec = {out.data(), out.size()};
        switch_decmpfs_xattr_req req = {
            SWITCH_DECMPFS_TYPE_ZLIB_XATTR, plain.size(), raw.data(), raw.size(), 0ULL, plain.size(), &vec, 1, nullptr};
        uint64_t got = 0ULL;
        EXPECT_EQ(switch_decmpfs_decompress_xattr(&req, &got), 0);
        EXPECT_EQ(got, plain.size());
        EXPECT_EQ(out, plain);

        Bytes part_a(100u);
        Bytes part_b(250u);
        const switch_decmpfs_iovec vecs[2] = {{part_a.data(), part_a.size()}, {part_b.data(), part_b.size()}};
        req.offset = 500ULL;
        req.size = 350u;
        req.vec = vecs;
        req.nvec = 2;
        EXPECT_EQ(switch_decmpfs_decompress_xattr(&req, &got), 0);
        EXPECT_EQ(got, 350ULL);
        EXPECT_EQ(std::memcmp(part_a.data(), plain.data() + 500u, 100u), 0);
        EXPECT_EQ(std::memcmp(part_b.data(), plain.data() + 600u, 250u), 0);
    }

    for (const int level : {1, 6, 9}) {
        const Bytes comp = ZlibCompress(plain, level);
        EXPECT_EQ(ZlibDecompressRef(comp, plain.size()), plain);
        Bytes out(plain.size());
        const switch_decmpfs_iovec vec = {out.data(), out.size()};
        const switch_decmpfs_xattr_req req = {SWITCH_DECMPFS_TYPE_ZLIB_XATTR,
                                              plain.size(),
                                              comp.data(),
                                              comp.size(),
                                              0ULL,
                                              plain.size(),
                                              &vec,
                                              1,
                                              nullptr};
        uint64_t got = 0ULL;
        EXPECT_EQ(switch_decmpfs_decompress_xattr(&req, &got), 0);
        EXPECT_EQ(got, plain.size());
        EXPECT_EQ(out, plain);
    }

    // Empty 0-byte Type 3 file.
    uint64_t got = 1ULL;
    const switch_decmpfs_xattr_req empty_req = {
        SWITCH_DECMPFS_TYPE_ZLIB_XATTR, 0ULL, nullptr, 0u, 0ULL, 0u, nullptr, 0, nullptr};
    EXPECT_EQ(switch_decmpfs_decompress_xattr(&empty_req, &got), 0);
    EXPECT_EQ(got, 0ULL);

    // Large high-ratio xattr (> 64 KiB) exercises streaming slice inflate + early stop.
    Bytes big(192u * 1024u, 0x5Au);
    for (size_t i = 0; i < big.size(); i += 4096u) {
        big[i] = static_cast<uint8_t>((i >> 12) & 0xFFu);
    }
    const Bytes big_comp = ZlibCompress(big, 9);
    ASSERT_LT(big_comp.size(), SWITCH_DECMPFS_MAX_XATTR_SIZE);
    Bytes slice(12345u);
    const switch_decmpfs_iovec svec = {slice.data(), slice.size()};
    const switch_decmpfs_xattr_req sreq = {SWITCH_DECMPFS_TYPE_ZLIB_XATTR,
                                           big.size(),
                                           big_comp.data(),
                                           big_comp.size(),
                                           70000ULL,
                                           slice.size(),
                                           &svec,
                                           1,
                                           nullptr};
    EXPECT_EQ(switch_decmpfs_decompress_xattr(&sreq, &got), 0);
    EXPECT_EQ(got, slice.size());
    EXPECT_EQ(std::memcmp(slice.data(), big.data() + 70000u, slice.size()), 0);
}

TEST(SwitchDecmpfsNative, Type4MultiChunkMixedAndPartialRead)
{
    const size_t total_size = 4u * SWITCH_DECMPFS_CHUNK_SIZE + 13777u;
    const Bytes plain = MakePattern(total_size, 3u);
    std::vector<Bytes> chunks;
    for (size_t c = 0; c < 5u; c++) {
        const size_t off = c * SWITCH_DECMPFS_CHUNK_SIZE;
        const size_t len = std::min<size_t>(SWITCH_DECMPFS_CHUNK_SIZE, total_size - off);
        const Bytes part(plain.begin() + static_cast<std::ptrdiff_t>(off),
                         plain.begin() + static_cast<std::ptrdiff_t>(off + len));
        chunks.push_back((c % 2u == 1u) ? MakeRaw(0xFFu, part) : ZlibCompress(part, 6));
    }
    const Bytes rsrc = BuildType4Rsrc(chunks);

    switch_decmpfs_chunk_desc descs[5] = {};
    uint32_t total_chunks = 0u;
    const switch_decmpfs_rsrc_view view = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC, total_size, rsrc.data(), rsrc.size()};
    ASSERT_EQ(switch_decmpfs_parse_rsrc_table(&view, 0u, 5u, descs, &total_chunks), 0);
    ASSERT_EQ(total_chunks, 5u);
    EXPECT_EQ(descs[4].uncomp_size, 13777u);

    MemReader full_reader = {&rsrc, {}, 0, false};
    Bytes full_out(total_size);
    const switch_decmpfs_iovec full_vec = {full_out.data(), full_out.size()};
    const switch_decmpfs_rsrc_req req = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC,
                                         total_size,
                                         rsrc.size(),
                                         MemReadCallback,
                                         &full_reader,
                                         0ULL,
                                         total_size,
                                         &full_vec,
                                         1,
                                         nullptr};
    uint64_t got = 0ULL;
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&req, &got), 0);
    EXPECT_EQ(got, total_size);
    EXPECT_EQ(full_out, plain);

    // Partial read spanning chunks 1 and 2 must not touch chunks 0, 3, or 4 payload bytes.
    MemReader part_reader = {&rsrc, {}, 0, false};
    const uint64_t read_off = SWITCH_DECMPFS_CHUNK_SIZE + 50000ULL;
    const size_t read_len = 30000u;
    Bytes v0(7000u);
    Bytes v1(13000u);
    Bytes v2(10000u);
    const switch_decmpfs_iovec vecs[3] = {{v0.data(), v0.size()}, {v1.data(), v1.size()}, {v2.data(), v2.size()}};
    const switch_decmpfs_rsrc_req preq = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC,
                                          total_size,
                                          rsrc.size(),
                                          MemReadCallback,
                                          &part_reader,
                                          read_off,
                                          read_len,
                                          vecs,
                                          3,
                                          nullptr};
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&preq, &got), 0);
    EXPECT_EQ(got, read_len);
    EXPECT_EQ(std::memcmp(v0.data(), plain.data() + read_off, v0.size()), 0);
    EXPECT_EQ(std::memcmp(v1.data(), plain.data() + read_off + 7000u, v1.size()), 0);
    EXPECT_EQ(std::memcmp(v2.data(), plain.data() + read_off + 20000u, v2.size()), 0);
    EXPECT_FALSE(AnyReadOverlaps(part_reader, descs[0].rsrc_offset, descs[0].rsrc_offset + descs[0].comp_size));
    EXPECT_FALSE(AnyReadOverlaps(part_reader, descs[3].rsrc_offset, descs[3].rsrc_offset + descs[3].comp_size));
    EXPECT_FALSE(AnyReadOverlaps(part_reader, descs[4].rsrc_offset, descs[4].rsrc_offset + descs[4].comp_size));

    // Large inter-chunk gap forces serial fetch path.
    const Bytes gapped = BuildType4Rsrc(chunks, 8192u);
    MemReader gap_reader = {&gapped, {}, 0, false};
    Bytes gap_out(total_size);
    const switch_decmpfs_iovec gvec = {gap_out.data(), gap_out.size()};
    const switch_decmpfs_rsrc_req greq = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC,
                                          total_size,
                                          gapped.size(),
                                          MemReadCallback,
                                          &gap_reader,
                                          0ULL,
                                          total_size,
                                          &gvec,
                                          1,
                                          nullptr};
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&greq, &got), 0);
    EXPECT_EQ(gap_out, plain);
}

TEST(SwitchDecmpfsNative, Type7And8Lzvn)
{
    const Bytes small = MakePattern(3100u, 77u);
    const Bytes raw7 = MakeRaw(0x06u, small);
    const Bytes comp7 = LzvnCompress(small);

    for (const Bytes &payload : {raw7, comp7}) {
        Bytes out(small.size());
        const switch_decmpfs_iovec vec = {out.data(), out.size()};
        const switch_decmpfs_xattr_req req = {SWITCH_DECMPFS_TYPE_LZVN_XATTR,
                                              small.size(),
                                              payload.data(),
                                              payload.size(),
                                              0ULL,
                                              small.size(),
                                              &vec,
                                              1,
                                              nullptr};
        uint64_t got = 0ULL;
        EXPECT_EQ(switch_decmpfs_decompress_xattr(&req, &got), 0);
        EXPECT_EQ(got, small.size());
        EXPECT_EQ(out, small);
    }

    const size_t total_size = 3u * SWITCH_DECMPFS_CHUNK_SIZE + 4096u;
    const Bytes plain = MakePattern(total_size, 91u);
    std::vector<Bytes> chunks;
    for (size_t c = 0; c < 4u; c++) {
        const size_t off = c * SWITCH_DECMPFS_CHUNK_SIZE;
        const size_t len = std::min<size_t>(SWITCH_DECMPFS_CHUNK_SIZE, total_size - off);
        const Bytes part(plain.begin() + static_cast<std::ptrdiff_t>(off),
                         plain.begin() + static_cast<std::ptrdiff_t>(off + len));
        chunks.push_back(c == 1u ? MakeRaw(0x06u, part) : LzvnCompress(part));
    }
    const Bytes rsrc = BuildOffsetRsrc(chunks);
    switch_decmpfs_chunk_desc descs[4] = {};
    const switch_decmpfs_rsrc_view view = {SWITCH_DECMPFS_TYPE_LZVN_RSRC, total_size, rsrc.data(), rsrc.size()};
    ASSERT_EQ(switch_decmpfs_parse_rsrc_table(&view, 0u, 4u, descs, nullptr), 0);

    MemReader reader = {&rsrc, {}, 0, false};
    Bytes out(total_size);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    const switch_decmpfs_rsrc_req req = {SWITCH_DECMPFS_TYPE_LZVN_RSRC,
                                         total_size,
                                         rsrc.size(),
                                         MemReadCallback,
                                         &reader,
                                         0ULL,
                                         total_size,
                                         &vec,
                                         1,
                                         nullptr};
    uint64_t got = 0ULL;
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&req, &got), 0);
    EXPECT_EQ(got, total_size);
    EXPECT_EQ(out, plain);

    MemReader part_reader = {&rsrc, {}, 0, false};
    const uint64_t off = 2ULL * SWITCH_DECMPFS_CHUNK_SIZE + 60000ULL;
    const size_t len = 8000u;
    Bytes part(len);
    const switch_decmpfs_iovec pvec = {part.data(), part.size()};
    const switch_decmpfs_rsrc_req preq = {SWITCH_DECMPFS_TYPE_LZVN_RSRC,
                                          total_size,
                                          rsrc.size(),
                                          MemReadCallback,
                                          &part_reader,
                                          off,
                                          len,
                                          &pvec,
                                          1,
                                          nullptr};
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&preq, &got), 0);
    EXPECT_EQ(got, len);
    EXPECT_EQ(std::memcmp(part.data(), plain.data() + off, len), 0);
    EXPECT_FALSE(AnyReadOverlaps(part_reader, descs[0].rsrc_offset, descs[0].rsrc_offset + descs[0].comp_size));
    EXPECT_FALSE(AnyReadOverlaps(part_reader, descs[1].rsrc_offset, descs[1].rsrc_offset + descs[1].comp_size));
}

TEST(SwitchDecmpfsNative, Type11And12Lzfse)
{
    const Bytes small = MakePattern(1500u, 5u);
    const Bytes medium = MakePattern(24000u, 19u);
    const Bytes rand_buf = MakeRandom(2048u, 0xCAFEULL);

    const std::vector<std::pair<Bytes, Bytes>> cases = {
        {small, MakeRaw(0xFFu, small)},     {small, MakeRaw(0x06u, small)},
        {small, LzfseCompressApple(small)}, {medium, LzfseCompressApple(medium)},
        {medium, LzfseCompressOss(medium)}, {rand_buf, LzfseCompressApple(rand_buf)},
    };
    for (const auto &tc : cases) {
        Bytes out(tc.first.size());
        const switch_decmpfs_iovec vec = {out.data(), out.size()};
        const switch_decmpfs_xattr_req req = {SWITCH_DECMPFS_TYPE_LZFSE_XATTR,
                                              tc.first.size(),
                                              tc.second.data(),
                                              tc.second.size(),
                                              0ULL,
                                              tc.first.size(),
                                              &vec,
                                              1,
                                              nullptr};
        uint64_t got = 0ULL;
        EXPECT_EQ(switch_decmpfs_decompress_xattr(&req, &got), 0);
        EXPECT_EQ(got, tc.first.size());
        EXPECT_EQ(out, tc.first);
    }

    const size_t total_size = 4u * SWITCH_DECMPFS_CHUNK_SIZE + 9111u;
    Bytes plain = MakePattern(total_size, 42u);
    const Bytes noisy = MakeRandom(SWITCH_DECMPFS_CHUNK_SIZE, 0xBEEFULL);
    std::memcpy(plain.data() + SWITCH_DECMPFS_CHUNK_SIZE, noisy.data(), noisy.size());

    std::vector<Bytes> chunks;
    for (size_t c = 0; c < 5u; c++) {
        const size_t off = c * SWITCH_DECMPFS_CHUNK_SIZE;
        const size_t len = std::min<size_t>(SWITCH_DECMPFS_CHUNK_SIZE, total_size - off);
        const Bytes part(plain.begin() + static_cast<std::ptrdiff_t>(off),
                         plain.begin() + static_cast<std::ptrdiff_t>(off + len));
        if (c == 2u) {
            chunks.push_back(MakeRaw(0xFFu, part));
        } else if (c == 3u) {
            chunks.push_back(MakeRaw(0x06u, part));
        } else {
            chunks.push_back(LzfseCompressApple(part));
        }
    }
    const Bytes rsrc = BuildOffsetRsrc(chunks);
    MemReader reader = {&rsrc, {}, 0, false};
    Bytes out(total_size);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    const switch_decmpfs_rsrc_req req = {SWITCH_DECMPFS_TYPE_LZFSE_RSRC,
                                         total_size,
                                         rsrc.size(),
                                         MemReadCallback,
                                         &reader,
                                         0ULL,
                                         total_size,
                                         &vec,
                                         1,
                                         nullptr};
    uint64_t got = 0ULL;
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&req, &got), 0);
    EXPECT_EQ(got, total_size);
    EXPECT_EQ(out, plain);
}

TEST(SwitchDecmpfsNative, SlotReuseCustomCodecsAndConcurrentThreads)
{
    const Bytes p_z = MakePattern(32768u, 1u);
    const Bytes p_l = MakePattern(32768u, 2u);
    const Bytes p_v = MakePattern(32768u, 3u);
    const Bytes c_z = ZlibCompress(p_z, 6);
    const Bytes c_l = LzfseCompressApple(p_l);
    const Bytes c_v = LzvnCompress(p_v);

    // Custom codec hook override.
    const Bytes custom_in = {0x10u, 0x20u, 0x30u, 0x40u};
    Bytes custom_out(custom_in.size());
    const switch_decmpfs_codecs custom_codecs = {nullptr, FakeXorLzvnDecode};
    ASSERT_EQ(switch_decmpfs_decompress_chunk(SWITCH_DECMPFS_TYPE_LZVN_RSRC, custom_in.data(), custom_in.size(),
                                              custom_out.data(), custom_out.size(), &custom_codecs),
              0);
    EXPECT_EQ(custom_out, (Bytes{0xB5u, 0x85u, 0x95u, 0xE5u}));

    // 10 threads (> 8 pooled slots) alternate Zlib/LZFSE/LZVN across pooled + transient slots.
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 10; t++) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 12; iter++) {
                const int kind = (t + iter) % 3;
                const bool ok = kind == 0   ? VerifyChunkDecode(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, c_z, p_z)
                                : kind == 1 ? VerifyChunkDecode(SWITCH_DECMPFS_TYPE_LZFSE_RSRC, c_l, p_l)
                                            : VerifyChunkDecode(SWITCH_DECMPFS_TYPE_LZVN_RSRC, c_v, p_v);
                if (!ok) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);
}

TEST(SwitchDecmpfsNative, EightChunkCoalescedFetch)
{
    constexpr size_t kChunks = 8u;
    const size_t total_size = kChunks * SWITCH_DECMPFS_CHUNK_SIZE;
    const Bytes plain = MakePattern(total_size, 101u);
    std::vector<Bytes> chunks;
    size_t comp_total = 0u;
    for (size_t c = 0; c < kChunks; c++) {
        const size_t off = c * SWITCH_DECMPFS_CHUNK_SIZE;
        const Bytes part(plain.begin() + static_cast<std::ptrdiff_t>(off),
                         plain.begin() + static_cast<std::ptrdiff_t>(off + SWITCH_DECMPFS_CHUNK_SIZE));
        chunks.push_back(LzfseCompressApple(part));
        comp_total += chunks.back().size();
    }
    const Bytes rsrc = BuildOffsetRsrc(chunks);
    const uint64_t data_base = static_cast<uint64_t>((kChunks + 1u) * 4u);

    MemReader reader = {&rsrc, {}, 0, false};
    Bytes out(total_size);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    const switch_decmpfs_rsrc_req req = {SWITCH_DECMPFS_TYPE_LZFSE_RSRC,
                                         total_size,
                                         rsrc.size(),
                                         MemReadCallback,
                                         &reader,
                                         0ULL,
                                         total_size,
                                         &vec,
                                         1,
                                         nullptr};
    uint64_t got = 0ULL;
    ASSERT_EQ(switch_decmpfs_fetch_rsrc(&req, &got), 0);
    EXPECT_EQ(got, total_size);
    EXPECT_EQ(out, plain);

    // All 8 chunks must be fetched in a single coalesced payload read covering [data_base, data_base + comp_total).
    size_t payload_reads = 0u;
    bool saw_full_span = false;
    for (const auto &span : reader.reads) {
        if (span.first >= data_base) {
            payload_reads++;
            if (span.first == data_base && span.second == data_base + comp_total) {
                saw_full_span = true;
            }
        }
    }
    EXPECT_EQ(payload_reads, 1u);
    EXPECT_TRUE(saw_full_span);
}

TEST(SwitchDecmpfsNative, AdjustRangeAndDecodeChunksBatch)
{
    int64_t off = 1000;
    int64_t sz = 4096;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_ZLIB_XATTR, 12000ULL, &off, &sz);
    EXPECT_EQ(off, 0);
    EXPECT_EQ(sz, 12000);

    off = 1000;
    sz = 4096;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_ZLIB_XATTR, 100000ULL, &off, &sz);
    EXPECT_EQ(off, 1000);
    EXPECT_EQ(sz, 4096);

    off = 70000;
    sz = 16384;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_LZFSE_RSRC, 150000ULL, &off, &sz);
    EXPECT_EQ(off, 65536);
    EXPECT_EQ(sz, 65536);

    off = 135000;
    sz = 40000;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, 150000ULL, &off, &sz);
    EXPECT_EQ(off, 131072);
    EXPECT_EQ(sz, 150000 - 131072);

    off = -4;
    sz = 16;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, 100000ULL, &off, &sz);
    EXPECT_EQ(off, -4);
    off = 0;
    sz = 16;
    switch_decmpfs_adjust_range(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, std::numeric_limits<uint64_t>::max(), &off, &sz);
    EXPECT_EQ(sz, 16);

    const Bytes p0 = MakePattern(4096u, 10u);
    const Bytes p1 = MakePattern(4096u, 20u);
    const Bytes c0 = ZlibCompress(p0);
    const Bytes c1 = LzfseCompressApple(p1);
    Bytes out(6000u);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    const switch_decmpfs_chunk_task tasks[2] = {
        {c0.data(), c0.size(), &vec, 1, out.data(), 0u, 0u, 4096u, SWITCH_DECMPFS_TYPE_ZLIB_RSRC, 4096u},
        {c1.data(), c1.size(), &vec, 1, nullptr, 4096u, 100u, 1904u, SWITCH_DECMPFS_TYPE_LZFSE_RSRC, 4096u},
    };
    EXPECT_EQ(switch_decmpfs_decode_chunks(tasks, 2u, nullptr), 0);
    EXPECT_EQ(std::memcmp(out.data(), p0.data(), 4096u), 0);
    EXPECT_EQ(std::memcmp(out.data() + 4096u, p1.data() + 100u, 1904u), 0);
    EXPECT_EQ(switch_decmpfs_decode_chunks(nullptr, 0u, nullptr), 0);
    EXPECT_EQ(switch_decmpfs_decode_chunks(nullptr, 1u, nullptr), EINVAL);
}

TEST(SwitchDecmpfsNative, MalformedXattrAndCodecInputs)
{
    Bytes out(4096u);
    const Bytes bad_zlib = {0x78u, 0x00u, 0x01u, 0x02u};
    EXPECT_EQ(switch_decmpfs_validate_xattr(SWITCH_DECMPFS_TYPE_ZLIB_XATTR, 100ULL, bad_zlib.data(), bad_zlib.size()),
              EINVAL);
    EXPECT_EQ(switch_decmpfs_validate_xattr(99u, 100ULL, bad_zlib.data(), bad_zlib.size()), EINVAL);
    const Bytes short_raw = {0xFFu, 1u, 2u};
    EXPECT_EQ(switch_decmpfs_validate_xattr(SWITCH_DECMPFS_TYPE_ZLIB_XATTR, 10ULL, short_raw.data(), short_raw.size()),
              EINVAL);
    const Bytes bad_lzfse = {'N', 'O', 'P', 'E', 0u, 0u};
    EXPECT_EQ(switch_decmpfs_validate_xattr(SWITCH_DECMPFS_TYPE_LZFSE_XATTR, 10ULL, bad_lzfse.data(), bad_lzfse.size()),
              EINVAL);

    // Zlib bomb expanding past expected_len and corrupt adler32 trailer.
    const Bytes bomb = ZlibCompress(Bytes(4096u, 0x41u), 9);
    EXPECT_EQ(switch_decmpfs_decompress_chunk(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, bomb.data(), bomb.size(), out.data(),
                                              1024u, nullptr),
              EIO);
    Bytes bad_crc = bomb;
    bad_crc.back() ^= 0xFFu;
    EXPECT_EQ(switch_decmpfs_decompress_chunk(SWITCH_DECMPFS_TYPE_ZLIB_RSRC, bad_crc.data(), bad_crc.size(), out.data(),
                                              4096u, nullptr),
              EIO);
    EXPECT_EQ(switch_decmpfs_decompress_chunk(99u, bomb.data(), bomb.size(), out.data(), 1024u, nullptr), ENOTSUP);
}

TEST(SwitchDecmpfsNative, MalformedResourceForkAndIoErrors)
{
    const Bytes valid4 = BuildType4Rsrc({ZlibCompress(MakePattern(1024u, 1u))});
    switch_decmpfs_chunk_desc desc = {};
    const auto check_t4_bad = [&](const Bytes &buf) {
        const switch_decmpfs_rsrc_view v = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC, 1024ULL, buf.data(), buf.size()};
        EXPECT_NE(switch_decmpfs_parse_rsrc_table(&v, 0u, 1u, &desc, nullptr), 0);
    };
    check_t4_bad(Bytes(16u, 0u));
    const std::vector<std::pair<size_t, uint32_t>> be_muts = {{0u, 8u}, {8u, 0xFFFFFFFFu}};
    for (const auto &m : be_muts) {
        Bytes b = valid4;
        WriteBe32At(b, m.first, m.second);
        check_t4_bad(b);
    }
    const std::vector<std::pair<size_t, uint32_t>> le_muts = {
        {0x104u, 2u}, {0x108u, 4u}, {0x10Cu, 0u}, {0x10Cu, SWITCH_DECMPFS_MAX_CHUNK_COMP + 1u}};
    for (const auto &m : le_muts) {
        Bytes b = valid4;
        WriteLe32At(b, m.first, m.second);
        check_t4_bad(b);
    }

    const Bytes valid12 = BuildOffsetRsrc({LzfseCompressApple(MakePattern(1024u, 2u))});
    const auto check_t12_bad = [&](const Bytes &buf) {
        const switch_decmpfs_rsrc_view v = {SWITCH_DECMPFS_TYPE_LZFSE_RSRC, 1024ULL, buf.data(), buf.size()};
        EXPECT_NE(switch_decmpfs_parse_rsrc_table(&v, 0u, 1u, &desc, nullptr), 0);
    };
    check_t12_bad(Bytes(4u, 0u));
    const std::vector<std::pair<size_t, uint32_t>> off_muts = {
        {0u, 12u}, {4u, 8u}, {4u, static_cast<uint32_t>(valid12.size() + 1u)}};
    for (const auto &m : off_muts) {
        Bytes b = valid12;
        WriteLe32At(b, m.first, m.second);
        check_t12_bad(b);
    }

    Bytes out(1024u);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    MemReader err_reader = {&valid4, {}, EIO, false};
    switch_decmpfs_rsrc_req ereq = {SWITCH_DECMPFS_TYPE_ZLIB_RSRC,
                                    1024ULL,
                                    valid4.size(),
                                    MemReadCallback,
                                    &err_reader,
                                    0ULL,
                                    1024u,
                                    &vec,
                                    1,
                                    nullptr};
    uint64_t got = 0ULL;
    EXPECT_EQ(switch_decmpfs_fetch_rsrc(&ereq, &got), EIO);
    err_reader.force_err = 0;
    err_reader.force_short = true;
    EXPECT_EQ(switch_decmpfs_fetch_rsrc(&ereq, &got), EIO);
    ereq.uncompressed_size = std::numeric_limits<uint64_t>::max();
    EXPECT_EQ(switch_decmpfs_fetch_rsrc(&ereq, &got), EINVAL);
}

TEST(SwitchDecmpfsNative, DeterministicMutationFuzz)
{
    const Bytes plain = MakePattern(4096u, 13u);
    const Bytes seed_t3 = ZlibCompress(plain, 6);
    const Bytes seed_t4 = BuildType4Rsrc({seed_t3});
    const Bytes seed_t8 = BuildOffsetRsrc({LzvnCompress(plain)});
    const Bytes seed_t12 = BuildOffsetRsrc({LzfseCompressApple(plain)});

    Bytes out(4096u);
    const switch_decmpfs_iovec vec = {out.data(), out.size()};
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    const auto next_u32 = [&]() -> uint32_t {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<uint32_t>(rng >> 32);
    };

    for (int i = 0; i < 64; i++) {
        uint64_t got = 0ULL;
        Bytes m3 = seed_t3;
        m3[next_u32() % m3.size()] ^= static_cast<uint8_t>((next_u32() % 255u) + 1u);
        if (i % 4 == 0) {
            m3.resize(next_u32() % m3.size());
        }
        const switch_decmpfs_xattr_req xreq = {
            SWITCH_DECMPFS_TYPE_ZLIB_XATTR, plain.size(), m3.data(), m3.size(), 0ULL, plain.size(), &vec, 1, nullptr};
        (void)switch_decmpfs_decompress_xattr(&xreq, &got);

        const std::pair<uint32_t, const Bytes *> rsrc_seeds[3] = {
            {SWITCH_DECMPFS_TYPE_ZLIB_RSRC, &seed_t4},
            {SWITCH_DECMPFS_TYPE_LZVN_RSRC, &seed_t8},
            {SWITCH_DECMPFS_TYPE_LZFSE_RSRC, &seed_t12},
        };
        for (const auto &rs : rsrc_seeds) {
            Bytes m = *rs.second;
            m[next_u32() % m.size()] ^= static_cast<uint8_t>((next_u32() % 255u) + 1u);
            if (i % 5 == 0) {
                m.resize(next_u32() % m.size());
            }
            MemReader mr = {&m, {}, 0, false};
            const switch_decmpfs_rsrc_req rreq = {rs.first,     plain.size(), m.size(), MemReadCallback, &mr, 0ULL,
                                                  plain.size(), &vec,         1,        nullptr};
            (void)switch_decmpfs_fetch_rsrc(&rreq, &got);
        }
    }
}

}  // namespace
