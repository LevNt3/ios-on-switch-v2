// SPDX-License-Identifier: BSD-2-Clause-Patent
// Broadcom msgbuf protocol over PCIe for the BCM4356A3's FullMAC firmware: rings in host memory, their indices in
// the chip's RAM, doorbells through the PCIe2 core's mailbox, completions announced by MSI.
//
// Ported from MyEcoria/nxk user/wlan/src/msgbuf.rs (MIT OR Apache-2.0), itself Linux brcmfmac pcie.c,
// commonring.c and msgbuf.c; message layouts checked against CTCaer's switch-l4t-kernel-4.9 brcmfmac (shared area
// v5, the pre-v7 completion item sizes): control path (ioctls, firmware events), received frames, and one TX flow
// ring for interface 0 (a station needs no more: brcmfmac's STA mode keys flow rings on the interface alone).
// The data path's batching follows brcmfmac (ISC; Copyright (c) 2014 Broadcom Corporation): commonring.c's cached
// read pointer (brcmf_commonring_reserve_for_write reads the chip's index only when the ring looks full) and one
// write-index update and doorbell per batch (brcmf_commonring_write_complete), msgbuf.c's receive buffers reposted
// together after a completion pass (brcmf_msgbuf_rxbuf_data_fill) and its TX flush per batch
// (brcmf_msgbuf_txflow).
//
// Memory: the AFI is not cache coherent, and IOBufferMemoryDescriptor hands out a cacheable kernel mapping, so
// every buffer is cleaned/invalidated by hand (SwitchWLANPrivate.h). Completion rings need one more rule. nxk
// notes the write index in RAM can be seen before the item it announces has landed in host memory, and zeroes each
// item it consumed so a zero message type means "not landed yet" (no message type is 0). Zeroing an item with the
// CPU dirties a whole 64-byte cache line, which holds several 16/24/32-byte items; evicting that line later would
// overwrite items the chip wrote meanwhile. So lines are zeroed (and cleaned out of the cache) only once every
// item in them has been consumed, and the read index the chip sees advances only past zeroed lines: the chip never
// writes into a line the CPU may still hold dirty, and every slot it writes was zero before.
//
// Receive buffers are never written by the CPU after attach (the area is cleaned out of the cache then, and frames
// are only read, after their lines are invalidated), so a buffer goes back to the chip without cache maintenance.
// Transmit buffers are written once, by the caller copying the frame in, and cleaned before the batch is announced.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include "SwitchWLANPrivate.h"
#include "SwitchWLANDma.h"
#include "../../kits/SwitchRing/SwitchRing.h"

namespace swlan {
namespace {

// Common rings (brcmf_ring_max_item / brcmf_ring_itemsize, shared v5): two host-to-dongle, three back.
enum : unsigned {
    CONTROL_SUBMIT,
    RXPOST_SUBMIT,
    CONTROL_COMPLETE,
    TX_COMPLETE,
    RX_COMPLETE,
    RING_COUNT
};

constexpr unsigned FLOW = RING_COUNT;  // the flow rings' slot after the common rings

constexpr uint16_t kRingItems[RING_COUNT] = {64, 512, 64, 1024, 512};
constexpr uint16_t kRingItemSize[RING_COUNT] = {40, 32, 24, 16, 32};

// Shared area fields (BRCMF_SHARED_*) and the ring info block (BRCMF_SHARED_RING_*).
enum : uint32_t {
    SHARED_MAX_RXBUFPOST = 34,
    SHARED_RX_DATAOFFSET = 36,
    SHARED_HTOD_MB_DATA = 40,
    SHARED_DTOH_MB_DATA = 44,
    SHARED_RING_INFO = 48,
    SHARED_SCRATCH_LEN = 52,
    SHARED_SCRATCH_ADDR = 56,
    SHARED_RINGUPD_LEN = 64,
    SHARED_RINGUPD_ADDR = 68,
};

enum : uint32_t {
    RINGINFO_MEM = 0,
    RINGINFO_H2D_W = 4,
    RINGINFO_H2D_R = 8,
    RINGINFO_D2H_W = 12,
    RINGINFO_D2H_R = 16
};

constexpr uint32_t kRingMemSize = 16, kRingMaxItem = 4, kRingLenItems = 6, kRingBaseAddr = 8;
constexpr uint32_t kSharedHostReadyDb1 = 0x10000000;

// PCIe2 core mailbox (core rev < 64).
constexpr uint32_t kMailboxInt = 0x48, kMailboxMask = 0x4C, kH2DMailbox0 = 0x140, kH2DMailbox1 = 0x144;
constexpr uint32_t kMbFn0 = 0x0300, kMbD2HDoorbells = 0x00FF0000;
constexpr uint32_t kH2DHostD3Inform = 0x00000001u, kH2DHostD0Inform = 0x00000010u;
constexpr uint32_t kD2HDevD3Ack = 0x00000001u, kD2HDevDsExitNote = 0x00000004u;
constexpr uint32_t kD2HFwHalt = 0x10000000u;

// Message types (brcmfmac msgbuf.c MSGBUF_TYPE_*).
enum : uint8_t {
    MSG_FLOW_RING_CREATE = 0x03,
    MSG_FLOW_RING_CREATE_CMPLT = 0x04,
    MSG_FLOW_RING_DELETE = 0x05,
    MSG_FLOW_RING_DELETE_CMPLT = 0x06,
    MSG_IOCTLPTR_REQ = 0x09,
    MSG_IOCTLPTR_REQ_ACK = 0x0A,
    MSG_IOCTLRESP_BUF_POST = 0x0B,
    MSG_IOCTL_CMPLT = 0x0C,
    MSG_EVENT_BUF_POST = 0x0D,
    MSG_WL_EVENT = 0x0E,
    MSG_TX_POST = 0x0F,
    MSG_TX_STATUS = 0x10,
    MSG_RXBUF_POST = 0x11,
    MSG_RX_CMPLT = 0x12,
};

constexpr uint32_t kIoctlReqPktId = 0xFFFE;
constexpr uint32_t kControlBuffers = 8, kControlBufferSize = 8192;  // ioctl responses 0..7, events 8..15
constexpr uint32_t kIoctlMax = 1518;                                // BRCMF_TX_IOCTL_MAX_MSG_SIZE
constexpr unsigned kRxFlags = 18, kRxFrameMask = 0x07;  // msgbuf_rx_complete flags: BRCMF_MSGBUF_PKT_FLAGS_FRAME_*
// brcmf_msgbuf's BRCMF_DEF_MAX_RXBUFPOST: what the chip takes when its shared area leaves max_rxbufpost 0.
constexpr uint16_t kDefaultMaxRxPost = 255;
// The TX flow ring: its id follows the two common H2D rings (BRCMF_H2D_MSGRING_FLOWRING_IDSTART), its indices
// follow theirs in RAM; 512 items of the pre-v7 48-byte TX post (BRCMF_H2D_TXFLOWRING_MAX_ITEM), more than there are
// transmit buffers, so a frame that has a buffer always has a slot.
constexpr uint16_t kFlowRingId = 2, kFlowItems = 512, kFlowItemSize = 48;
// The AWDL interface's flow rings follow the station's (ids 3..), smaller: AirDrop's traffic is a few peers.
constexpr uint16_t kAwdlFlowItems = 128;
constexpr uint32_t kRingInfoMaxFlowRings = 52;  // brcmf_pcie_dhi_ringinfo.max_flowrings (v5: all submission rings)
constexpr uint32_t kEthHeader = 14;
constexpr uint8_t kPktFrame8023 = 0x01;  // BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3, priority 0
constexpr uint32_t kScratchLength = 8, kRingUpdLength = 1024;
constexpr uint32_t kLandingSpinUs = 10000;
// Completions taken from one ring before the others get their turn (a busy receive direction cannot hold back the
// transmit completions that free buffers for the other direction's ACKs).
constexpr unsigned kTxDrainBudget = 256;
constexpr unsigned kDrainBudget = 64;
constexpr unsigned kMaxDrainRepolls = 4;
// en0's queue is started again once this many transmit buffers are free: a batch worth a thread wakeup.
constexpr unsigned kTxResumeFree = 16;
constexpr unsigned kAwdlTxReserve = 32;
constexpr unsigned kEn0TxMaxInFlight = 128;

constexpr AreaLayout kLayouts[] = {kAreaLarge, kAreaMedium, kAreaSmall};
// The station's flow ring holds at most the frames in flight, so with fewer transmit buffers than ring slots a free
// buffer always has a slot: txRoom() is the free buffers (the ring's read index is read only when a post finds it
// full by the index last seen).
static_assert(kAreaLarge.txBuffers < kFlowItems && kAreaMedium.txBuffers < kFlowItems &&
                  kAreaSmall.txBuffers < kFlowItems,
              "flow ring under the buffers");

// Firmware event frames (brcmf_fweh_process_skb): Ethernet header, 10-byte Broadcom header, the big-endian event
// message, then its data.
constexpr uint16_t kEthPLinkCtl = 0x886C;
constexpr uint32_t kEventMsg = 14 + 10, kEventData = kEventMsg + 48;

}  // namespace

// The area, once per driver lifetime: the large layout, else the small one (one line); and the transmit ids'
// bookkeeping, sized for the large layout.
bool Msgbuf::allocateArea(char *why, size_t whyLength)
{
    uint64_t pa = 0;
    IOByteCount segment = 0;
    uint64_t failedPa = 0;
    IOByteCount failedSegment = 0;
    for (const AreaLayout &layout : kLayouts) {
        const uint64_t masks[2] = {layout.length >= (4u << 20) ? 0x00000000FFC00000ULL : 0x00000000FFFFF000ULL,
                                   0x00000000FFFFF000ULL};
        const unsigned attempts = masks[0] != masks[1] ? 2u : 1u;
        for (unsigned attempt = 0; attempt < attempts; ++attempt) {
            auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut) |
                    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                    static_cast<IOOptionBits>(kIOMemoryMapperNone),
                layout.length, masks[attempt]);
            segment = 0;
            pa = memory ? memory->getPhysicalSegment(0, &segment, kIOMemoryMapperNone) : 0;
            if (memory && pa && segment >= layout.length && pa + layout.length <= (1ULL << 32)) {
                memory_ = memory;
                area_ = static_cast<uint8_t *>(memory->getBytesNoCopy());
                areaPA_ = static_cast<uint32_t>(pa);
                layout_ = layout;
                if (layout.length != kAreaLarge.length) {
                    IOLog("SwitchWLAN: msgbuf: %u KiB contiguous below 4 GiB not available (pa %#llx, run %llu); "
                          "taking %u KiB with %u receive and %u transmit buffers\n",
                          kAreaLarge.length / 1024, failedPa, static_cast<unsigned long long>(failedSegment),
                          layout.length / 1024, layout.rxBuffers, layout.txBuffers);
                }
                break;
            }
            if (layout.length == kAreaLarge.length && attempt + 1 == attempts) {
                failedPa = pa;
                failedSegment = segment;
            }
            OSSafeReleaseNULL(memory);
        }
        if (memory_)
            break;
    }
    if (!memory_) {
        snprintf(why, whyLength, "DMA area: %u bytes contiguous below 4 GiB not available (pa %#llx, run %llu)",
                 kAreaSmall.length, pa, static_cast<unsigned long long>(segment));
        return false;
    }
    constexpr size_t kSlots = kAreaLarge.txBuffers;
    txSlots_ = IOMallocZeroData(kSlots * (2 * sizeof(uint16_t) + 1));
    if (!txSlots_) {
        detach();
        snprintf(why, whyLength, "no memory for the transmit ids");
        return false;
    }
    txFree_ = static_cast<uint16_t *>(txSlots_);
    txStatus_ = txFree_ + kSlots;
    txRing_ = reinterpret_cast<uint8_t *>(txStatus_ + kSlots);
    constexpr size_t kRxSlots = kAreaLarge.rxBuffers;
    rxSlots_ = IOMallocZeroData(kRxSlots * (2 * sizeof(uint16_t) + 1));
    if (!rxSlots_) {
        detach();
        snprintf(why, whyLength, "no memory for the receive ids");
        return false;
    }
    rxFree_ = static_cast<uint16_t *>(rxSlots_);
    rxLoanBytes_ = rxFree_ + kRxSlots;
    rxInStack_ = reinterpret_cast<uint8_t *>(rxLoanBytes_ + kRxSlots);
    return true;
}

