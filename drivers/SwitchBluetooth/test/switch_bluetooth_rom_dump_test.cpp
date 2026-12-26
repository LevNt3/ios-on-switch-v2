// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <vector>

#include "drivers/SwitchBluetooth/SwitchBluetoothRomDump.h"

namespace {

struct ChunkCall {
    uint32_t addr;
    uint8_t len;
};

struct FakeMemory {
    uint32_t base = 0u;
    uint32_t mappedEnd = 0u;
    int unmappedError = EIO;
    int failWriteAtCall = -1;
    int writeError = ENOSPC;
    int writeCalls = 0;
    std::vector<ChunkCall> reads;
    std::vector<uint8_t> written;

    FakeMemory(uint32_t baseAddr, uint32_t endAddr, int unmappedErr = EIO, int failWriteCall = -1,
               int writeErr = ENOSPC)
        : base(baseAddr), mappedEnd(endAddr), unmappedError(unmappedErr), failWriteAtCall(failWriteCall),
          writeError(writeErr)
    {}

    static uint8_t byteAt(uint32_t addr)
    {
        return static_cast<uint8_t>((addr * 131u) ^ (addr >> 8) ^ (addr >> 16) ^ 0x5au);
    }

    static int readChunk(uint32_t addr, uint8_t *out, uint8_t len, void *ctx)
    {
        auto *mem = static_cast<FakeMemory *>(ctx);
        mem->reads.push_back({addr, len});
        if (addr < mem->base || addr > mem->mappedEnd || len > mem->mappedEnd - addr)
            return mem->unmappedError;
        for (uint8_t i = 0; i < len; ++i)
            out[i] = byteAt(addr + i);
        return 0;
    }

    static int writeBytes(const uint8_t *data, uint32_t len, void *ctx)
    {
        auto *mem = static_cast<FakeMemory *>(ctx);
        if (mem->failWriteAtCall >= 0 && mem->writeCalls == mem->failWriteAtCall)
            return mem->writeError;
        ++mem->writeCalls;
        mem->written.insert(mem->written.end(), data, data + len);
        return 0;
    }
};

void expectPattern(const std::vector<uint8_t> &bytes, uint32_t base)
{
    for (size_t i = 0; i < bytes.size(); ++i)
        ASSERT_EQ(bytes[i], FakeMemory::byteAt(base + static_cast<uint32_t>(i))) << "offset " << i;
}

TEST(SwitchBluetoothRomDump, ReadRamParamsEncodesLittleEndianAddressAndLength)
{
    uint8_t params[5] = {};
    switch_bt_read_ram_params(params, 0x12345678u, 248u);
    EXPECT_EQ(params[0], 0x78u);
    EXPECT_EQ(params[1], 0x56u);
    EXPECT_EQ(params[2], 0x34u);
    EXPECT_EQ(params[3], 0x12u);
    EXPECT_EQ(params[4], 248u);

    switch_bt_read_ram_params(params, 0x0021a000u, 128u);
    EXPECT_EQ(params[0], 0x00u);
    EXPECT_EQ(params[1], 0xa0u);
    EXPECT_EQ(params[2], 0x21u);
    EXPECT_EQ(params[3], 0x00u);
    EXPECT_EQ(params[4], 128u);
}

TEST(SwitchBluetoothRomDump, ReadRamReplyLenValidatesStatusAndBounds)
{
    uint8_t reply[255] = {};
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 249u, 248u), 248u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 252u, 248u), 248u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 248u, 248u), 0u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 0u, 1u), 0u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 1u, 0u), 0u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(nullptr, 249u, 248u), 0u);
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 255u, 255u), 0u);

    reply[0] = 0x12u;
    EXPECT_EQ(switch_bt_read_ram_reply_len(reply, 249u, 248u), 0u);
}

