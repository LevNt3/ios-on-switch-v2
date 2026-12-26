// SPDX-License-Identifier: MIT
#include "lock.h"
#include "transfer.h"
#include "fx/fx_image.h"
#include "kit.h"
#include "fence.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace gm20b {

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
namespace {

enum class FailArm : uint8_t {
    Off,
    Armed,
    Fired
};
thread_local FailArm tFailArm = FailArm::Off;

}  // namespace

bool failNextTransfer(bool armed)
{
    const bool fired = tFailArm == FailArm::Fired;
    tFailArm = armed ? FailArm::Armed : FailArm::Off;
    return fired;
}
#endif

void TextureTransfers::reset(Kernel &kernel, std::unique_lock<gm20b::PiMutex> &serial)
{
    channelReady_.wait(serial, [&] {
        return submitting_ == 0 && !channelOpening_;
    });
    const uint32_t oldChannel = channel_;
    channel_ = next_ = 0;
    ++resets_;
    fence_ = nullptr;
    std::vector<std::shared_ptr<void>> droppedOwners;
    for (auto &slot : slots_) {
        slot.pending = false;
        if (slot.owner)
            droppedOwners.push_back(std::move(slot.owner));
    }
    if (oldChannel) {
        channelOpening_ = true;
        serial.unlock();
        kernel.closeChannel(oldChannel);
        droppedOwners.clear();
        serial.lock();
        channelOpening_ = false;
        channelReady_.notify_all();
    }
}

// lock_ held through `serial`, the slot claimed: true once its last copy ran. The WaitFence runs with lock_ released (the
// kernel's wait looks the channel up again and a close wakes it). False: the copy failed, or another thread's reset()
// closed the channel meanwhile (its copies drained, the slot no longer pending), whose fence record a new channel may hold
// by now.
bool TextureTransfers::retire(Kernel &kernel, std::unique_lock<gm20b::PiMutex> &serial, Slot &slot)
{
    if (!slot.pending)
        return true;
    const auto *fence = reinterpret_cast<const volatile TegraGM20BAbiFence *>(fence_);
    bool wait = int32_t(__atomic_load_n(fence_, __ATOMIC_ACQUIRE) - slot.sequence) < 0;
    if (!wait) {
        const auto *semantic = reinterpret_cast<const volatile TegraGM20BAbiFenceSemantic *>(fence + 1);
        const auto status = readSemanticFence(semantic, slot.sequence).status;
        if (status == SemanticFenceStatus::Failed)
            return false;
        wait = status == SemanticFenceStatus::Pending;
    }
    if (wait) {
        const uint32_t channel = channel_, resets = resets_, sequence = slot.sequence;
        serial.unlock();
        const bool waited = kernel.wait(channel, sequence);
        serial.lock();
        if (resets != resets_ || !waited)
            return false;
    }
    if (kernel.killRecords()) {
        std::atomic_thread_fence(std::memory_order_acquire);
        if (fence->error) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (int32_t(slot.sequence - fence->killed_first) >= 0 && int32_t(fence->killed_last - slot.sequence) >= 0)
                return false;
        }
    } else if (kernel.lost(channel_)) {
        return false;
    }
    slot.pending = false;
    slot.owner.reset();
    return true;
}

namespace {

// The caller's rows (`row`, `image` apart) into the staging rows (`pitch`, `plane` apart) where `in`, else out: a line
// each, or a multisampled region's pixels' samples to and from their cells of the sample grid
void moveRows(const TextureTransfer &region, uint8_t *bytes, uint64_t row, uint64_t image, uint8_t *staging,
              uint64_t pitch, uint64_t plane, bool in)
{
    const uint32_t bpp = region.bpp;
    if (region.samples <= 1) {
        const uint64_t line = uint64_t(region.width) * bpp;
        for (uint32_t z = 0; z < region.planes; ++z)
            for (uint32_t y = 0; y < region.height; ++y) {
                uint8_t *caller = bytes + z * image + y * row, *ours = staging + z * plane + y * pitch;
                in ? std::memcpy(ours, caller, line) : std::memcpy(caller, ours, line);
            }
        return;
    }
    const uint32_t cellW = 1u << region.sxLog2, cellH = 1u << region.syLog2;
    for (uint32_t y = 0; y < region.height; ++y)
        for (uint32_t s = 0; s < region.samples; ++s) {
            const uint8_t cell = fx::sampleCell(region.samples, s);
            uint8_t *ours = staging + uint64_t(y * cellH + (cell >> 2)) * pitch + (cell & 3) * bpp;
            for (uint32_t p = 0; p < region.width; ++p) {
                uint8_t *caller = bytes + y * row + (uint64_t(p) * region.samples + s) * bpp;
                uint8_t *at = ours + uint64_t(p) * cellW * bpp;
                in ? std::memcpy(at, caller, bpp) : std::memcpy(caller, at, bpp);
            }
        }
}

}  // namespace

