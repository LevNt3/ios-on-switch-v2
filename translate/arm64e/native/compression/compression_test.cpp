#include <bzlib.h>
#include <compression.h>
#include <gtest/gtest.h>
#include <zlib.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "translate/arm64e/native/splice_test_harness.h"

extern "C" {
#include "brotli/decode.h"
#include "lzma.h"

extern const void *BrotliGetDictionary(void);
extern const void *BrotliGetTransforms(void);
extern size_t BrotliTransformDictionaryWord(uint8_t *dst, const uint8_t *word, int len, const void *transforms,
                                            int transform_idx);
}

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/compression/compression_24B119.a64xsplice";

struct CompressionFixture : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

std::vector<uint8_t> makeCorpus(size_t n, uint32_t seed)
{
    std::vector<uint8_t> out(n);
    const char *phrase = "The quick brown fox jumps over the lazy dog. Cortex-A57 native compression test! ";
    size_t plen = strlen(phrase);
    uint32_t s = seed;
    for (size_t i = 0; i < n; i++) {
        if ((i % 97u) < 70u) {
            out[i] = static_cast<uint8_t>(phrase[(i + seed) % plen]);
        } else {
            s = s * 1664525u + 1013904223u;
            out[i] = static_cast<uint8_t>(s >> 24);
        }
    }
    return out;
}

std::vector<uint8_t> makeRandom(size_t n, uint32_t seed)
{
    std::vector<uint8_t> out(n);
    uint32_t s = seed;
    for (size_t i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        out[i] = static_cast<uint8_t>(s >> 24);
    }
    return out;
}

extern "C" void *mockZCalloc(void *, unsigned items, unsigned size)
{
    return calloc(items, size);
}

extern "C" void mockZCFree(void *, void *ptr)
{
    free(ptr);
}

extern "C" void *mockBzAlloc(void *, int items, int size)
{
    return malloc(static_cast<size_t>(items) * static_cast<size_t>(size));
}

extern "C" void mockBzFree(void *, void *ptr)
{
    free(ptr);
}

extern "C" void *mockBrotliAlloc(void *, size_t sz)
{
    return malloc(sz);
}

extern "C" void mockBrotliFree(void *, void *ptr)
{
    free(ptr);
}

extern "C" void *mockLzmaAlloc(size_t sz, const lzma_allocator *alloc)
{
    if (alloc && alloc->alloc)
        return alloc->alloc(alloc->opaque, 1, sz);
    return malloc(sz ? sz : 1);
}

extern "C" void *mockLzmaAllocZero(size_t sz, const lzma_allocator *alloc)
{
    if (alloc && alloc->alloc) {
        void *p = alloc->alloc(alloc->opaque, 1, sz);
        if (p)
            memset(p, 0, sz);
        return p;
    }
    return calloc(1, sz ? sz : 1);
}

extern "C" void mockLzmaFree(void *ptr, const lzma_allocator *alloc)
{
    if (alloc && alloc->free)
        alloc->free(alloc->opaque, ptr);
    else
        free(ptr);
}

int g_lzfse_fb_calls = 0;

extern "C" size_t mockLzfseFallback(uint8_t *, size_t, const uint8_t *, size_t, void *, int)
{
    g_lzfse_fb_calls++;
    return 0xDEAD;
}

int g_custom_zalloc_calls = 0;

extern "C" void *customZAlloc(void *, unsigned items, unsigned size)
{
    g_custom_zalloc_calls++;
    return calloc(items, size);
}

extern "C" void customZFree(void *, void *p)
{
    free(p);
}

TEST_F(CompressionFixture, PureArmv80AndCounts)
{
    EXPECT_EQ(b.nunits, 6u);
    EXPECT_EQ(b.nentries, 80u);
    ASSERT_EQ(verifyStrictArmv80(b, false), "");
}