void Msgbuf::detach()
{
    reclaimReturnedRx();
    if (txSlots_) {
        constexpr size_t kSlots = kAreaLarge.txBuffers;
        IOFreeData(txSlots_, kSlots * (2 * sizeof(uint16_t) + 1));
        txSlots_ = nullptr;
        txFree_ = nullptr;
        txStatus_ = nullptr;
        txRing_ = nullptr;
    }
    if (rxSlots_) {
        constexpr size_t kRxSlots = kAreaLarge.rxBuffers;
        IOFreeData(rxSlots_, kRxSlots * (2 * sizeof(uint16_t) + 1));
        rxSlots_ = nullptr;
        rxFree_ = nullptr;
        rxLoanBytes_ = nullptr;
        rxInStack_ = nullptr;
    }
    if (memory_) {
        auto *memory = static_cast<IOBufferMemoryDescriptor *>(memory_);
        memory_ = nullptr;
        memory->release();
    }
    area_ = nullptr;
    areaPA_ = 0;
    areaUsed_ = 0;
    msiPA_ = 0;
    layout_ = {};
    rxCount_ = 0;
    rxPostLimit_ = 0;
    txCount_ = 0;
    txFreeHead_ = 0;
    txFreeCount_ = 0;
    en0TxInFlight_ = 0;
    rxFreeHead_ = 0;
    rxFreeCount_ = 0;
    flow_ = FLOW_CLOSED;
    replyReady_ = false;
    ioctlPending_ = false;
    landingPending_ = false;
    busLost_ = false;
    syncTxRoom();
    chip_ = nullptr;
}

bool Msgbuf::allocate(uint32_t length, uint32_t align, Buffer &out)
{
    const uint32_t at = (areaUsed_ + align - 1) & ~(align - 1);
    if (at + length > layout_.length)
        return false;
    areaUsed_ = at + length;
    out.va = area_ + at;
    out.pa = areaPA_ + at;
    return true;
}

