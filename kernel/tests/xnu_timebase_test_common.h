// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared host checks for switch_timebase_{21H461,24B119}.h (included after the pinned header).
#pragma once
#include <gtest/gtest.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <random>

namespace {
constexpr uint64_t kChunkFileoff = SWITCH_TB_PAGE_FILEOFF + SWITCH_TB_CHUNK_OFFSET;

std::array<uint8_t, SWITCH_TB_CHUNK_SIZE> StockChunk()
{
    std::array<uint8_t, SWITCH_TB_CHUNK_SIZE> chunk;
    chunk.fill(0x5a);
    std::memcpy(chunk.data() + SWITCH_TB_INSN_OFFSET, switch_tb_stock, sizeof(switch_tb_stock));
    return chunk;
}

void VerifyExactCacheIdentity()
{
    std::array<uint8_t, SWITCH_TB_UUID_OFFSET + 16> header{};
    std::memcpy(header.data(), switch_tb_magic, sizeof(switch_tb_magic));
    std::memcpy(header.data() + SWITCH_TB_UUID_OFFSET, switch_tb_uuid, sizeof(switch_tb_uuid));
    ASSERT_TRUE(switch_tb_header(header.data(), header.size()));
    EXPECT_FALSE(switch_tb_header(header.data(), header.size() - 1));
    for (unsigned i = 0; i < 32; ++i) {
        const unsigned offset = i < 16 ? i : SWITCH_TB_UUID_OFFSET + i - 16;
        header[offset] ^= 1;
        EXPECT_FALSE(switch_tb_header(header.data(), header.size()));
        header[offset] ^= 1;
    }
}

void VerifyOnlyConversionChanges()
{
    auto chunk = StockChunk();
    auto expected = chunk;
    std::memcpy(expected.data() + SWITCH_TB_INSN_OFFSET, switch_tb_native, sizeof(switch_tb_native));
    ASSERT_TRUE(switch_tb_patch(chunk.data(), chunk.size(), kChunkFileoff));
    EXPECT_EQ(chunk, expected);
    for (size_t i = 0; i < sizeof(switch_tb_stock); ++i) {
        chunk = StockChunk();
        chunk[SWITCH_TB_INSN_OFFSET + i] ^= 1;
        const auto before = chunk;
        EXPECT_FALSE(switch_tb_patch(chunk.data(), chunk.size(), kChunkFileoff));
        EXPECT_EQ(chunk, before);
    }
    chunk = StockChunk();
    EXPECT_FALSE(switch_tb_patch(chunk.data(), chunk.size() - 1, kChunkFileoff));
    EXPECT_FALSE(switch_tb_patch(chunk.data(), chunk.size(), kChunkFileoff + 1));
    EXPECT_EQ(chunk, StockChunk());
}

template <typename CheckFn> void VerifyTimebaseDomain(CheckFn &&check)
{
    for (uint64_t ns = 0; ns < 12500; ++ns)
        check(ns);
    for (uint64_t ns : {UINT64_C(60'050'000'000), UINT64_C(3'600'050'000'000), UINT64_MAX / 3, UINT64_MAX / 3 + 1,
                        UINT64_MAX / 2 - 1, UINT64_MAX / 2, UINT64_MAX})
        check(ns);
    std::mt19937_64 random(0x19200000);
    for (unsigned i = 0; i < 100000; ++i)
        check(random());
}
}  // namespace
