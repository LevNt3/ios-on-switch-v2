// SPDX-License-Identifier: MIT
#include "TegraGM20BMetalPlan.h"

void SwitchMetalCommandPlan::registerResource(void *object, SwitchMetalResourceFacts facts, uint32_t slot)
{
    if (!object)
        return;
    if (!slot && slotOf_)
        slot = slotOf_(object);
    if (slot) {
        if (slot >= slotFacts_.size()) {
            const size_t n = size_t(slot) + 64u;
            slotFacts_.resize(n);
            slotFactsEpoch_.resize(n, 0u);
        }
        slotFacts_[slot] = facts;
        slotFactsEpoch_[slot] = factsEpoch_;
        return;
    }
    resourceFacts_.insert(object, facts);
}

// An encoder's own range by its begin (what a reader of the tape asks for, which reads no list the writer extends); any
// other by a look through the live ones
const SwitchMetalCommandPlan::Range *SwitchMetalCommandPlan::findRange(size_t from, size_t to) const
{
    if (from < to && isEncoderBegin(operations_[from].op)) {
        const SwitchMetalPlanBegin &begin = begins_[operations_[from].payload];
        if (begin.end == to) {
            if (begin.range < rangeIndex_.size()) {
                const Range *own = rangeIndex_[begin.range];
                if (own->from == from && own->to == to)
                    return own;
            }
            return nullptr;
        }
    }
    for (size_t i = 0; i < rangeCount_; ++i)
        if (ranges_[i].from == from && ranges_[i].to == to)
            return &ranges_[i];
    return nullptr;
}

const SwitchMetalCommandPlan::Range &SwitchMetalCommandPlan::rangeAt(size_t from, size_t to) const
{
    static const Range none;
    const Range *found = findRange(from, to);
    return found ? *found : none;
}

// The range's resources with their facts, ordered by kind (Range::first), in the order of their uses within a kind
void SwitchMetalCommandPlan::classifyRange(Range &range)
{
    const UseSpan span = ownSpan(range.uses);
    range.resources.clear();
    range.first = {};
    range.roles = 0;
    uint8_t maxKind = 0;
    bool sorted = true;
    for (uint32_t i = 0; i < span.count; ++i) {
        const auto &use = uses_.own(span.begin + i);
        const SwitchMetalResourceFacts *found = factsOf(use.object, use.slot);
        const SwitchMetalResourceFacts facts = found ? *found : SwitchMetalResourceFacts{};
        range.roles |= facts.roles;
        const uint8_t kind = uint8_t(facts.kind);
        if (kind < maxKind)
            sorted = false;
        else
            maxKind = kind;
        range.resources.push_back({use.object, facts, use.access});
        range.first[size_t(kind) + 1]++;
    }
    for (size_t kind = 1; kind <= size_t(SwitchMetalResourceKind::Count); ++kind)
        range.first[kind] += range.first[kind - 1];
    if (sorted)
        return;
    // a stable counting sort: each kind's resources from its first slot, in order
    std::array<uint32_t, size_t(SwitchMetalResourceKind::Count)> next{};
    for (size_t kind = 0; kind < next.size(); ++kind)
        next[kind] = range.first[kind];
    const size_t count = range.resources.size();
    if (count <= 32) {
        SwitchMetalRangeResource sortedBuf[32];
        for (size_t i = 0; i < count; ++i)
            sortedBuf[next[size_t(range.resources[i].facts.kind)]++] = range.resources[i];
        std::copy(sortedBuf, sortedBuf + count, range.resources.begin());
    } else {
        range.resources.resize(2 * count);
        for (size_t i = 0; i < count; ++i)
            range.resources[count + next[size_t(range.resources[i].facts.kind)]++] = range.resources[i];
        std::copy(range.resources.begin() + count, range.resources.end(), range.resources.begin());
        range.resources.resize(count);
    }
}

size_t SwitchMetalCommandPlan::rangeStorageBytes() const
{
    size_t bytes = resourceFacts_.storageBytes() + usePositions_.storageBytes() +
                   slotFacts_.capacity() * sizeof(SwitchMetalResourceFacts) +
                   slotFactsEpoch_.capacity() * sizeof(uint32_t) + useStamps_.capacity() * sizeof(UseStamp) +
                   encoderUseStamps_.capacity() * sizeof(EncoderUseStamp) + spanMarks_.capacity() * sizeof(uint32_t) +
                   (mergedPipelines_.capacity() + mergedVariants_.capacity()) * sizeof(void *) +
                   mergedComputes_.capacity() * sizeof(size_t);
    for (const Range &range : ranges_)
        bytes += sizeof(Range) + (range.pipelines.capacity() + range.variants.capacity()) * sizeof(void *) +
                 range.computes.capacity() * sizeof(size_t) +
                 range.resources.capacity() * sizeof(SwitchMetalRangeResource);
    return bytes;
}