bool Msgbuf::attach(Chip *chip, EventHandler events, FrameHandler frames, void *context, char *why, size_t whyLength)
{
    chip_ = chip;
    events_ = events;
    frames_ = frames;
    context_ = context;
    const Mmio &tcm = chip->tcm();
    const uint32_t shared = chip->shared();
    if (!chip->containsRam(shared, SHARED_RINGUPD_ADDR + 8)) {
        snprintf(why, whyLength, "shared area outside firmware RAM");
        return false;
    }
    const uint32_t info = tcm.r32(shared + SHARED_RING_INFO);
    if (!chip->containsRam(info, kRingInfoMaxFlowRings + 2)) {
        snprintf(why, whyLength, "ring info outside firmware RAM");
        return false;
    }
    uint32_t mem = tcm.r32(info + RINGINFO_MEM);
    const uint32_t h2dW = tcm.r32(info + RINGINFO_H2D_W);
    const uint32_t h2dR = tcm.r32(info + RINGINFO_H2D_R);
    const uint32_t d2hW = tcm.r32(info + RINGINFO_D2H_W);
    const uint32_t d2hR = tcm.r32(info + RINGINFO_D2H_R);
    const uint32_t htodMailbox = tcm.r32(shared + SHARED_HTOD_MB_DATA);
    const uint32_t mailbox = tcm.r32(shared + SHARED_DTOH_MB_DATA);
    const uint16_t submissionRings = tcm.r16(info + kRingInfoMaxFlowRings);
    if (submissionRings <= kFlowRingId || !chip->containsRam(mem, RING_COUNT * kRingMemSize) ||
        !chip->containsRam(h2dW, 4u * submissionRings, 2) || !chip->containsRam(h2dR, 4u * submissionRings, 2) ||
        !chip->containsRam(d2hW, 12, 2) || !chip->containsRam(d2hR, 12, 2) || !chip->containsRam(mailbox, 4) ||
        (htodMailbox && !chip->containsRam(htodMailbox, 4))) {
        snprintf(why, whyLength, "ring or mailbox span outside firmware RAM");
        return false;
    }
    const uint32_t dataOffset = tcm.r32(shared + SHARED_RX_DATAOFFSET);
    if (dataOffset >= kRxBufferSize) {
        snprintf(why, whyLength, "invalid shared receive offset %u (buffer %u bytes)", dataOffset, kRxBufferSize);
        return false;
    }
    dataOffset_ = dataOffset;
    const Core *pcie2 = chip->find(0x83C);
    pcie2_ = pcie2 ? pcie2->base : 0;

    // One physically contiguous area below 4 GiB, zeroed and out of the caches before the chip learns of it.
    const bool firstAttach = !memory_;
    if (!memory_ && !allocateArea(why, whyLength))
        return false;
    if (!switch_wlan_dma_map(areaPA_, layout_.length, why, whyLength))
        return false;
    reclaimReturnedRx();
    areaUsed_ = 0;
    auto zeroClean = [](void *p, size_t len) {
        bzero(p, len);
        switch_dcache_clean_invalidate(p, len);
    };
    if (firstAttach || !rxCount_) {
        zeroClean(area_, layout_.length);
    } else {
        // Preserve any RX cluster buffers still referenced by XNU mbufs across a chip recovery.
        if (rxBase_)
            zeroClean(area_, rxBase_);
        const uint32_t rxEnd = rxBase_ + static_cast<uint32_t>(rxCount_) * kRxBufferSize;
        for (unsigned id = 0; id < rxCount_; ++id) {
            if (!rxInStack_[id])
                zeroClean(rxVa(id), kRxBufferSize);
        }
        if (rxEnd < layout_.length)
            zeroClean(area_ + rxEnd, layout_.length - rxEnd);
    }
    flow_ = FLOW_CLOSED;
    flowStatus_ = 0;
    en0TxInFlight_ = 0;
    lastDrainFrames_ = 0;
    syncTxRoom();
    replyReady_ = false;
    ioctlPending_ = false;
    landingPending_ = false;
    busLost_ = false;
    ioctlOutLength_ = 0;
    dsState_ = DS_AWAKE;
    awdlRings_ = 0;
    for (auto &f : awdl_)
        f = {};
    txWanted_ = false;
    awdlTxWanted_ = false;
    awdlTxWake_ = false;
    data_.txInFlight = data_.rxPosted = 0;  // the rest counts on across chip resets
#if SWITCH_WLAN_MSGBUF_STATS
    data_.txPeak = 0;
#endif

    Buffer msi;
    allocate(4096, 4096, msi);  // the MSI target page: the AFI decodes writes to it, memory never sees them
    msiPA_ = msi.pa;

    for (unsigned k = 0; k <= RING_COUNT; ++k) {
        const uint16_t items = k == FLOW ? kFlowItems : kRingItems[k];
        const uint16_t size = k == FLOW ? kFlowItemSize : kRingItemSize[k];
        Buffer b;
        // 64-byte aligned, so ring offsets and cache lines line up (the completion-ring rule above relies on it).
        if (!allocate(static_cast<uint32_t>(items) * size, 64, b)) {
            snprintf(why, whyLength, "DMA area too small for ring %u", k);
            return false;
        }
        if (k != FLOW) {  // the flow ring is described to the firmware by its create request instead
            tcm.w32(mem + kRingBaseAddr, b.pa);
            tcm.w32(mem + kRingBaseAddr + 4, 0);
            tcm.w16(mem + kRingMaxItem, items);
            tcm.w16(mem + kRingLenItems, size);
            mem += kRingMemSize;
        }
        // H2D indices: control submit, rx post, then the flow rings; D2H: the three completion rings.
        const bool h2d = k < 2 || k == FLOW;
        uint32_t slot = k < 2 ? 4 * k : 4 * (k - 2);
        if (k == FLOW)
            slot = 4 * kFlowRingId;
        rings_[k] = {b.va, b.pa, items, size, (h2d ? h2dW : d2hW) + slot, (h2d ? h2dR : d2hR) + slot, 0, 0, 0, 0, 0, 0};
    }
    Buffer scratch;
    Buffer ringUpd;
    if (!allocate(kScratchLength, 64, scratch) || !allocate(kRingUpdLength, 64, ringUpd) ||
        !allocate(kIoctlMax + 18, 64, ioctlBuffer_)) {
        snprintf(why, whyLength, "DMA area too small");
        return false;
    }
    tcm.w32(shared + SHARED_SCRATCH_ADDR, scratch.pa);
    tcm.w32(shared + SHARED_SCRATCH_ADDR + 4, 0);
    tcm.w32(shared + SHARED_SCRATCH_LEN, kScratchLength);
    tcm.w32(shared + SHARED_RINGUPD_ADDR, ringUpd.pa);
    tcm.w32(shared + SHARED_RINGUPD_ADDR + 4, 0);
    tcm.w32(shared + SHARED_RINGUPD_LEN, kRingUpdLength);
    for (auto &buffer : control_) {
        if (!allocate(kControlBufferSize, 64, buffer)) {
            snprintf(why, whyLength, "DMA area too small for control buffers");
            return false;
        }
    }
    // Transmit buffers, every id free (oldest freed first out).
    Buffer txBuffers;
    txCount_ = layout_.txBuffers;
    if (!allocate(static_cast<uint32_t>(txCount_) * kTxBufferSize, 64, txBuffers)) {
        snprintf(why, whyLength, "DMA area too small for transmit buffers");
        return false;
    }
    txBase_ = static_cast<uint32_t>(txBuffers.va - area_);
    for (unsigned i = 0; i < txCount_; ++i) {
        txFree_[i] = static_cast<uint16_t>(i + 1);
        txRing_[i] = 0;
        txStatus_[i] = 0;
    }
    txFreeHead_ = 0;
    txFreeCount_ = txCount_;
    maxRxPost_ = tcm.r16(shared + SHARED_MAX_RXBUFPOST);
    const uint16_t takes = maxRxPost_ ? maxRxPost_ : kDefaultMaxRxPost;
    rxPostLimit_ = layout_.rxBuffers < takes ? layout_.rxBuffers : takes;
    rxCount_ = layout_.rxBuffers;
    Buffer rxBuffers;
    if (!allocate(static_cast<uint32_t>(rxCount_) * kRxBufferSize, 64, rxBuffers)) {
        snprintf(why, whyLength, "DMA area too small for receive buffers");
        return false;
    }
    rxBase_ = static_cast<uint32_t>(rxBuffers.va - area_);
    htodMailbox_ = htodMailbox;
    dtohMailbox_ = mailbox;

    // The AWDL flow rings, last, so none of the station's memory moves; as many as the firmware's flow rings
    // (v5: max_flowrings counts the two common submission rings too) and the area allow. Unused until AWDL runs.
    maxFlowRings_ = submissionRings > 2 ? static_cast<uint16_t>(submissionRings - 2) : 0;
    for (unsigned k = 0; k < kAwdlFlows && 1u + k < maxFlowRings_; ++k) {
        Buffer b;
        if (!allocate(static_cast<uint32_t>(kAwdlFlowItems) * kFlowItemSize, 64, b) ||
            !allocate(kTxBufferSize, 64, awdl_[k].pending))
            break;
        const uint32_t slot = 4u * (kFlowRingId + 1 + k);
        rings_[FLOW + 1 + k] = {b.va, b.pa, kAwdlFlowItems, kFlowItemSize, h2dW + slot, h2dR + slot, 0, 0, 0, 0, 0, 0};
        awdlRings_ = k + 1;
    }

    for (uint32_t id = 0; id < 2 * kControlBuffers; ++id) {
        if (!postControl(id)) {
            snprintf(why, whyLength, "control submit ring full at buffer %u", id);
            return false;
        }
    }
    rxFreeHead_ = 0;
    rxFreeCount_ = 0;
    for (uint32_t id = 0; id < rxCount_; ++id) {
        if (rxInStack_[id])
            continue;
        if (data_.rxPosted < rxPostLimit_) {
            if (!postRx(id)) {
                snprintf(why, whyLength, "rx post ring full at buffer %u", id);
                return false;
            }
        } else {
            rxFree_[rxFreeCount_++] = static_cast<uint16_t>(id);
        }
    }
    publish(RXPOST_SUBMIT);
    return true;
}

void Msgbuf::describe(char *out, size_t length) const
{
    snprintf(out, length,
             "%u KiB DMA area at %#x: %u receive buffers posted (the firmware takes %u%s), %u transmit buffers, "
             "TX flow ring of %u",
             layout_.length / 1024, areaPA_, rxPostLimit_, maxRxPost_ ? maxRxPost_ : kDefaultMaxRxPost,
             maxRxPost_ ? "" : ", its default", txCount_, kFlowItems);
}