TEST_F(CompressionFixture, ZlibFullInteropAndAppleAllocInfo)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "zlib_full",
                       {
                           {"0x2c92c9040+0", reinterpret_cast<const void *>(mockZCalloc)},
                           {"0x2c92c6180+0", reinterpret_cast<const void *>(mockZCFree)},
                           {"0x2c92c8814+0", reinterpret_cast<const void *>(mockZCalloc)},
                           {"0x2c92c881c+0", reinterpret_cast<const void *>(mockZCFree)},
                       }));

    auto f_c2 = u.entry<int (*)(Bytef *, uLongf *, const Bytef *, uLong, int)>("_compress2");
    auto f_u2 = u.entry<int (*)(Bytef *, uLongf *, const Bytef *, uLong *)>("_uncompress2");
    auto f_dinit2 = u.entry<int (*)(z_streamp, int, int, int, int, int, const char *, int)>("_deflateInit2_");
    auto f_def = u.entry<int (*)(z_streamp, int)>("_deflate");
    auto f_dend = u.entry<int (*)(z_streamp)>("_deflateEnd");
    auto f_iinit2 = u.entry<int (*)(z_streamp, int, const char *, int)>("_inflateInit2_");
    auto f_inf = u.entry<int (*)(z_streamp, int)>("_inflate");
    auto f_ireset = u.entry<int (*)(z_streamp)>("_inflateReset");
    auto f_iend = u.entry<int (*)(z_streamp)>("_inflateEnd");
    ASSERT_NE(f_c2, nullptr);
    ASSERT_NE(f_u2, nullptr);

    for (size_t sz : {0u, 1u, 17u, 4096u, 65537u}) {
        auto src = makeCorpus(sz, static_cast<uint32_t>(sz + 7));
        for (int lvl : {0, 1, 3, 6, 9}) {
            std::vector<uint8_t> comp(compressBound(sz) + 64);
            uLongf clen = comp.size();
            ASSERT_EQ(f_c2(comp.data(), &clen, src.data(), sz, lvl), Z_OK);

            std::vector<uint8_t> sys_out(sz + 1);
            uLongf sys_len = sz;
            ASSERT_EQ(uncompress(sys_out.data(), &sys_len, comp.data(), clen), Z_OK);
            ASSERT_EQ(sys_len, sz);
            EXPECT_EQ(memcmp(sys_out.data(), src.data(), sz), 0);

            std::vector<uint8_t> sys_comp(compressBound(sz) + 64);
            uLongf sclen = sys_comp.size();
            ASSERT_EQ(compress2(sys_comp.data(), &sclen, src.data(), sz, lvl), Z_OK);
            std::vector<uint8_t> our_out(sz + 1);
            uLongf olen = sz;
            uLong slen = sclen;
            ASSERT_EQ(f_u2(our_out.data(), &olen, sys_comp.data(), &slen), Z_OK);
            ASSERT_EQ(olen, sz);
            EXPECT_EQ(memcmp(our_out.data(), src.data(), sz), 0);
        }
    }

    auto src = makeCorpus(32768, 42);
    std::vector<uint8_t> gz(src.size() + 1024);
    z_stream ds{};

    struct AppleAllocInfo {
        alloc_func a;
        free_func f;
        void *o;
    } info{customZAlloc, customZFree, nullptr};

    ds.zalloc = reinterpret_cast<alloc_func>(u.tramp_vas["0x2c92c8814+0"]);
    ds.zfree = reinterpret_cast<free_func>(u.tramp_vas["0x2c92c881c+0"]);
    ds.opaque = &info;
    g_custom_zalloc_calls = 0;
    ASSERT_EQ(f_dinit2(&ds, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY, ZLIB_VERSION, sizeof(z_stream)), Z_OK);
    EXPECT_GT(g_custom_zalloc_calls, 0);
    ds.next_in = src.data();
    ds.avail_in = static_cast<uInt>(src.size());
    ds.next_out = gz.data();
    ds.avail_out = static_cast<uInt>(gz.size());
    ASSERT_EQ(f_def(&ds, Z_FINISH), Z_STREAM_END);
    size_t gz_len = ds.total_out;
    ASSERT_EQ(f_dend(&ds), Z_OK);

    z_stream is{};
    ASSERT_EQ(f_iinit2(&is, 15 + 16, ZLIB_VERSION, sizeof(z_stream)), Z_OK);
    for (int pass = 0; pass < 2; pass++) {
        std::vector<uint8_t> out(src.size());
        is.next_in = gz.data();
        is.avail_in = static_cast<uInt>(gz_len);
        is.next_out = out.data();
        is.avail_out = static_cast<uInt>(out.size());
        ASSERT_EQ(f_inf(&is, Z_FINISH), Z_STREAM_END);
        EXPECT_EQ(out, src);
        ASSERT_EQ(f_ireset(&is), Z_OK);
    }
    ASSERT_EQ(f_iend(&is), Z_OK);
}

