// SPDX-License-Identifier: MIT
#include "apps/hwtest/bench/compiler_input.h"
#include "drivers/TegraGM20BMetal/cache_io.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>

namespace bench::compiler {
namespace {

constexpr uint32_t kLegacyEntryFormat19 = 19;
constexpr uint32_t kLegacyEntryFormat20 = 20;
constexpr uint8_t kSplitPresent = 2;
constexpr size_t kPackPipelineV34Bytes = offsetof(gm20b::PackPipeline, guestBaseWord);

static_assert(offsetof(gm20b::PackPipeline, guestBaseWord) == 728 && sizeof(gm20b::PackPipeline) == 736,
              "PackPipeline layout changed; update format-19/Pack-v34 SWRAWREC compatibility");
static_assert(sizeof(gm20b::PackPipeline::guestBaseWord) + sizeof(gm20b::PackPipeline::guestBaseSlot) ==
                  sizeof(gm20b::PackPipeline) - kPackPipelineV34Bytes,
              "PackPipeline tail fields changed; update format-19/Pack-v34 SWRAWREC compatibility");
static_assert(sizeof(gm20b::PackSplit) == 322,
              "PackSplit layout changed; update format-19/Pack-v34 SWRAWREC compatibility");
static_assert(gm20b::kEntryFormat == 21, "SWRAWREC entry format changed; update legacy entry compatibility");

class SpanReader {
public:
    explicit SpanReader(std::string_view in) : in_(in)
    {}

    bool bytes(void *dst, size_t n)
    {
        if (!ok_ || n > in_.size() - at_)
            return ok_ = false;
        if (n)
            memcpy(dst, in_.data() + at_, n);
        at_ += n;
        return true;
    }

    template <class T> T value()
    {
        T v{};
        bytes(&v, sizeof(v));
        return v;
    }

    bool skip(size_t n)
    {
        if (!ok_ || n > in_.size() - at_)
            return ok_ = false;
        at_ += n;
        return true;
    }

    bool skipList(size_t elemSize)
    {
        const uint32_t count = value<uint32_t>();
        if (!ok_ || count > (in_.size() - at_) / elemSize)
            return ok_ = false;
        at_ += static_cast<size_t>(count) * elemSize;
        return true;
    }

    bool skipText()
    {
        return skipList(1);
    }

    std::string_view textView()
    {
        const uint32_t count = value<uint32_t>();
        if (!ok_ || count > in_.size() - at_) {
            ok_ = false;
            return {};
        }
        const std::string_view s = in_.substr(at_, count);
        at_ += count;
        return s;
    }

    const char *data() const
    {
        return in_.data();
    }

    size_t at() const
    {
        return at_;
    }