void Msgbuf::enableInterrupts()
{
    chip_->write(pcie2_ + kMailboxMask, kMbD2HDoorbells | kMbFn0);
    // brcmf_pcie_hostready: some firmware waits for this doorbell before it serves the rings.
    if (chip_->sharedFlags() & kSharedHostReadyDb1)
        chip_->write(pcie2_ + kH2DMailbox1, 1);
}

void Msgbuf::disableInterrupts()
{
    if (chip_ && pcie2_)
        chip_->write(pcie2_ + kMailboxMask, 0);
}

void Msgbuf::rearmInterrupts()
{
    chip_->write(pcie2_ + kMailboxMask, kMbD2HDoorbells | kMbFn0);
}

bool Msgbuf::chipSignalling(uint32_t *mailboxInt, uint32_t *mailboxMask)
{
    *mailboxInt = chip_->read(pcie2_ + kMailboxInt);
    *mailboxMask = chip_->read(pcie2_ + kMailboxMask);
    return *mailboxInt != 0xFFFFFFFF && (*mailboxInt & *mailboxMask) != 0;
}

bool Msgbuf::sendMbData(uint32_t data)
{
    if (!htodMailbox_)
        return false;
    const Mmio &tcm = chip_->tcm();
    if (tcm.r32(htodMailbox_) != 0)
        return false;
    tcm.w32(htodMailbox_, data);
    chip_->ringSbMailbox();
    return true;
}

void Msgbuf::wakeDongle()
{
    if (dsState_ != DS_ASLEEP)
        return;
    chip_->write(pcie2_ + kH2DMailbox1, 1);
    dsState_ = DS_AWAKE;
}

bool Msgbuf::informD3()
{
    if (!htodMailbox_)
        return false;
    wakeDongle();
    if (!sendMbData(kH2DHostD3Inform))
        return false;
    dsState_ = DS_D3_INFORMED;
    return true;
}

void Msgbuf::informD0()
{
    dsState_ = DS_AWAKE;
    if (htodMailbox_)
        (void)sendMbData(kH2DHostD0Inform);
}

void Msgbuf::rxReleaseThunk(void *context, uint32_t id)
{
    static_cast<Msgbuf *>(context)->returnRxBuffer(id);
}

void Msgbuf::returnRxBuffer(uint32_t id)
{
    if (id >= kAreaLarge.rxBuffers)
        return;
    __atomic_fetch_or(&rxReturnedMask_[id >> 6], 1ULL << (id & 63), __ATOMIC_RELEASE);
}

void Msgbuf::pushFreeRx(uint16_t id)
{
    if (rxFreeCount_ < kAreaLarge.rxBuffers) {
        rxFree_[(rxFreeHead_ + rxFreeCount_) % kAreaLarge.rxBuffers] = id;
        ++rxFreeCount_;
    }
}

void Msgbuf::reclaimReturnedRx()
{
    if (!rxSlots_)
        return;
    constexpr unsigned kWords = kAreaLarge.rxBuffers / 64;
    bool reclaimed = false;
    for (unsigned w = 0; w < kWords; ++w) {
        if (!__atomic_load_n(&rxReturnedMask_[w], __ATOMIC_RELAXED))
            continue;
        uint64_t bits = __atomic_exchange_n(&rxReturnedMask_[w], 0ULL, __ATOMIC_ACQ_REL);
        while (bits) {
            const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
            bits &= bits - 1;
            const uint32_t id = (w << 6) | bit;
            if (id < rxCount_ && rxInStack_[id]) {
                rxInStack_[id] = 0;
                const uint32_t dirtyBytes = rxLoanBytes_[id] ? rxLoanBytes_[id] : kRxBufferSize;
                rxLoanBytes_[id] = 0;
                const uint32_t aligned = (dirtyBytes + SWITCH_DCACHE_LINE - 1u) & ~(SWITCH_DCACHE_LINE - 1u);
                switch_dcache_invalidate_lines(rxVa(id), aligned < kRxBufferSize ? aligned : kRxBufferSize);
                reclaimed = true;
                pushFreeRx(static_cast<uint16_t>(id));
            }
        }
    }
    if (reclaimed)
        switch_dcache_sync();
}

void Msgbuf::refillRx(bool reclaim)
{
    if (reclaim)
        reclaimReturnedRx();
    while (data_.rxPosted < rxPostLimit_ && rxFreeCount_ > 0) {
        const uint16_t id = rxFree_[rxFreeHead_];
        if (!postRx(id))
            break;
        rxFreeHead_ = (rxFreeHead_ + 1) % kAreaLarge.rxBuffers;
        --rxFreeCount_;
#if SWITCH_WLAN_MSGBUF_STATS
        ++data_.rxReposted;
#endif
    }
}

// A ring index in the chip's RAM: a PCIe read, the one thing on the data path that waits for the bus.
uint16_t Msgbuf::readIndex(uint32_t tcmAddress)
{
    wakeDongle();
#if SWITCH_WLAN_MSGBUF_STATS
    ++data_.indexReads;
#endif
    return chip_->tcm().r16(tcmAddress);
}

// Free slots on a host-to-dongle ring (one always stays free), by the chip's read index as last seen; read again
// only when that says the ring is full. A chip gone from the bus (all ones) leaves the ring full.
unsigned Msgbuf::space(unsigned ring)
{
    Ring &r = rings_[ring];
    const auto room = [&r] {
        return static_cast<unsigned>(switch_ring_pending(switch_ring_next(r.pos, r.items), r.seen, r.items));
    };
    if (room() == 0) {
        const uint16_t read = readIndex(r.rIndex);
        if (read < r.items)
            r.seen = read;
    }
    return room();
}

// Room for one more item on a host-to-dongle ring; nullptr when full.
uint8_t *Msgbuf::reserve(unsigned ring)
{
    const Ring &r = rings_[ring];
    if (!space(ring))
        return nullptr;
    uint8_t *item = r.va + static_cast<size_t>(r.pos) * r.size;
    memset(item, 0, r.size);
    return item;
}

// The reserved item written; the chip learns of it at the next publish().
void Msgbuf::advance(unsigned ring)
{
    Ring &r = rings_[ring];
    r.pos = static_cast<uint16_t>(switch_ring_next(r.pos, r.items));
}

// The items written since the last publish out of the cache (one range, two when they wrap; the barrier also
// completes any switch_dcache_clean_lines of their buffers), then the new write index, then one doorbell.
void Msgbuf::publish(unsigned ring)
{
    Ring &r = rings_[ring];
    if (r.pos == r.told)
        return;
    wakeDongle();
    const uint32_t from = static_cast<uint32_t>(r.told) * r.size;
    const uint32_t to = static_cast<uint32_t>(r.pos) * r.size;
    if (r.pos > r.told) {
        switch_dcache_clean_lines(r.va + from, to - from);
    } else {
        switch_dcache_clean_lines(r.va + from, static_cast<uint32_t>(r.items) * r.size - from);
        switch_dcache_clean_lines(r.va, to);
    }
    switch_dcache_sync();
    chip_->tcm().w16(r.wIndex, r.pos);
    r.told = r.pos;
    chip_->write(pcie2_ + kH2DMailbox0, 1);
#if SWITCH_WLAN_MSGBUF_STATS
    ++data_.doorbells;
#endif
}

void Msgbuf::commit(unsigned ring)
{
    advance(ring);
    publish(ring);
}

// A control buffer back to the firmware: ioctl responses (ids 0..7) or events (8..15). Flushed first, so no line
// of it is dirty in the cache while the chip writes it.
bool Msgbuf::postControl(uint32_t id)
{
    switch_dcache_clean_invalidate(control_[id].va, kControlBufferSize);
    uint8_t *p = reserve(CONTROL_SUBMIT);
    if (!p)
        return false;
    p[0] = id < kControlBuffers ? MSG_IOCTLRESP_BUF_POST : MSG_EVENT_BUF_POST;
    put32(p + 4, id);
    put16(p + 8, static_cast<uint16_t>(kControlBufferSize));
    put32(p + 16, control_[id].pa);
    put32(p + 20, 0);
    commit(CONTROL_SUBMIT);
    return true;
}

