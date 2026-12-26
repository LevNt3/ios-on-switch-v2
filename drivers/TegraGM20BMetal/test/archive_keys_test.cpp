// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include "../archive_keys.h"
#include "../compute_key.h"
#include "../function_constants_key.h"

namespace {
using gm20b::ArchiveAnswer;
using gm20b::ArchiveKeys;

TEST(ArchiveKeys, WhatItWritesItReadsBack)
{
    ArchiveKeys keys;
    for (uint64_t key : {0x9e3779b97f4a7c15ull, 1ull, 0ull, 1ull})
        keys.add(key);
    const std::vector<uint8_t> bytes = keys.serialized();
    ASSERT_EQ(bytes.size(), gm20b::kArchiveHeaderBytes + 3 * 8);
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(bytes.data()), 8), "SWBARCH1");
    ArchiveKeys read;
    ASSERT_TRUE(ArchiveKeys::parse(bytes.data(), bytes.size(), read));
    EXPECT_EQ(read.size(), 3u);
    for (uint64_t key : {0x9e3779b97f4a7c15ull, 1ull, 0ull})
        EXPECT_TRUE(read.holds(key));
    EXPECT_FALSE(read.holds(2));
}

TEST(ArchiveKeys, AFileOfAnotherFormatOrCutShortIsNone)
{
    ArchiveKeys keys;
    keys.add(7);
    std::vector<uint8_t> bytes = keys.serialized();
    ArchiveKeys read;
    EXPECT_FALSE(ArchiveKeys::parse(bytes.data(), bytes.size() - 1, read));
    EXPECT_FALSE(ArchiveKeys::parse(bytes.data(), 8, read));
    bytes[0] = 'M';
    EXPECT_FALSE(ArchiveKeys::parse(bytes.data(), bytes.size(), read));
    const uint8_t m2v[16] = {'M', '2', 'V', 'B', 'A', 'R', 'C', 'H'};
    EXPECT_FALSE(ArchiveKeys::parse(m2v, sizeof m2v, read));
}

std::vector<uint8_t> universal(std::vector<std::pair<uint32_t, std::vector<uint8_t>>> slices)
{
    std::vector<uint8_t> bytes;
    const auto big = [&](uint32_t v) {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.push_back(uint8_t(v >> shift));
    };
    big(0xcafebabe);
    big(uint32_t(slices.size()));
    uint32_t offset = uint32_t(8 + 20 * slices.size());
    for (const auto &[cpu, body] : slices) {
        big(cpu);
        big(0);
        big(offset);
        big(uint32_t(body.size()));
        big(0);
        offset += uint32_t(body.size());
    }
    for (const auto &slice : slices)
        bytes.insert(bytes.end(), slice.second.begin(), slice.second.end());
    return bytes;
}

TEST(ArchiveFile, EveryFormatM2vsReaderTookOpensAndNothingElse)
{
    const std::vector<uint8_t> metallib = {'M', 'T', 'L', 'B', 1, 0, 2, 0};
    const std::vector<uint8_t> gpu = {0xcf, 0xfa, 0xed, 0xfe, 0x13, 0, 0, 0x01};
    const auto file = [](const std::vector<uint8_t> &b) {
        return gm20b::archiveFile(b.data(), b.size());
    };
    EXPECT_EQ(file(metallib), gm20b::ArchiveFile::Apple);
    EXPECT_EQ(file(gpu), gm20b::ArchiveFile::Apple);
    EXPECT_EQ(file(universal({{0x01000017, metallib}, {0x01000013, gpu}})), gm20b::ArchiveFile::Apple);
    EXPECT_EQ(file(universal({{0x01000017, gpu}})), gm20b::ArchiveFile::None);
    EXPECT_EQ(file(universal({{0x0100000c, gpu}})), gm20b::ArchiveFile::None);
    std::vector<uint8_t> cut = universal({{0x01000013, gpu}});
    cut.resize(cut.size() - 1);
    EXPECT_EQ(file(cut), gm20b::ArchiveFile::None);
    EXPECT_EQ(file(ArchiveKeys().serialized()), gm20b::ArchiveFile::Keys);
    EXPECT_EQ(file({'M', '2', 'V', 'B', 'A', 'R', 'C', 'H'}), gm20b::ArchiveFile::M2v);
    EXPECT_EQ(file({'n', 'o', ' ', 'a', 'r', 'c', 'h', 'i', 'v', 'e'}), gm20b::ArchiveFile::None);
    EXPECT_EQ(file({'M', 'T', 'L'}), gm20b::ArchiveFile::None);
}

