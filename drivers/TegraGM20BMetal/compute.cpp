// SPDX-License-Identifier: MIT
// See compute.h. Method numbers are NVIDIA's (kits/SwitchGM20B: Mesa's clb1c0.h, clb1c0qmd.h, MIT).
#include "lock.h"
#include "compute.h"
#include "cbuf.h"
#include "compute_slot.h"
#include "compute_opening.h"
#include "../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../../kits/SwitchGM20BEmit/SwitchGM20BEmitPredicate.h"
#include "kit.h"
#include "level_view.h"
#include "level_zero.h"
#include "compute_visibility.h"
#include "dispatch_bands.h"
#include "stamps.h"
#include "icb_compute.h"
#include "pack_preread.h"
#include "residual.h"
#include <mach/vm_page_size.h>
#include <os/log.h>
#include "sampler_map.h"
#include "slm.h"
#include "tiled_cache.h"
#include "view.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>

namespace gm20b {
namespace {

enum : uint32_t {
    SEND_PCAS_A = NVB1C0_SEND_PCAS_A,
    SEND_SIGNALING_PCAS_B = NVB1C0_SEND_SIGNALING_PCAS_B,
    INVALIDATE_SHADER_CACHES = NVB1C0_INVALIDATE_SHADER_CACHES,
    INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI = NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI,
};

constexpr uint32_t kRootBytes = 0x800, kRootSets = 0x38, kRootPush = 0x700, kUploadChunk = 0x100;
constexpr uint32_t kPcasInvalidateSchedule =
    NVDEF(NVB1C0, SEND_SIGNALING_PCAS_B, INVALIDATE, TRUE) | NVDEF(NVB1C0, SEND_SIGNALING_PCAS_B, SCHEDULE, TRUE);
constexpr uint32_t kInvalidateData = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, DATA, TRUE),
                   kFlushData = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, FLUSH_DATA, TRUE),
                   kInvalidateConstant = NVDEF(NVB1C0, INVALIDATE_SHADER_CACHES, CONSTANT, TRUE);
constexpr uint32_t kEncoderWords = 1 << 12;
static_assert(kSlotViewSrgb == kKernelWindowSrgb);

// PackKernelEntry.slot of a constexpr sampler: its index in the pack's (pack/kernels.py CONSTEXPR)
constexpr uint8_t kConstexprSampler = 0x80;

// QMDV01_07 words
constexpr uint32_t kQmdProgramOffset = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_PROGRAM_OFFSET),
                   kQmdRasterWidth = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CTA_RASTER_WIDTH),
                   kQmdRasterHeightDepth = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CTA_RASTER_HEIGHT),
                   kQmdCbufValid = SWITCH_NVB1C0_QMD_WORD(NVB1C0_QMDV01_07_CONSTANT_BUFFER_VALID(0)),
                   kQmdCbufSizeShift = SWITCH_NVB1C0_QMD_SHIFT(NVB1C0_QMDV01_07_CONSTANT_BUFFER_SIZE(0));

constexpr uint32_t qmdCbufLo(uint32_t i)
{
    return 29 + 2 * i;
}

// The states made, by device and key (a pack kernel's keyHash, a record's address): a device lives as long as its process
gm20b::UnfairMutex gStatesLock;
std::map<std::pair<const Device *, uint64_t>, ComputeState> gStates;

void initComputeStateMeta(ComputeState &c, const PackKernel &r)
{
    uint32_t uboMask = 0;
    for (uint32_t i = 0; i < 8; i++)
        if (cbufKind(c.cbufType[i]) == CbufUbo)
            uboMask |= 1u << (c.cbufType[i] >> 3);
    c.uboMask = uboMask;
    uint32_t texRead = 0, texWrite = 0, texWindow = 0;
    uint32_t bufRead = 0, bufWrite = 0;
    uint16_t sampSlot = 0;
    uint8_t winCount = 0;
    bool winExact = true;
    bool hasTexPlane = false, hasUnpairedSampler = false, hasTableEntry = false;
    for (uint32_t i = 0; i < r.entries; ++i) {
        const PackKernelEntry &e = r.entry[i];
        const uint8_t kind = kernelEntryKind(e);
        const bool writes = kernelEntryWrites(r, i);
        if (kind == KernelBuffer) {
            if (e.slot < 31)
                (writes ? bufWrite : bufRead) |= 1u << e.slot;
        } else if (kind == KernelTexture || kind == KernelTexturePlane) {
            if (kind == KernelTexturePlane)
                hasTexPlane = true;
            const uint8_t slot = kernelTextureSlot(e);
            if (slot < 31) {
                (writes ? texWrite : texRead) |= 1u << slot;
                if (e.window) {
                    texWindow |= 1u << slot;
                    if (kind == KernelTexture) {
                        const uint32_t w0 = kernelTextureWord0(e.window);
                        const bool srgb = (e.window & kKernelWindowSrgb) != 0;
                        bool dup = false;
                        for (uint8_t j = 0; j < winCount; ++j)
                            if (c.windowChecks[j].slot == slot && c.windowChecks[j].word0 == w0 &&
                                c.windowChecks[j].wantSrgb == srgb) {
                                dup = true;
                                break;
                            }
                        if (!dup) {
                            if (winCount < 4) {
                                c.windowChecks[winCount++] = {w0, slot, uint8_t(texelBytes(w0)), srgb};
                            } else {
                                winExact = false;
                            }
                        }
                    } else {
                        winExact = false;
                    }
                }
            }
        } else if (kind == KernelSampler) {
            if (e.slot < 16)
                sampSlot |= uint16_t(1u << e.slot);
            if (!kernelSamplerPairsKnown(e))
                hasUnpairedSampler = true;
        } else if (kind == KernelTextureTable || kind == KernelSamplerTable) {
            hasTableEntry = true;
        }
    }
    c.texReadMask = texRead;
    c.texWriteMask = texWrite;
    c.texWindowMask = texWindow;
    c.windowCheckCount = winCount;
    c.windowChecksExact = winExact;
    c.bufReadMask = bufRead;
    c.bufWriteMask = bufWrite;
    c.sampSlotMask = sampSlot;
    c.hasTexPlane = hasTexPlane;
    c.hasUnpairedSampler = hasUnpairedSampler;
    c.hasTableEntry = hasTableEntry;
    bool anyStageInStride = false;
    for (const auto &stride : r.stageInStride)
        if (stride[1] && stride[1] <= 32) {
            anyStageInStride = true;
            break;
        }
    c.hasStageIn = r.stageInRegionWord != 0 || anyStageInStride;
    c.hasActiveRootPush = r.pushMask != 0 || r.regionWord >= 0 ||
                          (r.rootSlots && r.rootTableWord && r.rootTableWord <= 31) ||
                          (r.stageInRegionWord && r.stageInRegionWord - 1u + 8u <= 32) || anyStageInStride;
    c.metaReady = true;
}

}  // namespace

const ComputeState *computeState(Device &dev, uint64_t keyHash)
{
    dev.ensurePackWindow();
    {
        std::lock_guard<gm20b::UnfairMutex> hold(gStatesLock);
        if (auto it = gStates.find({&dev, keyHash}); it != gStates.end())
            return &it->second;
    }
    const PackKernel *k = dev.pack().findKernel(keyHash);
    if (!k)
        return nullptr;
    prereadPackKernel(dev.pack(), *k, uint64_t(vm_page_size));
    std::lock_guard<gm20b::UnfairMutex> hold(gStatesLock);
    if (auto it = gStates.find({&dev, keyHash}); it != gStates.end())
        return &it->second;
    ComputeState c;
    c.rec = k;
    {
        std::lock_guard<gm20b::Mutex> l(dev.lock_);
        if (!dev.slmNeed(slmPerWarpOfQmd(k->qmd)) || !dev.place(k->program, c.program, c.data)) {
            dev.stats.heapFull++;
            return nullptr;
        }
    }
    const PackProgram &p = dev.pack().section<PackProgram>(PackPrograms)[k->program];
    c.instructions = std::max(1u, (p.dataBytes ? p.dataOffset : p.bytes) / 8);
    memcpy(c.cbufType, p.cbufType, std::min<size_t>(sizeof c.cbufType, p.cbufs));
    c.spill = dev.pack().spills(*k);
    dev.bindKernelArguments(c, *k);
    initComputeStateMeta(c, *k);
    return &gStates.emplace(std::make_pair(&dev, keyHash), c).first->second;
}

// as the bind macro makes an inherited buffer's (switch_gm20b_macros.c build_icb_bind): the range of a base off 16 bytes
// runs from the rounded-down base, the residual word or none
void kernelBufferDescriptor(const PackKernelEntry &e, uint64_t va, uint32_t size, BufferDescriptor &d, bool storage)
{
    const int word = kernelResidualWord(e);
    bufferDescriptor(storage, kernelBufferWindow(e), word < 0 ? 0 : word, va, size, d);
    if (word < 0) {
        d.word = -1;
        d.residual = 0;
    }
}