TEST_F(CompressionFixture, Bzip2CoreInterop)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "bzip2_core",
                       {
                           {"0x2c76fd81c+0", reinterpret_cast<const void *>(mockBzAlloc)},
                           {"0x2c77030a0+0", reinterpret_cast<const void *>(mockBzFree)},
                       }));
    auto f_comp =
        u.entry<int (*)(char *, unsigned int *, char *, unsigned int, int, int, int)>("_BZ2_bzBuffToBuffCompress");
    auto f_decomp =
        u.entry<int (*)(char *, unsigned int *, char *, unsigned int, int, int)>("_BZ2_bzBuffToBuffDecompress");
    ASSERT_NE(f_comp, nullptr);
    ASSERT_NE(f_decomp, nullptr);

    char dummy = 0;
    for (size_t sz : {0u, 1u, 257u, 32768u}) {
        auto src = makeCorpus(sz, 99);
        char *src_p = sz ? reinterpret_cast<char *>(src.data()) : &dummy;
        std::vector<char> comp(sz + sz / 50 + 1024);
        unsigned int clen = static_cast<unsigned int>(comp.size());
        ASSERT_EQ(f_comp(comp.data(), &clen, src_p, static_cast<unsigned int>(sz), 5, 0, 30), BZ_OK);

        std::vector<char> sys_out(sz + 1);
        unsigned int slen = static_cast<unsigned int>(sz);
        ASSERT_EQ(BZ2_bzBuffToBuffDecompress(sys_out.data(), &slen, comp.data(), clen, 0, 0), BZ_OK);
        ASSERT_EQ(slen, sz);
        EXPECT_EQ(memcmp(sys_out.data(), src.data(), sz), 0);

        for (int small : {0, 1}) {
            std::vector<char> our_out(sz + 1);
            unsigned int olen = static_cast<unsigned int>(sz);
            ASSERT_EQ(f_decomp(our_out.data(), &olen, comp.data(), clen, small, 0), BZ_OK);
            ASSERT_EQ(olen, sz);
            EXPECT_EQ(memcmp(our_out.data(), src.data(), sz), 0);
        }
    }
}

