// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

#include "drivers/TegraGM20B/SwitchGpuCdeLayout.h"

namespace {

std::vector<uint8_t> readFirmware()
{
    std::ifstream in(GPU2CDE_BIN, std::ios::binary | std::ios::ate);
    EXPECT_TRUE(in.is_open()) << "failed to open " << GPU2CDE_BIN;
    const auto sz = in.tellg();
    EXPECT_GT(sz, 0);
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    in.read(reinterpret_cast<char *>(bytes.data()), sz);
    EXPECT_TRUE(in.good());
    return bytes;
}

uint32_t readU32(const std::vector<uint8_t> &buf, uint64_t off)
{
    uint32_t v = 0;
    memcpy(&v, buf.data() + off, sizeof(v));
    return v;
}

uint64_t readU64(const std::vector<uint8_t> &buf, uint64_t off)
{
    uint64_t v = 0;
    memcpy(&v, buf.data() + off, sizeof(v));
    return v;
}

uint64_t readPatchedField(const std::vector<uint8_t> &buf, uint64_t off, uint32_t type)
{
    if (type == SWITCH_GPU_CDE_TYPE_U32)
        return readU32(buf, off);
    uint64_t v = readU64(buf, off);
    if (type == SWITCH_GPU_CDE_TYPE_U64_BIG)
        v = (v >> 32) | (v << 32);
    return v;
}

uint64_t applyShiftMask(uint64_t value, int64_t dataOffset, int32_t shift, uint64_t mask)
{
    uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(value) + dataOffset);
    if (shift >= 0)
        v = shift < 64 ? (v << shift) : 0ULL;
    else
        v = -shift < 64 ? (v >> -shift) : 0ULL;
    return v & mask;
}

const switch_gpu_cde_hdr_param *findParam(const switch_gpu_cde_image &img, uint32_t id)
{
    for (uint32_t i = 0; i < img.num_params; ++i)
        if (img.params[i].id == id)
            return &img.params[i];
    return nullptr;
}

struct SlotStorage {
    std::vector<uint8_t> bufs[3];
    uint8_t *ptrs[3] = {};
    uint64_t vas[3] = {0x10000000ULL, 0x10010000ULL, 0x10020000ULL};

    void alloc(const switch_gpu_cde_image &img)
    {
        for (uint32_t i = 0; i < 3; ++i) {
            bufs[i].resize(static_cast<size_t>(img.bufs[i].num_bytes));
            ptrs[i] = bufs[i].data();
        }
    }
};

switch_gpu_cde_job_params baseJob()
{
    switch_gpu_cde_job_params job = {};
    job.comptags_per_cacheline = 4;
    job.gpu_configuration = 0;
    job.gobs_per_comptagline_per_slice = 2;
    job.comptag_offset = 17;
    job.comptag_lines = 450;
    job.backingstore_va = 0x100200000ULL;
    job.backingstore_size = 0x40000ULL;
    job.backingstore_base_hw = 0x800123u;
    job.source_pre_smmu_addr = 0x543210000ULL;
    job.destination_va = 0x200300000ULL;
    job.destination_size = 20480u;
    job.compbits_hoffset = 0;
    job.compbits_voffset = 0;
    job.width = 720;
    job.height = 1280;
    job.block_height_log2 = 4;
    job.mode = SWITCH_GPU_CDE_MODE_H;
    return job;
}

