// SPDX-License-Identifier: MIT
// See pack.h.
#include "pack.h"
#include "gm20b_util.h"
#include "set_entries.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gm20b {

uint64_t Pack::fnv(const void *p, size_t n)
{
    return fnv1a(p, n);
}

void Pack::reset()
{
    for (const Mapping &m : mappings_)
        if (m.base && m.bytes)
            munmap(const_cast<uint8_t *>(m.base), size_t(m.bytes));
    mappings_.clear();
    for (int s = 0; s < PackSectionCount; s++) {
        sectionBase_[s] = nullptr;
        sectionMap_[s] = 0;
    }
    size_ = 0;
    hdr_ = nullptr;
}

Pack::~Pack()
{
    reset();
}

namespace {

bool readExactAt(int fd, void *dst, size_t n, off_t off)
{
    uint8_t *out = static_cast<uint8_t *>(dst);
    size_t done = 0;
    while (done < n) {
        const ssize_t got = ::pread(fd, out + done, n - done, off + off_t(done));
        if (got <= 0)
            return false;
        done += size_t(got);
    }
    return true;
}

uint64_t roundUp(uint64_t value, uint64_t align)
{
    return alignUp(value, align);
}

}  // namespace

bool Pack::load(const char *path, uint64_t stack, std::string &err)
{
    return loadWithMapLimit(path, stack, kPackMapSoftLimit, err);
}