uint32_t ComputeEncoder::kernelUboOffsets(const ComputeState &k)
{
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 8; i++)
        if (cbufKind(k.cbufType[i]) == CbufUbo)
            mask |= 1u << (k.cbufType[i] >> 3);
    return mask;
}

const ComputeState *placeCompute(Device &dev, const ComputeRecord &r)
{
    dev.ensurePackWindow();
    std::lock_guard<gm20b::UnfairMutex> hold(gStatesLock);
    const uint64_t key = uint64_t(uintptr_t(&r));
    if (auto it = gStates.find({&dev, key}); it != gStates.end())
        return &it->second;
    const std::vector<uint8_t> slot = computeSlot(r);
    ComputeState c;
    c.placed = r.kernel;
    c.instructions = uint32_t(std::max<size_t>(1, r.code.size() / 8));
    uint64_t at = 0;
    {
        std::lock_guard<gm20b::Mutex> l(dev.lock_);
        for (uint32_t i = 0; i < c.placed.entries; i++) {
            PackKernelEntry &e = c.placed.entry[i];
            uint32_t index = 0;
            if (kernelEntryKind(e) != KernelSampler || !(e.slot & kConstexprSampler))
                continue;
            if ((e.slot & ~kConstexprSampler) >= r.samplers.size() ||
                !dev.constexprSampler(r.samplers[e.slot & ~kConstexprSampler], index) || index >= kConstexprSampler)
                return nullptr;
            e.slot = uint8_t(kConstexprSampler | index);
        }
        if (!dev.slmNeed(slmPerWarpOfQmd(r.kernel.qmd)) || !dev.heapPlace(slot.data(), uint32_t(slot.size()), at)) {
            dev.stats.heapFull++;
            return nullptr;
        }
    }
    SWITCH_METAL_DIAGNOSTIC(dev.stats.programsPlaced++);
    memcpy(c.cbufType, r.cbufType, sizeof c.cbufType);
    c.program = uint32_t(at);
    c.data = r.data.empty() ? 0 : dev.heap_.va + at + computeSlotDataAt(r);
    c.spill = r.spill.size() == r.kernel.spillWords ? r.spill.data() : nullptr;
    dev.bindKernelArguments(c, r.kernel);
    initComputeStateMeta(c, c.placed);
    ComputeState &placed = gStates.emplace(std::make_pair(&dev, key), c).first->second;
    placed.rec = &placed.placed;
    return &placed;
}

// What a kernel's reads through argument buffers take of every dispatch, as bindArguments for a state: its root table
// address (a kernel whose root table holds buffer slots takes its own per dispatch) and ExecutionStatus address words,
// and its set 1. Where the device has no memory for them its dispatches are refused until one binds them
// (rebindKernelArguments); the flag is published last.
void Device::bindKernelArguments(ComputeState &c, const PackKernel &k)
{
    const PackKernelEntry *end = k.entry + std::min<uint32_t>(k.entries, kKernelEntries);
    const bool tables = std::any_of(k.entry, end, [](const PackKernelEntry &e) {
        return kernelEntryKind(e) == KernelTextureTable || kernelEntryKind(e) == KernelSamplerTable;
    });
    if (!k.rootTableWord && !k.statusWord && !k.heapArrays && !tables)
        return;
    std::lock_guard<gm20b::Mutex> l(lock_);
    const HeapSet *set = nullptr;
    const bool bound = heapMemory() && (!k.heapArrays || (set = heapSet(heapLayout(k))));
    if (bound) {
        const auto address = [&](uint8_t word, uint64_t va) {
            if (!word || word > 31)
                return;
            c.argumentPush[word - 1] = uint32_t(va);
            c.argumentPush[word] = uint32_t(va >> 32);
            c.argumentMask |= 3u << (word - 1);
        };
        address(k.rootTableWord, k.rootSlots ? 0 : heapTables_.rootTableVa());
        address(k.statusWord, heapTables_.statusVa());
        c.heapSet = set;
    }
    __atomic_store_n(&c.heapMissing, !bound, __ATOMIC_RELEASE);
}

// A placed kernel is never moved (gStates' node), and only this binds its argument words after its placement
bool Device::rebindKernelArguments(const ComputeState &placed)
{
    auto &c = const_cast<ComputeState &>(placed);
    if (!c.rec)
        return false;
    bindKernelArguments(c, *c.rec);
    const bool bound = !__atomic_load_n(&c.heapMissing, __ATOMIC_ACQUIRE);
    if (!bound)
        os_log_error(gm20b::log(), "SwitchMetal: no memory for a kernel's argument tables: this dispatch is refused");
    return bound;
}

void ComputeEncoder::openStream()
{
    CommandBuffer &cb = *cb_;
    Device &dev = *dev_;
    cb.heldSegment_.lose();
    uint64_t va;
    start_ = reinterpret_cast<uint32_t *>(dev.alloc(dev.push_, kEncoderWords * 4, 4, va));
    p_ = Push{start_, start_ + kEncoderWords};
    cb.loops_.openSegment(stream());
    if (tiledCache(dev.k_.info()) && cb.tiledCacheDirty_) {
        tiledCacheDrain(p_, dev.k_.info());
        cb.tiledCacheDirty_ = false;
    }
    const BarrierForms forms = cb.barrierForms();
    const bool alreadyIdle = forms.switchForm == SwitchForm::Rule && cb.computeReleased_;
    const uint64_t chGen = dev.channelGeneration();
    if (!cb.computeHeaderUpdated_) {
        cb.computeTicBefore_ = cb.computeTicInvalidated_;
        cb.computeTscBefore_ = cb.computeTscInvalidated_;
        cb.computeHeaderGenBefore_ = cb.computeHeaderGen_;
        cb.computeHeaderUpdated_ = true;
    }
    if (cb.computeHeaderGen_ != chGen) {
        cb.computeTicInvalidated_ = 0;
        cb.computeTscInvalidated_ = 0;
        cb.computeHeaderGen_ = chGen;
    }
    const uint64_t ticGen = dev.ticWritten_.load(std::memory_order_acquire);
    const uint64_t tscGen = dev.tscWritten_.load(std::memory_order_acquire);
    const bool invHeaders = ticGen != cb.computeTicInvalidated_;
    const bool invSamplers = tscGen != cb.computeTscInvalidated_;
    if (invHeaders)
        cb.computeTicInvalidated_ = ticGen;
    if (invSamplers)
        cb.computeTscInvalidated_ = tscGen;
    [[maybe_unused]] const Opened opened = computeEncoderOpening(
        p_, switchFormFor(forms.switchForm, cb.lastEngine_, BarrierEngine::Compute), entryFormFor(forms.entry),
        cb.lastEngine_, alreadyIdle, invSamplers, invHeaders, cb.pendingShaderFlush_);
    cb.pendingShaderFlush_ = false;
    cb.lastEngine_ = BarrierEngine::Compute;
    cb.passShaderFlushed_ = false;
    cb.computeReleased_ = false;
    cb.encodersOpened_++;
    SWITCH_METAL_DIAGNOSTIC(cb.taken_.count(opened));
}

ComputeEncoder::ComputeEncoder(CommandBuffer &cb, Device &dev) : cb_(&cb), dev_(&dev)
{
    openStream();
}

void ComputeEncoder::open(CommandBuffer &cb, Device &dev)
{
    for (uint32_t m = touchedBufs_; m; m &= m - 1)
        bufs_[__builtin_ctz(m)] = Bound{};
    touchedBufs_ = 0;
    for (uint32_t m = touchedTexs_; m; m &= m - 1)
        textures_[__builtin_ctz(m)] = nullptr;
    touchedTexs_ = 0;
    for (uint16_t m = touchedSamps_; m; m &= uint16_t(m - 1))
        samplers_[__builtin_ctz(m)] = nullptr;
    touchedSamps_ = 0;
    if (__builtin_expect(touchedStrides_ != 0, 0)) {
        for (uint32_t m = touchedStrides_; m; m &= m - 1)
            stageIn_.strides[__builtin_ctz(m)] = kNoBindStride;
        touchedStrides_ = 0;
    }
    if (__builtin_expect(stageInDirty_, 0)) {
        stageIn_.region = {};
        stageInDirty_ = false;
    }
    cb_ = &cb;
    dev_ = &dev;
    state_ = nullptr;
    serial_ = false;
    dispatched_ = false;
    apiWork_ = 0;
    bindingRevision_ = 0;
    describedRevision_ = 0;
    describedState_ = nullptr;
    descriptorData_ = nullptr;
    descriptorBytes_ = 0;
    residualMask_ = 0;
    setVa_ = 0;
    rootVa_ = 0;
    rootBytes_ = 0x800;
    slotTableVa_ = 0;
    grid_ = {};
    base_ = {};
    region_ = {};
    stageInRegion_ = nullptr;
    stageInRegionOffset_ = 0;
    curReadCount_ = 0;
    curWriteCount_ = 0;
    curUnknownRead_ = false;
    curUnknownWrite_ = false;
    pendingReadCount_ = 0;
    pendingWriteCount_ = 0;
    pendingUnknownRead_ = false;
    pendingUnknownWrite_ = false;
    dispatches_ = 0;
    failure_ = ComputeFailure::Internal;
    candidate_ = {};
#if defined(SWITCH_METAL_HARNESS_MARKS)
    benchQmd = {};
#endif
    openStream();
}

