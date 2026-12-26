// SPDX-License-Identifier: MIT
#include "apps/hwtest/bench/compiler_input.h"
#include "drivers/TegraGM20BMetal/cache_io.h"
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>
#include <gtest/gtest.h>

namespace {

constexpr size_t kPackPipelineV34Bytes = offsetof(gm20b::PackPipeline, guestBaseWord);
constexpr uint8_t kSplitTried = 1, kSplitPresent = 2;

gm20b::CapturedProgram makeProgram(const std::string &id, uint8_t gprs, uint8_t boundTextures = 0)
{
    gm20b::CapturedProgram p;
    p.id = id;
    p.image.assign(112, 0x11);
    p.data.assign(16, 0x22);
    p.cbufTypes = {gm20b::CbufRoot, gm20b::CbufShaderData};
    p.farUbos = {0, 0};
    p.gprs = gprs;
    p.boundTextures = boundTextures;
    return p;
}

gm20b::RuntimeRecord makeRecord(uint64_t keyHash, const std::string &keyString, bool withExtras = true)
{
    gm20b::RuntimeRecord rec;
    rec.pipeline.keyHash = keyHash;
    rec.pipeline.setBytes = 256;
    gm20b::setEntryCount(rec.pipeline, 2);
    rec.pipeline.entry[0] = {0, gm20b::EntryUbo, 1, 0, 0, 0, 0};
    rec.pipeline.entry[1] = {16, gm20b::EntryTexture, 2, 0, gm20b::SamplerConstexpr, 0, 0};
    rec.keyString = keyString;
    rec.programs[0] = makeProgram("vs-" + keyString, 24);
    rec.programs[1] = makeProgram("fs-" + keyString, 32, 1);
    rec.blob = {0x1a00, 0x1111, 0x1234, 0x5678};
    rec.samplers = {{{1, 2, 3, 4, 5, 6, 7, 8}}};
    if (withExtras) {
        rec.pipeline.controlWord = 2;
        rec.tessPrograms[0] = makeProgram("tc-" + keyString, 16);
        rec.tessPrograms[1] = makeProgram("te-" + keyString, 20);
        rec.extras = {{0x2000, 7}};
        rec.restore = {{0x2000, 0}};
        rec.splitTried = true;
        rec.split = true;
        rec.splitRecord.thresholdPixels = 1024;
        rec.splitRecord.frontierBytes = 64;
        rec.splitPrograms[0] = makeProgram("sp0-" + keyString, 28);
        rec.splitPrograms[1] = makeProgram("sp1-" + keyString, 12);
        rec.pipeline.variantCount[0] = 1;
        rec.pipeline.variantCount[1] = 1;
        rec.variants.push_back({gm20b::AssumeUniformAligned, makeProgram("v0-" + keyString, 22)});
        rec.variants.push_back({gm20b::AssumeTurned, makeProgram("v1-" + keyString, 30)});
        rec.pipeline.spillWords[0] = 1;
        rec.pipeline.spillWords[1] = 2;
        rec.spill = {0xaa, 0xbb, 0xcc};
    }
    return rec;
}

void writeProgram(gm20b::Writer &w, const gm20b::CapturedProgram &p)
{
    w.text(p.id);
    w.list(p.image);
    w.list(p.data);
    w.list(p.cbufTypes);
    w.list(p.farUbos);
    w.value(p.gprs);
    w.value(p.boundTextures);
}

void writeRecordV34(gm20b::Writer &w, const gm20b::RuntimeRecord &rec, bool forceNestedTwinFlag = false)
{
    w.bytes(&rec.pipeline, kPackPipelineV34Bytes);
    w.text(rec.keyString);
    writeProgram(w, rec.programs[0]);
    writeProgram(w, rec.programs[1]);
    if (gm20b::tessellates(rec.pipeline)) {
        writeProgram(w, rec.tessPrograms[0]);
        writeProgram(w, rec.tessPrograms[1]);
    }
    w.list(rec.blob);
    w.list(rec.extras);
    w.list(rec.restore);
    w.list(rec.samplers);
    w.value(static_cast<uint8_t>((rec.splitTried ? kSplitTried : 0) | (rec.split ? kSplitPresent : 0)));
    if (rec.split) {
        w.value(rec.splitRecord);
        writeProgram(w, rec.splitPrograms[0]);
        writeProgram(w, rec.splitPrograms[1]);
    }
    w.value(static_cast<uint32_t>(rec.variants.size()));
    for (const gm20b::RuntimeRecord::Variant &v : rec.variants) {
        w.value(v.assume);
        writeProgram(w, v.program);
    }
    w.list(rec.spill);
    w.list(rec.far);
    const bool hasTwin = rec.strideTwin != nullptr || forceNestedTwinFlag;
    w.value(static_cast<uint8_t>(hasTwin ? 1 : 0));
    if (rec.strideTwin)
        writeRecordV34(w, *rec.strideTwin, forceNestedTwinFlag);
}

std::string encodeFormat19Entry(const gm20b::CacheKey &cache, const gm20b::RuntimeRecord &rec,
                                bool forceNestedTwinFlag = false)
{
    gm20b::Writer w;
    w.bytes(gm20b::kEntryMagic, sizeof(gm20b::kEntryMagic));
    w.value(uint32_t{19});
    w.value(gm20b::kKindRecord);
    w.value(cache.stack);
    w.bytes(cache.vertexAir, sizeof(cache.vertexAir));
    w.bytes(cache.fragmentAir, sizeof(cache.fragmentAir));
    w.text(cache.key);
    writeRecordV34(w, rec, forceNestedTwinFlag);
    w.value(gm20b::Pack::fnv(w.out.data(), w.out.size()));
    return w.out;
}

std::string resignFormat19(std::string payload)
{
    const uint64_t sum = gm20b::Pack::fnv(payload.data(), payload.size());
    payload.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
    return payload;
}

void writeNvidiaStage(gm20b::Writer &w, uint32_t stageType, uint32_t gprs = 32)
{
    w.value(gprs);
    std::vector<uint8_t> image(112, 0);
    const uint32_t head = stageType << 10;
    memcpy(image.data(), &head, sizeof(head));
    w.list(image);
    std::vector<uint8_t> data(16, 0x5a);
    w.list(data);
}

std::string wrapSwab(const std::string &key, const std::string &entry, uint32_t entryCount, uint32_t samples = 1,
                     uint32_t depth = 0, uint32_t seedCount = 4)
{
    gm20b::Writer w;
    w.bytes("SWAB0001", 8);
    w.text(key);
    w.text(entry);
    w.value(samples);
    w.value(depth);
    w.list(std::vector<uint32_t>{80});
    w.list(std::vector<uint8_t>(entryCount, 6));
    writeNvidiaStage(w, 1);
    writeNvidiaStage(w, 5);
    w.value(seedCount);
    for (uint32_t i = 0; i < seedCount; ++i) {
        w.value(i + 100);
        w.value(uint32_t{1});
        w.value(uint32_t{1});
        w.value(uint32_t{0});
        w.value(uint32_t{0});
        w.list(std::vector<uint8_t>{1, 2, 3, 4});
    }
    return w.out;
}

TEST(CompilerInput, Format20V36DecodesWithGuestBasesAndStrideTwin)
{
    gm20b::CacheKey cache{};
    cache.key = "format20key";
    gm20b::RuntimeRecord src = makeRecord(0x1111222233334444ull, "primary-v36");
    src.pipeline.guestBaseWord[0] = 5;
    src.pipeline.guestBaseSlot[0] = 3 | gm20b::kGuestBaseFragment;
    auto twin = std::make_shared<gm20b::RuntimeRecord>(makeRecord(0x5555666677778888ull, "twin-v36", false));
    twin->pipeline.guestBaseWord[1] = 7;
    twin->pipeline.guestBaseSlot[1] = 2;
    src.strideTwin = twin;

    const std::string entry = gm20b::encodeEntry(cache, &src, {});
    gm20b::RuntimeRecord decoded;
    std::string why;
    ASSERT_TRUE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why)) << why;
    EXPECT_TRUE(why.empty());
    EXPECT_EQ(uint64_t{decoded.pipeline.keyHash}, uint64_t{src.pipeline.keyHash});
    EXPECT_EQ(decoded.pipeline.guestBaseWord[0], 5u);
    EXPECT_EQ(decoded.pipeline.guestBaseSlot[0], 3u | gm20b::kGuestBaseFragment);
    EXPECT_EQ(decoded.keyString, "primary-v36");
    EXPECT_EQ(decoded.variants.size(), 2u);
    EXPECT_TRUE(decoded.split);
    ASSERT_NE(decoded.strideTwin, nullptr);
    EXPECT_EQ(uint64_t{decoded.strideTwin->pipeline.keyHash}, uint64_t{twin->pipeline.keyHash});
    EXPECT_EQ(decoded.strideTwin->pipeline.guestBaseWord[1], 7u);
    EXPECT_EQ(decoded.strideTwin->pipeline.guestBaseSlot[1], 2u);
    EXPECT_EQ(decoded.strideTwin->keyString, "twin-v36");

    const std::string swab = wrapSwab(cache.key, entry, gm20b::entryCount(src.pipeline));
    bench::compiler::Input input;
    ASSERT_TRUE(bench::compiler::decode(swab, cache.key.c_str(), input, why)) << why;
    EXPECT_EQ(input.key, cache.key);
    EXPECT_EQ(input.seeds.size(), 4u);
    EXPECT_EQ(input.nak.pipeline.guestBaseWord[0], 5u);
    ASSERT_NE(input.nak.strideTwin, nullptr);
    EXPECT_EQ(input.nak.strideTwin->pipeline.guestBaseWord[1], 7u);
}