void SwitchMetalCommandPlan::trimStampStorage(size_t maxSlots)
{
    if (slotFacts_.capacity() > maxSlots || slotFactsEpoch_.capacity() > maxSlots) {
        std::vector<SwitchMetalResourceFacts>().swap(slotFacts_);
        std::vector<uint32_t>().swap(slotFactsEpoch_);
        factsEpoch_ = 1;
    }
    if (useStamps_.capacity() > maxSlots) {
        std::vector<UseStamp>().swap(useStamps_);
        useStampEpoch_ = 1;
    }
    if (encoderUseStamps_.capacity() > maxSlots) {
        std::vector<EncoderUseStamp>().swap(encoderUseStamps_);
        encoderUseEpoch_ = 1;
    }
}

void SwitchMetalCommandPlan::prepareRange(size_t from, size_t to)
{
    if (findRange(from, to))
        return;
    const size_t end = std::min(to, size());
    const bool singleEncoder =
        from < end && isEncoderBegin(operations_.own(from).op) && begins_.own(operations_.own(from).payload).end == to;
    // the encoders inside first, so the merge below runs alone on the working lists
    if (!singleEncoder) {
        for (size_t at = from; at < end;) {
            const auto &operation = operations_.own(at);
            if (operation.op == OpRender || operation.op == OpCompute || operation.op == OpBlit) {
                const size_t encoderEnd = begins_.own(operation.payload).end;
                if (encoderEnd > at && encoderEnd <= to && (at != from || encoderEnd != to)) {
                    prepareRange(at, encoderEnd);
                    at = encoderEnd;
                    continue;
                }
            }
            ++at;
        }
    }
    if (singleEncoder) {
        if (rangeCount_ == ranges_.size())
            ranges_.emplace_back();
        Range &range = ranges_[rangeCount_++];
        range.from = from;
        range.to = to;
        range.pipelines.clear();
        range.variants.clear();
        range.computes.clear();
        uint32_t singleSpan = 0;
        bool multiSpan = false;
        uint32_t lastRaster = gm20b::kNoSnapshot;
        void *lastPipeline = nullptr, *lastVariant = nullptr;
        auto addPipeline = [&](void *object) {
            if (!object || object == lastPipeline)
                return;
            lastPipeline = object;
            if (std::find(range.pipelines.begin(), range.pipelines.end(), object) == range.pipelines.end())
                range.pipelines.push_back(object);
        };
        auto addVariant = [&](void *object) {
            if (!object || object == lastVariant)
                return;
            lastVariant = object;
            if (std::find(range.variants.begin(), range.variants.end(), object) == range.variants.end())
                range.variants.push_back(object);
        };
        const auto &headOp = operations_.own(from);
        bool contiguousUses = false;
        bool singleDedupedSpan = false;
        uint32_t contiguousBegin = 0, contiguousCount = 0;
        if (headOp.op == OpRender && !begins_.own(headOp.payload).hasZeroDraw &&
            !begins_.own(headOp.payload).hasNonDraw) {
            const SwitchMetalPlanBegin &enc = begins_.own(headOp.payload);
            const uint32_t groupEnd = enc.rasterBegin + enc.rasterCount;
            for (uint32_t g = enc.rasterBegin; g < groupEnd; ++g) {
                const uint32_t r = rasterGroups_.own(g).state;
                if (r != lastRaster) {
                    lastRaster = r;
                    const auto &state = raster.own(r);
                    addPipeline(state.pipeline);
                    addVariant(state.nativeVariant);
                }
            }
            singleSpan = enc.singleUseSpan;
            multiSpan = enc.multiUseSpan;
            if (enc.usesContiguous && !enc.hasUpgradedUse && !enc.unfinalDraws) {
                contiguousUses = true;
                contiguousBegin = enc.usesBegin;
                contiguousCount = enc.usesCount;
            }
        } else if (headOp.op == OpCompute && !begins_.own(headOp.payload).hasPendingCompute &&
                   !begins_.own(headOp.payload).hasNonDispatch) {
            const SwitchMetalPlanBegin &enc = begins_.own(headOp.payload);
            singleSpan = enc.singleUseSpan;
            multiSpan = enc.multiUseSpan;
            singleDedupedSpan = !multiSpan;
            if (enc.usesContiguous && !enc.hasUpgradedUse) {
                contiguousUses = true;
                contiguousBegin = enc.usesBegin;
                contiguousCount = enc.usesCount;
            }
        } else {
            for (size_t at = from; at < end; ++at) {
                const auto &operation = operations_.own(at);
                if (const uint32_t s = operation.uses) {
                    if (!singleSpan)
                        singleSpan = s;
                    else if (s != singleSpan)
                        multiSpan = true;
                }
                if (isPlanDraw(operation.op)) {
                    const uint32_t r = renderStates.own(draws_.own(operation.payload).state).raster;
                    if (r != lastRaster) {
                        lastRaster = r;
                        const auto &state = raster.own(r);
                        addPipeline(state.pipeline);
                        addVariant(state.nativeVariant);
                    }
                } else if (operation.op == OpDispatch && dispatches_.own(operation.payload).pending) {
                    range.computes.push_back(at);
                }
            }
        }
        const bool reuseSingle =
            !multiSpan && (!singleSpan || singleDedupedSpan || singleSpan == operations_.own(from).uses ||
                           useSpans_.own(singleSpan).count <= 1);
        if (reuseSingle) {
            range.uses = singleSpan;
        } else if (contiguousUses) {
            if (!contiguousCount) {
                range.uses = 0;
            } else {
                if (useSpans_.empty())
                    useSpans_.push_back({});
                const uint32_t uses = static_cast<uint32_t>(useSpans_.size());
                useSpans_.push_back({contiguousBegin, contiguousCount});
                range.uses = uses;
            }
        } else {
            if (spanMarks_.size() < useSpans_.size())
                spanMarks_.resize(useSpans_.size(), 0);
            if (!++spanStamp_) {
                std::fill(spanMarks_.begin(), spanMarks_.end(), 0);
                spanStamp_ = 1;
            }
            nextUseStampEpoch();
            const uint32_t usesBegin = static_cast<uint32_t>(uses_.size());
            bool usedMap = false;
            uint32_t unstamped = 0;
            for (size_t at = from; at < end; ++at) {
                const uint32_t index = operations_.own(at).uses;
                if (!index || spanMarks_[index] == spanStamp_)
                    continue;
                spanMarks_[index] = spanStamp_;
                const UseSpan use = useSpans_.own(index);
                for (uint32_t i = 0; i < use.count; ++i)
                    appendDedupedUse(uses_.own(use.begin + i), usesBegin, usedMap, unstamped);
            }
            uint32_t uses = 0;
            if (uses_.size() > usesBegin) {
                if (useSpans_.empty())
                    useSpans_.push_back({});
                uses = static_cast<uint32_t>(useSpans_.size());
                useSpans_.push_back({usesBegin, static_cast<uint32_t>(uses_.size()) - usesBegin});
            }
            range.uses = uses;
        }
        classifyRange(range);
        rangeIndex_.push_back(&range);
        begins_.own(operations_.own(from).payload).range = uint32_t(rangeIndex_.size() - 1);
        return;
    }
    if (spanMarks_.size() < useSpans_.size())
        spanMarks_.resize(useSpans_.size(), 0);
    if (!++spanStamp_) {
        std::fill(spanMarks_.begin(), spanMarks_.end(), 0);
        spanStamp_ = 1;
    }
    nextUseStampEpoch();
    const uint32_t usesBegin = static_cast<uint32_t>(uses_.size());
    bool usedMap = false;
    uint32_t unstamped = 0;
    mergedPipelines_.clear();
    mergedVariants_.clear();
    mergedComputes_.clear();
    void *lastPipeline = nullptr, *lastVariant = nullptr;
    auto variant = [&](void *object) {
        if (!object || object == lastVariant)
            return;
        lastVariant = object;
        if (std::find(mergedVariants_.begin(), mergedVariants_.end(), object) == mergedVariants_.end())
            mergedVariants_.push_back(object);
    };
    auto pipeline = [&](void *object) {
        if (!object || object == lastPipeline)
            return;
        lastPipeline = object;
        if (std::find(mergedPipelines_.begin(), mergedPipelines_.end(), object) == mergedPipelines_.end())
            mergedPipelines_.push_back(object);
    };
    auto span = [&](uint32_t index) {
        if (!index || spanMarks_[index] == spanStamp_)
            return;
        spanMarks_[index] = spanStamp_;
        const UseSpan use = useSpans_.own(index);
        for (uint32_t i = 0; i < use.count; ++i)
            appendDedupedUse(uses_.own(use.begin + i), usesBegin, usedMap, unstamped);
    };
    for (size_t at = from; at < end;) {
        const auto &operation = operations_.own(at);
        if (!singleEncoder && (operation.op == OpRender || operation.op == OpCompute || operation.op == OpBlit)) {
            const size_t encoderEnd = begins_.own(operation.payload).end;
            const Range *cached = encoderEnd > at && encoderEnd <= to && (at != from || encoderEnd != to)
                                      ? findRange(at, encoderEnd)
                                      : nullptr;
            if (cached) {
                span(cached->uses);
                for (void *object : cached->pipelines)
                    pipeline(object);
                for (void *object : cached->variants)
                    variant(object);
                mergedComputes_.insert(mergedComputes_.end(), cached->computes.begin(), cached->computes.end());
                at = encoderEnd;
                continue;
            }
        }
        span(operation.uses);
        if (isPlanDraw(operation.op)) {
            const auto &state = raster.own(renderStates.own(draws_.own(operation.payload).state).raster);
            pipeline(state.pipeline);
            variant(state.nativeVariant);
        } else if (operation.op == OpDispatch && dispatches_.own(operation.payload).pending)
            mergedComputes_.push_back(at);
        ++at;
    }
    uint32_t uses = 0;
    if (uses_.size() > usesBegin) {
        if (useSpans_.empty())
            useSpans_.push_back({});
        uses = static_cast<uint32_t>(useSpans_.size());
        useSpans_.push_back({usesBegin, static_cast<uint32_t>(uses_.size()) - usesBegin});
    }
    if (rangeCount_ == ranges_.size())
        ranges_.emplace_back();
    Range &range = ranges_[rangeCount_++];
    range.from = from;
    range.to = to;
    range.uses = uses;
    range.pipelines.assign(mergedPipelines_.begin(), mergedPipelines_.end());
    range.variants.assign(mergedVariants_.begin(), mergedVariants_.end());
    range.computes.assign(mergedComputes_.begin(), mergedComputes_.end());
    classifyRange(range);
    rangeIndex_.push_back(&range);
    if (from < to && isEncoderBegin(operations_.own(from).op) && begins_.own(operations_.own(from).payload).end == to)
        begins_.own(operations_.own(from).payload).range = uint32_t(rangeIndex_.size() - 1);
}