void ComputeEncoder::emitKindSwitch()
{
    if (!cb_->takeKindSwitch())
        return;
    room(SWITCH_GM20B_KIND_SWITCH_WORDS);
    kit(p_, switch_gm20b_kind_switch);
}

void ComputeEncoder::room(uint32_t words)
{
    if (p_.room() >= words + 16)
        return;
    cb_->loops_.closeSegment(stream());
    dev_->push_.head = uint64_t(reinterpret_cast<uint8_t *>(p_.at) - dev_->push_.bo.cpu);
    uint64_t va;
    auto *chunk = reinterpret_cast<uint32_t *>(dev_->alloc(dev_->push_, kEncoderWords * 4, 4, va));
    p_ = Push{chunk, chunk + kEncoderWords};
    cb_->loops_.openSegment(stream());
}

LoopStream ComputeEncoder::stream()
{
    return cb_->loopStream(p_, start_);
}

void ComputeEncoder::setBytes(uint32_t slot, const void *bytes, uint32_t length)
{
    if (slot >= 31)
        return;
    uint64_t va;
    const uint32_t chunk = std::max((length + kUploadChunk - 1) & ~(kUploadChunk - 1), kUploadChunk);
    uint8_t *m = dev_->alloc(dev_->upload_, chunk, kUploadChunk, va);
    if (length)
        memcpy(m, bytes, length);
    const uint32_t aligned = length ? (length + 15u) & ~15u : 16u;
    if (aligned > length)
        memset(m + length, 0, aligned - length);
    bindBuffer(slot, {va, length, nullptr, 0, dev_->upload_.bo.va});
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.uploadBytes += chunk);
}

void ComputeEncoder::setBytesAt(uint32_t slot, uint64_t va, uint32_t length, const Buffer *allocation)
{
    if (slot < 31) {
        bindBuffer(slot, {va, length, nullptr, 0, allocation ? allocation->va : va});
        if (allocation) {
            cb_->use(*allocation, false);
            if (allocation->hostVisible && !allocation->wc && allocation->cpu && va >= allocation->va &&
                va - allocation->va <= allocation->length && length <= allocation->length - (va - allocation->va))
                cb_->clean(allocation->cpu + (va - allocation->va), length);
        }
    }
}

void ComputeEncoder::setKernelBytes(uint32_t slot, uint64_t va, uint32_t length)
{
    if (slot < 31)
        bindBuffer(slot, {va, length, nullptr, 0, va, true});
}

void ComputeEncoder::setBuffer(uint32_t slot, const Buffer *b, uint64_t offset)
{
    if (slot >= 31)
        return;
    if (!b) {
        bindBuffer(slot, {});
        return;
    }
    bindBuffer(slot, {b->va + offset,
                      uint32_t(std::min<uint64_t>(b->length - std::min(offset, b->length), 0xffffffffu)), b, offset});
}

void ComputeEncoder::setBufferOffset(uint32_t slot, uint64_t offset)
{
    if (slot < 31 && bufs_[slot].buffer)
        setBuffer(slot, bufs_[slot].buffer, offset);
}

void ComputeEncoder::setBufferStride(uint32_t slot, uint32_t stride)
{
    if (slot < 31 && stageIn_.strides[slot] != stride) {
        stageIn_.strides[slot] = stride;
        touchedStrides_ |= 1u << slot;
        rootVa_ = 0;
    }
}

void ComputeEncoder::setStageInRegion(const std::array<uint32_t, 6> &region)
{
    if (__builtin_expect(!stageInDirty_ && (region[0] | region[1] | region[2] | region[3] | region[4] | region[5]) == 0,
                         1))
        return;
    const std::array<uint32_t, 8> words = {region[0], region[1], region[2], 0, region[3], region[4], region[5], 0};
    if (words != stageIn_.region) {
        stageIn_.region = words;
        stageInDirty_ = true;
        rootVa_ = 0;
    }
}

void ComputeEncoder::barrier()
{
    room(8);
    p_.m(INVALIDATE_SHADER_CACHES, kInvalidateData | kFlushData | kInvalidateConstant, SUBC_COMPUTE);
    p_.m(INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, 0, SUBC_COMPUTE);
    pendingReadCount_ = 0;
    pendingWriteCount_ = 0;
    pendingUnknownRead_ = false;
    pendingUnknownWrite_ = false;
}

bool ComputeEncoder::dispatchHasHazard(const AccessRange *extraReads, uint32_t extraReadCount) const
{
    const auto overlapsList = [](const AccessRange &a, const AccessRange *list, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i)
            if (a.lo < list[i].hi && list[i].lo < a.hi)
                return true;
        return false;
    };
    const bool curHasReads = curUnknownRead_ || curReadCount_ > 0 || extraReadCount > 0;
    const bool curHasWrites = curUnknownWrite_ || curWriteCount_ > 0;
    if (pendingUnknownWrite_ && (curHasReads || curHasWrites))
        return true;
    if (pendingUnknownRead_ && curHasWrites)
        return true;
    if (curUnknownWrite_ && (pendingWriteCount_ > 0 || pendingReadCount_ > 0))
        return true;
    if (curUnknownRead_ && pendingWriteCount_ > 0)
        return true;
    for (uint32_t i = 0; i < curReadCount_; ++i)
        if (overlapsList(curReads_[i], pendingWrites_, pendingWriteCount_))
            return true;
    for (uint32_t i = 0; i < extraReadCount; ++i)
        if (overlapsList(extraReads[i], pendingWrites_, pendingWriteCount_))
            return true;
    for (uint32_t i = 0; i < curWriteCount_; ++i)
        if (overlapsList(curWrites_[i], pendingWrites_, pendingWriteCount_) ||
            overlapsList(curWrites_[i], pendingReads_, pendingReadCount_))
            return true;
    return false;
}

void ComputeEncoder::recordDispatchAccesses(const AccessRange *extraReads, uint32_t extraReadCount)
{
    const auto appendRange = [](AccessRange *dst, uint32_t &count, bool &unknown, const AccessRange &r) {
        if (r.lo >= r.hi)
            return;
        for (uint32_t i = 0; i < count; ++i)
            if (dst[i].lo == r.lo && dst[i].hi == r.hi)
                return;
        if (count < kHazardRanges)
            dst[count++] = r;
        else
            unknown = true;
    };
    pendingUnknownRead_ |= curUnknownRead_;
    pendingUnknownWrite_ |= curUnknownWrite_;
    for (uint32_t i = 0; i < curReadCount_; ++i)
        appendRange(pendingReads_, pendingReadCount_, pendingUnknownRead_, curReads_[i]);
    for (uint32_t i = 0; i < extraReadCount; ++i)
        appendRange(pendingReads_, pendingReadCount_, pendingUnknownRead_, extraReads[i]);
    for (uint32_t i = 0; i < curWriteCount_; ++i)
        appendRange(pendingWrites_, pendingWriteCount_, pendingUnknownWrite_, curWrites_[i]);
}

Predication::Answer ComputeEncoder::startIf(uint64_t wordVa, PredicateCompare compare, uint32_t reference)
{
    room(Predication::kStartWords);
    uint64_t va;
    uint8_t *cpu = dev_->alloc(dev_->upload_, Predication::kSlotBytes, Predication::kSlotAlign, va);
    return cb_->predication_.startIf(p_, {cpu, va}, wordVa, predicateTest(compare, reference));
}

Predication::Answer ComputeEncoder::startElse()
{
    room(Predication::kStartWords);
    uint64_t va;
    uint8_t *cpu = dev_->alloc(dev_->upload_, Predication::kSlotBytes, Predication::kSlotAlign, va);
    return cb_->predication_.startElse(p_, {cpu, va});
}

Predication::Answer ComputeEncoder::endIf()
{
    return cb_->predication_.endIf();
}

void ComputeEncoder::setTexture(uint32_t slot, const Texture *t)
{
    if (slot < 31 && textures_[slot] != t) {
        textures_[slot] = t;
        touchedTexs_ |= 1u << slot;
        ++bindingRevision_;
    }
}