bool Pack::loadWithMapLimit(const char *path, uint64_t stack, uint64_t mapSoftLimit, std::string &err)
{
    reset();
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) {
        err = std::string("cannot open ") + path;
        return false;
    }
    struct stat st = {};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) {
        ::close(fd);
        err = std::string("cannot stat ") + path;
        return false;
    }
    const uint64_t fileSize = uint64_t(st.st_size);
    PackHeader h = {};
    if (fileSize < sizeof(PackHeader) || !readExactAt(fd, &h, sizeof h, 0) || memcmp(h.magic, "GM20BPK1", 8)) {
        ::close(fd);
        err = "not a raw pack";
        return false;
    }
    if (h.version != kPackVersion) {
        ::close(fd);
        err = "a version-" + std::to_string(h.version) + " pack: this runtime reads version " +
              std::to_string(kPackVersion) + " only";
        return false;
    }
    if (stack && h.stack != stack) {
        ::close(fd);
        err = "the pack is another build's (stack key differs)";
        return false;
    }
    for (int s = 0; s < PackSectionCount; s++)
        if (h.section[s].offset > fileSize || h.section[s].bytes > fileSize - h.section[s].offset ||
            h.tier0[s] > h.section[s].bytes) {
            ::close(fd);
            err = "truncated pack";
            return false;
        }
    if (uint64_t(h.pipelines) * sizeof(PackPipeline) > h.section[PackPipelines].bytes ||
        uint64_t(h.programs) * sizeof(PackProgram) > h.section[PackPrograms].bytes) {
        ::close(fd);
        err = "a pipeline or program count past its section";
        return false;
    }

    const uint64_t page = uint64_t(getpagesize());
    // 64 KiB file-offset alignment preserves ProgramPages grain alignment across PackHeap mappings.
    const uint64_t mapAlign = std::max<uint64_t>(page, kPackMapGrain);
    const uint64_t softLimit = std::max(mapSoftLimit, mapAlign);

    struct Planned {
        uint64_t fileOff, end;
    };

    std::vector<Planned> planned;
    uint8_t chosenMap[PackSectionCount] = {};
    if (roundUp(fileSize, page) <= softLimit && roundUp(fileSize, page) < kPackMapGuardLimit) {
        planned.push_back({0, fileSize});
    } else {
        struct Span {
            uint64_t start, end;
            int sectionId;
        };

        std::vector<Span> spans;
        spans.reserve(PackSectionCount + 1);
        spans.push_back({0, sizeof(PackHeader), -1});
        for (int s = 0; s < PackSectionCount; s++) {
            if (!h.section[s].bytes)
                continue;
            uint64_t end = h.section[s].offset + h.section[s].bytes;
            if (s == PackHeap) {
                end = std::min(fileSize, end + kPackProgramPrefetchBytes);
                const uint64_t grainEnd = std::min(fileSize, roundUp(end, mapAlign));
                const uint64_t heapBase = h.section[s].offset / mapAlign * mapAlign;
                if (roundUp(grainEnd - heapBase, page) < kPackMapGuardLimit)
                    end = grainEnd;
            }
            spans.push_back({h.section[s].offset, end, s});
        }
        std::sort(spans.begin(), spans.end(), [](const Span &a, const Span &b) {
            return a.start != b.start ? a.start < b.start : a.end < b.end;
        });
        for (const Span &sp : spans) {
            const uint64_t alignedStart = sp.start / mapAlign * mapAlign;
            if (!planned.empty()) {
                const uint64_t mergedEnd = std::max(planned.back().end, sp.end);
                const uint64_t mergedLen = roundUp(mergedEnd - planned.back().fileOff, page);
                if (mergedLen <= softLimit && mergedLen < kPackMapGuardLimit) {
                    planned.back().end = mergedEnd;
                    if (sp.sectionId >= 0)
                        chosenMap[sp.sectionId] = uint8_t(planned.size() - 1);
                    continue;
                }
            }
            planned.push_back({alignedStart, sp.end});
            if (sp.sectionId >= 0)
                chosenMap[sp.sectionId] = uint8_t(planned.size() - 1);
        }
    }

    for (const Planned &p : planned) {
        if (roundUp(p.end - p.fileOff, page) >= kPackMapGuardLimit) {
            ::close(fd);
            reset();
            err = "pack section too large for one mapping";
            return false;
        }
    }
    mappings_.reserve(planned.size());
    for (const Planned &p : planned) {
        const uint64_t bytes = p.end - p.fileOff;
        void *m = mmap(nullptr, size_t(bytes), PROT_READ, MAP_SHARED, fd, off_t(p.fileOff));
        if (m == MAP_FAILED) {
            ::close(fd);
            reset();
            err = "mmap failed";
            return false;
        }
        mappings_.push_back({static_cast<const uint8_t *>(m), p.fileOff, bytes, roundUp(bytes, page)});
    }
    ::close(fd);

    size_ = size_t(fileSize);
    hdr_ = reinterpret_cast<const PackHeader *>(mappings_[0].base);
    for (int s = 0; s < PackSectionCount; s++) {
        if (!h.section[s].bytes) {
            sectionMap_[s] = 0;
            sectionBase_[s] = mappings_[0].base;
            continue;
        }
        const uint8_t idx = chosenMap[s];
        const Mapping &m = mappings_[idx];
        if (h.section[s].offset < m.fileOffset || h.section[s].offset - m.fileOffset + h.section[s].bytes > m.bytes) {
            reset();
            err = "pack section outside mapped regions";
            return false;
        }
        sectionMap_[s] = idx;
        sectionBase_[s] = m.base + (h.section[s].offset - m.fileOffset);
    }
    return true;
}

uint32_t relocated(const PackInitMethod &m, const InitAddresses &a)
{
    switch (m.reloc) {
    case RelocHeapHi:
        return uint32_t(a.heap >> 32);
    case RelocHeapLo:
        return uint32_t(a.heap);
    case RelocZeroHi:
        return uint32_t(a.zero >> 32);
    case RelocZeroLo:
        return uint32_t(a.zero);
    case RelocRootHi:
        return uint32_t(a.root >> 32);
    case RelocRootLo:
        return uint32_t(a.root);
    case RelocTicHi:
        return uint32_t(a.tic >> 32);
    case RelocTicLo:
        return uint32_t(a.tic);
    case RelocTicMax:
        return a.ticMax;
    case RelocTscHi:
        return uint32_t(a.tsc >> 32);
    case RelocTscLo:
        return uint32_t(a.tsc);
    case RelocTscMax:
        return a.tscMax;
    case RelocTicketsLo:
        return uint32_t(a.tickets);
    case RelocTicketsHi:
        return uint32_t(a.tickets >> 32);
    default:
        return m.data;
    }
}