TEST_F(CompressionFixture, LzfseAndLz4InteropWithAppleLibcompression)
{
    LoadedUnit ulzfse;
    ASSERT_TRUE(ulzfse.load(b, "lzfse_codec",
                            {
                                {"0x2c77704b4+4", reinterpret_cast<const void *>(mockLzfseFallback)},
                                {"0x2c7777264+4", reinterpret_cast<const void *>(mockLzfseFallback)},
                            }));
    auto f_lzfse_dec =
        ulzfse.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *, int)>(0x2c77704b4);
    auto f_lzfse_enc =
        ulzfse.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *, int)>(0x2c7777264);
    auto f_lzfse_ssz = ulzfse.entryByVa<size_t (*)(int)>(0x2c7777228);
    ASSERT_NE(f_lzfse_dec, nullptr);
    ASSERT_NE(f_lzfse_enc, nullptr);
    ASSERT_NE(f_lzfse_ssz, nullptr);

    std::vector<uint8_t> dscratch(0xb910);
    std::vector<uint8_t> escratch(f_lzfse_ssz(0x801));
    EXPECT_GE(escratch.size(), 0xa7160u);
    EXPECT_EQ(f_lzfse_ssz(0x891), 0x8ea60u);
    EXPECT_EQ(f_lzfse_ssz(0x802), 0xfd00u);

    for (auto src : {makeCorpus(512, 1), makeCorpus(32768, 2), makeRandom(16384, 3)}) {
        std::vector<uint8_t> comp(src.size() + 4096);
        size_t cn = f_lzfse_enc(comp.data(), comp.size(), src.data(), src.size(), escratch.data(), 0x801);
        ASSERT_GT(cn, 0u);
        std::vector<uint8_t> apple_out(src.size() + 16);
        size_t an =
            compression_decode_buffer(apple_out.data(), src.size(), comp.data(), cn, nullptr, COMPRESSION_LZFSE);
        ASSERT_EQ(an, src.size());
        EXPECT_EQ(memcmp(apple_out.data(), src.data(), src.size()), 0);

        std::vector<uint8_t> acomp(src.size() + 4096);
        size_t acn =
            compression_encode_buffer(acomp.data(), acomp.size(), src.data(), src.size(), nullptr, COMPRESSION_LZFSE);
        ASSERT_GT(acn, 0u);
        std::vector<uint8_t> our_out(src.size() + 16);
        size_t on = f_lzfse_dec(our_out.data(), src.size(), acomp.data(), acn, dscratch.data(), 0x801);
        ASSERT_EQ(on, src.size());
        EXPECT_EQ(memcmp(our_out.data(), src.data(), src.size()), 0);
    }
    g_lzfse_fb_calls = 0;
    EXPECT_EQ(f_lzfse_dec(nullptr, 0, nullptr, 0, dscratch.data(), 0x891), 0xDEADu);
    EXPECT_EQ(f_lzfse_enc(nullptr, 0, nullptr, 0, escratch.data(), 0x891), 0xDEADu);
    EXPECT_EQ(g_lzfse_fb_calls, 2);

    LoadedUnit ulz4;
    ASSERT_TRUE(ulz4.load(b, "lz4_codec"));
    auto f_lz4raw_dec = ulz4.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t)>(0x2c777589c);
    auto f_lz4raw_enc = ulz4.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *)>(0x2c77a029c);
    auto f_lz4_dec = ulz4.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t)>(0x2c777bd6c);
    auto f_lz4_enc = ulz4.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *)>(0x2c776a870);
    std::vector<uint8_t> lz4_scratch(0x8000);

    for (auto src : {makeCorpus(1024, 10), makeCorpus(150000, 11), makeRandom(70000, 12)}) {
        std::vector<uint8_t> comp(src.size() + 4096);
        size_t cn = f_lz4_enc(comp.data(), comp.size(), src.data(), src.size(), lz4_scratch.data());
        ASSERT_GT(cn, 4u);
        std::vector<uint8_t> apple_out(src.size() + 16);
        size_t an = compression_decode_buffer(apple_out.data(), src.size(), comp.data(), cn, nullptr, COMPRESSION_LZ4);
        ASSERT_EQ(an, src.size());
        EXPECT_EQ(memcmp(apple_out.data(), src.data(), src.size()), 0);

        std::vector<uint8_t> acomp(src.size() + 4096);
        size_t acn =
            compression_encode_buffer(acomp.data(), acomp.size(), src.data(), src.size(), nullptr, COMPRESSION_LZ4);
        ASSERT_GT(acn, 4u);
        std::vector<uint8_t> our_out(src.size() + 16);
        size_t on = f_lz4_dec(our_out.data(), src.size(), acomp.data(), acn);
        ASSERT_EQ(on, src.size());
        EXPECT_EQ(memcmp(our_out.data(), src.data(), src.size()), 0);
    }

    auto rsrc = makeCorpus(32768, 20);
    std::vector<uint8_t> rcomp(rsrc.size() + 4096);
    size_t rcn = f_lz4raw_enc(rcomp.data(), rcomp.size(), rsrc.data(), rsrc.size(), lz4_scratch.data());
    ASSERT_GT(rcn, 0u);
    std::vector<uint8_t> rout(rsrc.size());
    EXPECT_EQ(compression_decode_buffer(rout.data(), rout.size(), rcomp.data(), rcn, nullptr, COMPRESSION_LZ4_RAW),
              rsrc.size());
    EXPECT_EQ(rout, rsrc);
    std::fill(rout.begin(), rout.end(), 0);
    EXPECT_EQ(f_lz4raw_dec(rout.data(), rout.size(), rcomp.data(), rcn), rsrc.size());
    EXPECT_EQ(rout, rsrc);
}