void ComputeEncoder::setSampler(uint32_t slot, const Sampler *s)
{
    if (slot < 16 && samplers_[slot] != s) {
        samplers_[slot] = s;
        touchedSamps_ |= uint16_t(1u << slot);
        ++bindingRevision_;
    }
}

void ComputeEncoder::bindBuffer(uint32_t slot, const Bound &binding)
{
    if (!(bufs_[slot] == binding)) {
        bufs_[slot] = binding;
        touchedBufs_ |= 1u << slot;
        ++bindingRevision_;
    }
}

const char *ComputeEncoder::pairedSamplerTsc(const Device &dev, const PackKernelEntry &e,
                                             const Texture *const (&textures)[31], const Sampler *const (&samplers)[16],
                                             bool mapsStated, uint32_t &tsc)
{
    const bool constant = e.slot & kConstexprSampler;
    const uint32_t index = e.slot & ~kConstexprSampler;
    const Sampler *s = !constant && e.slot < 16 ? samplers[e.slot] : nullptr;
    if (constant && index >= dev.constexprCount_)
        return "a kernel's constexpr sampler the pack holds no header of";
    const auto leaves = [&](uint8_t m) {
        if (constant)
            return dev.constexprLeaves(index, m);
        return !s || mapLeavesModes(s->desc.sAddress, s->desc.tAddress, s->desc.rAddress, m);
    };
    const auto mapOf = [&](uint32_t slot) -> uint8_t {
        return slot < 31 && textures[slot] ? textures[slot]->addressMap : 0;
    };
    if (!mapsStated && !pairedSamplerKept(kernelSamplerPairs(e), leaves, mapOf))
        return "a kernel sampler whose modes a converted texture's address map changes, compiled without that map";
    bool levelZero = false, other = false;
    for (uint32_t p = kernelSamplerPairs(e); p; p &= p - 1)
        if (const uint32_t slot = uint32_t(__builtin_ctz(p)); slot < 31 && textures[slot]) {
            levelZero |= textures[slot]->levelZero;
            other |= !samplesLevelZeroAlone(*textures[slot]);
        }
    if (levelZero && other)
        return "a kernel sampler of a texture whose every lod reads level 0 and of a mipmapped texture";
    if (levelZero) {
        tsc = constant ? dev.constexprMapped_[index][kLevelZeroMap] : s ? s->mapped[kLevelZeroMap] : dev.neutralTsc_;
        return tsc ? nullptr : "a kernel sampler without its header for a texture whose every lod reads level 0";
    }
    tsc = constant ? dev.constexprTsc_[index] : s ? s->tsc : dev.neutralTsc_;
    return nullptr;
}

inline bool ComputeEncoder::resolveKernelTextureTic(const Texture &t, uint32_t window, const FormatInfo *fmt,
                                                    uint32_t own, int level, bool oneLevel, bool cubeAsArray,
                                                    bool useChainStore, uint32_t &tic, const char **why)
{
    if (__builtin_expect(fmt != nullptr, 1)) {
        SlotView view = SlotView::Own;
        uint32_t targetWord0 = own;
        if (__builtin_expect(window != 0, 0)) {
            view = slotView(window, fmt->tic0, own, fmt->bpp, blockCompressed(fmt), fmt->srgb);
            if (view == SlotView::None) {
                *why = "a kernel m2v binds a view of another texel size at a texture slot";
                return false;
            }
            const uint32_t word0 = kernelTextureWord0(window);
            targetWord0 = view == SlotView::Own || word0 == fmt->tic0 ? own : word0;
        }
        if (oneLevel) {
            const bool srgb = view == SlotView::Own && fmt->srgb;
            if (useChainStore &&
                __builtin_expect(!srgb && targetWord0 == t.chain->storeWord0 && t.chain->levelStoreTic[level] != 0,
                                 1)) {
                tic = t.chain->levelStoreTic[level];
            } else if (!(tic = dev_->levelViewTic(t, uint32_t(level), targetWord0, srgb))) {
                *why = "no texture header left for a kernel's view of one level";
                failure_ = ComputeFailure::OutOfMemory;
                return false;
            }
            return true;
        }
        if (view == SlotView::View) {
            if (!(tic = dev_->viewTic(t, targetWord0, ViewAccess::Texture, cubeAsArray))) {
                *why = "no texture header left for a kernel's view of another format";
                failure_ = ComputeFailure::OutOfMemory;
                return false;
            }
            return true;
        }
    }
    if (cubeAsArray && !(tic = dev_->arrayViewTic(t))) {
        *why = "no texture header left for a kernel's 2D array view of a cube";
        failure_ = ComputeFailure::OutOfMemory;
        return false;
    }
    return true;
}