bool TextureTransfers::copy(Kernel &kernel, ResourceSet &set, gm20b::Mutex &allocationLock,
                            const TextureTransfer &region, void *bytes, uint64_t row, uint64_t image, bool write,
                            std::shared_ptr<void> owner)
{
    (void)allocationLock;
    if (!kernel.exactJobs() || !bytes || !region.width || !region.height || !region.planes || !region.bpp ||
        region.bpp > 16 || (region.bpp & (region.bpp - 1)) || !region.samples ||
        (region.samples > 1 && (region.planes != 1 || region.samples != (1u << (region.sxLog2 + region.syLog2)))))
        return false;
    const uint32_t cellW = 1u << region.sxLog2, cellH = 1u << region.syLog2;
    const uint32_t gridWidth = region.width * cellW, gridHeight = region.height * cellH;
    const uint64_t line = uint64_t(region.width) * region.samples * region.bpp;
    if (!row && region.height == 1)
        row = line;
    if (row < line || row > std::numeric_limits<size_t>::max() / region.height)
        return false;
    if (!image)
        image = row * region.height;
    if (image < row * region.height || image > std::numeric_limits<size_t>::max() / region.planes)
        return false;
    const uint64_t gridLine = uint64_t(gridWidth) * region.bpp, pitch = (gridLine + 31) & ~uint64_t(31);
    if (pitch > UINT32_MAX || pitch > UINT64_MAX / gridHeight)
        return false;
    const uint64_t plane = pitch * gridHeight;
    if (plane > UINT64_MAX / region.planes)
        return false;
    const uint64_t dataBytes = plane * region.planes;
    const uint64_t commandOffset = write ? ((dataBytes + 255) & ~uint64_t(255)) : 0;
    const uint64_t commandBytes = uint64_t(region.planes) * 32 * sizeof(uint32_t);
    if ((write && commandOffset < dataBytes) || commandOffset > UINT64_MAX - commandBytes ||
        commandBytes / 4 >= (1u << 21))
        return false;
    std::unique_lock<gm20b::PiMutex> serial(lock_);
    uint32_t channel = 0, resets = 0;
    const Claim opened = open(kernel, serial, commandOffset + commandBytes, write ? 0 : dataBytes, channel, resets);
    if (!opened)
        return false;
    serial.unlock();
    Slot &slot = *opened;
    const Bo &stagingBo = write ? slot.memory : slot.readback;
    if (write)
        moveRows(region, static_cast<uint8_t *>(bytes), row, image, stagingBo.cpu, pitch, plane, true);
    auto *start = reinterpret_cast<uint32_t *>(slot.memory.cpu + commandOffset);
    Push push{start, start + commandBytes / sizeof(uint32_t)};
    SurfaceList uses;
    uses.add(slot.memory.handle, false);
    if (!write)
        uses.add(stagingBo.handle, true);
    SetView localView;
    std::vector<SetUse> localRecorded;
    set.view(localView);
    const uint32_t removals = localView.removals;
    for (uint32_t z = 0; z < region.planes; ++z) {
        CopySurface texture = region.texture;
        if (region.layerBytes)
            texture.va += z * region.layerBytes;
        else
            texture.layer += z;
        const CopySurface staging{stagingBo.va + z * plane, uint32_t(pitch)};
        name(kernel, set, localView, localRecorded, uses, texture.va, 1, write, 0);
        const uint32_t remap = write ? region.remapIn : region.remapOut;
        emitCopy(push, write ? staging : texture, write ? texture : staging, gridWidth, gridHeight,
                 remap ? remap : copyTexelRemap(region.bpp), true);
    }
    KernelJob job;
    job.visibility = write ? JobVisibility::Internal : JobVisibility::External;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (tFailArm == FailArm::Armed) {
        tFailArm = FailArm::Fired;
        return false;
    }
#endif
    if (!submit(kernel, set, serial, slot, channel, resets, localView, localRecorded, commandOffset, start, push.at,
                uses, removals, job, std::move(owner)))
        return false;
    if (write)
        return true;
    if (!retire(kernel, serial, slot))
        return false;
    serial.unlock();
#if defined(__aarch64__)
    const uintptr_t begin = uintptr_t(stagingBo.cpu) & ~uintptr_t(63);
    const uintptr_t end = (uintptr_t(stagingBo.cpu) + dataBytes + 63) & ~uintptr_t(63);
    for (uintptr_t address = begin; address < end; address += 64)
        __asm__ volatile("dc civac, %0" ::"r"(address) : "memory");
    __asm__ volatile("dsb osh" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_acquire);
#endif
    moveRows(region, static_cast<uint8_t *>(bytes), row, image, stagingBo.cpu, pitch, plane, false);
    return true;
}