TEST(ArchiveAnswer, OnlyAskedUnderTheOptionWithArchivesListed)
{
    const auto none = [](size_t) {
        return false;
    };
    EXPECT_EQ(gm20b::archiveAnswer(false, 2, none), ArchiveAnswer::NotAsked);
    EXPECT_EQ(gm20b::archiveAnswer(true, 0, none), ArchiveAnswer::NotAsked);
    EXPECT_EQ(gm20b::archiveAnswer(true, 2, none), ArchiveAnswer::Missed);
}

// gpu.gm20b.archive_miss on T-v1: HW Test's own state, held by the device, was made under an empty archive, where Metal
// (and an M4 Max's AGX driver) answers nil with its error
TEST(ArchiveAnswer, OnlyAListedArchiveHoldingTheStateIsAHit)
{
    EXPECT_EQ(gm20b::archiveAnswer(true, 1,
                                   [](size_t) {
                                       return false;
                                   }),
              ArchiveAnswer::Missed);
    EXPECT_EQ(gm20b::archiveAnswer(true, 3,
                                   [](size_t i) {
                                       return i == 2;
                                   }),
              ArchiveAnswer::Declared);
}

TEST(ArchiveKeys, ComputeKeysAreThePacks)
{
    EXPECT_EQ(gm20b::computeArchiveKey("CoreImage ci_kernel", "", 1024, true),
              "k CoreImage ci_kernel | max=1024 tgm=1");
    EXPECT_EQ(gm20b::computeArchiveKey("f", "c0=1", 0, false), "k f c0=1 | max=0 tgm=0");
}

uint64_t fnv(const std::string &s)
{
    return gm20b::Pack::fnv(s.data(), s.size());
}

// A pack whose archive list names `path` (pack/archives.py: the fnv64 of its inventory path) with `keys`, ascending
std::string writePackDeclaring(const std::string &path, std::vector<uint64_t> keys)
{
    std::sort(keys.begin(), keys.end());
    std::vector<uint8_t> file(0x400, 0);
    gm20b::PackHeader h = {};
    memcpy(h.magic, "GM20BPK1", 8);
    h.version = gm20b::kPackVersion;
    const uint32_t counts[2] = {1, uint32_t(keys.size())};
    const gm20b::PackArchive archive = {fnv(path), 0, uint32_t(keys.size())};
    h.section[gm20b::PackArchives] = {0x200, uint32_t(sizeof counts + sizeof archive + 8 * keys.size())};
    memcpy(file.data(), &h, sizeof h);
    memcpy(file.data() + 0x200, counts, sizeof counts);
    memcpy(file.data() + 0x200 + sizeof counts, &archive, sizeof archive);
    memcpy(file.data() + 0x200 + sizeof counts + sizeof archive, keys.data(), 8 * keys.size());
    const std::string out = std::string(getenv("TEST_TMPDIR") ?: "/tmp") + "/declaring.bin";
    FILE *f = fopen(out.c_str(), "wb");
    fwrite(file.data(), 1, file.size(), f);
    fclose(f);
    return out;
}