TEST(SwitchBluetoothRomDump, PlanMatchesBcm4356A3Layout)
{
    size_t count = 0;
    const switch_bt_dump_region_spec *plan = switch_bt_dump_plan(&count);
    ASSERT_NE(plan, nullptr);
    ASSERT_EQ(count, 3u);

    EXPECT_STREQ(plan[0].filename, "bt-rom.bin");
    EXPECT_EQ(plan[0].base, 0x00000000u);
    EXPECT_EQ(plan[0].guaranteed_len, 0x00090000u);
    EXPECT_EQ(plan[0].probe_end, 0x000d0000u);
    EXPECT_EQ(plan[0].probe_step, 0x00001000u);
    EXPECT_EQ(switch_bt_dump_region_max_len(&plan[0]), 0x000d0000u);

    EXPECT_STREQ(plan[1].filename, "bt-sram.bin");
    EXPECT_EQ(plan[1].base, 0x000d0000u);
    EXPECT_EQ(plan[1].guaranteed_len, 0x00008000u);
    EXPECT_EQ(plan[1].probe_end, 0x000f0000u);
    EXPECT_EQ(plan[1].probe_step, 0x00001000u);
    EXPECT_EQ(switch_bt_dump_region_max_len(&plan[1]), 0x00020000u);

    EXPECT_STREQ(plan[2].filename, "bt-ram.bin");
    EXPECT_EQ(plan[2].base, 0x00200000u);
    EXPECT_EQ(plan[2].guaranteed_len, 0x0001a000u);
    EXPECT_EQ(plan[2].probe_end, 0x00240000u);
    EXPECT_EQ(plan[2].probe_step, 0x00001000u);
    EXPECT_EQ(switch_bt_dump_region_max_len(&plan[2]), 0x00040000u);
}