TEST(CompilerInput, Format19V34WithoutStrideTwinUpgradesAndDecodes)
{
    gm20b::CacheKey cache{};
    cache.key = "format19primary";
    gm20b::RuntimeRecord src = makeRecord(0xaaaaaaaaaaaaaaaaull, "primary-v34");
    src.pipeline.guestBaseWord[0] = 9;
    src.pipeline.guestBaseSlot[0] = 4;

    const std::string entry = encodeFormat19Entry(cache, src);
    gm20b::RuntimeRecord decoded;
    std::string why;
    ASSERT_TRUE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why)) << why;
    EXPECT_EQ(uint64_t{decoded.pipeline.keyHash}, uint64_t{src.pipeline.keyHash});
    EXPECT_EQ(decoded.keyString, "primary-v34");
    EXPECT_EQ(decoded.programs[0].id, src.programs[0].id);
    EXPECT_EQ(decoded.programs[1].id, src.programs[1].id);
    EXPECT_EQ(decoded.tessPrograms[0].id, src.tessPrograms[0].id);
    EXPECT_EQ(decoded.tessPrograms[1].id, src.tessPrograms[1].id);
    EXPECT_EQ(decoded.blob, src.blob);
    EXPECT_EQ(decoded.extras, src.extras);
    EXPECT_EQ(decoded.restore, src.restore);
    EXPECT_EQ(decoded.samplers, src.samplers);
    EXPECT_TRUE(decoded.splitTried);
    EXPECT_TRUE(decoded.split);
    EXPECT_EQ(uint32_t{decoded.splitRecord.thresholdPixels}, 1024u);
    EXPECT_EQ(uint16_t{decoded.splitRecord.frontierBytes}, 64u);
    EXPECT_EQ(decoded.splitPrograms[0].id, src.splitPrograms[0].id);
    EXPECT_EQ(decoded.variants.size(), 2u);
    EXPECT_EQ(decoded.spill, src.spill);
    EXPECT_EQ(decoded.strideTwin, nullptr);
    for (uint8_t w : decoded.pipeline.guestBaseWord)
        EXPECT_EQ(w, 0u);
    for (uint8_t s : decoded.pipeline.guestBaseSlot)
        EXPECT_EQ(s, 0u);

    const std::string swab = wrapSwab(cache.key, entry, gm20b::entryCount(src.pipeline));
    bench::compiler::Input input;
    ASSERT_TRUE(bench::compiler::decode(swab, cache.key.c_str(), input, why)) << why;
    EXPECT_EQ(input.key, cache.key);
    EXPECT_EQ(input.nak.keyString, "primary-v34");
    EXPECT_EQ(input.nvidia[0].id, "format19primary-r32-vertex");
    EXPECT_EQ(input.nvidia[1].id, "format19primary-r32-fragment");
}