namespace {

// The entries of [first, end) whose key is `key`, each tier's part of the span ([first, split), [split, end)) in key order
template <class T, class Key>
std::pair<const T *, const T *> tieredRange(const T *first, const T *split, const T *end, uint64_t key, Key keyOf)
{
    for (const auto &[from, to] : {std::pair{first, split}, std::pair{split, end}}) {
        const T *at = std::lower_bound(from, to, key, [&](const T &entry, uint64_t wanted) {
            return keyOf(entry) < wanted;
        });
        const T *last = at;
        while (last != to && keyOf(*last) == key)
            last++;
        if (last != at)
            return {at, last};
    }
    return {end, end};
}

}  // namespace

PackRun Pack::run(uint64_t keyHash) const
{
    const PackPipeline *p = section<PackPipeline>(PackPipelines);
    const auto [first, last] = tieredRange(p, p + tier0Entries(PackPipelines, sizeof(PackPipeline)),
                                           p + hdr_->pipelines, keyHash, [](const PackPipeline &r) {
                                               return r.keyHash;
                                           });
    return first == last ? PackRun{} : PackRun{first, uint32_t(last - first)};
}

PackRun Pack::fastRun(uint64_t fast) const
{
    const PackFastKey *k = section<PackFastKey>(PackFastKeys);
    const auto [at, last] = tieredRange(k, k + tier0Entries(PackFastKeys, sizeof(PackFastKey)),
                                        k + bytes(PackFastKeys) / sizeof(PackFastKey), fast, [](const PackFastKey &f) {
                                            return f.fast;
                                        });
    if (at == last)
        return {};
    return {section<PackPipeline>(PackPipelines) + at->first, at->records};
}

const PackPipeline *Pack::find(const PackRun &run, PackForm form) const
{
    const PackPipeline *fallback = nullptr;
    for (const PackPipeline *at = run.first; at != run.first + run.records; at++) {
        if (at->flags & PipelineVariantRecord)
            continue;
        if (form == PackForm::FetchFree || (at->flags & PipelineFetchFreeForm)) {
            if (form == PackForm::FetchFree && (at->flags & PipelineFetchFreeForm))
                return at;
        } else if (form == PackForm::Barrier) {
            if (at->flags & PipelineBarrierForm)
                return at;
        } else {
            if (at->flags & PipelineStorageMetadata)
                return at;
            if (!fallback)
                fallback = at;
        }
    }
    return fallback;
}

const PackPipeline *Pack::find(uint64_t keyHash, PackForm form) const
{
    return find(run(keyHash), form);
}

std::vector<const PackPipeline *> Pack::variantRecords(const PackRun &run) const
{
    std::vector<const PackPipeline *> out;
    for (const PackPipeline *at = run.first; at != run.first + run.records; at++)
        if (at->flags & PipelineVariantRecord)
            out.push_back(at);
    return out;
}

std::vector<const PackPipeline *> Pack::variantRecords(uint64_t keyHash) const
{
    return variantRecords(run(keyHash));
}

const PackPipeline *Pack::variantRecord(const PackRun &run, const std::string &name, PackForm form) const
{
    for (const PackPipeline *rec : variantRecords(run))
        if (name == string(rec->variantName) && bool(rec->flags & PipelineBarrierForm) == (form == PackForm::Barrier))
            return rec;
    return nullptr;
}

const PackPipeline *Pack::variantRecord(uint64_t keyHash, const std::string &name, PackForm form) const
{
    return variantRecord(run(keyHash), name, form);
}

// mkpack.py writes the kernels in keyHash order
const PackKernel *Pack::findKernel(uint64_t keyHash) const
{
    const PackKernel *k = section<PackKernel>(PackKernels);
    const PackKernel *end = k + bytes(PackKernels) / sizeof(PackKernel);
    const PackKernel *at = std::lower_bound(k, end, keyHash, [](const PackKernel &a, uint64_t h) {
        return a.keyHash < h;
    });
    return at != end && at->keyHash == keyHash ? at : nullptr;
}