TEST(SwitchGpuCdeLayout, ParsesRealFirmwareAndRejectsCorruptInputs)
{
    const auto fw = readFirmware();
    ASSERT_EQ(fw.size(), 28308u);

    switch_gpu_cde_image img = {};
    ASSERT_EQ(switch_gpu_cde_parse(fw.data(), fw.size(), &img), 0);
    EXPECT_EQ(img.version, SWITCH_GPU_CDE_FW_VERSION);
    EXPECT_EQ(img.required_class, SWITCH_GPU_CDE_REQUIRED_CLASS);
    EXPECT_EQ(img.num_bufs, 3u);
    EXPECT_EQ(img.bufs[0].num_bytes, 164u);
    EXPECT_EQ(img.bufs[1].num_bytes, 72u);
    EXPECT_EQ(img.bufs[2].num_bytes, 24320u);
    EXPECT_EQ(img.num_init_cmds, 1u);
    EXPECT_EQ(img.num_convert_cmds, 1u);
    EXPECT_TRUE(img.has_array[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET]);
    EXPECT_TRUE(img.has_array[SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT]);
    EXPECT_TRUE(img.has_array[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND]);
    EXPECT_EQ(img.num_bufs + img.num_replaces + img.num_params + 1u + 2u + 3u, 77u);

    EXPECT_NE(switch_gpu_cde_parse(nullptr, fw.size(), &img), 0);
    EXPECT_NE(switch_gpu_cde_parse(fw.data(), 4, &img), 0);
    EXPECT_NE(switch_gpu_cde_parse(fw.data(), fw.size() - 1, &img), 0);

    auto badVersion = fw;
    badVersion[0] = 2;
    EXPECT_NE(switch_gpu_cde_parse(badVersion.data(), badVersion.size(), &img), 0);

    auto badElem = fw;
    uint32_t badType = 99;
    memcpy(badElem.data() + 8, &badType, sizeof(badType));
    EXPECT_NE(switch_gpu_cde_parse(badElem.data(), badElem.size(), &img), 0);
}

TEST(SwitchGpuCdeLayout, CompbitsSizingMatchesHardwired128ByteRowStride)
{
    EXPECT_EQ(switch_gpu_cde_compbits_bytes(720, 1280, SWITCH_GPU_CDE_MODE_H), 20480u);
    EXPECT_EQ(switch_gpu_cde_compbits_pages(720, 1280, SWITCH_GPU_CDE_MODE_H), 5u);

    EXPECT_EQ(switch_gpu_cde_compbits_bytes(1280, 720, SWITCH_GPU_CDE_MODE_V), 20480u);
    EXPECT_EQ(switch_gpu_cde_compbits_pages(1280, 720, SWITCH_GPU_CDE_MODE_V), 5u);

    EXPECT_EQ(switch_gpu_cde_compbits_bytes(720, 1280, SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V), 32768u);
    EXPECT_EQ(switch_gpu_cde_compbits_pages(720, 1280, SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V), 8u);

    EXPECT_EQ(switch_gpu_cde_compbits_bytes(4096, 4096, SWITCH_GPU_CDE_MODE_H), 65536u);
    EXPECT_EQ(switch_gpu_cde_compbits_pages(4096, 4096, SWITCH_GPU_CDE_MODE_H), 16u);

    EXPECT_EQ(switch_gpu_cde_compbits_bytes(0, 1280, SWITCH_GPU_CDE_MODE_H), 0u);
    EXPECT_EQ(switch_gpu_cde_compbits_bytes(720, 0, SWITCH_GPU_CDE_MODE_H), 0u);
    EXPECT_EQ(switch_gpu_cde_compbits_bytes(4097, 1280, SWITCH_GPU_CDE_MODE_H), 0u);
    EXPECT_EQ(switch_gpu_cde_compbits_bytes(720, 4097, SWITCH_GPU_CDE_MODE_H), 0u);
    EXPECT_EQ(switch_gpu_cde_compbits_bytes(720, 1280, SWITCH_GPU_CDE_MODE_NONE), 0u);
}

TEST(SwitchGpuCdeLayout, PatchValueHandlesU64BigSwapAndPartialMasks)
{
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));

    const uint64_t seedBig = 0x1122334455667788ULL;
    const uint64_t seedSwapped = (seedBig >> 32) | (seedBig << 32);
    memcpy(buf + 4, &seedSwapped, sizeof(seedSwapped));
    ASSERT_EQ(switch_gpu_cde_patch_value(buf, sizeof(buf), 4, SWITCH_GPU_CDE_TYPE_U64_BIG, 0, 0x000000ffffffffffULL,
                                         0x000000ab12345678ULL),
              0);
    uint64_t outSwapped = 0;
    memcpy(&outSwapped, buf + 4, sizeof(outSwapped));
    const uint64_t outLogical = (outSwapped >> 32) | (outSwapped << 32);
    EXPECT_EQ(outLogical, 0x112233ab12345678ULL);

    uint32_t lo = 0, hi = 0;
    memcpy(&hi, buf + 4, 4);
    memcpy(&lo, buf + 8, 4);
    EXPECT_EQ(hi, 0x112233abu);
    EXPECT_EQ(lo, 0x12345678u);
}

