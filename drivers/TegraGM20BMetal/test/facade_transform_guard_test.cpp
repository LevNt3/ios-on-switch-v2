// SPDX-License-Identifier: MIT
// Core Animation's fixed transform is read twice. The pack's linker marks a record off its key (PipelineCaTransform),
// and the render server places it ahead by that mark. The facade reads the vertex function's name and framework at a
// state's creation, and the encoder draws by that. Where the two agree the placed record is the state's. Where they do
// not, the creation places the state's records again by its own reading and counts it: drawn by the other, layers would
// be culled or placed wrong. Through the facade over the fixture pack, with a QuartzCore library whose vertex function
// is named as Core Animation's.
#include "facade_harness.h"
#include "pack_fixture_facade.h"
#include "pack_fixture_image.h"

#include <gtest/gtest.h>

#include "bazel/testing/fresh_process.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr const char *kTransformVertex = "fixed_vert_lh_spc";

// The fixture with its plain state filed under the fast key of the same state over kTransformVertex, each of its records
// marked as the linker marks a state with the transform where `marked`; the path of the copy, "" where it holds none
std::string writeTransformPack(std::vector<uint8_t> &bytes, bool marked)
{
    gm20b::PackHeader h = {};
    std::memcpy(&h, bytes.data(), sizeof h);
    const gm20b::StageKey vertex{kTransformVertex, ""}, fragment{"f", ""};
    const std::string key =
        gm20b::pipelineKey(harness::descriptor(nil, pack_fixture::kPlainFormat), &vertex, &fragment, "", "QuartzCore");
    const uint64_t filed = gm20b::Pack::fnv(pack_fixture::kPlainKey, std::strlen(pack_fixture::kPlainKey));
    const uint64_t tier0 = h.tier0[gm20b::PackFastKeys] / sizeof(gm20b::PackFastKey);
    auto *keys = reinterpret_cast<gm20b::PackFastKey *>(bytes.data() + h.section[gm20b::PackFastKeys].offset);
    const auto mine = std::find_if(keys, keys + tier0, [&](const gm20b::PackFastKey &k) {
        return k.fast == filed;
    });
    if (mine == keys + tier0)
        return "";
    auto *records = reinterpret_cast<gm20b::PackPipeline *>(bytes.data() + h.section[gm20b::PackPipelines].offset);
    for (uint32_t i = 0; i < mine->records; i++) {
        gm20b::PackPipeline &pp = records[mine->first + i];
        if (!(pp.flags & gm20b::PipelineQuartzCore))
            return "";
        pp.flags = marked ? pp.flags | gm20b::PipelineCaTransform : pp.flags & ~uint32_t(gm20b::PipelineCaTransform);
    }
    mine->fast = harness::fastKeyOfText(key);
    std::sort(keys, keys + tier0, [](const gm20b::PackFastKey &a, const gm20b::PackFastKey &b) {
        return a.fast < b.fast;
    });
    const std::string path = harness::dir() + "/pack_v34_transform.bin";
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    return path;
}

// The render server's states placed ahead by the linker's mark, then the state made of QuartzCore's function named as
// Core Animation's fixed transform: it draws with the transform whatever the mark said
void makeTransformState(bool marked, NSString *specializedName = nil)
{
    std::vector<uint8_t> bytes = pack_fixture::readFileBytes(pack_fixture::kPath);
    ASSERT_FALSE(bytes.empty());
    const std::string pack = writeTransformPack(bytes, marked);
    ASSERT_FALSE(pack.empty());
    pack_fixture::configurePackImageFromBytes(bytes, true);
    id<MTLDevice> device = harness::open(pack);
    ASSERT_TRUE(device != nil);

    const std::string framework = harness::dir() + "/QuartzCore.framework";
    mkdir(framework.c_str(), 0755);
    const std::string metallib = framework + "/default.metallib";
    const std::string made = made_metallib::universal({kTransformVertex, "f", "k"}, 0xA0, 0xEE, {0, 1, 2});
    std::ofstream(metallib, std::ios::binary).write(made.data(), std::streamsize(made.size()));
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
    ASSERT_TRUE(library != nil) << (error ? error.localizedDescription.UTF8String : "");

    const std::atomic<bool> running{false};
    ASSERT_GT(gRM->raw->placeServerStates(running), 0u);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    if (specializedName) {
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = @(kTransformVertex);
        fd.specializedName = specializedName;
        d.vertexFunction = [library newFunctionWithDescriptor:fd error:&error];
        ASSERT_TRUE(d.vertexFunction != nil) << (error ? error.localizedDescription.UTF8String : "");
    } else {
        d.vertexFunction = [library newFunctionWithName:@(kTransformVertex)];
    }
    d.fragmentFunction = [library newFunctionWithName:@"f"];
    d.colorAttachments[0].pixelFormat = pack_fixture::kPlainFormat;
    ASSERT_TRUE(d.vertexFunction != nil && d.fragmentFunction != nil);

    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
    ASSERT_TRUE(state != nil) << (error ? error.localizedDescription.UTF8String : "");
    SwitchMetalPipeline *p = (SwitchMetalPipeline *)state;
    ASSERT_TRUE(p->_packed && p->_raw) << "the pack's record was not the state's";
    EXPECT_TRUE(p->_caTransform) << "the facade did not read the function as Core Animation's";
    EXPECT_TRUE(p->_raw->caTransform) << "the state draws by a record placed without the transform its function has";
    const uint32_t expected = marked ? 0 : 1;
    EXPECT_EQ(gRM->raw->transformMismatches.load(), expected);

    id<MTLRenderPipelineState> again = [device newRenderPipelineStateWithDescriptor:d error:&error];
    ASSERT_TRUE(again != nil);
    EXPECT_EQ(((SwitchMetalPipeline *)again)->_raw, p->_raw);
    EXPECT_EQ(gRM->raw->transformMismatches.load(), expected) << "the first creation settled it";
}

TEST(GM20BFacadeTransformGuard, ARecordPlacedByAMarkItsFunctionsAgreeWithIsTheStates)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        makeTransformState(true);
    });
}

TEST(GM20BFacadeTransformGuard, ARecordPlacedByAMarkItsFunctionsDenyIsPlacedAgainByThem)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        makeTransformState(false);
    });
}

TEST(GM20BFacadeTransformGuard, ASpecializedVertexNameReadsItsLibraryFunctionsTransform)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        makeTransformState(true, @"com.apple.coreanimation.specialized_vertex");
    });
}

}  // namespace