// brcmf_msgbuf_rxbuf_data_post, without the doorbell: the caller publishes the batch.
bool Msgbuf::postRx(uint32_t id)
{
    uint8_t *p = reserve(RXPOST_SUBMIT);
    if (!p)
        return false;
    p[0] = MSG_RXBUF_POST;
    put32(p + 4, id);
    put16(p + 10, static_cast<uint16_t>(kRxBufferSize));
    put32(p + 24, rxPa(id));
    put32(p + 28, 0);
    advance(RXPOST_SUBMIT);
    ++data_.rxPosted;
    return true;
}

// The chip's write index of a completion ring, read once per interrupt (brcmf_commonring_get_read_ptr): whatever
// the chip writes after this read raises the mailbox interrupt again (service() cleared only the status it read), so
// the next interrupt takes it. The items it announces are invalidated here as one batch, completed by drain()'s one
// barrier, rather than one barrier per item.
void Msgbuf::refresh(unsigned ring)
{
    Ring &r = rings_[ring];
    const uint16_t write = readIndex(r.wIndex);
    if (write >= r.items) {  // a chip gone from the bus reads all ones: never chase that index
        IOLog("SwitchWLAN: ring %u write index %#x of %u items, chip gone?\n", ring, write, r.items);
        return;
    }
    r.seen = write;
    const uint32_t from = static_cast<uint32_t>(r.pos) * r.size;
    const uint32_t to = static_cast<uint32_t>(write) * r.size;
    if (write >= r.pos) {
        switch_dcache_invalidate_lines(r.va + from, to - from);
    } else {
        switch_dcache_invalidate_lines(r.va + from, static_cast<uint32_t>(r.items) * r.size - from);
        switch_dcache_invalidate_lines(r.va, to);
    }
}

// Next completion of `ring` up to its write index as last read, copied out. An announced item still reading zero
// defers via landingPending_ instead of spinning CPU; if it stays empty past kLandingSpinUs, mark bus loss if the
// chip fell off PCIe or panic if the chip is still live.
bool Msgbuf::next(unsigned ring, uint8_t *item)
{
    Ring &r = rings_[ring];
    if (r.pos == r.seen || busLost_)
        return false;
    const uint8_t *p = r.va + static_cast<size_t>(r.pos) * r.size;
    if (!p[0]) {
        switch_dcache_clean_invalidate(p, r.size);
        if (!p[0]) {
            const uint64_t now = mach_absolute_time();
            if (!r.stallDeadline) {
                r.stallDeadline = switch_deadline_us(kLandingSpinUs);
            } else if (now >= r.stallDeadline) {
                if (chip_->liveFlags() == 0xFFFFFFFFu) {
                    busLost_ = true;
                    landingPending_ = false;
                    r.stallDeadline = 0;
                    IOLog("SwitchWLAN: ring %u item %u stall after %u ms: chip fell off the bus\n", ring, r.pos,
                          kLandingSpinUs / 1000);
                    return false;
                }
                panic("SwitchWLAN: ring %u item %u announced (write index %u) but still empty after %u ms: the chip's "
                      "DMA writes are not reaching memory (area %#x)",
                      ring, r.pos, r.seen, kLandingSpinUs / 1000, areaPA_);
            }
            landingPending_ = true;
            return false;
        }
    }
    r.stallDeadline = 0;
    memcpy(item, p, r.size);
    r.pos = static_cast<uint16_t>(switch_ring_next(r.pos, r.items));
    r.consumed += r.size;
    return true;
}

// Lines whose items are all consumed: zeroed and cleaned out of the cache, then the read index advanced to the
// first item not wholly inside them.
void Msgbuf::retire(unsigned ring)
{
    Ring &r = rings_[ring];
    const uint32_t bytes = static_cast<uint32_t>(r.items) * r.size;
    const uint64_t target = r.consumed & ~static_cast<uint64_t>(SWITCH_DCACHE_LINE - 1);
    if (r.cleared >= target)
        return;
    while (r.cleared < target) {
        uint8_t *line = r.va + static_cast<uint32_t>(r.cleared % bytes);
        memset(line, 0, SWITCH_DCACHE_LINE);
        switch_dcache_clean_invalidate_lines(line, SWITCH_DCACHE_LINE);
        r.cleared += SWITCH_DCACHE_LINE;
    }
    switch_dcache_sync();
    chip_->tcm().w16(r.rIndex, static_cast<uint16_t>((r.cleared / r.size) % r.items));
}

void Msgbuf::txRelease(uint32_t id, uint16_t status)
{
    if (id < 1 || id > txCount_ || !txRing_[id - 1])
        return;  // not one of ours in flight (a stale completion)
    if (txRing_[id - 1] == FLOW + 1 && en0TxInFlight_)
        --en0TxInFlight_;
    txRing_[id - 1] = 0;
    txStatus_[id - 1] = status;
    txFree_[switch_ring_advance(txFreeHead_, txFreeCount_, txCount_)] = static_cast<uint16_t>(id);
    ++txFreeCount_;
    syncTxRoom();
    --data_.txInFlight;
    ++data_.txDone;
    if (status) {
        ++data_.txFailed;
        txFailStatus_ = status;
    }
    if (awdlTxWanted_) {
        awdlTxWanted_ = false;
        awdlTxWake_ = true;
    }
}