    bool ok() const
    {
        return ok_;
    }

private:
    std::string_view in_;
    size_t at_ = 0;
    bool ok_ = true;
};

bool skipProgram(SpanReader &r)
{
    return r.skipText() && r.skipList(sizeof(uint8_t)) && r.skipList(sizeof(uint8_t)) && r.skipList(sizeof(uint8_t)) &&
           r.skipList(sizeof(uint16_t)) && r.skip(2);
}

bool upgradeRecordLegacy(SpanReader &r, gm20b::Writer &w, uint32_t format, bool allowTwin, std::string &why)
{
    const std::string label = "format-" + std::to_string(format) + (allowTwin ? " record" : " strideTwin record");
    gm20b::PackPipeline pipeline{};
    const size_t pipelineBytes = format == kLegacyEntryFormat19 ? kPackPipelineV34Bytes : sizeof(gm20b::PackPipeline);
    if (!r.bytes(&pipeline, pipelineBytes)) {
        why = label + " truncated inside PackPipeline";
        return false;
    }
    // Format-19 (Pack v34) records predate PackPipeline::guestBaseWord/guestBaseSlot; leave them zeroed.
    w.value(pipeline);

    const size_t bodyStart = r.at();
    if (!r.skipText() || !skipProgram(r) || !skipProgram(r)) {
        why = label + " truncated in programs";
        return false;
    }
    if (gm20b::tessellates(pipeline) && (!skipProgram(r) || !skipProgram(r))) {
        why = label + " truncated in tessellation programs";
        return false;
    }
    if (!r.skipList(sizeof(uint32_t)) || !r.skipList(sizeof(std::pair<uint32_t, uint32_t>)) ||
        !r.skipList(sizeof(std::pair<uint32_t, uint32_t>)) || !r.skipList(sizeof(std::array<uint32_t, 8>))) {
        why = label + " truncated in state lists";
        return false;
    }
    const uint8_t split = r.value<uint8_t>();
    if (!r.ok()) {
        why = label + " truncated before split flags";
        return false;
    }
    if ((split & kSplitPresent) && (!r.skip(sizeof(gm20b::PackSplit)) || !skipProgram(r) || !skipProgram(r))) {
        why = label + " truncated in split payload";
        return false;
    }
    const uint32_t variants = r.value<uint32_t>();
    if (!r.ok()) {
        why = label + " truncated before variant count";
        return false;
    }
    const uint32_t expectedVariants = static_cast<uint32_t>(pipeline.variantCount[0]) + pipeline.variantCount[1];
    if (variants != expectedVariants) {
        why = label + " variant count mismatch (" + std::to_string(variants) + " vs " +
              std::to_string(expectedVariants) + ")";
        return false;
    }
    w.bytes(r.data() + bodyStart, r.at() - bodyStart);
    for (uint32_t i = 0; i < variants; ++i) {
        const size_t varStart = r.at();
        if (!r.skip(sizeof(uint32_t)) || !skipProgram(r)) {
            why = label + " truncated in variant " + std::to_string(i);
            return false;
        }
        w.bytes(r.data() + varStart, r.at() - varStart);
        w.value(uint8_t(0));
    }
    const size_t tailStart = r.at();
    if (!r.skipList(sizeof(uint32_t)) || !r.skipList(sizeof(uint32_t))) {
        why = label + " truncated in spill/far lists";
        return false;
    }
    const uint8_t hasTwin = r.value<uint8_t>();
    if (!r.ok()) {
        why = label + " truncated before strideTwin flag";
        return false;
    }
    w.bytes(r.data() + tailStart, r.at() - tailStart);
    if (hasTwin) {
        if (!allowTwin) {
            why = label + " cannot nest another strideTwin";
            return false;
        }
        return upgradeRecordLegacy(r, w, format, false, why);
    }
    return true;
}

bool stage(gm20b::Reader &r, uint32_t type, const std::string &key, gm20b::CapturedProgram &p, std::string &why)
{
    const char *const stageName = type == 1 ? "vertex" : "fragment";
    const uint32_t gprs = r.value<uint32_t>();
    p.image = r.list<uint8_t>();
    p.data = r.list<uint8_t>();
    if (!r.ok()) {
        why = std::string("truncated NVIDIA ") + stageName + " stage";
        return false;
    }
    if (!gprs || gprs > 255) {
        why = std::string("invalid NVIDIA ") + stageName + " GPR count " + std::to_string(gprs);
        return false;
    }
    if (p.image.size() < 112 || (p.image.size() - 80) % 32) {
        why = std::string("invalid NVIDIA ") + stageName + " image size " + std::to_string(p.image.size());
        return false;
    }
    if (p.data.size() > 65536) {
        why = std::string("NVIDIA ") + stageName + " shader data too large (" + std::to_string(p.data.size()) + ")";
        return false;
    }
    uint32_t head = 0;
    memcpy(&head, p.image.data(), sizeof(head));
    if (((head >> 10) & 15) != type) {
        why = std::string("NVIDIA ") + stageName + " SPH stage type mismatch";
        return false;
    }
    p.gprs = static_cast<uint8_t>(gprs);
    p.id = key + (type == 1 ? "-r32-vertex" : "-r32-fragment");
    p.data.resize((p.data.size() + 255) & ~size_t(255));
    p.cbufTypes = {gm20b::CbufRoot};
    if (!p.data.empty())
        p.cbufTypes.push_back(gm20b::CbufShaderData);
    return true;
}

}  // namespace

bool decodeEntryCompat(std::string_view entry, const gm20b::CacheKey &cache, gm20b::RuntimeRecord &record,
                       std::string &why)
{
    why.clear();
    if (entry.size() < sizeof(gm20b::kEntryMagic) + sizeof(uint32_t)) {
        why = "SWRAWREC entry truncated before format";
        return false;
    }
    if (memcmp(entry.data(), gm20b::kEntryMagic, sizeof(gm20b::kEntryMagic)) != 0) {
        why = "SWRAWREC entry has bad magic";
        return false;
    }
    uint32_t format = 0;
    memcpy(&format, entry.data() + sizeof(gm20b::kEntryMagic), sizeof(format));

    std::string refusal;
    if (format == gm20b::kEntryFormat) {
        const auto found = gm20b::decodeEntry(entry, cache, record, refusal);
        if (found == gm20b::RecordCache::Found::Record)
            return true;
        if (found == gm20b::RecordCache::Found::Refusal) {
            why = "SWRAWREC entry is a refusal: " + refusal;
            return false;
        }
        gm20b::Reader r(entry);
        uint32_t kind = 0;
        if (!gm20b::readEntryHead(entry, r, cache, kind))
            why = "SWRAWREC format-" + std::to_string(gm20b::kEntryFormat) + " entry header or key mismatch";
        else if (kind != gm20b::kKindRecord)
            why = "SWRAWREC format-" + std::to_string(gm20b::kEntryFormat) + " entry kind is not a render record (" +
                  std::to_string(kind) + ")";
        else
            why = "SWRAWREC format-" + std::to_string(gm20b::kEntryFormat) + " render record is truncated or invalid";
        return false;
    }

    if (format != kLegacyEntryFormat19 && format != kLegacyEntryFormat20) {
        why = "unsupported SWRAWREC entry format " + std::to_string(format);
        return false;
    }

    const std::string tag = "format-" + std::to_string(format);
    std::string_view payload = entry;
    if (format == kLegacyEntryFormat19) {
        // Staged 24B119 .swab fixtures embed format-19 entries: a trailing 8-byte FNV-1a sum and 728-byte Pack-v34
        // PackPipeline headers on both the primary record and any nested strideTwin.
        if (entry.size() < sizeof(gm20b::kEntryMagic) + sizeof(uint32_t) + sizeof(uint64_t)) {
            why = "format-19 SWRAWREC entry truncated before FNV-1a checksum";
            return false;
        }
        uint64_t sum = 0;
        memcpy(&sum, entry.data() + entry.size() - sizeof(sum), sizeof(sum));
        payload = entry.substr(0, entry.size() - sizeof(sum));
        if (sum != gm20b::Pack::fnv(payload.data(), payload.size())) {
            why = "format-19 SWRAWREC entry FNV-1a checksum mismatch";
            return false;
        }
    }

    SpanReader r(payload);
    r.skip(sizeof(gm20b::kEntryMagic) + sizeof(uint32_t));
    const uint32_t kind = r.value<uint32_t>();
    const uint64_t stack = r.value<uint64_t>();
    uint8_t vertexAir[32]{};
    uint8_t fragmentAir[32]{};
    r.bytes(vertexAir, sizeof(vertexAir));
    r.bytes(fragmentAir, sizeof(fragmentAir));
    const std::string_view entryKey = r.textView();
    if (!r.ok()) {
        why = tag + " SWRAWREC entry header truncated";
        return false;
    }
    if (kind != gm20b::kKindRecord) {
        why = tag + " SWRAWREC entry kind is not a render record (" + std::to_string(kind) + ")";
        return false;
    }
    if (stack != cache.stack || memcmp(vertexAir, cache.vertexAir, sizeof(vertexAir)) != 0 ||
        memcmp(fragmentAir, cache.fragmentAir, sizeof(fragmentAir)) != 0 || entryKey != cache.key) {
        why = tag + " SWRAWREC entry cache key mismatch";
        return false;
    }

    gm20b::Writer upgraded;
    upgraded.out.reserve(payload.size() + 2 * (sizeof(gm20b::PackPipeline) - kPackPipelineV34Bytes) + 16);
    gm20b::writeEntryHead(upgraded, cache, gm20b::kKindRecord);
    if (!upgradeRecordLegacy(r, upgraded, format, true, why))
        return false;
    if (r.at() != payload.size()) {
        why = tag + " SWRAWREC entry has trailing bytes (" + std::to_string(payload.size() - r.at()) + ")";
        return false;
    }
    if (gm20b::decodeEntry(upgraded.out, cache, record, refusal) != gm20b::RecordCache::Found::Record) {
        why = "upgraded " + tag + " SWRAWREC record failed validation";
        return false;
    }
    return true;
}

bool decode(std::string_view bytes, const char *key, Input &in, std::string &why)
{
    why.clear();
    if (!key) {
        why = "null key";
        return false;
    }
    gm20b::Reader r(bytes);
    char magic[8]{};
    if (!r.bytes(magic, sizeof(magic)) || memcmp(magic, "SWAB0001", sizeof(magic)) != 0) {
        why = "bad SWAB magic";
        return false;
    }
    Input out;
    out.key = r.text();
    if (!r.ok()) {
        why = "truncated SWAB key";
        return false;
    }
    if (out.key != key) {
        why = "SWAB key mismatch (expected " + std::string(key) + ", got " + out.key + ")";
        return false;
    }
    const std::string_view entry = r.textView();
    if (!r.ok()) {
        why = "truncated embedded SWRAWREC entry";
        return false;
    }
    gm20b::CacheKey cache{};
    cache.key = out.key;
    if (!decodeEntryCompat(entry, cache, out.nak, why))
        return false;

    out.samples = r.value<uint32_t>();
    out.depth = r.value<uint32_t>();
    out.colors = r.list<uint32_t>();
    out.kinds = r.list<uint8_t>();
    if (!r.ok()) {
        why = "truncated attachment metadata";
        return false;
    }
    if (out.samples != 1 && out.samples != 4) {
        why = "unsupported sample count " + std::to_string(out.samples);
        return false;
    }
    if (out.depth && out.depth != 260) {
        why = "unsupported depth format " + std::to_string(out.depth);
        return false;
    }
    if (out.colors.empty() || out.colors.size() > 3) {
        why = "invalid color attachment count " + std::to_string(out.colors.size());
        return false;
    }
    const uint32_t entries = gm20b::entryCount(out.nak.pipeline);
    if (out.kinds.size() != entries) {
        why = "descriptor kind count mismatch (" + std::to_string(out.kinds.size()) + " vs " + std::to_string(entries) +
              " pipeline entries)";
        return false;
    }
    if (!stage(r, 1, out.key, out.nvidia[0], why) || !stage(r, 5, out.key, out.nvidia[1], why))
        return false;

    const uint32_t seedCount = r.value<uint32_t>();
    if (!r.ok()) {
        why = "truncated seed count";
        return false;
    }
    if (seedCount != 4) {
        why = "unexpected seed count " + std::to_string(seedCount);
        return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
        auto &s = out.seeds.emplace_back();
        s.number = r.value<uint32_t>();
        const uint32_t count = r.value<uint32_t>();
        if (!r.ok()) {
            why = "truncated seed " + std::to_string(i) + " header";
            return false;
        }
        if (!count || count > 16) {
            why = "invalid block count " + std::to_string(count) + " in seed " + std::to_string(i);
            return false;
        }
        for (uint32_t j = 0; j < count; ++j) {
            Block b;
            b.stage = r.value<uint32_t>();
            b.slot = r.value<uint32_t>();
            b.offset = r.value<uint32_t>();
            b.bytes = r.list<uint8_t>();
            if (!r.ok()) {
                why = "truncated block " + std::to_string(j) + " in seed " + std::to_string(i);
                return false;
            }
            if ((b.stage != 1 && b.stage != 2) || b.slot >= 32 || b.offset > 256 || b.bytes.empty() ||
                b.bytes.size() > 65536) {
                why = "invalid block " + std::to_string(j) + " parameters in seed " + std::to_string(i);
                return false;
            }
            s.blocks.emplace_back(std::move(b));
        }
    }
    if (!r.ok()) {
        why = "truncated SWAB payload";
        return false;
    }
    if (r.at() != bytes.size()) {
        why = "trailing bytes after SWAB payload (" + std::to_string(bytes.size() - r.at()) + ")";
        return false;
    }
    in = std::move(out);
    return true;
}

}  // namespace bench::compiler