TEST(SwitchGpuCdeLayout, HPassPatchingPreservesDataOffsetU64BigAnd35BitSmmuAddr)
{
    const auto fw = readFirmware();
    switch_gpu_cde_image img = {};
    ASSERT_EQ(switch_gpu_cde_parse(fw.data(), fw.size(), &img), 0);

    SlotStorage slot;
    slot.alloc(img);
    ASSERT_EQ(switch_gpu_cde_init_slot(&img, fw.data(), slot.ptrs, slot.vas, 3), 0);

    const switch_gpu_cde_job_params job = baseJob();
    ASSERT_EQ(switch_gpu_cde_patch_job(&img, slot.ptrs, 3, &job), 0);

    for (uint32_t i = 0; i < img.num_replaces; ++i) {
        const auto &r = img.replaces[i];
        const uint64_t expected =
            applyShiftMask(slot.vas[r.source_buf] + r.source_byte_offset, 0, r.shift, r.mask);
        const uint64_t actual = readPatchedField(slot.bufs[r.target_buf], r.target_byte_offset, r.type) & r.mask;
        EXPECT_EQ(actual, expected) << "replace[" << i << "]";
    }

    const auto *srcSmmu = findParam(img, SWITCH_GPU_CDE_PARAM_SOURCE_SMMU_ADDR);
    ASSERT_NE(srcSmmu, nullptr);
    const uint64_t expectedSmmu =
        applyShiftMask(job.source_pre_smmu_addr, srcSmmu->data_offset, srcSmmu->shift, srcSmmu->mask);
    const uint64_t patchedSmmu =
        readPatchedField(slot.bufs[srcSmmu->target_buf], srcSmmu->target_byte_offset, srcSmmu->type) & srcSmmu->mask;
    EXPECT_EQ(patchedSmmu, expectedSmmu);
    EXPECT_NE(patchedSmmu, applyShiftMask(job.source_pre_smmu_addr ^ (1ULL << 34), srcSmmu->data_offset,
                                          srcSmmu->shift, srcSmmu->mask));
    EXPECT_NE(patchedSmmu, applyShiftMask(job.source_pre_smmu_addr ^ (1ULL << 33), srcSmmu->data_offset,
                                          srcSmmu->shift, srcSmmu->mask));

    const auto *dstSize = findParam(img, SWITCH_GPU_CDE_PARAM_DESTINATION_SIZE);
    ASSERT_NE(dstSize, nullptr);
    EXPECT_EQ(dstSize->data_offset, -1);
    const uint64_t expectedDstSize =
        applyShiftMask(job.destination_size, dstSize->data_offset, dstSize->shift, dstSize->mask);
    EXPECT_EQ(readPatchedField(slot.bufs[dstSize->target_buf], dstSize->target_byte_offset, dstSize->type) &
                  dstSize->mask,
              expectedDstSize);

    const auto *hLaunch1 = findParam(img, SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD1);
    const auto *hLaunch2 = findParam(img, SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD2);
    const auto *vLaunch1 = findParam(img, SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD1);
    const auto *vLaunch2 = findParam(img, SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD2);
    ASSERT_NE(hLaunch1, nullptr);
    ASSERT_NE(hLaunch2, nullptr);
    ASSERT_NE(vLaunch1, nullptr);
    ASSERT_NE(vLaunch2, nullptr);
    EXPECT_EQ(readU32(slot.bufs[hLaunch1->target_buf], hLaunch1->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][0]);
    EXPECT_EQ(readU32(slot.bufs[hLaunch2->target_buf], hLaunch2->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][1]);
    EXPECT_EQ(readU32(slot.bufs[vLaunch1->target_buf], vLaunch1->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][2]);
    EXPECT_EQ(readU32(slot.bufs[vLaunch2->target_buf], vLaunch2->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][3]);

    const auto *hGridW = findParam(img, SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_WIDTH);
    const auto *hGridH = findParam(img, SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_HEIGHT);
    ASSERT_NE(hGridW, nullptr);
    ASSERT_NE(hGridH, nullptr);
    EXPECT_EQ(readPatchedField(slot.bufs[hGridW->target_buf], hGridW->target_byte_offset, hGridW->type) & hGridW->mask,
              applyShiftMask(3u, hGridW->data_offset, hGridW->shift, hGridW->mask));
    EXPECT_EQ(readPatchedField(slot.bufs[hGridH->target_buf], hGridH->target_byte_offset, hGridH->type) & hGridH->mask,
              applyShiftMask(20u, hGridH->data_offset, hGridH->shift, hGridH->mask));
}