bool TextureTransfers::copyBytes(Kernel &kernel, ResourceSet &set, gm20b::Mutex &allocationLock, uint64_t source,
                                 uint64_t destination, uint64_t bytes, std::shared_ptr<void> owner)
{
    (void)allocationLock;
    if (!kernel.exactJobs() || !source || !destination || !bytes || bytes > UINT32_MAX)
        return false;
    std::unique_lock<gm20b::PiMutex> serial(lock_);
    constexpr uint32_t kWords = kCopyBytesWords + SWITCH_GM20B_KIND_SWITCH_WORDS;
    uint32_t channel = 0, resets = 0;
    const Claim slot = open(kernel, serial, kWords * sizeof(uint32_t), 0, channel, resets);
    if (!slot)
        return false;
    serial.unlock();
    auto *start = reinterpret_cast<uint32_t *>(slot->memory.cpu);
    Push push{start, start + kWords};
    emitCopyBytes(push, source, destination, bytes);
    kit(push, switch_gm20b_kind_switch);
    SurfaceList uses;
    uses.add(slot->memory.handle, false);
    SetView localView;
    std::vector<SetUse> localRecorded;
    set.view(localView);
    const uint32_t removals = localView.removals;
    KernelJob job;
    job.visibility = JobVisibility::Internal;
    job.hostWritten = name(kernel, set, localView, localRecorded, uses, source, bytes, false,
                           TegraGM20BSurfaceRange | TegraGM20BSurfaceHostWritten);
    name(kernel, set, localView, localRecorded, uses, destination, bytes, true, TegraGM20BSurfaceRange);
    return submit(kernel, set, serial, *slot, channel, resets, localView, localRecorded, 0, start, push.at, uses,
                  removals, job, std::move(owner));
}

// lock_ held: the next slot no copy holds, claimed, next_ past it; a new slot when every one is held
TextureTransfers::Claim TextureTransfers::claim()
{
    for (size_t i = 0; i < slots_.size(); ++i) {
        Slot &slot = slots_[(next_ + i) % slots_.size()];
        if (!slot.claimed.load(std::memory_order_acquire)) {
            next_ = uint32_t((next_ + i + 1) % slots_.size());
            slot.claimed.store(true, std::memory_order_relaxed);
            return Claim(&slot);
        }
    }
    Slot &added = slots_.emplace_back();
    next_ = 0;
    added.claimed.store(true, std::memory_order_relaxed);
    return Claim(&added);
}

// lock_ held through `serial`: the next slot, claimed, its last copy retired, with `bytes` of memory, on a live channel;
// null: none
TextureTransfers::Claim TextureTransfers::open(Kernel &kernel, std::unique_lock<gm20b::PiMutex> &serial, uint64_t bytes,
                                               uint64_t readbackBytes, uint32_t &channel, uint32_t &resets)
{
    Claim slot = claim();
    auto ensureChannel = [&]() -> bool {
        channelReady_.wait(serial, [&] {
            return !channelOpening_;
        });
        const bool killed =
            channel_ && kernel.killRecords() && reinterpret_cast<const volatile TegraGM20BAbiFence *>(fence_)->error;
        if (channel_ && (killed || kernel.lost(channel_) || (!retire(kernel, serial, *slot) && slot->pending)))
            reset(kernel, serial);
        channelReady_.wait(serial, [&] {
            return !channelOpening_;
        });
        if (!channel_) {
            if (!refusal_.mayAsk(kernel))
                return false;
            channelOpening_ = true;
            serial.unlock();
            uint32_t ch = 0;
            const volatile uint32_t *fence = nullptr;
            const bool made = kernel.channel(TegraGM20BEngineCopy, ch, fence);
            serial.lock();
            channelOpening_ = false;
            if (made) {
                channel_ = ch;
                fence_ = fence;
                refusal_.made();
            } else {
                refusal_.refused(false);
            }
            channelReady_.notify_all();
            if (!made)
                return false;
        }
        return true;
    };
    if (!ensureChannel())
        return nullptr;
    const bool needMem = slot->memory.bytes < bytes;
    const bool needReadback = readbackBytes && slot->readback.bytes < readbackBytes;
    if (needMem || needReadback) {
        serial.unlock();
        bool ok = true;
        if (needMem) {
            Bo replacement;
            if (kernel.allocControl(std::max<uint64_t>(0x10000, bytes), replacement, ControlUse::TransferSlot)) {
                kernel.free(slot->memory);
                slot->memory = replacement;
            } else {
                ok = false;
            }
        }
        if (ok && needReadback) {
            Bo replacement;
            if (kernel.alloc(std::max<uint64_t>(0x10000, readbackBytes), false, replacement, 0, 0x10000, false,
                             false)) {
                kernel.free(slot->readback);
                slot->readback = replacement;
            } else {
                ok = false;
            }
        }
        serial.lock();
        if (!ok)
            return nullptr;
        if (!channel_ && !ensureChannel())
            return nullptr;
    }
    channel = channel_;
    resets = resets_;
    return slot;
}