TEST(CompilerInput, Format19V34WithStrideTwinUpgradesBothRecords)
{
    gm20b::CacheKey cache{};
    cache.key = "format19twin";
    gm20b::RuntimeRecord src = makeRecord(0x1010101010101010ull, "primary-with-twin");
    auto twin = std::make_shared<gm20b::RuntimeRecord>(makeRecord(0x2020202020202020ull, "twin-v34", true));
    src.strideTwin = twin;

    const std::string entry = encodeFormat19Entry(cache, src);
    gm20b::RuntimeRecord decoded;
    std::string why;
    ASSERT_TRUE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why)) << why;
    EXPECT_EQ(uint64_t{decoded.pipeline.keyHash}, uint64_t{src.pipeline.keyHash});
    EXPECT_EQ(decoded.keyString, "primary-with-twin");
    ASSERT_NE(decoded.strideTwin, nullptr);
    EXPECT_EQ(uint64_t{decoded.strideTwin->pipeline.keyHash}, uint64_t{twin->pipeline.keyHash});
    EXPECT_EQ(decoded.strideTwin->keyString, "twin-v34");
    EXPECT_EQ(decoded.strideTwin->programs[1].id, twin->programs[1].id);
    EXPECT_EQ(decoded.strideTwin->variants.size(), 2u);
    EXPECT_EQ(decoded.strideTwin->strideTwin, nullptr);
    for (uint8_t w : decoded.strideTwin->pipeline.guestBaseWord)
        EXPECT_EQ(w, 0u);
    for (uint8_t s : decoded.strideTwin->pipeline.guestBaseSlot)
        EXPECT_EQ(s, 0u);

    const std::string swab = wrapSwab(cache.key, entry, gm20b::entryCount(src.pipeline));
    bench::compiler::Input input;
    ASSERT_TRUE(bench::compiler::decode(swab, cache.key.c_str(), input, why)) << why;
    ASSERT_NE(input.nak.strideTwin, nullptr);
    EXPECT_EQ(input.nak.strideTwin->keyString, "twin-v34");
}