TEST(SwitchBluetoothRomDump, ChunksExactMultipleAndNonMultipleSizes)
{
    {
        const switch_bt_dump_region_spec spec = {"aligned.bin", 0x1000u, 248u * 3u, 0x1000u + 248u * 3u, 0x1000u};
        FakeMemory mem{0x1000u, 0x2000u};
        switch_bt_dump_result res = {};
        ASSERT_EQ(switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
        EXPECT_EQ(res.bytes_written, 248u * 3u);
        EXPECT_EQ(res.guaranteed_written, 248u * 3u);
        EXPECT_EQ(res.tail_written, 0u);
        EXPECT_EQ(res.probe_error, 0);
        ASSERT_EQ(mem.reads.size(), 3u);
        EXPECT_EQ(mem.reads[0].addr, 0x1000u);
        EXPECT_EQ(mem.reads[0].len, 248u);
        EXPECT_EQ(mem.reads[1].addr, 0x1000u + 248u);
        EXPECT_EQ(mem.reads[1].len, 248u);
        EXPECT_EQ(mem.reads[2].addr, 0x1000u + 496u);
        EXPECT_EQ(mem.reads[2].len, 248u);
        ASSERT_EQ(mem.written.size(), 248u * 3u);
        expectPattern(mem.written, 0x1000u);
    }

    {
        const switch_bt_dump_region_spec spec = {"short-tail.bin", 0x2000u, 248u * 2u + 17u, 0u, 0x1000u};
        FakeMemory mem{0x2000u, 0x3000u};
        switch_bt_dump_result res = {};
        ASSERT_EQ(switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
        EXPECT_EQ(res.bytes_written, 513u);
        ASSERT_EQ(mem.reads.size(), 3u);
        EXPECT_EQ(mem.reads[0].len, 248u);
        EXPECT_EQ(mem.reads[1].len, 248u);
        EXPECT_EQ(mem.reads[2].addr, 0x2000u + 496u);
        EXPECT_EQ(mem.reads[2].len, 17u);
        ASSERT_EQ(mem.written.size(), 513u);
        expectPattern(mem.written, 0x2000u);
    }

    {
        const switch_bt_dump_region_spec spec = {"tiny.bin", 0x3000u, 13u, 0u, 0x1000u};
        FakeMemory mem{0x3000u, 0x4000u};
        switch_bt_dump_result res = {};
        ASSERT_EQ(switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
        EXPECT_EQ(res.bytes_written, 13u);
        ASSERT_EQ(mem.reads.size(), 1u);
        EXPECT_EQ(mem.reads[0].len, 13u);
        expectPattern(mem.written, 0x3000u);
    }
}

TEST(SwitchBluetoothRomDump, GuaranteedRegionErrorPropagatesAndPreservesPriorBytes)
{
    const switch_bt_dump_region_spec spec = {"err.bin", 0x10000u, 0x2000u, 0x14000u, 0x1000u};
    FakeMemory mem{0x10000u, 0x10000u + 248u * 3u, EPROTO};
    switch_bt_dump_result res = {};

    const int err = switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res);
    EXPECT_EQ(err, EPROTO);
    EXPECT_EQ(res.guaranteed_written, 248u * 3u);
    EXPECT_EQ(res.tail_written, 0u);
    EXPECT_EQ(res.bytes_written, 248u * 3u);
    EXPECT_EQ(res.probe_error, 0);
    ASSERT_EQ(mem.reads.size(), 4u);
    ASSERT_EQ(mem.written.size(), 248u * 3u);
    expectPattern(mem.written, 0x10000u);
}

TEST(SwitchBluetoothRomDump, ProbedTailStopsCleanlyAtFirstUnmappedPage)
{
    const switch_bt_dump_region_spec spec = {"probe.bin", 0x90000u, 0x1000u, 0x96000u, 0x1000u};
    // 1 guaranteed page (0x90000..0x91000) + 2 valid tail pages (0x91000..0x93000); 0x93000 is unmapped.
    FakeMemory mem{0x90000u, 0x93000u, EIO};
    switch_bt_dump_result res = {};

    ASSERT_EQ(switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
    EXPECT_EQ(res.guaranteed_written, 0x1000u);
    EXPECT_EQ(res.tail_written, 0x2000u);
    EXPECT_EQ(res.bytes_written, 0x3000u);
    EXPECT_EQ(res.probe_error, EIO);
    ASSERT_EQ(mem.written.size(), 0x3000u);
    expectPattern(mem.written, 0x90000u);

    // Every chunk in the tail must stay inside a single 4 KiB page and the failing read must be right at 0x93000.
    for (const ChunkCall &call : mem.reads) {
        if (call.addr >= 0x91000u)
            EXPECT_EQ(call.addr / 0x1000u, (call.addr + call.len - 1u) / 0x1000u);
    }
    ASSERT_FALSE(mem.reads.empty());
    EXPECT_EQ(mem.reads.back().addr, 0x93000u);
    EXPECT_EQ(mem.reads.back().len, SWITCH_BT_READ_RAM_CHUNK);
}

TEST(SwitchBluetoothRomDump, ProbedTailImmediateFailurePreservesGuaranteedBytes)
{
    const switch_bt_dump_region_spec spec = {"immediate.bin", 0xd0000u, 0x2000u, 0xd8000u, 0x1000u};
    FakeMemory mem{0xd0000u, 0xd2000u, ETIMEDOUT};
    switch_bt_dump_result res = {};

    ASSERT_EQ(switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
    EXPECT_EQ(res.guaranteed_written, 0x2000u);
    EXPECT_EQ(res.tail_written, 0u);
    EXPECT_EQ(res.bytes_written, 0x2000u);
    EXPECT_EQ(res.probe_error, ETIMEDOUT);
    ASSERT_EQ(mem.written.size(), 0x2000u);
    expectPattern(mem.written, 0xd0000u);
    EXPECT_EQ(mem.reads.back().addr, 0xd2000u);
}

TEST(SwitchBluetoothRomDump, WriteErrorDuringTailProbePropagates)
{
    const switch_bt_dump_region_spec spec = {"write-err.bin", 0x200000u, 248u, 0x202000u, 0x1000u};
    FakeMemory mem{0x200000u, 0x202000u, EIO, 2, ENOSPC};
    switch_bt_dump_result res = {};

    const int err = switch_bt_dump_region(&spec, &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res);
    EXPECT_EQ(err, ENOSPC);
    EXPECT_EQ(res.guaranteed_written, 248u);
    EXPECT_EQ(res.tail_written, 248u);
    EXPECT_EQ(res.bytes_written, 496u);
    EXPECT_EQ(res.probe_error, 0);
    ASSERT_EQ(mem.written.size(), 496u);
    expectPattern(mem.written, 0x200000u);
}

TEST(SwitchBluetoothRomDump, FullPlanDumpsThreeRegionsAcrossSimulatedMemoryMap)
{
    size_t count = 0;
    const switch_bt_dump_region_spec *plan = switch_bt_dump_plan(&count);
    ASSERT_EQ(count, 3u);

    const uint32_t mappedEnds[3] = {0x000a0000u, 0x000e0000u, 0x00220000u};
    const uint32_t expectedSizes[3] = {0x000a0000u, 0x00010000u, 0x00020000u};
    for (size_t i = 0; i < count; ++i) {
        FakeMemory mem{plan[i].base, mappedEnds[i], EIO};
        switch_bt_dump_result res = {};
        ASSERT_EQ(switch_bt_dump_region(&plan[i], &FakeMemory::readChunk, &FakeMemory::writeBytes, &mem, &res), 0);
        EXPECT_EQ(res.guaranteed_written, plan[i].guaranteed_len);
        EXPECT_EQ(res.bytes_written, expectedSizes[i]);
        EXPECT_EQ(res.probe_error, EIO);
        ASSERT_EQ(mem.written.size(), expectedSizes[i]);
        expectPattern(mem.written, plan[i].base);
    }
}

}  // namespace
