// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchXUDC (SwitchXUDC.h): the family's endpoint methods (stall, abort, address, toggle, endpoint numbers,
// activation, buffers).
#include "SwitchXUDC.h"

namespace {
// USB transfer types as passed to activateEndpoint.
enum : int {
    kTypeIsochronous = 1,
    kTypeBulk = 2,
    kTypeInterrupt = 3
};

uint32_t log2Floor(uint32_t v)
{
    uint32_t n = 0;
    while (v > 1) {
        v >>= 1;
        ++n;
    }
    return n;
}
}  // namespace

void SwitchXUDC::startSetHalt(uint32_t dci, bool halt)
{
    if (hw.startSetHalt(dci, halt, dciSettles[dci]) == SettleStatus::Pending) {
        recomputeSettlingMask();
        armSettleTimer();
        return;
    }
    recomputeSettlingMask();
    if (dci >= 2 && halt)
        drainSoon();
}

void SwitchXUDC::startHaltAfterBabble(uint32_t dci)
{
    if (hw.startHaltAfterBabble(dci, dciSettles[dci]) == SettleStatus::Pending) {
        recomputeSettlingMask();
        armSettleTimer();
    }
}

void SwitchXUDC::startResetSequence(uint32_t dci)
{
    if (hw.startResetSequence(dci, dciSettles[dci]) == SettleStatus::Pending) {
        recomputeSettlingMask();
        armSettleTimer();
        return;
    }
    recomputeSettlingMask();
    kick(dci);
}

void SwitchXUDC::stopIfNoActiveEndpoints()
{
    for (uint32_t d = 2; d < kMaxDci; ++d) {
        if (endpoints[d].active)
            return;
    }
    hw.stop();
}

void SwitchXUDC::startDisableEndpoint(uint32_t dci)
{
    if (hw.startDisableEndpoint(dci, dciSettles[dci]) == SettleStatus::Pending) {
        recomputeSettlingMask();
        armSettleTimer();
        return;
    }
    recomputeSettlingMask();
    stopIfNoActiveEndpoints();
}

void SwitchXUDC::runPendingOp(uint32_t dci)
{
    Endpoint &ep = endpoints[dci];
    const PendingEpOp pending = ep.pendingOp;
    ep.pendingOp = PendingEpOp::None;
    switch (pending) {
    case PendingEpOp::None:
        break;
    case PendingEpOp::Halt:
        startSetHalt(dci, true);
        break;
    case PendingEpOp::UnhaltReset:
        startResetSequence(dci);
        break;
    case PendingEpOp::Disable:
        startDisableEndpoint(dci);
        break;
    case PendingEpOp::Enable: {
        const SettleStatus st = hw.startEnableEndpoint(dci, ep.pendingType, ep.pendingPacket, ep.pendingPeriod,
                                                       ep.pendingBurst, ep.pendingPauseMask, dciSettles[dci]);
        if (st == SettleStatus::Pending) {
            recomputeSettlingMask();
            armSettleTimer();
        } else if (st == SettleStatus::TimedOut) {
            ep.active = false;
            cancelUnqueued(dci, kIOReturnTimeout);
        } else {
            recomputeSettlingMask();
            if (ep.active)
                kick(dci);
        }
        break;
    }
    }
}

IOReturn SwitchXUDC::handleStallEndpoint(int address, bool stall)
{
    const uint32_t dci = dciFor(address);
    if (dci >= kMaxDci)
        return kIOReturnBadArgument;
    if (!dci) {
        if (stall)
            ep0Cancel(kIOReturnAborted);
        if (dciSettles[0].active()) {
            ep0PendingHalt = stall ? Ep0PendingHalt::Halt : Ep0PendingHalt::Unhalt;
        } else {
            startSetHalt(0, stall);
        }
    } else if (endpoints[dci].isoch) {
        switch_refusal("usb-device", "isochronous-halt",
                       "halt of isochronous endpoint %#x refused: isochronous "
                       "endpoints have no halt (USB 2.0 9.4.5)",
                       static_cast<unsigned>(address));
        return kIOReturnUnsupported;
    } else if (stall) {
        if (endpoints[dci].cancelling || dciSettles[dci].active())
            endpoints[dci].pendingOp = PendingEpOp::Halt;
        else
            startSetHalt(dci, true);
    } else {
        if (endpoints[dci].cancelling || dciSettles[dci].active())
            endpoints[dci].pendingOp = PendingEpOp::UnhaltReset;
        else
            startResetSequence(dci);
    }
    return kIOReturnSuccess;
}

IOReturn SwitchXUDC::handleAbortEndpoint(int address)
{
    const uint32_t dci = dciFor(address);
    if (dci >= kMaxDci)
        return kIOReturnBadArgument;
    if (!dci) {
        ep0Cancel(kIOReturnAborted);
    } else {
        cancel(dci, kIOReturnAborted);
    }
    return kIOReturnSuccess;
}