// An archive opened from an Apple file, through whichever mount, holds what the pack declares for that file and nothing else
TEST(ArchiveKeys, AnAppleArchiveHoldsWhatThePackDeclaresForItsFile)
{
    const std::string render = "a render state's TegraGM20BMetalPipelineKey";
    const std::string compute = gm20b::computeArchiveKey("QuartzCore kernel", "", 256, false);
    gm20b::Pack pack;
    std::string err;
    ASSERT_TRUE(pack.load(writePackDeclaring("/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                                             {fnv(render), fnv(compute)})
                              .c_str(),
                          0, err))
        << err;
    const gm20b::PackArchive *declared =
        gm20b::declaredBy(pack, "/System/Cryptexes/OS/System/Library/Frameworks/QuartzCore.framework/default.metallib");
    ASSERT_NE(declared, nullptr);
    const auto answer = [&](const std::string &key) {
        return gm20b::archiveAnswer(true, 1, [&](size_t) {
            return pack.declares(*declared, fnv(key));
        });
    };
    EXPECT_EQ(answer(render), ArchiveAnswer::Declared);
    EXPECT_EQ(answer(compute), ArchiveAnswer::Declared);
    EXPECT_EQ(answer("another state"), ArchiveAnswer::Missed);
    EXPECT_EQ(gm20b::declaredBy(pack, "/System/Library/Frameworks/RenderBox.framework/archive.metallib"), nullptr);
}

TEST(ArchiveKeys, TileKeysNameFormatsSamplesAndTheTileMatch)
{
    EXPECT_EQ(gm20b::archiveTileKey("lib tile", "", {80, 0}, 1, true), "t lib tile | 80 0 s=1 m=1");
    EXPECT_NE(gm20b::archiveTileKey("lib tile", "", {80, 0}, 4, true),
              gm20b::archiveTileKey("lib tile", "", {80, 0}, 1, true));
}

TEST(FunctionConstantsKey, QuartzCoreMixedAndUndeclaredConstantsCanonicalizeToArchiveKey)
{
    const std::vector<gm20b::FunctionConstantTag> declared = {
        {"fc_generic", 53, 0, true},
        {"fc_blend_function", 49, 1, false},
        {"fc_debug_backdrop_magenta", 53, 67, false},
        {"fc_single_quad_backdrop", 53, 68, false},
        {"fc_backdrop_downsample", 53, 69, false},
        {"fc_backdrop_edge_clear", 53, 70, false},
    };
    const std::string raw = "#67:53:00 #68:53:01 #69:53:01 #70:53:00 "
                            "fc_attachment_count:49:02 fc_blend_function:49:3f fc_framebuffer_fetch:53:00 "
                            "fc_generic:53:00 fc_has_attachment_0:53:00 fc_perspective:53:00";
    const std::string canonical = gm20b::canonicalizeConstantsText(raw, declared, true);
    const std::string expected = "fc_backdrop_downsample:53:01 fc_backdrop_edge_clear:53:00 fc_blend_function:49:3f "
                                 "fc_debug_backdrop_magenta:53:00 fc_generic:53:00 fc_single_quad_backdrop:53:01";
    EXPECT_EQ(canonical, expected);
    EXPECT_EQ(gm20b::computeArchiveKey("backdrop_capture_compute_tile_lph", canonical, 0, false),
              gm20b::computeArchiveKey("backdrop_capture_compute_tile_lph", expected, 0, false));
}

TEST(FunctionConstantsKey, PreservesIndexedWhenNamingOffAndDeduplicatesNamedOverIndexed)
{
    const std::vector<gm20b::FunctionConstantTag> declared = {
        {"alpha", 53, 0, true},
        {"beta", 49, 2, false},
    };
    EXPECT_EQ(gm20b::canonicalizeConstantsText("#0:53:01 #2:49:07 #99:53:01", declared, false), "#0:53:01 #2:49:07");
    EXPECT_EQ(gm20b::canonicalizeConstantsText("#0:53:01 #1:53:00 #2:53:00", {}, false), "");
    EXPECT_EQ(gm20b::canonicalizeConstantsText("#0:53:00 alpha:53:01", declared, true), "alpha:53:01");
    EXPECT_EQ(gm20b::canonicalizeConstantsText("", declared, true), "");
    EXPECT_EQ(gm20b::canonicalizeConstantsText("malformed", declared, true), "malformed");
    EXPECT_TRUE(gm20b::usesNamedConstantKeys("QuartzCore"));
    EXPECT_FALSE(gm20b::usesNamedConstantKeys("RenderBox"));
    EXPECT_FALSE(gm20b::usesNamedConstantKeys("CoreImage"));
    EXPECT_FALSE(gm20b::usesNamedConstantKeys(""));
}

}  // namespace