TEST(SwitchGpuCdeLayout, VPassSelectsLargeOrSmallProgramAndNopsHPass)
{
    const auto fw = readFirmware();
    switch_gpu_cde_image img = {};
    ASSERT_EQ(switch_gpu_cde_parse(fw.data(), fw.size(), &img), 0);

    SlotStorage slot;
    slot.alloc(img);
    ASSERT_EQ(switch_gpu_cde_init_slot(&img, fw.data(), slot.ptrs, slot.vas, 3), 0);

    auto job = baseJob();
    job.width = 1280;
    job.height = 720;
    job.mode = SWITCH_GPU_CDE_MODE_V;
    job.block_height_log2 = 4;
    job.compbits_hoffset = 0;
    job.compbits_voffset = 0;
    ASSERT_EQ(switch_gpu_cde_patch_job(&img, slot.ptrs, 3, &job), 0);

    const auto *hLaunch1 = findParam(img, SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD1);
    const auto *vLaunch1 = findParam(img, SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD1);
    const auto *vProg = findParam(img, SWITCH_GPU_CDE_PATCH_V_QMD_PROGRAM_OFFSET);
    const auto *vRegs = findParam(img, SWITCH_GPU_CDE_PATCH_V_QMD_REGISTER_COUNT);
    const auto *vDstOff = findParam(img, SWITCH_GPU_CDE_PATCH_V_USER_CONST_DSTOFFSET);
    ASSERT_NE(hLaunch1, nullptr);
    ASSERT_NE(vLaunch1, nullptr);
    ASSERT_NE(vProg, nullptr);
    ASSERT_NE(vRegs, nullptr);
    ASSERT_NE(vDstOff, nullptr);

    EXPECT_EQ(readU32(slot.bufs[hLaunch1->target_buf], hLaunch1->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][2]);
    EXPECT_EQ(readU32(slot.bufs[vLaunch1->target_buf], vLaunch1->target_byte_offset),
              img.arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][0]);
    EXPECT_EQ(readPatchedField(slot.bufs[vProg->target_buf], vProg->target_byte_offset, vProg->type) & vProg->mask,
              applyShiftMask(img.arrays[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET][SWITCH_GPU_CDE_PROG_VPASS_LARGE],
                             vProg->data_offset, vProg->shift, vProg->mask));
    EXPECT_EQ(readPatchedField(slot.bufs[vRegs->target_buf], vRegs->target_byte_offset, vRegs->type) & vRegs->mask,
              applyShiftMask(img.arrays[SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT][SWITCH_GPU_CDE_PROG_VPASS_LARGE],
                             vRegs->data_offset, vRegs->shift, vRegs->mask));

    job.block_height_log2 = 1;
    job.mode = SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V;
    job.compbits_voffset = 20480u;
    job.destination_size = 32768u;
    ASSERT_EQ(switch_gpu_cde_patch_job(&img, slot.ptrs, 3, &job), 0);
    EXPECT_EQ(readPatchedField(slot.bufs[vProg->target_buf], vProg->target_byte_offset, vProg->type) & vProg->mask,
              applyShiftMask(img.arrays[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET][SWITCH_GPU_CDE_PROG_VPASS_SMALL],
                             vProg->data_offset, vProg->shift, vProg->mask));
    EXPECT_EQ(readPatchedField(slot.bufs[vDstOff->target_buf], vDstOff->target_byte_offset, vDstOff->type) &
                  vDstOff->mask,
              applyShiftMask(20480u, vDstOff->data_offset, vDstOff->shift, vDstOff->mask));
}