void Msgbuf::drain()
{
    landingPending_ = false;
    lastDrainFrames_ = 0;
    uint8_t item[40];
    refresh(CONTROL_COMPLETE);
    refresh(TX_COMPLETE);
    refresh(RX_COMPLETE);
    switch_dcache_sync();
    unsigned repolls = 0;
    unsigned totalData = 0;
    unsigned totalRx = 0;
    for (bool more = true; more;) {
        while (next(CONTROL_COMPLETE, item)) {
            const uint32_t id = le32(item + 4);
            if (item[0] == MSG_IOCTL_CMPLT && id < kControlBuffers) {
                if (ioctlPending_ && le16(item + 14) == transId_ && le32(item + 16) == ioctlCommand_) {
                    // Broadcom msgbuf returns the shared in/out buffer length; cap to the caller's reply capacity.
                    size_t length = le16(item + 12);
                    if (length > ioctlOutLength_)
                        length = ioctlOutLength_;
                    if (length > sizeof(reply_))
                        length = sizeof(reply_);
                    if (length) {
                        switch_dcache_clean_invalidate(control_[id].va, length);
                        memcpy(reply_, control_[id].va, length);
                    }
                    replyLength_ = length;
                    replyStatus_ = static_cast<int16_t>(le16(item + 8));
                    replyReady_ = true;
                    ioctlPending_ = false;
                }
                postControl(id);
            } else if (item[0] == MSG_WL_EVENT && id >= kControlBuffers && id < 2 * kControlBuffers) {
                const uint32_t length = le16(item + 12);
                if (dataOffset_ >= kControlBufferSize || length > kControlBufferSize - dataOffset_) {
                    postControl(id);
                    continue;
                }
                const uint8_t *frame = control_[id].va + dataOffset_;
                switch_dcache_clean_invalidate(frame, length);
                if (length >= kEventData && switch_be16(frame + 12) == kEthPLinkCtl && events_) {
                    Event e;
                    e.flags = switch_be16(frame + kEventMsg + 2);
                    e.type = be32(frame + kEventMsg + 4);
                    e.status = be32(frame + kEventMsg + 8);
                    e.reason = be32(frame + kEventMsg + 12);
                    const uint32_t dataLength = be32(frame + kEventMsg + 20);
                    memcpy(e.addr, frame + kEventMsg + 24, 6);
                    e.ifidx = frame[kEventMsg + 46];  // after the 16-byte interface name
                    e.bsscfgidx = frame[kEventMsg + 47];
                    e.data = frame + kEventData;
                    e.length = dataLength < length - kEventData ? dataLength : length - kEventData;
                    events_(context_, e);
                }
                postControl(id);
            } else if (item[0] == MSG_FLOW_RING_CREATE_CMPLT && le16(item + 10) > kFlowRingId) {
                const unsigned k = le16(item + 10) - kFlowRingId - 1u;  // an AWDL flow ring
                if (k < awdlRings_ && awdl_[k].state == FLOW_PENDING) {
                    AwdlFlow &f = awdl_[k];
                    f.state = le16(item + 8) ? FLOW_REFUSED : FLOW_OPEN;
                    if (f.state == FLOW_OPEN)
                        awdlTxWake_ = true;
                    else
                        f.pendingLength = 0;
                }
            } else if (item[0] == MSG_FLOW_RING_CREATE_CMPLT) {
                flowStatus_ = le16(item + 8);
                flow_ = flowStatus_ ? FLOW_REFUSED : FLOW_OPEN;
                syncTxRoom();
            } else if (item[0] == MSG_FLOW_RING_DELETE_CMPLT && le16(item + 10) > kFlowRingId) {
                const unsigned k = le16(item + 10) - kFlowRingId - 1u;
                if (k < awdlRings_ && awdl_[k].state == FLOW_DELETING)
                    awdl_[k].state = le16(item + 8) ? FLOW_DELETE_FAILED : FLOW_CLOSED;
            } else if (item[0] == MSG_FLOW_RING_DELETE_CMPLT && le16(item + 10) == kFlowRingId) {
                flowStatus_ = le16(item + 8);
                if (flow_ == FLOW_DELETING) {
                    flow_ = FLOW_CLOSED;
                    syncTxRoom();
                }
            }
            // MSG_IOCTLPTR_REQ_ACK and status messages (general and ring status) need no answer.
        }
        retire(CONTROL_COMPLETE);
        for (unsigned k = 0; k < awdlRings_; ++k)
            if (awdl_[k].state == FLOW_DELETE_PENDING)
                awdlDelete(k);
        // Transmit completions first: they free the buffers the next batch (and the receive direction's ACKs) go
        // out of.
        unsigned n = 0;
        while (n < kTxDrainBudget && next(TX_COMPLETE, item)) {
            ++n;
            if (item[0] == MSG_TX_STATUS)
                txRelease(le32(item + 4), le16(item + 8));
        }
        totalData += n;
        lastDrainFrames_ += n;
        retire(TX_COMPLETE);
        for (unsigned k = 0; k < awdlRings_ && txFreeCount_; ++k) {
            AwdlFlow &f = awdl_[k];
            if (f.state == FLOW_OPEN && f.pendingLength && post(FLOW + 1 + k, f.ifidx, f.pending.va, f.pendingLength))
                f.pendingLength = 0;
        }

        // brcmf_msgbuf_process_rx_complete: the frame at its own offset, or at the firmware's default one; each
        // buffer back to the chip after its frame was copied out, one doorbell for the pass. Every frame's lines are
        // invalidated first, with one barrier for the pass, before any frame is read.
        struct Arrival {
            uint32_t id;
            uint16_t offset, length;
            uint8_t ifidx, kind;
        };

        Arrival arrivals[kDrainBudget];
        unsigned arrived = 0;
        n = 0;
        while (n < kDrainBudget && next(RX_COMPLETE, item)) {
            ++n;
            const uint32_t id = le32(item + 4);
            if (item[0] != MSG_RX_CMPLT || id >= rxCount_)
                continue;
            uint32_t offset = le16(item + 16) ? le16(item + 16) : dataOffset_;
            uint32_t length = le16(item + 14);
            if (offset >= kRxBufferSize || length > kRxBufferSize - offset) {
                offset = length = 0;
            } else if (length) {
                const uintptr_t start = switch_dcache_line_of(reinterpret_cast<uintptr_t>(rxVa(id) + offset));
                const uintptr_t end =
                    switch_dcache_line_of(reinterpret_cast<uintptr_t>(rxVa(id) + offset + length - 1)) +
                    SWITCH_DCACHE_LINE;
                switch_dcache_invalidate_lines(reinterpret_cast<const void *>(start), end - start);
            }
            arrivals[arrived++] = {id, static_cast<uint16_t>(offset), static_cast<uint16_t>(length), item[1],
                                   static_cast<uint8_t>(le16(item + kRxFlags) & kRxFrameMask)};
        }
        totalData += arrived;
        lastDrainFrames_ += arrived;
        totalRx += arrived;
        if (arrived)
            switch_dcache_sync();
        reclaimReturnedRx();
        for (unsigned i = 0; i < arrived; ++i) {
            const Arrival &a = arrivals[i];
            --data_.rxPosted;
            ++data_.rxFrames;
            data_.rxBytes += a.length;
            bool loaned = false;
            if (rxLoan_ && a.ifidx == 0 && a.length >= kEthHeader && rxFreeCount_ > 0) {
                const size_t loanBytes = static_cast<size_t>(a.offset) + a.length;
                rxInStack_[a.id] = 1;
                rxLoanBytes_[a.id] = static_cast<uint16_t>(loanBytes);
                loaned = rxLoan_(context_, rxVa(a.id), a.offset, a.length, loanBytes, a.id, a.ifidx, a.kind,
                                 &Msgbuf::rxReleaseThunk, this);
                if (!loaned) {
                    rxInStack_[a.id] = 0;
                    rxLoanBytes_[a.id] = 0;
                }
            }
            if (!loaned && frames_ && a.length >= kEthHeader)
                frames_(context_, rxVa(a.id) + a.offset, a.length, a.ifidx, a.kind);
            if (loaned) {
                const uint16_t spare = rxFree_[rxFreeHead_];
                if (postRx(spare)) {
                    rxFreeHead_ = (rxFreeHead_ + 1) % kAreaLarge.rxBuffers;
                    --rxFreeCount_;
#if SWITCH_WLAN_MSGBUF_STATS
                    ++data_.rxReposted;
#endif
                }
            } else if (postRx(a.id)) {
#if SWITCH_WLAN_MSGBUF_STATS
                ++data_.rxReposted;
#endif
            } else {
                pushFreeRx(static_cast<uint16_t>(a.id));
            }
        }
        if (busLost_)
            break;
        refillRx(false);
        retire(RX_COMPLETE);
        publish(RXPOST_SUBMIT);
        // Another round while either ring still has completions announced at the interrupt.
        more = !busLost_ && !landingPending_ &&
               (rings_[TX_COMPLETE].pos != rings_[TX_COMPLETE].seen ||
                rings_[RX_COMPLETE].pos != rings_[RX_COMPLETE].seen);
        if (!more && !busLost_ && !landingPending_ && totalData >= kDrainBudget && repolls < kMaxDrainRepolls) {
            ++repolls;
            totalData = 0;
            refresh(TX_COMPLETE);
            refresh(RX_COMPLETE);
            more = rings_[TX_COMPLETE].pos != rings_[TX_COMPLETE].seen ||
                   rings_[RX_COMPLETE].pos != rings_[RX_COMPLETE].seen;
            if (more)
                switch_dcache_sync();
        }
    }
    if (totalRx && rxFlush_)
        rxFlush_(context_);
}

void Msgbuf::drainPending()
{
    if (dsState_ == DS_D3_ACKED)
        return;
    drain();
}

uint32_t Msgbuf::service(bool *halted, bool rearm, MsiAckHandler ackMsi, void *ackContext)
{
    *halted = false;
#if SWITCH_WLAN_MSGBUF_STATS
    ++data_.drains;
#endif
    chip_->write(pcie2_ + kMailboxMask, 0);
    const uint32_t status = chip_->read(pcie2_ + kMailboxInt);
    if (status == 0xFFFFFFFF) {
        if (ackMsi)
            ackMsi(ackContext);
        return status;  // the chip is gone; the caller reports it, the mask stays off
    }
    if (status)
        chip_->write(pcie2_ + kMailboxInt, status);
    if (ackMsi)
        ackMsi(ackContext);
    if (status & kMbFn0) {
        const Mmio &tcm = chip_->tcm();
        const uint32_t data = tcm.r32(dtohMailbox_);
        if (data)
            tcm.w32(dtohMailbox_, 0);
        if (data & kD2HDevD3Ack)
            dsState_ = DS_D3_ACKED;
        if (data & kD2HDevDsExitNote)
            dsState_ = DS_AWAKE;
        if (data & kD2HFwHalt)
            *halted = true;
    }
    // After D3_ACK the dongle stops serving rings; draining would repost RX buffers and ring an H2D doorbell that wakes it.
    if (dsState_ == DS_D3_ACKED) {
        landingPending_ = false;
        lastDrainFrames_ = 0;
        return status;
    }
    /* Runtime deep-sleep requests are not granted: ring indices live in TCM, and waking without waiting for
     * DS_EXIT_NOTE stalls or races PCIe accesses. D3/D0 handshakes remain active for system suspend. */
    drain();
    if (busLost_)
        return 0xFFFFFFFFu;
    if (rearm && !*halted)
        rearmInterrupts();
    return status;
}