TEST(CompilerInput, Format19RejectsBadFnvChecksum)
{
    gm20b::CacheKey cache{};
    cache.key = "badfnv";
    const gm20b::RuntimeRecord src = makeRecord(0x1234ull, "k", false);
    std::string entry = encodeFormat19Entry(cache, src);
    entry[entry.size() - 1] ^= 0x01;

    gm20b::RuntimeRecord decoded;
    std::string why;
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why));
    EXPECT_NE(why.find("FNV-1a"), std::string::npos) << why;

    entry = encodeFormat19Entry(cache, src);
    entry[100] ^= 0x80;
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why));
    EXPECT_NE(why.find("FNV-1a"), std::string::npos) << why;
}

TEST(CompilerInput, Format19RejectsTruncatedAndTrailingPayloads)
{
    gm20b::CacheKey cache{};
    cache.key = "trunc";
    gm20b::RuntimeRecord src = makeRecord(0x5678ull, "k", false);
    src.strideTwin = std::make_shared<gm20b::RuntimeRecord>(makeRecord(0x9abcull, "twin", false));
    const std::string valid = encodeFormat19Entry(cache, src);
    const std::string payload = valid.substr(0, valid.size() - sizeof(uint64_t));

    gm20b::RuntimeRecord decoded;
    std::string why;

    EXPECT_FALSE(bench::compiler::decodeEntryCompat(valid.substr(0, 8), cache, decoded, why));
    EXPECT_NE(why.find("truncated"), std::string::npos) << why;

    EXPECT_FALSE(bench::compiler::decodeEntryCompat(valid.substr(0, 16), cache, decoded, why));
    EXPECT_NE(why.find("truncated"), std::string::npos) << why;

    for (size_t cut : {size_t{40}, size_t{100 + 200}, payload.size() - 20, payload.size() - 1}) {
        const std::string truncated = resignFormat19(payload.substr(0, cut));
        EXPECT_FALSE(bench::compiler::decodeEntryCompat(truncated, cache, decoded, why)) << "cut=" << cut;
        EXPECT_NE(why.find("truncated"), std::string::npos) << "cut=" << cut << " why=" << why;
    }

    const std::string withTrailing = resignFormat19(payload + "extra");
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(withTrailing, cache, decoded, why));
    EXPECT_NE(why.find("trailing"), std::string::npos) << why;

    const std::string nestedTwin = encodeFormat19Entry(cache, src, /*forceNestedTwinFlag=*/true);
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(nestedTwin, cache, decoded, why));
    EXPECT_NE(why.find("strideTwin"), std::string::npos) << why;
}

TEST(CompilerInput, RejectsWrongFormatMagicKindAndRefusal)
{
    gm20b::CacheKey cache{};
    cache.key = "fmt";
    const gm20b::RuntimeRecord src = makeRecord(0xdeadbeefull, "k", false);

    gm20b::RuntimeRecord decoded;
    std::string why;

    for (uint32_t badFormat : {uint32_t{0}, uint32_t{18}, gm20b::kEntryFormat + 1}) {
        std::string entry = gm20b::encodeEntry(cache, &src, {});
        memcpy(entry.data() + sizeof(gm20b::kEntryMagic), &badFormat, sizeof(badFormat));
        EXPECT_FALSE(bench::compiler::decodeEntryCompat(entry, cache, decoded, why));
        EXPECT_NE(why.find("unsupported SWRAWREC entry format"), std::string::npos) << why;
    }

    std::string badMagic = gm20b::encodeEntry(cache, &src, {});
    badMagic[0] = 'X';
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(badMagic, cache, decoded, why));
    EXPECT_NE(why.find("bad magic"), std::string::npos) << why;

    const std::string refusalEntry = gm20b::encodeEntry(cache, nullptr, "unsupported blend");
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(refusalEntry, cache, decoded, why));
    EXPECT_NE(why.find("unsupported blend"), std::string::npos) << why;

    gm20b::Writer badKind;
    badKind.bytes(gm20b::kEntryMagic, sizeof(gm20b::kEntryMagic));
    badKind.value(uint32_t{19});
    badKind.value(gm20b::kKindRefusal);
    badKind.value(cache.stack);
    badKind.bytes(cache.vertexAir, sizeof(cache.vertexAir));
    badKind.bytes(cache.fragmentAir, sizeof(cache.fragmentAir));
    badKind.text(cache.key);
    badKind.text("nope");
    EXPECT_FALSE(bench::compiler::decodeEntryCompat(resignFormat19(badKind.out), cache, decoded, why));
    EXPECT_NE(why.find("kind"), std::string::npos) << why;
}