// SET_ADDRESS takes effect before the status stage (hekate, Linux tegra_xudc_ep0_set_address).
IOReturn SwitchXUDC::handleSetAddressPreStatusPhase(int address)
{
    hw.setAddress(static_cast<uint32_t>(address) & 0x7fu);
    return kIOReturnSuccess;
}

IOReturn SwitchXUDC::resetEndpointDataToggle(int address)
{
    const uint32_t dci = dciFor(address);
    if (!dci || dci >= kMaxDci || endpoints[dci].isoch)
        return kIOReturnSuccess;
    if (endpoints[dci].cancelling || dciSettles[dci].active())
        endpoints[dci].pendingOp = PendingEpOp::UnhaltReset;
    else
        startResetSequence(dci);
    return kIOReturnSuccess;
}

// AppleUSBXDCI::provideEndpointIDsForConfiguration: per function interface, each alternate setting numbers its pipes
// from the next free IN/OUT endpoint; the widest alternate setting decides how many numbers the interface uses.
IOReturn SwitchXUDC::provideEndpointIDsForConfiguration(OSArray *interfaces, uint8_t *ids)
{
    if (!interfaces || !ids)
        return kIOReturnBadArgument;
    uint32_t nextIn = 1;
    uint32_t nextOut = 1;
    uint32_t written = 0;
    for (unsigned i = 0; i < interfaces->getCount(); ++i) {
        auto *interface = reinterpret_cast<IOUSBDeviceInterface *>(interfaces->getObject(i));
        if (!interface)
            continue;
        uint32_t widestIn = 0;
        uint32_t widestOut = 0;
        const int alternates = interface->getAlternateSettingCount();
        for (int alternate = 0; alternate < alternates; ++alternate) {
            uint32_t in = 0;
            uint32_t out = 0;
            const int pipes = interface->getPipeCountForAlternateSetting(static_cast<uint8_t>(alternate));
            for (int p = 0; p < pipes; ++p) {
                IOUSBDevicePipe *pipe = interface->getPipeForAlternateSetting(p, static_cast<uint8_t>(alternate));
                const int direction = pipe ? pipe->getDirection() : -1;
                if (direction == 1) {
                    if (nextIn + in > 15)
                        return kIOReturnNoResources;
                    ids[written++] = static_cast<uint8_t>(0x80 | (nextIn + in++));
                } else if (direction == 0) {
                    if (nextOut + out > 15)
                        return kIOReturnNoResources;
                    ids[written++] = static_cast<uint8_t>(nextOut + out++);
                }
            }
            if (in > widestIn)
                widestIn = in;
            if (out > widestOut)
                widestOut = out;
        }
        nextIn += widestIn;
        nextOut += widestOut;
    }
    return kIOReturnSuccess;
}