bool Msgbuf::ioctlSubmit(uint32_t cmd, uint8_t ifidx, const uint8_t *data, size_t length, size_t outLength, char *why,
                         size_t whyLength)
{
    if (ioctlPending_) {
        snprintf(why, whyLength, "previous ioctl still owns its DMA buffer");
        return false;
    }
    size_t n = length > outLength ? length : outLength;
    // brcmf_msgbuf_tx_ioctl: a longer request (actframe's whole brcmf_fil_af_params_le) declares its length as the
    // output length and carries its first BRCMF_TX_IOCTL_MAX_MSG_SIZE bytes
    const uint16_t declared = static_cast<uint16_t>(n > 0xffff ? 0xffff : n);
    if (n > kIoctlMax)
        n = kIoctlMax;
    if (n) {
        memset(ioctlBuffer_.va, 0, n);
        if (length && data)
            memcpy(ioctlBuffer_.va, data, length < n ? length : n);
        switch_dcache_clean(ioctlBuffer_.va, n);
    }
    uint8_t *p = reserve(CONTROL_SUBMIT);
    if (!p) {
        snprintf(why, whyLength, "control submit ring full");
        return false;
    }
    p[0] = MSG_IOCTLPTR_REQ;
    p[1] = ifidx;
    put32(p + 4, kIoctlReqPktId);
    put32(p + 8, cmd);
    put16(p + 12, ++transId_);
    put16(p + 14, static_cast<uint16_t>(n));  // input_buf_len
    put16(p + 16, declared);                  // output_buf_len
    put32(p + 24, ioctlBuffer_.pa);
    put32(p + 28, 0);
    ioctlCommand_ = cmd;
    ioctlOutLength_ = outLength;
    ioctlPending_ = true;
    replyReady_ = false;
    replyLength_ = 0;
    commit(CONTROL_SUBMIT);
    return true;
}

bool Msgbuf::submitFlowCreate(Ring &ring, uint16_t ringId, uint8_t ifidx, const uint8_t da[6], const uint8_t sa[6])
{
    uint8_t *p = reserve(CONTROL_SUBMIT);
    if (!p)
        return false;
    ring.pos = ring.seen = ring.told = 0;
    chip_->tcm().w16(ring.wIndex, 0);
    bzero(ring.va, static_cast<size_t>(ring.items) * ring.size);
    switch_dcache_clean_invalidate(ring.va, static_cast<size_t>(ring.items) * ring.size);
    p[0] = MSG_FLOW_RING_CREATE;
    p[1] = ifidx;
    memcpy(p + 8, da, 6);
    memcpy(p + 14, sa, 6);
    put16(p + 22, ringId);
    put16(p + 28, ring.items);
    put16(p + 30, ring.size);
    put32(p + 32, ring.pa);
    put32(p + 36, 0);
    commit(CONTROL_SUBMIT);
    return true;
}

bool Msgbuf::submitFlowDelete(uint16_t ringId, uint8_t ifidx)
{
    uint8_t *p = reserve(CONTROL_SUBMIT);
    if (!p)
        return false;
    p[0] = MSG_FLOW_RING_DELETE;
    p[1] = ifidx;
    put16(p + 8, ringId);
    commit(CONTROL_SUBMIT);
    return true;
}

bool Msgbuf::flowCreateSubmit(const uint8_t destination[6], const uint8_t source[6])
{
    if (flow_ == FLOW_OPEN || flow_ == FLOW_PENDING)
        return true;
    if (flow_ == FLOW_DELETING || flow_ == FLOW_DELETE_PENDING)
        return false;
    if (!submitFlowCreate(rings_[FLOW], kFlowRingId, 0, destination, source))
        return false;
    flow_ = FLOW_PENDING;
    syncTxRoom();
    return true;
}

bool Msgbuf::flowDeleteSubmit()
{
    if (flow_ == FLOW_CLOSED || flow_ == FLOW_REFUSED || flow_ == FLOW_DELETING)
        return true;
    if (!submitFlowDelete(kFlowRingId, 0))
        return false;
    flow_ = FLOW_DELETING;
    syncTxRoom();
    return true;
}

uint32_t Msgbuf::send(const uint8_t *frame, size_t length)
{
    if (flow_ != FLOW_OPEN) {
        ++data_.txRefused;
        return 0;
    }
    return post(FLOW, 0, frame, length);
}

unsigned Msgbuf::en0TxLimit() const
{
    const unsigned reserve = txCount_ > kAwdlTxReserve * 2u ? kAwdlTxReserve : 0u;
    const unsigned avail = txCount_ > reserve ? txCount_ - reserve : txCount_;
    return avail > kEn0TxMaxInFlight ? kEn0TxMaxInFlight : avail;
}

unsigned Msgbuf::en0TxRoom() const
{
    if (flow_ != FLOW_OPEN)
        return 0u;
    const unsigned reserve = txCount_ > kAwdlTxReserve * 2u ? kAwdlTxReserve : 0u;
    const unsigned freeForEn0 = txFreeCount_ > reserve ? txFreeCount_ - reserve : 0u;
    const unsigned limit = en0TxLimit();
    const unsigned capRoom = limit > en0TxInFlight_ ? limit - en0TxInFlight_ : 0u;
    return freeForEn0 < capRoom ? freeForEn0 : capRoom;
}

unsigned Msgbuf::txRoom()
{
    const unsigned room = en0TxRoom();
    if (!room && flow_ == FLOW_OPEN) {
#if SWITCH_WLAN_MSGBUF_STATS
        if (!txWanted_)
            ++data_.txFull;
#endif
        txWanted_ = true;
    }
    return room;
}

uint8_t *Msgbuf::txBuffer()
{
    return en0TxRoom() ? txVa(txFree_[txFreeHead_]) + kTxAlign : nullptr;
}

uint32_t Msgbuf::txPost(size_t length)
{
    if (flow_ != FLOW_OPEN) {
        ++data_.txRefused;
        return 0;
    }
    const uint32_t id = postFrame(FLOW, 0, length);
    if (!id)
        txWanted_ = true;
    return id;
}

void Msgbuf::txFlush()
{
    publish(FLOW);
}

bool Msgbuf::txResume()
{
    const unsigned limit = en0TxLimit();
    const unsigned enough = kTxResumeFree < limit / 2 ? kTxResumeFree : (limit / 2 ? limit / 2 : 1u);
    if (!txWanted_ || flow_ != FLOW_OPEN || en0TxRoom() < enough)
        return false;
    txWanted_ = false;
    return true;
}

#if SWITCH_WLAN_MSGBUF_STATS
DataCounters Msgbuf::takeCounters()
{
    const DataCounters c = data_;
    data_.txPeak = data_.txInFlight;
    return c;
}
#endif

// The frame already in the next free transmit buffer onto a TX flow ring of interface `ifidx`: its header in the
// ring item, the payload read from the buffer. The request id its completion answers for, 0 when it cannot go now.
// The ring's write index waits for publish().
uint32_t Msgbuf::postFrame(unsigned ring, uint8_t ifidx, size_t length)
{
    if (!txFreeCount_ || length < kEthHeader || length > kTxFrameMax) {
        ++data_.txRefused;
        return 0;
    }
    uint8_t *p = reserve(ring);
    if (!p) {
        ++data_.txRefused;
        return 0;
    }
    const uint16_t id = txFree_[txFreeHead_];
    txFreeHead_ = switch_ring_next(txFreeHead_, txCount_);
    --txFreeCount_;
    if (ring == FLOW)
        ++en0TxInFlight_;
    syncTxRoom();
    const uint8_t *frame = txVa(id) + kTxAlign;
    if (length > kEthHeader)
        switch_dcache_clean_lines(frame + kEthHeader, length - kEthHeader);
    txRing_[id - 1] = static_cast<uint8_t>(ring + 1);
    p[0] = MSG_TX_POST;
    p[1] = ifidx;
    put32(p + 4, id);
    memcpy(p + 8, frame, kEthHeader);
    p[22] = kPktFrame8023;
    p[23] = 1;  // one segment
    put32(p + 32, txPa(id) + kTxAlign + kEthHeader);
    put32(p + 36, 0);
    put16(p + 42, static_cast<uint16_t>(length - kEthHeader));
    advance(ring);
    ++data_.txFrames;
    data_.txBytes += length;
    ++data_.txInFlight;
#if SWITCH_WLAN_MSGBUF_STATS
    if (data_.txInFlight > data_.txPeak)
        data_.txPeak = data_.txInFlight;
#endif
    return id;
}