TEST_F(CompressionFixture, BrotliCodecInteropWithAppleLibcompression)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "brotli_codec",
                       {
                           {"0x2c7770934+0", reinterpret_cast<const void *>(BrotliGetDictionary)},
                           {"0x2c77708d0+0", reinterpret_cast<const void *>(BrotliGetTransforms)},
                           {"0x2c7779448+0", reinterpret_cast<const void *>(BrotliTransformDictionaryWord)},
                           {"0x2c7774d88+0", reinterpret_cast<const void *>(mockBrotliAlloc)},
                           {"0x2c777249c+0", reinterpret_cast<const void *>(mockBrotliFree)},
                       }));
    auto f_dec_buf = u.entryByVa<size_t (*)(uint8_t *, size_t, const uint8_t *, size_t)>(0x2c77c5c2c);
    auto f_create = u.entryByVa<BrotliDecoderState *(*)(brotli_alloc_func, brotli_free_func, void *)>(0x2c7770728);
    auto f_stream = u.entryByVa<BrotliDecoderResult (*)(BrotliDecoderState *, size_t *, const uint8_t **, size_t *,
                                                        uint8_t **, size_t *)>(0x2c777327c);
    auto f_destroy = u.entryByVa<void (*)(BrotliDecoderState *)>(0x2c7772270);
    ASSERT_NE(f_dec_buf, nullptr);
    ASSERT_NE(f_create, nullptr);

    for (auto src : {makeCorpus(256, 30), makeCorpus(40000, 31), makeRandom(8192, 32)}) {
        std::vector<uint8_t> comp(src.size() + 4096);
        size_t cn =
            compression_encode_buffer(comp.data(), comp.size(), src.data(), src.size(), nullptr, COMPRESSION_BROTLI);
        ASSERT_GT(cn, 0u);

        std::vector<uint8_t> out(src.size());
        ASSERT_EQ(f_dec_buf(out.data(), out.size(), comp.data(), cn), src.size());
        EXPECT_EQ(out, src);

        BrotliDecoderState *st = f_create(nullptr, nullptr, nullptr);
        ASSERT_NE(st, nullptr);
        std::vector<uint8_t> sout(src.size());
        uint8_t *next_out = sout.data();
        size_t avail_out = sout.size();
        size_t pos = 0;
        BrotliDecoderResult res = BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT;
        while (res == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && pos < cn) {
            size_t chunk = std::min<size_t>(17, cn - pos);
            const uint8_t *next_in = comp.data() + pos;
            size_t avail_in = chunk;
            res = f_stream(st, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            pos += chunk - avail_in;
        }
        EXPECT_EQ(res, BROTLI_DECODER_RESULT_SUCCESS);
        EXPECT_EQ(avail_out, 0u);
        EXPECT_EQ(sout, src);
        f_destroy(st);
    }
}

