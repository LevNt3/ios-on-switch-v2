// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <compression.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"

extern "C" {
size_t switch_lzfse_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                                  size_t scratch_size);
size_t switch_lzvn_kernel_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size);
size_t lzvn_encode_scratch_size(void);
size_t lzvn_encode_buffer(void *dst, size_t dst_size, const void *src, size_t src_size, void *work);
}

namespace {

using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

std::vector<uint8_t> makeSamplePayload(size_t size)
{
    std::vector<uint8_t> out(size);
    static constexpr const char kPattern[] =
        "SwitchLzfse decmpfs unaligned normal-memory decompression check 0123456789 ";
    const size_t patternLen = sizeof(kPattern) - 1u;
    for (size_t i = 0; i < size; ++i)
        out[i] = static_cast<uint8_t>(kPattern[i % patternLen] ^ ((i / 257u) & 0x1fu));
    return out;
}

TEST(SwitchLzfseBuildFlags, DoesNotPassStrictAlignToKernelDecompressor)
{
    const CodeText build(SourceText("../BUILD.bazel"));
    EXPECT_FALSE(build.has("-mstrict-align"));
    EXPECT_TRUE(build.has("-mgeneral-regs-only"));
}

TEST(SwitchLzfseDecode, DecodesLzfseAndLzvnAtEveryByteAlignment)
{
    const std::vector<uint8_t> plain = makeSamplePayload(32768);
    std::vector<uint8_t> compressedLzfse(plain.size() + 4096u);
    const size_t lzfseSize = compression_encode_buffer(compressedLzfse.data(), compressedLzfse.size(), plain.data(),
                                                       plain.size(), nullptr, COMPRESSION_LZFSE);
    ASSERT_GT(lzfseSize, 0u);
    ASSERT_LT(lzfseSize, plain.size());

    std::vector<uint8_t> compressedLzvn(plain.size() + 4096u);
    std::vector<uint8_t> lzvnWork(lzvn_encode_scratch_size());
    const size_t lzvnSize =
        lzvn_encode_buffer(compressedLzvn.data(), compressedLzvn.size(), plain.data(), plain.size(), lzvnWork.data());
    ASSERT_GT(lzvnSize, 0u);
    ASSERT_LT(lzvnSize, plain.size());

    std::vector<uint8_t> scratch(65536u);
    std::vector<uint8_t> srcBuf(plain.size() + 4096u + 16u);
    std::vector<uint8_t> dstBuf(plain.size() + 16u);

    for (size_t align = 0; align < 8u; ++align) {
        memcpy(srcBuf.data() + align, compressedLzfse.data(), lzfseSize);
        memset(dstBuf.data(), 0xcc, dstBuf.size());
        const size_t gotLzfse = switch_lzfse_kernel_decode(dstBuf.data() + align, plain.size(), srcBuf.data() + align,
                                                           lzfseSize, scratch.data(), scratch.size());
        ASSERT_EQ(gotLzfse, plain.size()) << "LZFSE align=" << align;
        EXPECT_EQ(memcmp(dstBuf.data() + align, plain.data(), plain.size()), 0) << "LZFSE align=" << align;

        memcpy(srcBuf.data() + align, compressedLzvn.data(), lzvnSize);
        memset(dstBuf.data(), 0xcc, dstBuf.size());
        const size_t gotLzvn =
            switch_lzvn_kernel_decode(dstBuf.data() + align, plain.size(), srcBuf.data() + align, lzvnSize);
        ASSERT_EQ(gotLzvn, plain.size()) << "LZVN align=" << align;
        EXPECT_EQ(memcmp(dstBuf.data() + align, plain.data(), plain.size()), 0) << "LZVN align=" << align;
    }
}

}  // namespace