const PackSplit *Pack::split(uint32_t wholeProgram) const
{
    const PackSplit *s = section<PackSplit>(PackSplits);
    const PackSplit *end = s + bytes(PackSplits) / sizeof(PackSplit);
    const PackSplit *at = std::lower_bound(s, end, wholeProgram, [](const PackSplit &x, uint32_t w) {
        return x.whole < w;
    });
    return at != end && at->whole == wholeProgram ? at : nullptr;
}

PackForm recordForm(const PackPipeline &pp)
{
    return pp.flags & PipelineFetchFreeForm ? PackForm::FetchFree
           : pp.flags & PipelineBarrierForm ? PackForm::Barrier
                                            : PackForm::Default;
}

const PackIteratedBlend *Pack::iterated(const PackPipeline &pp) const
{
    if (!pp.iterated || uint64_t(pp.iterated) * sizeof(PackIteratedBlend) > bytes(PackIterated))
        return nullptr;
    return section<PackIteratedBlend>(PackIterated) + pp.iterated - 1;
}

const uint32_t *Pack::far(const PackPipeline &pp) const
{
    return entryCount(pp) > kPackEntries ? section<uint32_t>(PackBlob) + farEntriesAt(pp) : nullptr;
}

const uint16_t *Pack::farUbos(const PackProgram &program) const
{
    const uint32_t at = programFarAt(program);
    return at ? reinterpret_cast<const uint16_t *>(section<uint32_t>(PackBlob) + at - 1) : nullptr;
}

namespace {
const uint32_t *spillWords(const Pack &pack, uint32_t at, uint32_t words)
{
    if (!words || (uint64_t(at) + words) * sizeof(uint32_t) > pack.bytes(PackBlob))
        return nullptr;
    return pack.section<uint32_t>(PackBlob) + at;
}
}  // namespace

const uint32_t *Pack::spills(const PackPipeline &pp) const
{
    return spillWords(*this, pp.spillAt, uint32_t(pp.spillWords[0]) + pp.spillWords[1]);
}

const uint32_t *Pack::spills(const PackKernel &k) const
{
    return spillWords(*this, k.spillAt, k.spillWords);
}

const PackVariant *Pack::variants(const PackPipeline &pp, uint32_t stage, uint32_t &count) const
{
    count = pp.variantCount[stage];
    const uint64_t first = uint64_t(pp.variants) + (stage ? pp.variantCount[0] : 0);
    if (!count || (first + count) * sizeof(PackVariant) > bytes(PackVariants)) {
        count = 0;
        return nullptr;
    }
    return section<PackVariant>(PackVariants) + first;
}

const PackArchive *Pack::archive(uint64_t pathHash) const
{
    if (bytes(PackArchives) < 8)
        return nullptr;
    const uint32_t *counts = section<uint32_t>(PackArchives);
    if (8 + uint64_t(counts[0]) * sizeof(PackArchive) + uint64_t(counts[1]) * 8 > bytes(PackArchives))
        return nullptr;
    const PackArchive *a = reinterpret_cast<const PackArchive *>(counts + 2), *end = a + counts[0];
    const PackArchive *at = std::lower_bound(a, end, pathHash, [](const PackArchive &x, uint64_t h) {
        return x.pathHash < h;
    });
    return at != end && at->pathHash == pathHash && uint64_t(at->first) + at->count <= counts[1] ? at : nullptr;
}

const PackComputeFacts *Pack::computeFacts(uint64_t keyHash) const
{
    const PackComputeFacts *f = section<PackComputeFacts>(PackComputeStates);
    const PackComputeFacts *end = f + bytes(PackComputeStates) / sizeof *f;
    const PackComputeFacts *at = std::lower_bound(f, end, keyHash, [](const PackComputeFacts &x, uint64_t h) {
        return x.keyHash < h;
    });
    return at != end && at->keyHash == keyHash ? at : nullptr;
}

