// SPDX-License-Identifier: MIT
// direct_encode.h against NVK's exports over the corpus: testdata/direct_encode_vectors.txt holds each distinct input a
// raw pack's direct compile asked NVK about (sampler headers, texture header word 0, set-0 slots and sizes, buffer
// descriptor sizes, compute and split QMDs) with NVK's answer, as x1-nomvk-shadow's packs recorded them for 21H461 and
// 24B119. Every answer must come out word for word.
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"
#include "../direct_encode.h"

namespace {

std::string hexWords(const uint32_t *w, size_t n)
{
    std::string out;
    char b[12];
    for (size_t i = 0; i < n; i++) {
        snprintf(b, sizeof b, "%s%08x", i ? "," : "", w[i]);
        out += b;
    }
    return out;
}

std::vector<NmbDirectBinding> bindingsOf(const std::string &text)
{
    std::vector<NmbDirectBinding> out;
    if (text == "-")
        return out;
    std::istringstream in(text);
    for (std::string item; std::getline(in, item, ';');) {
        NmbDirectBinding b = {};
        sscanf(item.c_str(), "%u:%d:%u:%u", &b.binding, &b.type, &b.count, &b.flags);
        out.push_back(b);
    }
    return out;
}

NmbDirectSamplerState samplerOf(const std::string &text)
{
    NmbDirectSamplerState s = {};
    int anisotropy = 0, compare = 0, unnormalized = 0;
    sscanf(text.c_str(), "%u,%u,%u,%u,%u,%u,%a,%a,%a,%d,%a,%d,%u,%u,%u,%u,%u,%u,%u,%d", &s.magFilter, &s.minFilter,
           &s.mipmapMode, &s.address[0], &s.address[1], &s.address[2], &s.mipLodBias, &s.minLod, &s.maxLod, &anisotropy,
           &s.maxAnisotropy, &compare, &s.compareOp, &s.borderColor, &s.reduction, &s.borderComponents[0],
           &s.borderComponents[1], &s.borderComponents[2], &s.borderComponents[3], &unnormalized);
    s.anisotropy = anisotropy, s.compare = compare, s.unnormalized = unnormalized;
    return s;
}

// The fields shadow::qmdInputs names: gprs, barriers, local size, smem, slm, crs, shader data, then each cbuf's type:set
gm20b::NvkStage stageOf(const std::string &text)
{
    gm20b::NvkStage s = {};
    unsigned gprs, bar, x, y, z, smem, slm, crs, data;
    sscanf(text.c_str(), "gprs=%u,bar=%u,local=%u:%u:%u,smem=%u,slm=%u,crs=%u,data=%u", &gprs, &bar, &x, &y, &z, &smem,
           &slm, &crs, &data);
    s.numGprs = uint8_t(gprs), s.numBarriers = uint8_t(bar);
    s.localSize[0] = uint16_t(x), s.localSize[1] = uint16_t(y), s.localSize[2] = uint16_t(z);
    s.smemSize = uint16_t(smem), s.slmSize = slm, s.crsSize = crs, s.dataBytes = data;
    for (size_t at = text.find(",cb"); at != std::string::npos; at = text.find(",cb", at + 3)) {
        unsigned c, type, set;
        if (sscanf(text.c_str() + at, ",cb%u=%u:%u", &c, &type, &set) == 3 && c < 16) {
            s.cbufTypes[c] = uint8_t(type), s.cbufSets[c] = uint8_t(set);
            s.cbufCount = c + 1;
        }
    }
    return s;
}

std::string answer(const std::string &kind, const std::string &input)
{
    if (kind == "tsc") {
        uint32_t w[8];
        return gm20b::samplerHeader(samplerOf(input), w) ? hexWords(w, 8) : "-";
    }
    if (kind == "tic0") {
        unsigned format, c[4];
        char use[16] = {};
        sscanf(input.c_str(), "%u %u,%u,%u,%u %15s", &format, &c[0], &c[1], &c[2], &c[3], use);
        const uint32_t components[4] = {c[0], c[1], c[2], c[3]};
        uint32_t word = 0;
        return gm20b::viewWord0(format, components, !strcmp(use, "storage"), word) ? hexWords(&word, 1) : "-";
    }
    if (kind == "slot") {
        const size_t at = input.rfind(" b=");
        const std::vector<NmbDirectBinding> b = bindingsOf(input.substr(0, at));
        gm20b::SetSlot slot;
        if (!gm20b::Set0(b.data(), uint32_t(b.size())).slot(uint32_t(std::stoul(input.substr(at + 3))), slot))
            return "-";
        return std::to_string(slot.offset) + "+" + std::to_string(slot.stride);
    }
    if (kind == "setbytes") {
        const std::vector<NmbDirectBinding> b = bindingsOf(input);
        return std::to_string(b.empty() ? 0 : uint16_t(gm20b::Set0(b.data(), uint32_t(b.size())).bytes()));
    }
    if (kind == "bufsize") {
        int type;
        unsigned long long range;
        sscanf(input.c_str(), "%d %llu", &type, &range);
        return std::to_string(gm20b::bufferDescriptorBytes(type, range));
    }
    uint32_t q[64] = {};
    if (kind == "qmd") {
        const size_t at = input.rfind(" set=");
        return gm20b::computeQmd(stageOf(input.substr(0, at)), uint32_t(std::stoul(input.substr(at + 5))), 0, q)
                   ? hexWords(q, 64)
                   : "-";
    }
    if (kind == "splitqmd")
        return gm20b::splitQmd(stageOf(input), q) ? hexWords(q, 64) : "-";
    return "unknown kind " + kind;
}

TEST(DirectEncode, AnswersAsNvk)
{
    std::istringstream text(switch_ios::test::SourceText("testdata/direct_encode_vectors.txt"));
    unsigned checked = 0;
    for (std::string line; std::getline(text, line);) {
        if (line.rfind("SHADOW ", 0) != 0)
            continue;
        const size_t kindEnd = line.find(' ', 7), eq = line.rfind(" = ");
        ASSERT_NE(eq, std::string::npos) << line;
        const std::string kind = line.substr(7, kindEnd - 7), input = line.substr(kindEnd + 1, eq - kindEnd - 1);
        EXPECT_EQ(answer(kind, input), line.substr(eq + 3)) << line;
        checked++;
    }
    EXPECT_GT(checked, 0u);
}

// VK_FORMAT_A8_UNORM, which Metal's A8Unorm views come as, under the extension name vk_format.c maps it by
// (VK_FORMAT_A8_UNORM_KHR, an alias in vulkan_core.h): NIL's A8_UNORM row, an R8 texture read as 000R
TEST(DirectEncode, AnA8ViewIsAnR8ViewReadAsAlpha)
{
    constexpr uint32_t kA8 = 1000470001, kR8 = 9, kA1B5G5R5 = 1000470000;
    const uint32_t identity[4] = {}, alpha[4] = {1, 1, 1, 3};
    uint32_t a8 = 0, r8 = 0, a1 = 0;
    ASSERT_TRUE(gm20b::viewWord0(kA8, identity, false, a8));
    ASSERT_TRUE(gm20b::viewWord0(kR8, alpha, false, r8));
    EXPECT_EQ(a8, r8);
    EXPECT_TRUE(gm20b::viewWord0(kA1B5G5R5, identity, false, a1));
}

// Set 1 as metal2vulkan's heap_set makes it on the driver's compile devices (pipeline/link.rs: binding n per heap
// class, 8192 elements, PARTIALLY_BOUND | UPDATE_AFTER_BIND, UPDATE_UNUSED_WHILE_PENDING on some), live and offline
// alike
constexpr uint32_t kHeapFlags = 0x4 | 0x1, kPendingFlag = 0x2, kUpdateAfterBindPool = 0x2;
constexpr int32_t kSampledImage = 2, kSamplerType = 0, kStorageImage = 3, kStorageBuffer = 7;

NmbDirectBinding binding(uint32_t number, int32_t type, uint32_t count, uint32_t flags)
{
    NmbDirectBinding b = {};
    b.binding = number, b.type = type, b.count = count, b.flags = flags;
    return b;
}

struct HeapLayout {
    std::vector<NmbDirectBinding> set0 = {binding(0, kStorageBuffer, 1, 0)}, heap;
    NmbDirectSet sets[2] = {};
    NmbDirectLayout layout = {};