// The commands [end, to) recorded on the encoder at `begin` after it ended (its OpEnd at end - 1) moved inside it,
// before its OpEnd, which now ends it at `to`. A render encoder's raster groups are listed again at the list's end, its
// late draws' after its own: a pass begun after it holds the groups that followed.
void SwitchMetalCommandPlan::joinEnded(size_t begin, size_t to)
{
    SwitchMetalPlanBegin &encoder = begins_.own(operations_.own(begin).payload);
    encoder.usesContiguous = false;
    const size_t end = encoder.end;
    std::rotate(operations_.ownData() + end - 1, operations_.ownData() + end, operations_.ownData() + to);
    encoder.end = to;
    if (operations_.own(begin).op != OpRender) {
        encoder.hasNonDispatch = true;
        return;
    }
    const uint32_t own = encoder.rasterBegin;
    encoder.rasterBegin = uint32_t(rasterGroups_.size());
    for (uint32_t i = 0; i < encoder.rasterCount; ++i) {
        const SwitchMetalPlanRasterGroup group = rasterGroups_.own(own + i);
        rasterGroups_.push_back(group);
    }
    for (size_t at = end - 1; at + 1 < to; ++at) {
        const SwitchMetalPlanOperation &operation = operations_.own(at);
        noteUseSpan(encoder, operation.uses);
        if (!isPlanDraw(operation.op)) {
            if (operation.op == OpWaitFence)
                encoder.hasWaitFence = true;
            if (operation.op != OpBarrier)
                encoder.hasNonDraw = true;
            continue;
        }
        const SwitchMetalPlanDraw &draw = draws_.own(operation.payload);
        if (!renderStates.own(draw.state).usesFinal)
            ++encoder.unfinalDraws;
        if (!draw.count || !draw.instances) {
            encoder.hasZeroDraw = true;
            continue;
        }
        const uint32_t state = renderStates.own(draw.state).raster;
        if (!encoder.rasterCount || rasterGroups_.own(rasterGroups_.size() - 1).state != state) {
            rasterGroups_.push_back({state, 0});
            ++encoder.rasterCount;
        }
        ++rasterGroups_.own(rasterGroups_.size() - 1).draws;
    }
}