bool TextureTransfers::name(Kernel &kernel, ResourceSet &set, const SetView &view, std::vector<SetUse> &recorded,
                            SurfaceList &uses, uint64_t va, uint64_t bytes, bool write, uint32_t flags)
{
    if (const SetMember *m = view.find(va, bytes)) {
        if (write && !(m->access & TegraGM20BSurfaceWrite))
            set.promote(kernel, m->handle);
        recorded.push_back({m->handle, write ? uint32_t(TegraGM20BSurfaceWrite) : uint32_t(TegraGM20BSurfaceRead)});
        return true;
    }
    uses.addAddress(va, bytes, write, flags);
    return false;
}

// serial unlocked on entry; returns with serial locked on true, unlocked on false
bool TextureTransfers::submit(Kernel &kernel, ResourceSet &set, std::unique_lock<gm20b::PiMutex> &serial, Slot &slot,
                              uint32_t channel, uint32_t resets, SetView &view, const std::vector<SetUse> &recorded,
                              uint64_t offset, const uint32_t *start, const uint32_t *end, SurfaceList &uses,
                              uint32_t removals, KernelJob job, std::shared_ptr<void> owner)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb oshst" ::: "memory");
#endif
    serial.lock();
    channelReady_.wait(serial, [&] {
        return !channelOpening_;
    });
    if (!channel_) {
        serial.unlock();
        return false;
    }
    channel = channel_;
    resets = resets_;
    ++submitting_;
    serial.unlock();

    const TegraGM20BAbiPush commands{slot.memory.va + offset, uint32_t(end - start), 0};
    job.channel = channel;
    job.pushes = &commands;
    job.pushCount = 1;
    uint32_t sequence = 0;
    const bool ok =
        submitInSet(kernel, set, view, !recorded.empty(), job, sequence, nullptr, &uses, &recorded, removals);

    serial.lock();
    if (--submitting_ == 0)
        channelReady_.notify_all();
    if (!ok || resets != resets_) {
        serial.unlock();
        return false;
    }
    slot.sequence = sequence;
    slot.pending = true;
    slot.owner = std::move(owner);
    return true;
}

void TextureTransfers::trim(Kernel &kernel)
{
    std::vector<Bo> toFree;
    {
        std::lock_guard<gm20b::PiMutex> serial(lock_);
        const auto *fence = fence_ ? reinterpret_cast<const volatile TegraGM20BAbiFence *>(fence_) : nullptr;
        const auto *semantic =
            fence ? reinterpret_cast<const volatile TegraGM20BAbiFenceSemantic *>(fence + 1) : nullptr;
        for (Slot &slot : slots_) {
            if (slot.claimed.load(std::memory_order_acquire))
                continue;
            if (slot.pending) {
                if (fence) {
                    if (int32_t(__atomic_load_n(fence_, __ATOMIC_ACQUIRE) - slot.sequence) < 0)
                        continue;
                    if (readSemanticFence(semantic, slot.sequence).status == SemanticFenceStatus::Pending)
                        continue;
                }
                slot.pending = false;
                slot.owner.reset();
            }
            if (slot.memory.handle) {
                toFree.push_back(slot.memory);
                slot.memory = {};
            }
            if (slot.readback.handle) {
                toFree.push_back(slot.readback);
                slot.readback = {};
            }
        }
    }
    for (Bo &bo : toFree)
        kernel.free(bo);
}

void TextureTransfers::close(Kernel &kernel, gm20b::Mutex &allocationLock)
{
    (void)allocationLock;
    std::vector<Bo> toFree;
    {
        std::unique_lock<gm20b::PiMutex> serial(lock_);
        reset(kernel, serial);
        for (auto &slot : slots_) {
            if (slot.memory.handle) {
                toFree.push_back(slot.memory);
                slot.memory = {};
            }
            if (slot.readback.handle) {
                toFree.push_back(slot.readback);
                slot.readback = {};
            }
        }
    }
    for (Bo &bo : toFree)
        kernel.free(bo);
}

}  // namespace gm20b