    explicit HeapLayout(std::vector<NmbDirectBinding> h) : heap(std::move(h))
    {
        sets[0] = {set0.data(), uint32_t(set0.size()), 0};
        sets[1] = {heap.data(), uint32_t(heap.size()), kUpdateAfterBindPool};
        layout = {sets, 2, nullptr, 0};
    }
};

void expectHeap(const HeapLayout &h, const std::vector<gm20b::PackHeapArray> &want, uint32_t wantBytes)
{
    uint32_t classes[8] = {};
    for (size_t a = 0; a < want.size(); a++)
        classes[a] = want[a].heapClass;
    gm20b::PackHeapArray arrays[gm20b::kPackHeapArrays] = {};
    uint32_t bytes = 0;
    ASSERT_EQ(gm20b::heapSetArrays(&h.layout, uint32_t(want.size()), classes, arrays, bytes), nullptr);
    for (size_t a = 0; a < want.size(); a++) {
        EXPECT_EQ(arrays[a].heapClass, want[a].heapClass) << a;
        EXPECT_EQ(arrays[a].offset, want[a].offset) << a;
    }
    EXPECT_EQ(bytes, wantBytes);
}

// The heap arrays and bytes NVK gave the argument-buffer records of x1-argbuffers3's HW Test pack (iOS 27, r10):
// argument_textures_fragment's and argument_array_fragment's state, and argument_kernel's
TEST(DirectEncode, HeapSetAsArgumentRecords)
{
    expectHeap(HeapLayout({binding(0, kSampledImage, 8192, kHeapFlags), binding(1, kSamplerType, 8192, kHeapFlags)}),
               {{5, 0}, {2, 0x8000}}, 0x10000);
    expectHeap(HeapLayout({binding(0, kSampledImage, 8192, kHeapFlags),
                           binding(1, kSampledImage, 8192, kHeapFlags | kPendingFlag),
                           binding(2, kStorageImage, 8192, kHeapFlags | kPendingFlag)}),
               {{5, 0}, {133, 0x8000}, {261, 0x10000}}, 0x18000);
}

TEST(DirectEncode, HeapSetOffTheRawHeapRefused)
{
    const uint32_t classes[8] = {5, 9};
    gm20b::PackHeapArray arrays[gm20b::kPackHeapArrays] = {};
    uint32_t bytes = 0;
    // a device without the raw heap's elements (metal2vulkan's TABLE_CAPACITY), and a heap of buffers
    const HeapLayout unsized(
        {binding(0, kSampledImage, 1u << 20, kHeapFlags), binding(1, kSamplerType, 1u << 20, kHeapFlags)});
    EXPECT_NE(gm20b::heapSetArrays(&unsized.layout, 2, classes, arrays, bytes), nullptr);
    const HeapLayout buffers(
        {binding(0, kStorageBuffer, 8192, kHeapFlags), binding(1, kSamplerType, 8192, kHeapFlags)});
    EXPECT_NE(gm20b::heapSetArrays(&buffers.layout, 2, classes, arrays, bytes), nullptr);
    const HeapLayout sized({binding(0, kSampledImage, 8192, kHeapFlags), binding(1, kSamplerType, 8192, kHeapFlags)});
    const uint32_t unworded[8] = {5, 0};
    EXPECT_NE(gm20b::heapSetArrays(&sized.layout, 2, unworded, arrays, bytes), nullptr);
    NmbDirectLayout setZeroOnly = sized.layout;
    setZeroOnly.setCount = 1;
    EXPECT_NE(gm20b::heapSetArrays(&setZeroOnly, 2, classes, arrays, bytes), nullptr);
}

// gpu.upload.blit_buffer and gpu.upload.replace_region read A8Unorm textures through read_float_texture, which m2v
// compiles over a VK_FORMAT_A8_UNORM view (1000470001, vulkan_core.h's VK_FORMAT_A8_UNORM_KHR alias): NIL's A8_UNORM
// row, R8 under the 0,0,0,R swizzle, which is raw's own A8Unorm header word (gpu.cpp kFormats), so the slot binds
// the texture's header. The generator once skipped alias enumerants and the kernel was refused ("a texture view of
// VkFormat 1000470001 NVK has no header for").
TEST(DirectEncode, AnA8ViewIsTheR8HeaderUnderAlphaFromRed)
{
    constexpr uint32_t kA8Unorm = 1000470001, kA1B5G5R5Unorm = 1000470000, kRawA8Word0 = 0x2002491d;
    const uint32_t identity[4] = {};
    uint32_t word = 0;
    ASSERT_TRUE(gm20b::viewWord0(kA8Unorm, identity, false, word));
    EXPECT_EQ(word, kRawA8Word0);
    EXPECT_TRUE(gm20b::viewWord0(kA8Unorm, identity, true, word)) << "NIL's A8_UNORM takes storage";
    EXPECT_TRUE(gm20b::viewWord0(kA1B5G5R5Unorm, identity, false, word));
}

// A kernel's set-1 constant buffer is sized as set 0's would be at the heap's bytes, and refused without them
TEST(DirectEncode, HeapSetQmd)
{
    gm20b::NvkStage heap = stageOf("gprs=16,bar=0,local=64:1:1,smem=0,slm=0,crs=0,data=0,cb0=1:0,cb1=11:1");
    gm20b::NvkStage set0 = stageOf("gprs=16,bar=0,local=64:1:1,smem=0,slm=0,crs=0,data=0,cb0=1:0,cb1=3:0");
    uint32_t a[64] = {}, b[64] = {};
    ASSERT_TRUE(gm20b::computeQmd(heap, 0x100, 0x8000, a));
    ASSERT_TRUE(gm20b::computeQmd(set0, 0x8000, 0, b));
    EXPECT_EQ(hexWords(a, 64), hexWords(b, 64));
    EXPECT_FALSE(gm20b::computeQmd(heap, 0x100, 0, a));
    gm20b::NvkStage set2 = stageOf("gprs=16,bar=0,local=64:1:1,smem=0,slm=0,crs=0,data=0,cb0=1:0,cb1=19:2");
    EXPECT_FALSE(gm20b::computeQmd(set2, 0x100, 0x8000, a));
}

TEST(DirectEncode, ComputeUboQmd)
{
    constexpr uint32_t kCbufValidWord = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CONSTANT_BUFFER_VALID(0));
    constexpr uint32_t kCbufSizeShift = SWITCH_NVB1C0_QMD_SHIFT(NVB1C0_QMDV01_07_CONSTANT_BUFFER_SIZE(0));
    gm20b::NvkStage s = stageOf("gprs=16,bar=0,local=64:1:1,smem=0,slm=0,crs=0,data=0,cb0=1:0");
    s.cbufTypes[1] = gm20b::uboCbufType(32);
    s.cbufSets[1] = 0;
    s.cbufCount = 2;
    uint32_t q[64] = {};
    ASSERT_TRUE(gm20b::computeQmd(s, 0x100, 0, q));
    EXPECT_EQ(q[kCbufValidWord] & 0x3u, 0x3u);
    EXPECT_EQ((q[30 + 2] >> kCbufSizeShift) & 0x1ffffu, 256u);

    EXPECT_FALSE(gm20b::computeQmd(s, 32, 0, q)) << "descriptor past setBytes";
    s.cbufSets[1] = 1;
    EXPECT_FALSE(gm20b::computeQmd(s, 0x100, 0, q)) << "UBO outside set 0";
}

TEST(DirectEncode, VkFormatSrgbMatchesSrgbFormatsAlone)
{
    for (uint32_t srgb : {15u, 22u, 43u, 50u, 132u, 134u, 136u, 138u, 146u, 148u, 150u, 152u, 158u, 172u, 184u})
        EXPECT_TRUE(gm20b::vkFormatSrgb(srgb)) << srgb;
    for (uint32_t linear : {9u, 16u, 37u, 44u, 97u, 131u, 145u, 147u, 157u, 171u, 183u, 1000470001u})
        EXPECT_FALSE(gm20b::vkFormatSrgb(linear)) << linear;
}

}  // namespace