bool ComputeEncoder::prepareDescriptors(const char **why)
{
    if (setVa_ && describedState_ == state_ && describedRevision_ == bindingRevision_)
        return true;
    // A refused rebuild may have changed scratch words/residuals. Never let it make the previous cache entry appear valid.
    setVa_ = rootVa_ = 0;
    describedState_ = nullptr;
    curReadCount_ = 0;
    curWriteCount_ = 0;
    const PackKernel &r = *state_->rec;
    curUnknownRead_ = curUnknownWrite_ = r.heapArrays || r.rootSlots || r.rootTableWord || r.statusWord;
    const auto noteAccess = [&](bool writes, uint64_t lo, uint64_t bytes) {
        if (!lo || !bytes)
            return;
        const AccessRange range{lo, lo + bytes};
        const auto add = [&](AccessRange *dst, uint32_t &count, bool &unknown) {
            for (uint32_t k = 0; k < count; ++k)
                if (dst[k].lo == range.lo && dst[k].hi == range.hi)
                    return;
            if (count < kHazardRanges)
                dst[count++] = range;
            else
                unknown = true;
        };
        if (writes) {
            add(curWrites_, curWriteCount_, curUnknownWrite_);
            add(curReads_, curReadCount_, curUnknownRead_);
        } else {
            add(curReads_, curReadCount_, curUnknownRead_);
        }
    };
    const uint32_t setBytes = std::max<uint32_t>((r.setBytes + 255) & ~255u, 256);
    uint32_t *set = nullptr;
    if (__builtin_expect(setBytes <= sizeof(descriptorInline_), 1)) {
        memset(descriptorInline_, 0, setBytes);
        set = descriptorInline_;
    } else {
        descriptorOverflow_.assign(setBytes / 4, 0);
        set = descriptorOverflow_.data();
    }
    descriptorData_ = set;
    descriptorBytes_ = setBytes;
    residualMask_ = 0;
    if (__builtin_expect(r.spillEntry != 0, 0)) {
        spilled_ = {};
        if (!state_->spill) {
            *why = "an argument table whose words the kernel's record does not hold";
            return false;
        }
    }
    // a planar or YCbCr texture's address map: its samplers' headers with the map applied, as a draw's handle takes them
    // (admission keeps a kernel here only where every texture it binds is under one map, or the map changes no sampler;
    // a sampler entry that holds its pairs only where its own textures' maps change none of its modes)
    // and the header of a texture whose every lod reads level 0 where the kernel reads no mipmapped texture, whose samples
    // it would move: else such a texture's samplers are no dispatch
    uint8_t map = 0;
    bool levelZero = false, other = false;
    if (__builtin_expect(!state_->metaReady || state_->hasUnpairedSampler, 0)) {
        for (uint32_t i = 0; i < r.entries; i++)
            if (kernelEntryKind(r.entry[i]) == KernelTexture && kernelTextureSlot(r.entry[i]) < 31 &&
                textures_[kernelTextureSlot(r.entry[i])]) {
                const Texture &t = *textures_[kernelTextureSlot(r.entry[i])];
                map = std::max(map, t.addressMap);
                if (!kernelEntryWrites(r, i)) {
                    levelZero |= t.levelZero;
                    other |= !samplesLevelZeroAlone(t);
                }
            }
    }
    const uint32_t uboMask = state_->metaReady ? state_->uboMask : kernelUboOffsets(*state_);
    uint32_t usedTexReadMask = 0, usedTexWriteMask = 0;
    const Texture *cachedTex = nullptr;
    const FormatInfo *cachedFmt = nullptr;
    uint32_t cachedOwn = 0;
    for (uint32_t i = 0; i < r.entries; i++) {
        const PackKernelEntry &e = r.entry[i];
        const bool writes = kernelEntryWrites(r, i);
        uint32_t *at = set + e.offset / 4;
        const uint8_t kind = kernelEntryKind(e);
        if (kind == KernelTexture || kind == KernelTexturePlane) {
            const uint8_t slot = kernelTextureSlot(e);
            const Texture *bound = slot < 31 ? textures_[slot] : nullptr;
            const Texture *t = writes ? bound : cb_->readTexture(bound);
            if (__builtin_expect(t != nullptr && t->tic != 0 && !t->standIn && !t->xrPlanes && !t->sampled &&
                                     kind == KernelTexture,
                                 1)) {
                const uint32_t slotBit = 1u << slot;
                if (!((writes ? usedTexWriteMask : usedTexReadMask) & slotBit)) {
                    (writes ? usedTexWriteMask : usedTexReadMask) |= slotBit;
                    cb_->use(*t, writes);
                    const auto st = t->storageRange();
                    noteAccess(writes, st.bytes ? st.va : t->va, st.bytes ? st.bytes : fusionImageBytes(*t));
                }
                const int level = kernelTextureLevel(e);
                const bool oneLevel = bindsOneLevel(*t, level);
                const bool cubeAsArray =
                    kernelTextureArray(e) && (t->type == fx::kTexCube || t->type == fx::kTexCubeArray);
                if (__builtin_expect(!e.window && !oneLevel && !cubeAsArray, 1)) {
                    at[0] |= t->tic;
                    continue;
                }
                if (oneLevel) {
                    if (__builtin_expect(t != bound || !t->chain || t->zeta || t->converted() ||
                                             kernelTextureArray(e) || t->layers != 1 || t->samples != 1 ||
                                             t->type != fx::kTexTwoD || uint32_t(level) >= t->chain->layout.levels,
                                         0)) {
                        *why = levelViewRefusal(*t, bound, uint32_t(level), kernelTextureArray(e));
                        return false;
                    }
                }
                if (t != cachedTex) {
                    cachedTex = t;
                    cachedFmt = formatInfo(t->format);
                    cachedOwn = cachedFmt ? swizzledWord0(cachedFmt->tic0, t->swizzle) : 0u;
                }
                uint32_t tic = t->tic;
                if (!resolveKernelTextureTic(*t, e.window, cachedFmt, cachedOwn, level, oneLevel, cubeAsArray, true,
                                             tic, why))
                    return false;
                at[0] |= tic;
                continue;
            }
            if (t && !t->tic) {  // memoryless, or depth without ShaderRead: a load reads header 0's zeros
                if (writes) {
                    *why = "a kernel stores a texture with no memory a shader can address";
                    return false;
                }
                continue;
            }
            if (t && !writes && t->standIn) {
                const FormatInfo *s = formatInfo(t->standIn->format);
                if (s && slotView(e.window, s->tic0, swizzledWord0(s->tic0, t->standIn->swizzle), s->bpp,
                                  blockCompressed(s), s->srgb) == SlotView::Own)
                    t = t->standIn;
            }
            // a two-plane texture's color words at the slot's own entry, its alpha bytes at its plane entry
            if (t && t->xrPlanes && t->luma && t->chroma) {
                t = kind == KernelTexturePlane ? t->chroma : t->luma;
            } else if (t && kind == KernelTexturePlane) {
                *why = "a kernel record's alpha plane at a texture held in one image";
                return false;
            }
            if (t) {
                cb_->use(*t, writes);
                const auto st = t->storageRange();
                noteAccess(writes, st.bytes ? st.va : t->va, st.bytes ? st.bytes : fusionImageBytes(*t));
                if (t->sampled) {
                    cb_->use(*t->sampled, writes);
                    const auto ss = t->sampled->storageRange();
                    noteAccess(writes, ss.bytes ? ss.va : t->sampled->va,
                               ss.bytes ? ss.bytes : fusionImageBytes(*t->sampled));
                }
            }
            uint32_t tic = t ? t->tic : 0;
            const bool cubeAsArray =
                t && kernelTextureArray(e) && (t->type == fx::kTexCube || t->type == fx::kTexCubeArray);
            const int level = kernelTextureLevel(e);
            const bool oneLevel = t && bindsOneLevel(*t, level);
            if (oneLevel)
                if (const char *refusal = levelViewRefusal(*t, bound, uint32_t(level), kernelTextureArray(e))) {
                    *why = refusal;
                    return false;
                }
            if (t) {
                const FormatInfo *f = formatInfo(t->format);
                const uint32_t own = f ? swizzledWord0(f->tic0, t->swizzle) : 0u;
                if (!resolveKernelTextureTic(*t, e.window, f, own, level, oneLevel, cubeAsArray, false, tic, why))
                    return false;
            }
            at[0] |= tic;
        } else if (kind == KernelBuffer) {
            const Bound &b = bufs_[e.slot];
            if (b.buffer) {
                cb_->use(*b.buffer, writes);
                noteAccess(writes, b.buffer->va, b.buffer->length);
            } else if (!b.kernelMemory) {
                cb_->useAddress(b.va, b.size, writes);
                noteAccess(writes, b.va, b.size);
            }
            const bool ubo = e.offset < kInlineUboBytes && (e.offset % 16) == 0 && (uboMask >> (e.offset / 16) & 1u);
            BufferDescriptor desc;
            kernelBufferDescriptor(e, b.va, b.size, desc, !ubo);
            if (spilledWord(desc.word)) {
                spilled_.set(desc.word, desc.residual);
            } else if (desc.word >= 0) {
                residuals_[desc.word] = desc.residual;
                residualMask_ |= 1u << desc.word;
            }
            if (b.buffer && b.buffer->hostVisible && !b.buffer->wc && b.buffer->cpu)
                cb_->clean(b.buffer->cpu + b.offset, std::min<uint64_t>(desc.range - desc.residual, b.size));
            // a slot bound to nothing reads the zero page: no buffer load is bounds-checked (nak_target.h)
            const uint64_t base = b.va ? desc.base : dev_->zero_.va;
            at[0] = uint32_t(base);
            at[1] = uint32_t(base >> 32);
            at[2] = b.va ? desc.range : 0;
            at[3] = 0;
        } else if (kind == KernelSpillTable) {
            continue;
        } else if (kind != KernelSampler && kind != KernelTextureTable && kind != KernelSamplerTable) {
            *why = "a kernel record entry of a kind the driver does not bind";
            return false;
        } else if (kind == KernelTextureTable || kind == KernelSamplerTable) {
            curUnknownRead_ = curUnknownWrite_ = true;
            tableDescriptor(*dev_, e, at);
        } else if (kernelSamplerPairsKnown(e)) {
            uint32_t tsc = 0;
            if (const char *refused = pairedSamplerTsc(*dev_, e, textures_, samplers_, r.mapsStated, tsc)) {
                *why = refused;
                return false;
            }
            at[0] |= tsc << 20;
        } else if (levelZero && other) {
            *why = "a kernel sampler of a texture whose every lod reads level 0 and of a mipmapped texture";
            return false;
        } else if (e.slot & kConstexprSampler) {
            const uint32_t index = e.slot & ~kConstexprSampler;
            if (index >= dev_->constexprCount_) {
                *why = "a kernel's constexpr sampler the pack holds no header of";
                return false;
            }
            const uint32_t tsc = levelZero ? dev_->constexprMapped_[index][kLevelZeroMap] : dev_->constexprTsc_[index];
            if (!tsc) {
                *why = "a kernel sampler without its header for a texture whose every lod reads level 0";
                return false;
            }
            at[0] |= tsc << 20;
        } else {
            const Sampler *s = e.slot < 16 ? samplers_[e.slot] : nullptr;
            const Texture *sampled = nullptr;
            for (uint32_t j = 0; s && s->desc.border && j < r.entries; j++)
                if (kernelEntryKind(r.entry[j]) == KernelTexture && r.entry[j].offset == e.offset &&
                    kernelTextureSlot(r.entry[j]) < 31)
                    sampled = textures_[kernelTextureSlot(r.entry[j])];
            const uint8_t sampledMap = levelZero ? kLevelZeroMap : map;
            const uint32_t mapped = s && sampledMap ? s->mapped[sampledMap] : 0;
            if (s && levelZero && !mapped) {
                *why = "a kernel sampler without its header for a texture whose every lod reads level 0";
                return false;
            }
            const uint32_t tsc = s ? (mapped ? mapped : borderedTsc(*s, sampled)) : dev_->neutralTsc_;
            if (!tsc) {
                *why = "a kernel's sampler without its opaque border's header for the texture";
                return false;
            }
            at[0] |= tsc << 20;
        }
    }
    if (__builtin_expect(r.spillEntry && r.spillEntry <= r.entries, 0)) {
        uint32_t words[kSpillWordsMax];
        composeSpill(state_->spill, r.spillWords, spilled_, words);
        uint64_t va = 0;
        memcpy(dev_->alloc(dev_->upload_, spillRange(r.spillWords), 256, va), words, r.spillWords * sizeof(uint32_t));
        spillDescriptor(va, r.spillWords, set + r.entry[r.spillEntry - 1].offset / 4);
    }
    // All descriptor read/modify/write operations above touch cached CPU scratch, never the WC upload.
    uint8_t *upload = dev_->alloc(dev_->upload_, setBytes, 256, setVa_);
    memcpy(upload, set, setBytes);
    describedState_ = state_;
    describedRevision_ = bindingRevision_;
    rootVa_ = 0;
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.uploadBytes += setBytes);
    return true;
}