const uint8_t *Pack::reflection(uint64_t keyHash, bool compute, uint32_t &length) const
{
    const uint64_t size = bytes(PackReflections);
    const uint8_t *at = section<uint8_t>(PackReflections);
    uint32_t counts[2] = {};
    if (size < sizeof counts)
        return nullptr;
    memcpy(counts, at, sizeof counts);
    if ((uint64_t(counts[0]) + counts[1]) * sizeof(PackReflection) > size - sizeof counts)
        return nullptr;
    const auto *first = reinterpret_cast<const PackReflection *>(at + sizeof counts) + (compute ? counts[0] : 0);
    const PackReflection *end = first + counts[compute ? 1 : 0];
    const PackReflection *found = std::lower_bound(first, end, keyHash, [](const PackReflection &r, uint64_t h) {
        return r.keyHash < h;
    });
    if (found == end || found->keyHash != keyHash || found->offset > size || found->bytes > size - found->offset)
        return nullptr;
    length = found->bytes;
    return at + found->offset;
}

bool Pack::declares(const PackArchive &archive, uint64_t keyHash) const
{
    const uint32_t *counts = section<uint32_t>(PackArchives);
    const uint64_t *keys =
        reinterpret_cast<const uint64_t *>(reinterpret_cast<const PackArchive *>(counts + 2) + counts[0]) +
        archive.first;
    return std::binary_search(keys, keys + archive.count, keyHash);
}

namespace {

bool segmentTableValid(const Pack &pack, PackSegmentTable &tbl)
{
    const uint64_t size = pack.bytes(PackSegments);
    if (size < sizeof(PackSegmentTable))
        return false;
    memcpy(&tbl, pack.section<uint8_t>(PackSegments), sizeof tbl);
    const uint64_t need = sizeof(PackSegmentTable) +
                          uint64_t(tbl.pipelineCount) * (sizeof(PackSegment) + sizeof(uint32_t)) +
                          uint64_t(tbl.variantComboCount) * sizeof(PackSegment);
    return need <= size;
}

}  // namespace

const PackSegment *Pack::pipelineSegment(uint32_t recIndex) const
{
    PackSegmentTable tbl = {};
    if (!segmentTableValid(*this, tbl) || recIndex >= tbl.pipelineCount)
        return nullptr;
    const auto *base = reinterpret_cast<const PackSegment *>(section<uint8_t>(PackSegments) + sizeof(PackSegmentTable));
    return base[recIndex].words ? &base[recIndex] : nullptr;
}

bool Pack::segmentWords(uint32_t &heapOffset, uint32_t &bytes) const
{
    PackSegmentTable tbl = {};
    if (!segmentTableValid(*this, tbl) || !tbl.wordsBytes)
        return false;
    heapOffset = tbl.wordsOffset;
    bytes = tbl.wordsBytes;
    return true;
}

const PackSegment *Pack::variantSegment(uint32_t recIndex, uint32_t comboIndex) const
{
    PackSegmentTable tbl = {};
    if (!segmentTableValid(*this, tbl) || recIndex >= tbl.pipelineCount)
        return nullptr;
    const uint8_t *raw = section<uint8_t>(PackSegments);
    const uint64_t varBaseOff = sizeof(PackSegmentTable) + uint64_t(tbl.pipelineCount) * sizeof(PackSegment);
    uint32_t first = 0;
    memcpy(&first, raw + varBaseOff + uint64_t(recIndex) * sizeof(uint32_t), sizeof first);
    if (first == ~0u || uint64_t(first) + comboIndex >= tbl.variantComboCount)
        return nullptr;
    const uint64_t combosOff = varBaseOff + uint64_t(tbl.pipelineCount) * sizeof(uint32_t);
    const auto *combos = reinterpret_cast<const PackSegment *>(raw + combosOff);
    const PackSegment &seg = combos[first + comboIndex];
    return seg.words ? &seg : nullptr;
}

}  // namespace gm20b