// One frame copied into a transmit buffer and onto `ring` at once (handshake frames, AWDL).
uint32_t Msgbuf::post(unsigned ring, uint8_t ifidx, const uint8_t *frame, size_t length)
{
    if (!txFreeCount_ || length < kEthHeader || length > kTxFrameMax) {
        ++data_.txRefused;
        return 0;
    }
    memcpy(txVa(txFree_[txFreeHead_]) + kTxAlign, frame, length);
    const uint32_t id = postFrame(ring, ifidx, length);
    if (id)
        publish(ring);
    return id;
}

bool Msgbuf::sent(uint32_t id, uint16_t *status) const
{
    if (id < 1 || id > txCount_ || txRing_[id - 1])
        return false;
    *status = txStatus_[id - 1];
    return true;
}

// brcmf_flowring_create for a non-station interface: one ring per destination, every group address on the
// broadcast one. The first frame to a new destination is kept until its ring is open (drain sends it).
uint16_t Msgbuf::awdlFirstRing() const
{
    return kFlowRingId + 1;
}

unsigned Msgbuf::awdlOutstanding() const
{
    unsigned count = 0;
    for (unsigned index = 0; index < txCount_; ++index)
        count += txRing_[index] > FLOW + 1;
    for (unsigned index = 0; index < awdlRings_; ++index)
        count += awdl_[index].pendingLength != 0;
    return count;
}

bool Msgbuf::awdlFailed() const
{
    for (unsigned index = 0; index < awdlRings_; ++index)
        if (awdl_[index].state == FLOW_DELETE_FAILED)
            return true;
    return false;
}

bool Msgbuf::awdlClosed() const
{
    for (unsigned index = 0; index < awdlRings_; ++index)
        if (awdl_[index].state != FLOW_CLOSED && awdl_[index].state != FLOW_REFUSED)
            return false;
    return true;
}

unsigned Msgbuf::findAwdlFlow(uint8_t ifidx, const uint8_t da[6], unsigned *freeSlot) const
{
    unsigned free = awdlRings_;
    for (unsigned k = 0; k < awdlRings_; ++k) {
        if ((awdl_[k].state == FLOW_OPEN || awdl_[k].state == FLOW_PENDING) && awdl_[k].ifidx == ifidx &&
            !memcmp(awdl_[k].da, da, 6)) {
            if (freeSlot)
                *freeSlot = free;
            return k;
        }
        if (free == awdlRings_ && (awdl_[k].state == FLOW_CLOSED || awdl_[k].state == FLOW_REFUSED))
            free = k;
    }
    if (freeSlot)
        *freeSlot = free;
    return awdlRings_;
}

bool Msgbuf::awdlCreateFlow(unsigned index, uint8_t ifidx, const uint8_t da[6], const uint8_t sa[6],
                            const uint8_t *pendingFrame, size_t pendingLength)
{
    if (!submitFlowCreate(rings_[FLOW + 1 + index], static_cast<uint16_t>(kFlowRingId + 1 + index), ifidx, da, sa))
        return false;
    AwdlFlow &f = awdl_[index];
    memcpy(f.da, da, 6);
    f.ifidx = ifidx;
    f.state = FLOW_PENDING;
    f.lastUse = ++awdlUse_;
    if (pendingFrame && pendingLength) {
        memcpy(f.pending.va, pendingFrame, pendingLength);
        f.pendingLength = static_cast<uint16_t>(pendingLength);
    } else {
        f.pendingLength = 0;
    }
    return true;
}

bool Msgbuf::awdlOpenMarkerFlow(uint8_t ifidx, const uint8_t da[6], const uint8_t sa[6])
{
    if (!da || !sa || !awdlRings_)
        return false;
    unsigned free = awdlRings_;
    if (findAwdlFlow(ifidx, da, &free) < awdlRings_)
        return true;
    return free < awdlRings_ && awdlCreateFlow(free, ifidx, da, sa, nullptr, 0);
}

unsigned Msgbuf::awdlPostDirectBatch(uint8_t ifidx, const uint8_t da[6], const uint8_t sa[6],
                                     size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx, unsigned max,
                                     int *lastError)
{
    const auto fail = [lastError](int err) {
        if (lastError)
            *lastError = err;
        return 0u;
    };
    if (!da || !sa || !fill)
        return fail(-EINVAL);
    if (!awdlRings_)
        return fail(-ENXIO);
    if (!max)
        return fail(0);
    const unsigned k = findAwdlFlow(ifidx, da);
    if (k == awdlRings_) {
        (void)awdlOpenMarkerFlow(ifidx, da, sa);
        return fail(-EAGAIN);
    }
    if (awdl_[k].state != FLOW_OPEN || awdl_[k].pendingLength) {
        if (awdl_[k].pendingLength)
            awdlTxWanted_ = true;
        return fail(-EAGAIN);
    }
    const unsigned ring = FLOW + 1 + k;
    unsigned sent = 0;
    int err = 0;
    while (sent < max) {
        if (!txFreeCount_ || !space(ring)) {
            awdlTxWanted_ = true;
            if (!sent)
                ++data_.txRefused;
            err = -ENOBUFS;
            break;
        }
        const uint16_t id = txFree_[txFreeHead_];
        const size_t n = fill(ctx, txVa(id) + kTxAlign, kTxFrameMax);
        if (!n) {
            if (!sent)
                err = -EAGAIN;
            break;
        }
        if (n < kEthHeader || n > kTxFrameMax) {
            ++data_.txRefused;
            err = -EMSGSIZE;
            break;
        }
        awdl_[k].lastUse = ++awdlUse_;
        if (!postFrame(ring, ifidx, n)) {
            awdlTxWanted_ = true;
            err = -ENOBUFS;
            break;
        }
        ++sent;
    }
    if (sent)
        publish(ring);
    if (lastError)
        *lastError = err;
    return sent;
}

int Msgbuf::awdlPostDirect(uint8_t ifidx, const uint8_t da[6], const uint8_t sa[6],
                           size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx)
{
    int error = 0;
    const unsigned sent = awdlPostDirectBatch(ifidx, da, sa, fill, ctx, 1, &error);
    return sent ? 0 : (error ? error : -EAGAIN);
}

bool Msgbuf::awdlTxResume()
{
    if (!awdlTxWake_)
        return false;
    awdlTxWake_ = false;
    return true;
}

int Msgbuf::awdlSend(uint8_t ifidx, const uint8_t *frame, size_t length, const uint8_t *source)
{
    if (!frame || length < kEthHeader || length > kTxFrameMax)
        return -1;
    static const uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t *da = (frame[0] & 1) ? kBroadcast : frame;
    unsigned free = awdlRings_;
    const unsigned k = findAwdlFlow(ifidx, da, &free);
    if (k < awdlRings_) {
        AwdlFlow &f = awdl_[k];
        f.lastUse = ++awdlUse_;
        if (f.state == FLOW_OPEN && !f.pendingLength)
            return post(FLOW + 1 + k, ifidx, frame, length) ? 1 : -1;
        if (source || f.pendingLength)
            return -1;
        memcpy(f.pending.va, frame, length);
        f.pendingLength = static_cast<uint16_t>(length);
        return 0;
    }
    if (free == awdlRings_)
        return -1;
    // Private envelopes remain caller-owned until an actual DMA post, including flow creation.
    if (!awdlCreateFlow(free, ifidx, da, source ? source : frame + 6, source ? nullptr : frame, source ? 0 : length))
        return -1;
    return source ? -1 : 0;
}

void Msgbuf::awdlDelete(unsigned index)
{
    AwdlFlow &flow = awdl_[index];
    if (submitFlowDelete(static_cast<uint16_t>(kFlowRingId + 1 + index), flow.ifidx))
        flow.state = FLOW_DELETING;
}

void Msgbuf::awdlClose()
{
    for (unsigned k = 0; k < awdlRings_; ++k) {
        AwdlFlow &f = awdl_[k];
        f.pendingLength = 0;
        if (f.state == FLOW_OPEN || f.state == FLOW_PENDING)
            f.state = FLOW_DELETE_PENDING;
        if (f.state == FLOW_DELETE_PENDING)
            awdlDelete(k);
    }
}

}  // namespace swlan