// A kernel placed while the device had no memory for its argument tables binds them at the dispatch that meets it
bool ComputeEncoder::argumentTables(const char **why)
{
    if (__builtin_expect(!__atomic_load_n(&state_->heapMissing, __ATOMIC_ACQUIRE), 1) ||
        dev_->rebindKernelArguments(*state_))
        return true;
    *why = "no memory for the tables a kernel reads argument buffers through";
    failure_ = ComputeFailure::OutOfMemory;
    return false;
}

bool ComputeEncoder::dispatch(const uint32_t groups[3], const uint32_t threads[3], const char **why)
{
    const auto plan = computeDispatch({groups[0], groups[1], groups[2]}, {threads[0], threads[1], threads[2]}, false);
    if (plan.reason != ComputeDispatch::Ready) {
        *why = "a dispatch outside the raw grid or local-size limits";
        return false;
    }
    return !plan.count || dispatchRegion(plan.regions[0], plan.grid, plan.nominal, true, true, why);
}

// NVK's root table of a dispatch (nvk_cmd_upload_qmd): the cs base group and group count, set 0's address and size, the push words with the
// SlotBindOffset residuals and m2v's DispatchRegion field
void ComputeEncoder::rootWords(const PackKernel &r, const uint32_t base[3], const uint32_t groups[3], uint64_t setVa,
                               uint32_t residualMask, const std::array<uint32_t, 32> &residuals,
                               const uint32_t region[8], uint32_t *root)
{
    for (uint32_t a = 0; a < 3; ++a) {
        root[a] = base[a];
        root[3 + a] = groups[a];
    }
    root[kRootSets / 4 + 0] = uint32_t(setVa);
    root[kRootSets / 4 + 1] = uint32_t(setVa >> 32);
    root[kRootSets / 4 + 2] = r.setBytes;
    for (uint32_t m = r.pushMask; m; m &= m - 1)
        root[kRootPush / 4 + __builtin_ctz(m)] = r.pushWords[__builtin_ctz(m)];
    for (uint32_t m = residualMask; m; m &= m - 1)
        root[kRootPush / 4 + __builtin_ctz(m)] = residuals[__builtin_ctz(m)];
    if (r.regionWord >= 0)
        memcpy(root + kRootPush / 4 + r.regionWord, region, std::min<size_t>(8 * 4, 4 * (32 - r.regionWord)));
}

// A command's region holds what a dispatch's uploads hold (icbRegionLayout): an argument table of bind offsets only
// where its entry names it, as the dispatch's binds it (prepareDescriptors)
const char *ComputeEncoder::icbRefusal(const ComputeState &k)
{
    const PackKernel &r = *k.rec;
    for (uint32_t i = 0; i < r.entries; i++) {
        const PackKernelEntry &e = r.entry[i];
        if (kernelEntryKind(e) == KernelBuffer && spilledWord(kernelResidualWord(e)) &&
            (!r.spillEntry || r.spillEntry > r.entries))
            return "a kernel whose bind offset spills past its push window into no argument table";
    }
    return nullptr;
}

bool ComputeEncoder::icbArgumentTables(Device &dev, const ComputeState &k)
{
    return !__atomic_load_n(&k.heapMissing, __ATOMIC_ACQUIRE) || dev.rebindKernelArguments(k);
}

void ComputeEncoder::tableDescriptor(const Device &dev, const PackKernelEntry &e, uint32_t *at)
{
    const HeapTables &tables = dev.heapTables_;
    const bool textures = kernelEntryKind(e) == KernelTextureTable;
    const uint64_t va = textures ? tables.textureTableVa() : tables.samplerTableVa();
    at[0] = uint32_t(va);
    at[1] = uint32_t(va >> 32);
    at[2] = textures ? tables.textureTableBytes() : tables.samplerTableBytes();
    at[3] = 0;
}

void ComputeEncoder::argumentWords(const ComputeState &k, const PackKernel &r, uint32_t *root)
{
    for (uint32_t m = k.argumentMask; m; m &= m - 1)
        root[kRootPush / 4 + __builtin_ctz(m)] = k.argumentPush[__builtin_ctz(m)];
    if (const HeapSet *heap = k.heapSet) {
        root[kRootSets / 4 + 4] = uint32_t(heap->memory.va);
        root[kRootSets / 4 + 5] = uint32_t(heap->memory.va >> 32);
        root[kRootSets / 4 + 6] = r.heapBytes;
    }
}

bool ComputeEncoder::icbBinds(const ComputeState &k, uint64_t va, std::vector<icb::ComputeBind> &out,
                              std::vector<icb::ComputeStride> &strides, std::vector<icb::ComputeRoot> &roots,
                              const char **why)
{
    if (const char *refusal = icbRefusal(k)) {
        *why = refusal;
        return false;
    }
    const PackKernel &r = *k.rec;
    const uint32_t uboMask = kernelUboOffsets(k);
    const uint64_t rootVa = va + icb::kComputeQmdBytes, setVa = rootVa + icb::kComputeRootBytes;
    for (uint32_t i = 0; i < r.entries; i++) {
        const PackKernelEntry &e = r.entry[i];
        if (kernelEntryKind(e) != KernelBuffer || e.slot >= 31)
            continue;
        if (e.offset < kInlineUboBytes && (e.offset % 16) == 0 && (uboMask >> (e.offset / 16) & 1u)) {
            *why = "an indirect command buffer inheriting a kernel's constant-buffer uniform";
            return false;
        }
        const int word = kernelResidualWord(e);
        const bool spilled = spilledWord(word);
        // a spilled residual goes to its word of the region's argument table (icbRegionLayout), as composeSpill places
        // it: none past the table or the residuals it holds
        const uint32_t spillAt = spilled ? uint32_t(word) - kRootPushWords : 0;
        const bool inTable = spilled && k.spill && spillAt < r.spillWords && spillAt < kSpillResidualWords;
        const uint64_t residual = word < 0 || (spilled && !inTable) ? 0
                                  : spilled                         ? va + icbRegionLayout(r).spill + 4 * spillAt
                                                                    : rootVa + kRootPush + 4 * uint32_t(word);
        // what rootWords and composeSpill leave there for a base on 16 bytes, which the macro writes back at each
        // execute since an earlier one's residual stays in the region's memory
        const uint32_t recorded = !residual                  ? 0
                                  : inTable                  ? k.spill[spillAt]
                                  : (r.pushMask >> word & 1) ? r.pushWords[word]
                                                             : 0;
        out.push_back({setVa + e.offset, residual, e.slot, kernelBufferWindow(e), recorded});
    }
    for (const auto &stride : r.stageInStride)
        if (stride[1] && stride[1] <= 32 && stride[0] < 31)
            strides.push_back({rootVa + kRootPush + 4 * (stride[1] - 1u), stride[0]});
    // icbRegion writes the slot table under the same condition
    if (r.rootSlots && r.rootTableWord && r.rootTableWord <= 31) {
        const uint64_t table = va + icbRegionLayout(r).slots;
        for (uint32_t n = 0; n < 31; n++)
            if (r.rootSlots >> n & 1)
                roots.push_back({table + sizeof(RootEntry) * (kFirstSlotRoot + n), n});
    }
    return true;
}

uint32_t ComputeEncoder::activeRootBytes(const ComputeState &k, const PackKernel &r, uint32_t residualMask,
                                         bool indirectStageIn)
{
    if (k.metaReady) {
        const bool usesPush = k.hasActiveRootPush || residualMask != 0 || k.argumentMask != 0 ||
                              (indirectStageIn && r.stageInRegionWord && r.stageInRegionWord + 7u <= 32);
        return usesPush ? kRootBytes : 256u;
    }
    bool usesPush = r.pushMask != 0 || residualMask != 0 || r.regionWord >= 0 || k.argumentMask != 0 ||
                    (r.rootSlots && r.rootTableWord && r.rootTableWord <= 31) ||
                    (r.stageInRegionWord && r.stageInRegionWord - 1u + 8u <= 32) ||
                    (indirectStageIn && r.stageInRegionWord && r.stageInRegionWord + 7u <= 32);
    if (!usesPush) {
        for (const auto &stride : r.stageInStride)
            if (stride[1] && stride[1] <= 32) {
                usesPush = true;
                break;
            }
    }
    return usesPush ? kRootBytes : 256u;
}