IOReturn SwitchXUDC::activateEndpoint(int address, int type, int maxPacketSize, int interval, int)
{
    const uint32_t dci = dciFor(address);
    if (!dci)
        return kIOReturnSuccess;  // EP0 is always ours
    if (dci >= kMaxDci || maxPacketSize <= 0)
        return kIOReturnBadArgument;
    const bool in = (static_cast<uint32_t>(address) & 0x80u) != 0;
    const bool isoch = type == kTypeIsochronous;
    uint32_t kind = 0;
    uint32_t period = 0;
    const uint32_t packet = static_cast<uint32_t>(maxPacketSize) & 0x7ffu;
    const uint32_t burst =
        endpointBurst(speed, type, static_cast<uint32_t>(maxPacketSize), static_cast<uint32_t>(superSpeedBulkMaxBurst));
    if (type == kTypeBulk) {
        kind = in ? EP_BULK_IN : EP_BULK_OUT;
    } else if (type == kTypeInterrupt) {
        kind = in ? EP_INTR_IN : EP_INTR_OUT;
        const uint32_t value = interval < 1 ? 1 : static_cast<uint32_t>(interval);
        period = speed == kSpeedFull ? log2Floor(value * 8) : (value > 16 ? 16 : value) - 1;  // 2^n x 125 us
    } else if (isoch) {
        uint32_t others = 0;
        for (uint32_t d = 2; d < kMaxDci; ++d)
            others += static_cast<uint32_t>(d != dci && endpoints[d].active && endpoints[d].isoch);
        if (others >= kMaxIsochEndpoints) {
            switch_refusal("usb-device", "isochronous-endpoints",
                           "isochronous endpoint %#x refused: the XUDC runs at most %u at once",
                           static_cast<unsigned>(address), kMaxIsochEndpoints);
            return kIOReturnNoResources;
        }
        kind = in ? EP_ISOCH_IN : EP_ISOCH_OUT;
        period = static_cast<uint32_t>(interval);  // bInterval as Linux tegra-xudc sets it
        if (interval < 1) {
            period = 1;
        } else if (interval > 16) {
            period = 16;
        }
    } else {
        switch_refusal_k(
            switch_refusal_key_with(switch_refusal_key("usb-device", "endpoint-type"), static_cast<uint64_t>(type)),
            "usb-device", "endpoint-type", "endpoint %#x of type %u refused: not a data endpoint type",
            static_cast<unsigned>(address), static_cast<unsigned>(type));
        return kIOReturnUnsupported;
    }
    if (!packet)
        return kIOReturnBadArgument;
    Endpoint &ep = endpoints[dci];
    if (ep.queue && ep.tds && (ep.count || ep.tds->busy() || (ep.iso && ep.iso->busy()) || ep.cancelling))
        cancel(dci, kIOReturnAborted);  // activated without a deactivation
    if (!ep.queue)
        ep.queue = IONewZero(Request, kQueueDepth);
    if (!ep.tds)
        ep.tds = IONewZero(Tds, 1);  // zeroed: empty, unfenced
    if (isoch && !ep.iso)
        ep.iso = IONewZero(IsocTds, 1);
    if (!ep.queue || !ep.tds || (isoch && !ep.iso))
        return kIOReturnNoMemory;
    if (!hw.ensureRing(dci)) {
        IOLog("SwitchUSB: endpoint %#x (DCI %u) not activated: no memory for its transfer ring\n", address, dci);
        return kIOReturnNoMemory;
    }
    if (!ep.cancelling) {
        ep.head = ep.count = 0;
        ep.serialBusy = false;
    }
    ep.in = in;
    ep.isoch = isoch;
    ep.mps = packet;
    ep.pendingOp = PendingEpOp::None;
    if (isoch)
        ep.isocInterval = switch_abs_from_ns(isocIntervalNs(speed == kSpeedFull, period));
    // Every other data endpoint that is not isochronous, interrupt endpoints too, is paused while an isochronous one
    // is set up, so that the controller has the resources for it (T210 TRM 22.9.5.4, "Enabling ISO Endpoints"; both
    // Linux tegra-xudc copies pause the bulk ones only).
    uint32_t pauseMask = 0;
    if (isoch) {
        for (uint32_t d = 2; d < kMaxDci; ++d) {
            if (d != dci && endpoints[d].active && !endpoints[d].isoch)
                pauseMask |= 1u << d;
        }
    }
    if (ep.cancelling || dciSettles[dci].active()) {
        ep.pendingType = kind;
        ep.pendingPacket = packet;
        ep.pendingPeriod = period;
        ep.pendingBurst = burst;
        ep.pendingPauseMask = pauseMask;
        ep.pendingOp = PendingEpOp::Enable;
        ep.active = true;
        return kIOReturnSuccess;
    }
    const SettleStatus st = hw.startEnableEndpoint(dci, kind, packet, period, burst, pauseMask, dciSettles[dci]);
    if (st == SettleStatus::TimedOut)
        return kIOReturnTimeout;
    ep.active = true;
    if (st == SettleStatus::Pending) {
        recomputeSettlingMask();
        armSettleTimer();
    }
    return kIOReturnSuccess;
}

IOReturn SwitchXUDC::deactivateEndpoint(int address)
{
    const uint32_t dci = dciFor(address);
    if (!dci || dci >= kMaxDci)
        return kIOReturnSuccess;
    Endpoint &ep = endpoints[dci];
    ep.active = false;
    ep.pendingOp = PendingEpOp::None;
    cancel(dci, kIOReturnAborted);
    if (ep.cancelling || dciSettles[dci].active()) {
        ep.pendingOp = PendingEpOp::Disable;
        return kIOReturnSuccess;
    }
    startDisableEndpoint(dci);
    return kIOReturnSuccess;
}

// AppleUSBXDCI::createIOBuffer gives pageable memory its DART maps. Here the controller reads and writes the buffer
// itself (SwitchXUDCData.cpp): up to 64 KiB, wired and one physically contiguous run below 4 GiB, so a request on
// it is one TRB, never bounced, and prepare() has nothing to wire; larger (or should that fail) pageable as before, the
// planner taking its pages wherever they are (arm64 ignores a below-4-GiB mask without contiguity: KMA_LOMEM is x86's).
IOBufferMemoryDescriptor *SwitchXUDC::createIOBuffer(IOOptionBits options, uint64_t capacity)
{
    if (capacity && capacity <= kTrbMaxBytes) {
        const IOOptionBits wired =
            (options & ~static_cast<IOOptionBits>(kIOMemoryPageable)) | kIOMemoryPhysicallyContiguous;
        if (IOBufferMemoryDescriptor *b =
                IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, wired, capacity, 0x00000000fffff000ULL))
            return b;
    }
    return IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options | kIOMemoryPageable, capacity,
                                                            ~static_cast<uint64_t>(PAGE_MASK));
}