TEST(CompilerInput, DecodeReportsSpecificSwabFailures)
{
    gm20b::CacheKey cache{};
    cache.key = "swabkey";
    const gm20b::RuntimeRecord src = makeRecord(0x4242ull, "k", false);
    const std::string entry = gm20b::encodeEntry(cache, &src, {});
    const uint32_t entries = gm20b::entryCount(src.pipeline);

    bench::compiler::Input input;
    std::string why;

    EXPECT_FALSE(bench::compiler::decode("BADMAGIC", "swabkey", input, why));
    EXPECT_NE(why.find("SWAB magic"), std::string::npos) << why;

    const std::string valid = wrapSwab(cache.key, entry, entries);
    EXPECT_FALSE(bench::compiler::decode(valid, "otherkey", input, why));
    EXPECT_NE(why.find("key mismatch"), std::string::npos) << why;

    const std::string badSamples = wrapSwab(cache.key, entry, entries, /*samples=*/2);
    EXPECT_FALSE(bench::compiler::decode(badSamples, cache.key.c_str(), input, why));
    EXPECT_NE(why.find("sample count"), std::string::npos) << why;

    const std::string badKinds = wrapSwab(cache.key, entry, entries + 1);
    EXPECT_FALSE(bench::compiler::decode(badKinds, cache.key.c_str(), input, why));
    EXPECT_NE(why.find("kind count"), std::string::npos) << why;

    const std::string badSeeds = wrapSwab(cache.key, entry, entries, 1, 0, /*seedCount=*/3);
    EXPECT_FALSE(bench::compiler::decode(badSeeds, cache.key.c_str(), input, why));
    EXPECT_NE(why.find("seed count"), std::string::npos) << why;

    EXPECT_FALSE(bench::compiler::decode(valid + "x", cache.key.c_str(), input, why));
    EXPECT_NE(why.find("trailing bytes"), std::string::npos) << why;
}

TEST(CompilerInput, DecodesStagedFixturesWhenProvided)
{
    const char *dir = std::getenv("SWITCH_COMPILER_SWAB_DIR");
    if (!dir || !*dir)
        GTEST_SKIP() << "SWITCH_COMPILER_SWAB_DIR not set";

    static constexpr const char *kKeys[] = {
        "3ef3a99e4f382ce1", "ae6d01e7cac0d964", "17d6ade58fef2152", "357f8355b68acebd", "3f9f7f04b2b91507",
    };
    for (const char *key : kKeys) {
        const std::string path = std::string(dir) + "/" + key + ".swab";
        std::ifstream f(path, std::ios::binary);
        ASSERT_TRUE(f.is_open()) << path;
        const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        bench::compiler::Input input;
        std::string why;
        ASSERT_TRUE(bench::compiler::decode(bytes, key, input, why)) << key << ": " << why;
        EXPECT_TRUE(why.empty()) << key;
        EXPECT_EQ(input.key, key);
        EXPECT_EQ(input.seeds.size(), 4u) << key;
        EXPECT_EQ(input.kinds.size(), gm20b::entryCount(input.nak.pipeline)) << key;
        EXPECT_FALSE(input.nak.programs[0].image.empty()) << key;
        EXPECT_FALSE(input.nak.programs[1].image.empty()) << key;
        EXPECT_FALSE(input.nvidia[0].image.empty()) << key;
        EXPECT_FALSE(input.nvidia[1].image.empty()) << key;
        for (uint8_t w : input.nak.pipeline.guestBaseWord)
            EXPECT_EQ(w, 0u) << key;
        for (uint8_t s : input.nak.pipeline.guestBaseSlot)
            EXPECT_EQ(s, 0u) << key;
    }
}

}  // namespace