bool ComputeEncoder::qmdWords(const ComputeState &k, const uint32_t groups[3], uint64_t rootVa, uint64_t setVa,
                              uint32_t *qmd, const char **why, uint32_t rootBytes, const uint32_t *setWords,
                              uint32_t setBytes)
{
    memcpy(qmd, k.rec->qmd, sizeof k.rec->qmd);
    qmd[kQmdProgramOffset] = k.program;
    qmd[kQmdRasterWidth] = groups[0];
    qmd[kQmdRasterHeightDepth] = groups[1] | groups[2] << 16;
    for (uint32_t valid = qmd[kQmdCbufValid] & 0xffu; valid; valid &= valid - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(valid));
        uint64_t va = 0;
        uint32_t size = 0;
        const uint8_t kind = cbufKind(k.cbufType[i]);
        switch (kind) {
        case CbufRoot:
            va = rootVa;
            size = rootBytes;
            break;
        case CbufSet:
            va = k.cbufType[i] == kCbufHeapSet ? (k.heapSet ? k.heapSet->memory.va : 0) : setVa;
            break;
        case CbufShaderData:
            va = k.data;
            break;
        case CbufUbo: {
            const uint32_t offset = cbufUboOffset(k.cbufType, nullptr, i);
            if (!setWords || offset + 12 > setBytes) {
                *why = "a kernel reading a set-0 uniform buffer past its set";
                return false;
            }
            const uint32_t *desc = setWords + offset / 4;
            const uint64_t uboVa = uint64_t(desc[1]) << 32 | desc[0];
            const uint32_t uboRange = desc[2];
            if (!uboRange) {
                qmd[kQmdCbufValid] &= ~(1u << i);
                qmd[qmdCbufLo(i)] = 0;
                qmd[qmdCbufLo(i) + 1] &= ~0xffu;
                continue;
            }
            if (uboVa & (kCbufUnit - 1)) {
                *why = "a kernel uniform buffer off 256-byte alignment";
                return false;
            }
            va = uboVa;
            size = cbufBindBytes(uboRange);
            break;
        }
        default:
            *why = "a kernel reading a constant buffer the driver does not bind";
            return false;
        }
        qmd[qmdCbufLo(i)] = uint32_t(va);
        uint32_t hi = (qmd[qmdCbufLo(i) + 1] & ~0xffu) | uint32_t(va >> 32);
        if (kind == CbufRoot || kind == CbufUbo)
            hi = (hi & ~(0x1ffffu << kQmdCbufSizeShift)) | (size << kQmdCbufSizeShift);
        qmd[qmdCbufLo(i) + 1] = hi;
    }
    return true;
}

bool ComputeEncoder::dispatchRegion(const ComputeRegion &part, const std::array<uint32_t, 3> &total,
                                    const std::array<uint32_t, 3> &nominal, bool first, bool last, const char **why)
{
    const auto *groups = part.groups.data();
    const auto *threads = part.local.data();
    cb_->scratch_->bufferWrites.anything();
    if (__builtin_expect(!state_, 0)) {
        *why = "a dispatch without a kernel";
        return false;
    }
    if (__builtin_expect(!groups[0] || !groups[1] || !groups[2], 0))
        return true;
    const uint64_t totalSlices = qmdSliceCount({groups[0], groups[1], groups[2]});
    if (__builtin_expect(totalSlices > kMaxQmdSlices, 0)) {
        *why = "a grid of more slices than raw launches";
        return false;
    }
    const PackKernel &r = *state_->rec;
    std::array<uint32_t, 8> region{};
    if (__builtin_expect(r.regionWord >= 0, 0) && !computeRegionWords(part.base, total, nominal, region.data())) {
        *why = "a threadgroup m2v's dispatch region cannot name";
        return false;
    }
    if (__builtin_expect(!argumentTables(why), 0))
        return false;
    if (__builtin_expect(!prepareDescriptors(why), 0))
        return false;
    const std::array<uint32_t, 3> grid{groups[0], groups[1], groups[2]};
    uint64_t units = 1;
    for (uint32_t axis = 0; axis < 3; ++axis)
        units = laneWork(laneWork(units, groups[axis]), threads[axis]);
    // A loop's body is laid down once and listed per copy (loop_copies.h): no band cuts a batch inside it, and its
    // copies end the batches between them
    const bool looping = cb_->loops_.open();
    uint8_t axis = 0;
    uint64_t progressVa = 0;
    uint32_t pieces = 1;
    if (__builtin_expect(!dev_->compositorClass() && !looping, 1)) {
        axis = pieceAxis(grid);
        progressVa = dev_->channelProgressVa();
        const bool unmeasured = units >= kMeasureUnits && !measuredOnce(state_->rate);
        const uint32_t maxPieces = progressVa ? kMaxTileBands : kMaxBands;
        const uint32_t left = progressVa
                                  ? kMaxTileBands
                                  : (cb_->bands < kBandsPerCommandBuffer ? kBandsPerCommandBuffer - cb_->bands : 0);
        pieces = pieceCount(estimatedNs(state_->rate, units, workNs(laneWork(units, state_->instructions))),
                            dev_->bandBudgetNs(), grid[axis], left, maxPieces, unmeasured,
                            state_->rate.nsPerBand.load(std::memory_order_relaxed));
        if (__builtin_expect(pieces > 1, 0)) {
            const uint32_t pieceCap = std::min<uint32_t>({grid[axis], left, maxPieces});
            pieces = std::min(probeBands(state_->rate, units, pieces, first && last && dispatches_ == 0), pieceCap);
        }
    }
    emitKindSwitch();
    AccessRange extras[1];
    uint32_t extraCount = 0;
    if (__builtin_expect(stageInRegion_ != nullptr, 0))
        extras[extraCount++] = {stageInRegion_->va + stageInRegionOffset_,
                                stageInRegion_->va + stageInRegionOffset_ + 24};
    if (serial_ && dispatched_ && first && (looping || dispatchHasHazard(extras, extraCount)))
        barrier();
    dispatched_ = true;
    if (first)
        recordDispatchAccesses(extras, extraCount);
    if (__builtin_expect(pieces > 1, 0) && cb_->batchWork_.operations) {
        if (progressVa) {
            room(kProgressReleaseWords);
            emitProgressRelease(p_, progressVa, dev_->nextProgressSeq());
            cb_->batchWork_ = {};
        } else {
            cutBatch();
        }
    }
    bool selfMeasured = false;
    DrawTiming selfTiming;
#if SWITCH_METAL_DIAGNOSTICS
    if (pieces > 1 && first && last && !looping && !dev_->compositorClass()) {
        dispatches_++;
        if (cb_->timings.size() < kMeasuredPerCommandBuffer && measure(state_->rate, units)) {
            noteProbeBands(state_->rate, pieces);
            selfMeasured = true;
            const uint32_t n = dev_->drawStamps_++;
            selfTiming = {&state_->rate,        units, n % kDrawStampSlots, n + 1 ? n + 1 : 1, state_->rec->keyHash,
                          state_->instructions, pieces};
            room(kStampWords);
            emitStamp(p_, dev_->stamps_.va + drawStampOffset(selfTiming.slot, false), selfTiming.payload);
        }
    } else if (first) {
        noteDispatch(units, looping, pieces);
    }
#endif
    slotTableVa_ = 0;
    if (__builtin_expect(pieces == 1 && totalSlices == 1, 1)) {
        const DispatchPiece whole{{0, 0, 0}, grid};
        if (!launch(grid, whole, region, why))
            return false;
    } else {
        for (uint32_t i = 0; i < pieces; i++) {
            const DispatchPiece piece = dispatchPiece(grid, axis, i, pieces);
            const uint64_t slices = qmdSliceCount({piece.groups[0], piece.groups[1], piece.groups[2]});
            for (uint64_t s = 0; s < slices; s++)
                if (!launch(grid, qmdSlice(piece, s), region, why))
                    return false;
            if (pieces > 1) {
                if (selfMeasured && i + 1 == pieces) {
                    room(kStampWords + (progressVa ? kProgressReleaseWords : 0));
                    emitStamp(p_, dev_->stamps_.va + drawStampOffset(selfTiming.slot, true), selfTiming.payload);
                }
                if (progressVa) {
                    room(kProgressReleaseWords);
                    emitProgressRelease(p_, progressVa, dev_->nextProgressSeq());
                    cb_->batchWork_ = {};
                } else {
                    cutBatch();
                }
            }
        }
    }
    if (__builtin_expect(selfMeasured, 0))
        cb_->timings.push_back(selfTiming);
    if (__builtin_expect(pieces > 1, 0)) {
        cb_->bands += pieces;
        SWITCH_METAL_DIAGNOSTIC(dev_->stats.bandedDispatches++; dev_->stats.bands += pieces);
    }
    const uint64_t work = BatchWork::product(state_->instructions, units);
    apiWork_ = std::min(BatchWork::kSaturated, (first ? 0 : apiWork_) + work);
    if (pieces < 2 && last && looping)
        cb_->loops_.addWork(apiWork_);
    else if (pieces < 2 && last && cb_->batchWork_.add(apiWork_, cb_->batchLimit()))
        cutBatch();
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.dispatches++);
    return true;
}