TEST(SwitchGpuCdeLayout, PreambleEmitsPoolsAndCacheInvalidates)
{
    uint32_t words[SWITCH_GPU_CDE_PREAMBLE_DWORDS] = {};
    EXPECT_EQ(switch_gpu_cde_emit_preamble(words, SWITCH_GPU_CDE_PREAMBLE_DWORDS - 1, 0x1234560000ULL), 0u);
    EXPECT_EQ(switch_gpu_cde_emit_preamble(nullptr, SWITCH_GPU_CDE_PREAMBLE_DWORDS, 0x1234560000ULL), 0u);

    const uint64_t va = 0x1234560000ULL;
    ASSERT_EQ(switch_gpu_cde_emit_preamble(words, SWITCH_GPU_CDE_PREAMBLE_DWORDS, va), SWITCH_GPU_CDE_PREAMBLE_DWORDS);
    EXPECT_EQ(words[0], 0x2001001eu);
    EXPECT_EQ(words[2], 0x2001000cu);
    EXPECT_EQ(words[4], 0x20022582u);
    EXPECT_EQ(words[5], 0x12u);
    EXPECT_EQ(words[6], 0x34560000u);
    EXPECT_EQ(words[7], 0x2003255du);
    EXPECT_EQ(words[8], 0x12u);
    EXPECT_EQ(words[9], 0x34565d00u);
    EXPECT_EQ(words[11], 0x20032557u);
    EXPECT_EQ(words[12], 0x12u);
    EXPECT_EQ(words[13], 0x34565e00u);
    EXPECT_EQ(words[23], 0x2001001eu);
}

TEST(SwitchGpuCdeLayout, FourSlotRingRecyclesAcrossWrapAndSuspend)
{
    switch_gpu_cde_ring ring = {};
    EXPECT_FALSE(ring.init_executed);

    for (int i = 0; i < 4; ++i) {
        const int slot = switch_gpu_cde_ring_acquire(&ring, 0);
        ASSERT_EQ(slot, i);
        switch_gpu_cde_ring_commit(&ring, slot, static_cast<uint32_t>(10 + i));
    }
    EXPECT_TRUE(ring.init_executed);
    EXPECT_EQ(switch_gpu_cde_ring_acquire(&ring, 9), -1);

    const int recycled = switch_gpu_cde_ring_acquire(&ring, 10);
    ASSERT_EQ(recycled, 0);
    switch_gpu_cde_ring_abort(&ring, recycled);
    EXPECT_EQ(switch_gpu_cde_ring_acquire(&ring, 9), 0);
    switch_gpu_cde_ring_commit(&ring, 0, 14);

    switch_gpu_cde_ring_suspend(&ring);
    EXPECT_FALSE(ring.init_executed);
    for (int i = 0; i < 4; ++i) {
        const int slot = switch_gpu_cde_ring_acquire(&ring, 0);
        ASSERT_GE(slot, 0);
        switch_gpu_cde_ring_commit(&ring, slot, 0xfffffffeu + static_cast<uint32_t>(i));
    }
    EXPECT_EQ(switch_gpu_cde_ring_acquire(&ring, 0xfffffffdu), -1);
    EXPECT_GE(switch_gpu_cde_ring_acquire(&ring, 0u), 0);
    EXPECT_GE(switch_gpu_cde_ring_acquire(&ring, 0u), 0);
    EXPECT_GE(switch_gpu_cde_ring_acquire(&ring, 0u), 0);
    EXPECT_EQ(switch_gpu_cde_ring_acquire(&ring, 0u), -1);
    EXPECT_GE(switch_gpu_cde_ring_acquire(&ring, 1u), 0);
}

}  // namespace