TEST_F(CompressionFixture, LzmaCodecRoundTripAndHardwareCrc)
{
    LoadedUnit u;
    ASSERT_TRUE(u.load(b, "lzma_codec",
                       {
                           {"0x2c7eec7d8+0", reinterpret_cast<const void *>(mockLzmaAlloc)},
                           {"0x2c7eec808+0", reinterpret_cast<const void *>(mockLzmaAllocZero)},
                           {"0x2c7eec888+0", reinterpret_cast<const void *>(mockLzmaFree)},
                       }));

    auto f_crc32 = u.entry<uint32_t (*)(const uint8_t *, size_t, uint32_t)>("_lzma_crc32");
    auto f_crc64 = u.entry<uint64_t (*)(const uint8_t *, size_t, uint64_t)>("_lzma_crc64");
    auto f_easy_buf = u.entry<lzma_ret (*)(uint32_t, lzma_check, const lzma_allocator *, const uint8_t *, size_t,
                                           uint8_t *, size_t *, size_t)>("_lzma_easy_buffer_encode");
    auto f_strm_buf_dec = u.entry<lzma_ret (*)(uint64_t *, uint32_t, const lzma_allocator *, const uint8_t *, size_t *,
                                               size_t, uint8_t *, size_t *, size_t)>("_lzma_stream_buffer_decode");
    auto f_easy_enc = u.entry<lzma_ret (*)(lzma_stream *, uint32_t, lzma_check)>("_lzma_easy_encoder");
    auto f_auto_dec = u.entry<lzma_ret (*)(lzma_stream *, uint64_t, uint32_t)>("_lzma_auto_decoder");
    auto f_code = u.entry<lzma_ret (*)(lzma_stream *, lzma_action)>("_lzma_code");
    auto f_end = u.entry<void (*)(lzma_stream *)>("_lzma_end");
    ASSERT_NE(f_crc32, nullptr);
    ASSERT_NE(f_crc64, nullptr);
    ASSERT_NE(f_easy_buf, nullptr);
    ASSERT_NE(f_strm_buf_dec, nullptr);

    const uint8_t check_vec[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    EXPECT_EQ(f_crc32(check_vec, 9, 0), 0xCBF43926u);
    EXPECT_EQ(f_crc64(check_vec, 9, 0), 0x995DC9BBDF1939FAull);
    auto big = makeCorpus(8192, 50);
    EXPECT_EQ(f_crc32(big.data(), big.size(), 0x12345678u),
              static_cast<uint32_t>(crc32(0x12345678u, big.data(), static_cast<uInt>(big.size()))));

    for (lzma_check chk : {LZMA_CHECK_CRC32, LZMA_CHECK_CRC64, LZMA_CHECK_SHA256}) {
        std::vector<uint8_t> comp(big.size() + 4096);
        size_t out_pos = 0;
        ASSERT_EQ(f_easy_buf(2, chk, nullptr, big.data(), big.size(), comp.data(), &out_pos, comp.size()), LZMA_OK);

        std::vector<uint8_t> out(big.size());
        uint64_t memlimit = UINT64_MAX;
        size_t in_pos = 0, dec_pos = 0;
        ASSERT_EQ(
            f_strm_buf_dec(&memlimit, 0, nullptr, comp.data(), &in_pos, out_pos, out.data(), &dec_pos, out.size()),
            LZMA_OK);
        EXPECT_EQ(dec_pos, big.size());
        EXPECT_EQ(out, big);
    }

    lzma_stream estrm = LZMA_STREAM_INIT;
    ASSERT_EQ(f_easy_enc(&estrm, 1, LZMA_CHECK_CRC64), LZMA_OK);
    std::vector<uint8_t> scom(big.size() + 4096);
    estrm.next_in = big.data();
    estrm.avail_in = big.size();
    estrm.next_out = scom.data();
    estrm.avail_out = scom.size();
    ASSERT_EQ(f_code(&estrm, LZMA_FINISH), LZMA_STREAM_END);
    size_t scom_len = estrm.total_out;
    f_end(&estrm);

    lzma_stream dstrm = LZMA_STREAM_INIT;
    ASSERT_EQ(f_auto_dec(&dstrm, UINT64_MAX, 0), LZMA_OK);
    std::vector<uint8_t> sdec(big.size());
    dstrm.next_in = scom.data();
    dstrm.avail_in = scom_len;
    dstrm.next_out = sdec.data();
    dstrm.avail_out = sdec.size();
    ASSERT_EQ(f_code(&dstrm, LZMA_FINISH), LZMA_STREAM_END);
    EXPECT_EQ(dstrm.total_out, big.size());
    EXPECT_EQ(sdec, big);
    f_end(&dstrm);
}

}  // namespace