// One launch of the bound kernel over `piece` of `grid`: its root table (the whole grid's cs.group_count, the piece's
// cs.base_group, dispatch_bands.h), the QMD with the piece's raster
bool ComputeEncoder::launch(const std::array<uint32_t, 3> &grid, const DispatchPiece &piece,
                            const std::array<uint32_t, 8> &region, const char **why)
{
    const PackKernel &r = *state_->rec;
    if (!rootVa_ || stageInRegion_ || grid_ != grid || base_ != piece.base || region_ != region) {
        const uint32_t rootBytes = activeRootBytes(*state_, r, residualMask_, stageInRegion_ != nullptr);
        uint32_t root[kRootBytes / 4];
        memset(root, 0, rootBytes);
        rootWords(r, piece.base.data(), grid.data(), setVa_, residualMask_, residuals_, region.data(), root);
        if (__builtin_expect(state_->argumentMask != 0 || state_->heapSet != nullptr || r.rootSlots != 0, 0))
            argumentRoot(r, root);
        if (rootBytes > kRootPush && (!state_->metaReady || state_->hasStageIn))
            stageInWords(r, stageIn_, root + kRootPush / 4);
        uint8_t *upload = dev_->alloc(dev_->upload_, rootBytes, 256, rootVa_);
        memcpy(upload, root, rootBytes);
        rootBytes_ = rootBytes;
        grid_ = grid;
        base_ = piece.base;
        region_ = region;
        SWITCH_METAL_DIAGNOSTIC(dev_->stats.uploadBytes += rootBytes);
        if (__builtin_expect(stageInRegion_ != nullptr, 0))
            stageInFromMemory(r, rootVa_);
    }
    uint64_t qmdVa = 0;
    uint32_t qmd[kQmdWords];
    if (!qmdWords(*state_, piece.groups.data(), rootVa_, setVa_, qmd, why, rootBytes_, descriptorData_,
                  descriptorBytes_))
        return false;
#if defined(SWITCH_METAL_HARNESS_MARKS)
    if (benchQmd && !benchQmd(qmd))
        return true;
#endif
    uint8_t *qmdUpload = dev_->alloc(dev_->upload_, sizeof qmd, 256, qmdVa);
    memcpy(qmdUpload, qmd, sizeof qmd);
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.uploadBytes += sizeof qmd);
    const bool looping = cb_->loops_.open();
    room(8 + Predication::kGuardWords + Predication::kReleaseWords +
         (looping ? SWITCH_GM20B_INLINE_WORDS_WORDS(kQmdWords) : 0));
    // Every copy of a loop launches this QMD: QMDV01_07 has words only the hardware writes (HW_ONLY_*, clb1c0qmd.h:429),
    // so each launch takes the CPU's bytes again, written in the stream before SEND_PCAS invalidates the scheduler's copy
    // as NVK writes an indirect dispatch's grid (nvk_CmdDispatchIndirect2KHR)
    if (__builtin_expect(looping, 0))
        kit(p_, switch_gm20b_compute_inline_words, qmdVa, qmd, kQmdWords);
    cb_->predication_.guard(p_);
    p_.m(SEND_PCAS_A, uint32_t(qmdVa >> 8), SUBC_COMPUTE);
    p_.m(SEND_SIGNALING_PCAS_B, kPcasInvalidateSchedule, SUBC_COMPUTE);
    cb_->predication_.release(p_);
    return true;
}

void ComputeEncoder::cutBatch()
{
    cb_->segment(start_, p_.at);
    cb_->segments_.finishBatch();
    cb_->batchWork_ = {};
    start_ = p_.at;
}

// A dispatch alone in its encoder is measured as a draw alone in its pass is (band_rates.h), with the host's semaphore
// after a wait for idle (the compute class's release has no pipeline location to wait at): the start stamp right after
// the encoder's opening wait for idle, which only the first dispatch follows, the end stamp ahead of the closing one. The
// start stamp goes out before the encoder knows the dispatch stays alone, so it is taken in a slot of its own; a second
// dispatch leaves it unread. The pick is counted at the end whether or not a start stamp went out.
void ComputeEncoder::noteDispatch(uint64_t units, bool looping, uint32_t pieces)
{
#if SWITCH_METAL_DIAGNOSTICS
    if (++dispatches_ != 1 || looping || dev_->compositorClass() || cb_->timings.size() >= kMeasuredPerCommandBuffer)
        return;
    candidate_ = {&state_->rate, units, 0, 0, state_->rec->keyHash, state_->instructions, pieces};
    if (!wouldMeasure(state_->rate, units))
        return;
    const uint32_t n = dev_->drawStamps_++;
    candidate_.slot = n % kDrawStampSlots;
    candidate_.payload = n + 1 ? n + 1 : 1;
    room(kStampWords);
    emitStamp(p_, dev_->stamps_.va + drawStampOffset(candidate_.slot, false), candidate_.payload);
#else
    (void)units;
    (void)looping;
    (void)pieces;
#endif
}

// The root table words of the kernel's reads through argument buffers: the device's root table and ExecutionStatus
// addresses, NVK's sets[1] for its heap arrays, and for a kernel whose root table holds buffer slots, that table of this
// dispatch's bound buffers in the upload ring (heap_tables.h writeDrawRoots), each slot's buffer used as written
void ComputeEncoder::argumentRoot(const PackKernel &r, uint32_t *root)
{
    argumentWords(*state_, r, root);
    if (!r.rootSlots || !r.rootTableWord || r.rootTableWord > 31)
        return;
    if (slotTableVa_) {
        root[kRootPush / 4 + r.rootTableWord - 1] = uint32_t(slotTableVa_);
        root[kRootPush / 4 + r.rootTableWord] = uint32_t(slotTableVa_ >> 32);
        return;
    }
    const uint32_t entries = drawRootEntries(r.rootSlots);
    RootSlot slot[32];
    for (uint32_t n = 0; kFirstSlotRoot + n < entries; n++) {
        const Bound &b = bufs_[n];
        slot[n] = {};
        if (!(r.rootSlots >> n & 1) || !b.va)
            continue;
        if (b.buffer) {
            cb_->use(*b.buffer, true);
            slot[n] = {b.buffer->va, b.buffer->length, b.offset};
        } else {
            if (!b.kernelMemory)
                cb_->useAddress(b.va, b.size, true);
            slot[n] = {b.va, b.size, 0};
        }
    }
    uint64_t va = 0;
    auto *table = reinterpret_cast<RootEntry *>(dev_->alloc(dev_->upload_, entries * sizeof(RootEntry), 256, va));
    writeDrawRoots(table, va, r.rootSlots, slot, dev_->heapTables_.sinkVa(), dev_->heapTables_.identityVa(),
                   dev_->zero_.va);
    slotTableVa_ = va;
    root[kRootPush / 4 + r.rootTableWord - 1] = uint32_t(va);
    root[kRootPush / 4 + r.rootTableWord] = uint32_t(va >> 32);
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.uploadBytes += entries * sizeof(RootEntry));
}

void ComputeEncoder::timestamp(uint64_t va)
{
    room(counters::kTimestampWords);
    cb_->useAddress(va, counters::kRecordBytes, true);
    counters::emitCompute(p_, va);
}

void ComputeEncoder::end()
{
    room(8 + kStampWords);
#if SWITCH_METAL_DIAGNOSTICS
    if (dispatches_ == 1 && candidate_.rate && measure(*candidate_.rate, candidate_.units) && candidate_.payload) {
        noteProbeBands(*candidate_.rate, candidate_.bands);
        emitStamp(p_, dev_->stamps_.va + drawStampOffset(candidate_.slot, true), candidate_.payload);
        cb_->timings.push_back(candidate_);
    }
#endif
    if (dispatched_)
        computeRelease(p_);
#if SWITCH_METAL_DIAGNOSTICS
    if (dispatched_ && cb_->drawTimes_) {
        TimedLabel l;
        l.kind = TimedKind::Compute;
        const uint32_t index = dev_->drawTimes_.reserve(*cb_->drawTimes_, l);
        if (index != kNoMark) {
            room(kTimedMarkWords);
            dev_->emitDrawTime(p_, index);
        }
    }
#endif
    cb_->computeReleased_ = true;
    cb_->loops_.closeSegment(stream());
    dev_->push_.head = uint64_t(reinterpret_cast<uint8_t *>(p_.at) - dev_->push_.bo.cpu);
    SWITCH_METAL_DIAGNOSTIC(dev_->stats.pushBytes += uint64_t(p_.at - start_) * 4);
}

}  // namespace gm20b
