// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchWLANUserClient.h"
#include <IOKit/IOBSD.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <sys/errno.h>
#include "SwitchWLANAddrMonitor.h"
#include "SwitchWLANApple80211.h"
#include "SwitchWLANNet.h"
#include "../../kits/SwitchLock/SwitchWorkSignal.h"

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs external linkage
class SwitchNetLoopOwner : public OSObject {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchNetLoopOwner);

public:
    bool init() APPLE_KEXT_OVERRIDE
    {
        return OSObject::init();
    }
};

OSDefineMetaClassAndStructors(SwitchNetLoopOwner, OSObject);

namespace {

constexpr uint32_t kRingSize = 64 * 1024;
constexpr uint32_t kEn0IoucStageSize = 16 * 1024;
constexpr unsigned kEn0IoucDrainBatch = 64u;
constexpr IOOptionBits kSharedOptions =
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);

constexpr uint32_t kNetBitEn0Events = 1u << 0;
constexpr uint32_t kNetBitAddrSync = 1u << 1;
constexpr uint32_t kNetBitAwdlNet = 1u << 2;
constexpr uint32_t kNetBitEn0Rx = 1u << 3;
constexpr uint32_t kNetBitCachedScan = 1u << 4;
constexpr uint32_t kNetBitEn0Iouc = 1u << 5;

struct NetLoopState {
    SwitchNetLoopOwner *owner;
    IOWorkLoop *loop;
    IOCommandGate *gate;
    SwitchWorkSignal *signal;
    IOTimerEventSource *cachedScanTimer;
    uint32_t cachedScanDelayMs;
    IOLock *en0IoucLock;
    uint8_t *en0IoucBuf;
    volatile uint32_t en0IoucState[2];
    a80211_ring en0IoucStage;
};

struct RingInstallArgs {
    IOBufferMemoryDescriptor *ring;
    IOBufferMemoryDescriptor *state;
    uint32_t type;
    IOBufferMemoryDescriptor *outMem;
};

NetLoopState *gNetState;

void (*gAwdlNetHandler)(void *);
void *gAwdlNetCtx;

void destroyNetLoopState(NetLoopState *s)
{
    if (!s)
        return;
    if (s->loop) {
        if (s->gate)
            s->loop->removeEventSource(s->gate);
        if (s->signal)
            s->loop->removeEventSource(s->signal);
        if (s->cachedScanTimer)
            s->loop->removeEventSource(s->cachedScanTimer);
    }
    OSSafeReleaseNULL(s->gate);
    OSSafeReleaseNULL(s->signal);
    OSSafeReleaseNULL(s->cachedScanTimer);
    OSSafeReleaseNULL(s->loop);
    OSSafeReleaseNULL(s->owner);
    if (s->en0IoucLock)
        IOLockFree(s->en0IoucLock);
    if (s->en0IoucBuf)
        IOFreeData(s->en0IoucBuf, kEn0IoucStageSize);
    IOFree(s, sizeof(*s));
}

int en0PassthroughGet(void *, int32_t type, int32_t *val, void *out, uint32_t *len, uint32_t capacity)
{
    return swlan::net::apple80211_iouc(false, type, val, out, len, capacity);
}

int en0PassthroughSet(void *, int32_t type, int32_t *val, void *data, uint32_t len)
{
    uint32_t written = len;
    return swlan::net::apple80211_iouc(true, type, val, data, &written, len);
}

SwitchIO80211EventHub gEn0Hub = {nullptr, en0PassthroughGet, en0PassthroughSet, nullptr, nullptr, "en0"};
SwitchIO80211EventHub gAwdlHub = {nullptr, nullptr, nullptr, nullptr, nullptr, "awdl0"};

void drainEn0IoucEvents(NetLoopState *s)
{
    if (!s || !s->en0IoucLock || !s->en0IoucStage.buf)
        return;
    static uint8_t payload[A80211_RING_MAX_PAYLOAD];
    unsigned taken = 0;
    while (taken < kEn0IoucDrainBatch) {
        uint32_t ev = 0, len = 0;
        char ifname[16] = {};
        IOLockLock(s->en0IoucLock);
        const int rc = a80211_ring_take(&s->en0IoucStage, &ev, ifname, payload, &len, sizeof(payload));
        IOLockUnlock(s->en0IoucLock);
        if (rc != 1)
            break;
        gEn0Hub.broadcast(ev, ifname, len ? payload : nullptr, len);
        ++taken;
    }
    if (taken == kEn0IoucDrainBatch)
        s->signal->trigger(kNetBitEn0Iouc);
}

void onNetSignal(void *ctx, uint32_t bits)
{
    auto *s = static_cast<NetLoopState *>(ctx);
    if (bits & kNetBitEn0Events)
        swlan::net::drain_en0_events();
    if (bits & kNetBitEn0Iouc)
        drainEn0IoucEvents(s);
    if (bits & kNetBitCachedScan)
        s->cachedScanTimer->setTimeoutMS(__atomic_load_n(&s->cachedScanDelayMs, __ATOMIC_ACQUIRE));
    if (bits & kNetBitAddrSync)
        switch_wlan_addr_monitor_sync();
    if (bits & kNetBitAwdlNet) {
        if (auto fn = __atomic_load_n(&gAwdlNetHandler, __ATOMIC_ACQUIRE))
            fn(__atomic_load_n(&gAwdlNetCtx, __ATOMIC_RELAXED));
    }
    if (bits & kNetBitEn0Rx)
        swlan::net::drain_en0_rx();
}

void onCachedScanTimer(OSObject *, IOTimerEventSource *)
{
    swlan::net::scan_done();
}

}  // namespace

OSDefineMetaClassAndStructors(SwitchIO80211UserClient, IOUserClient);

void SwitchIO80211EventHub::broadcast(uint32_t event, const char *ifname, const void *payload, uint32_t len)
{
    for (SwitchIO80211UserClient *c = head; c; c = c->next_)
        c->deliverLocked(event, ifname, payload, len);
}

void SwitchIO80211EventHub::postToClient(SwitchIO80211UserClient *client, uint32_t event, const char *ifname,
                                         const void *payload, uint32_t len)
{
    if (!client)
        return;
    client->deliverLocked(event, ifname, payload, len);
}

IOReturn SwitchIO80211UserClient::openClient(IOService *provider, SwitchIO80211EventHub *hub, task_t owningTask,
                                             void *securityID, UInt32 type, OSDictionary *properties,
                                             IOUserClient **handler)
{
    if (!provider || !hub || !handler)
        return kIOReturnBadArgument;
    if (!swlan::net::ensure_net_loop())
        return kIOReturnNoMemory;
    IOCommandGate *gate = swlan::net::net_gate();
    if (!gate)
        return kIOReturnNoMemory;
    SwitchIO80211UserClient *client = OSTypeAlloc(SwitchIO80211UserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type, properties)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    client->hub_ = hub;
    if (!client->attach(provider)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(provider)) {
        client->detach(provider);
        client->release();
        return kIOReturnError;
    }
    gate->runAction(attachGated, client);
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::attachGated(OSObject *, void *a0, void *, void *, void *)
{
    auto *c = static_cast<SwitchIO80211UserClient *>(a0);
    if (c && c->hub_ && !c->registered_ && !c->isInactive()) {
        c->next_ = c->hub_->head;
        __atomic_store_n(&c->hub_->head, c, __ATOMIC_RELEASE);
        c->registered_ = true;
    }
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::detachGated(OSObject *, void *a0, void *, void *, void *)
{
    auto *c = static_cast<SwitchIO80211UserClient *>(a0);
    if (!c)
        return kIOReturnSuccess;
    c->stopLocked();
    if (c->hub_ && c->registered_) {
        SwitchIO80211UserClient **slot = &c->hub_->head;
        while (*slot) {
            if (*slot == c) {
                __atomic_store_n(slot, c->next_, __ATOMIC_RELEASE);
                break;
            }
            slot = &(*slot)->next_;
        }
        c->next_ = nullptr;
        c->registered_ = false;
    }
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::allocatePendingRings(IOBufferMemoryDescriptor *&ring,
                                                       IOBufferMemoryDescriptor *&state) const
{
    if (!__atomic_load_n(&ringMem_, __ATOMIC_ACQUIRE)) {
        ring = IOBufferMemoryDescriptor::withOptions(kSharedOptions, kRingSize, page_size);
        if (!ring)
            return kIOReturnNoMemory;
        memset(ring->getBytesNoCopy(), 0, kRingSize);
    }
    if (!__atomic_load_n(&stateMem_, __ATOMIC_ACQUIRE)) {
        state = IOBufferMemoryDescriptor::withOptions(kSharedOptions, page_size, page_size);
        if (!state) {
            OSSafeReleaseNULL(ring);
            return kIOReturnNoMemory;
        }
        memset(state->getBytesNoCopy(), 0, page_size);
    }
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::installRingsLocked(IOBufferMemoryDescriptor *&ring, IOBufferMemoryDescriptor *&state)
{
    if (!ringMem_) {
        if (!ring)
            return kIOReturnNoMemory;
        __atomic_store_n(&ringMem_, ring, __ATOMIC_RELEASE);
        ring = nullptr;
    }
    if (!stateMem_) {
        if (!state)
            return kIOReturnNoMemory;
        __atomic_store_n(&stateMem_, state, __ATOMIC_RELEASE);
        state = nullptr;
    }
    if (!ring_.buf) {
        a80211_ring_init(&ring_, ringMem_->getBytesNoCopy(), kRingSize,
                         static_cast<volatile uint32_t *>(stateMem_->getBytesNoCopy()));
    }
    return kIOReturnSuccess;
}

void SwitchIO80211UserClient::stopLocked()
{
    monitoring_ = false;
    if (asyncArmed_) {
        releaseAsyncReference64(asyncRef_);
        asyncArmed_ = false;
    }
}

void SwitchIO80211UserClient::deliverLocked(uint32_t event, const char *ifname, const void *payload, uint32_t len)
{
    if (!monitoring_ || !ring_.buf || !ring_.state)
        return;
    if (a80211_ring_post(&ring_, event, ifname, payload, len) == 0 && asyncArmed_)
        sendAsyncResult64(asyncRef_, kIOReturnSuccess, nullptr, 0);
}

IOReturn SwitchIO80211UserClient::clientClose()
{
    if (IOCommandGate *gate = swlan::net::net_gate())
        gate->runAction(detachGated, this);
    terminate();
    return kIOReturnSuccess;
}

void SwitchIO80211UserClient::stop(IOService *provider)
{
    if (IOCommandGate *gate = swlan::net::net_gate())
        gate->runAction(detachGated, this);
    IOUserClient::stop(provider);
}

void SwitchIO80211UserClient::free()
{
    if (IOCommandGate *gate = swlan::net::net_gate())
        gate->runAction(detachGated, this);
    stopLocked();
    OSSafeReleaseNULL(ringMem_);
    OSSafeReleaseNULL(stateMem_);
    IOUserClient::free();
}

IOReturn SwitchIO80211UserClient::ensureRingGated(OSObject *, void *a0, void *a1, void *, void *)
{
    auto *c = static_cast<SwitchIO80211UserClient *>(a0);
    auto *args = static_cast<RingInstallArgs *>(a1);
    if (!c || !c->registered_ || c->isInactive())
        return kIOReturnNotAttached;
    const IOReturn r = c->installRingsLocked(args->ring, args->state);
    if (r != kIOReturnSuccess)
        return r;
    IOBufferMemoryDescriptor *md = args->type == 1 ? c->ringMem_ : (args->type == 2 ? c->stateMem_ : nullptr);
    if (!md)
        return kIOReturnBadArgument;
    md->retain();
    args->outMem = md;
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if (isInactive())
        return kIOReturnNotAttached;
    if ((type != 1 && type != 2) || !options || !memory)
        return kIOReturnBadArgument;
    IOCommandGate *gate = swlan::net::net_gate();
    if (!gate)
        return kIOReturnNotReady;
    RingInstallArgs args = {nullptr, nullptr, type, nullptr};
    const IOReturn allocErr = allocatePendingRings(args.ring, args.state);
    if (allocErr != kIOReturnSuccess)
        return allocErr;
    const IOReturn r = gate->runAction(ensureRingGated, this, &args);
    OSSafeReleaseNULL(args.ring);
    OSSafeReleaseNULL(args.state);
    if (r != kIOReturnSuccess || !args.outMem)
        return r != kIOReturnSuccess ? r : kIOReturnBadArgument;
    *memory = args.outMem;
    *options = type == 1 ? kIOMapReadOnly : 0;
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::startMonitorGated(OSObject *, void *a0, void *a1, void *, void *)
{
    auto *c = static_cast<SwitchIO80211UserClient *>(a0);
    auto *args = static_cast<RingInstallArgs *>(a1);
    if (!c || !c->registered_ || c->isInactive())
        return kIOReturnNotAttached;
    const IOReturn r = c->installRingsLocked(args->ring, args->state);
    if (r != kIOReturnSuccess)
        return r;
    a80211_ring_init(&c->ring_, c->ringMem_->getBytesNoCopy(), kRingSize,
                     static_cast<volatile uint32_t *>(c->stateMem_->getBytesNoCopy()));
    c->monitoring_ = true;
    if (c->hub_ && c->hub_->onMonitorStart)
        c->hub_->onMonitorStart(c->hub_->ctx, c);
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::stopMonitorGated(OSObject *, void *a0, void *, void *, void *)
{
    static_cast<SwitchIO80211UserClient *>(a0)->stopLocked();
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::armAsyncGated(OSObject *, void *a0, void *a1, void *, void *)
{
    auto *c = static_cast<SwitchIO80211UserClient *>(a0);
    auto *ref = static_cast<const OSAsyncReference64 *>(a1);
    if (!c || !c->registered_ || c->isInactive())
        return kIOReturnNotAttached;
    if (c->asyncArmed_)
        releaseAsyncReference64(c->asyncRef_);
    bcopy(ref, c->asyncRef_, sizeof(OSAsyncReference64));
    c->asyncArmed_ = true;
    if (c->monitoring_ && c->ring_.state &&
        __atomic_load_n(&c->ring_.state[0], __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&c->ring_.state[1], __ATOMIC_ACQUIRE)) {
        sendAsyncResult64(c->asyncRef_, kIOReturnSuccess, nullptr, 0);
    }
    return kIOReturnSuccess;
}

IOReturn SwitchIO80211UserClient::passthrough(IOExternalMethodArguments *a)
{
    if (!hub_)
        return EINVAL;
    const uint32_t size = a->structureInputDescriptor ? static_cast<uint32_t>(a->structureInputDescriptor->getLength())
                                                      : a->structureInputSize;
    if (size < 0x30 + 8 || size > 0x40000)
        return EINVAL;
    uint8_t head[8];
    uint8_t trailer[0x28];
    if (a->structureInputDescriptor) {
        IOMemoryDescriptor *md = a->structureInputDescriptor;
        if (md->prepare() != kIOReturnSuccess)
            return EFAULT;
        const bool ok = md->readBytes(0, head, 8) == 8 && md->readBytes(size - 0x28, trailer, 0x28) == 0x28;
        md->complete();
        if (!ok)
            return EFAULT;
    } else if (a->structureInput) {
        memcpy(head, a->structureInput, 8);
        memcpy(trailer, static_cast<const uint8_t *>(a->structureInput) + size - 0x28, 0x28);
    } else {
        return EINVAL;
    }

    uint32_t cmd = 0;
    uint32_t dataLen = 0;
    int32_t type = 0;
    int32_t val = 0;
    memcpy(&cmd, head, 4);
    memcpy(&dataLen, head + 4, 4);
    memcpy(&type, trailer + 0x10, 4);
    memcpy(&val, trailer + 0x14, 4);

    const uint32_t maxPayload = size - 0x30;
    if (dataLen > maxPayload)
        return EINVAL;

    const bool hasOutDesc = a->structureOutputDescriptor != nullptr;
    const uint32_t outCap =
        hasOutDesc ? a->structureOutputDescriptorSize : (a->structureOutput ? a->structureOutputSize : 0u);
    constexpr uint32_t kMaxPassthroughBuf = 0x10000u;
    if (outCap > kMaxPassthroughBuf)
        return EINVAL;

    const auto writeOut = [&](const void *src, uint32_t n) -> IOReturn {
        if (n > outCap)
            n = outCap;
        if (hasOutDesc) {
            IOMemoryDescriptor *outMd = a->structureOutputDescriptor;
            if (n) {
                if (outMd->prepare() != kIOReturnSuccess)
                    return EFAULT;
                const IOByteCount wrote = outMd->writeBytes(0, src, n);
                outMd->complete();
                if (wrote != n)
                    return EFAULT;
            }
            a->structureOutputDescriptorSize = n;
            return kIOReturnSuccess;
        }
        if (n && a->structureOutput)
            memcpy(a->structureOutput, src, n);
        a->structureOutputSize = n;
        return kIOReturnSuccess;
    };

    const auto readInPayload = [&](void *dst, uint32_t n) -> bool {
        if (!n)
            return true;
        if (a->structureInputDescriptor) {
            IOMemoryDescriptor *md = a->structureInputDescriptor;
            if (md->prepare() != kIOReturnSuccess)
                return false;
            const bool ok = md->readBytes(8, dst, n) == n;
            md->complete();
            return ok;
        }
        memcpy(dst, static_cast<const uint8_t *>(a->structureInput) + 8, n);
        return true;
    };

    if (cmd == SIOCGA80211) {
        if (!hub_->passthroughGet || !outCap)
            return EOPNOTSUPP;
        // IO80211 packs scalar GETs (req_len == 0) with dataLen == 0 and a 4-byte output pointing to &req->req_val.
        if (dataLen == 0 && outCap == sizeof(int32_t)) {
            uint32_t length = 0;
            const int err = hub_->passthroughGet(hub_->ctx, type, &val, nullptr, &length, 0);
            if (err)
                return static_cast<IOReturn>(err);
            return writeOut(&val, sizeof(val));
        }
        uint8_t stackBuf[256] = {};
        uint8_t *buf = outCap <= sizeof(stackBuf) ? stackBuf : static_cast<uint8_t *>(IOMallocZeroData(outCap));
        if (!buf)
            return ENOMEM;
        const uint32_t preCopy = dataLen < outCap ? dataLen : outCap;
        if (preCopy && !readInPayload(buf, preCopy)) {
            if (buf != stackBuf)
                IOFreeData(buf, outCap);
            return EFAULT;
        }
        uint32_t length = 0;
        const int err = hub_->passthroughGet(hub_->ctx, type, &val, buf, &length, outCap);
        IOReturn ret = err ? static_cast<IOReturn>(err) : writeOut(buf, length);
        if (buf != stackBuf)
            IOFreeData(buf, outCap);
        return ret;
    }

    if (cmd == SIOCSA80211) {
        if (!hub_->passthroughSet)
            return EOPNOTSUPP;
        const uint32_t allocLen = dataLen > outCap ? dataLen : outCap;
        uint8_t stackBuf[256] = {};
        uint8_t *buf = nullptr;
        if (allocLen) {
            buf = allocLen <= sizeof(stackBuf) ? stackBuf : static_cast<uint8_t *>(IOMallocZeroData(allocLen));
            if (!buf)
                return ENOMEM;
            if (dataLen && !readInPayload(buf, dataLen)) {
                if (buf != stackBuf)
                    IOFreeData(buf, allocLen);
                return EFAULT;
            }
        }
        const int err = hub_->passthroughSet(hub_->ctx, type, &val, buf, dataLen);
        IOReturn ret = static_cast<IOReturn>(err);
        if (!err && outCap && buf)
            ret = writeOut(buf, dataLen < outCap ? dataLen : outCap);
        if (buf && buf != stackBuf)
            IOFreeData(buf, allocLen);
        return ret;
    }

    return EOPNOTSUPP;
}

IOReturn SwitchIO80211UserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                 IOExternalMethodDispatch *, OSObject *, void *)
{
    if (isInactive())
        return kIOReturnNotAttached;
    IOCommandGate *gate = swlan::net::net_gate();
    if (!gate)
        return kIOReturnNotReady;
    switch (selector) {
    case 0:
        return passthrough(a);
    case 1:
#if defined(SWITCH_IPSW_KIND_24B119)
    case 7:
#endif
    case 5: {
        if (a->structureOutputSize < 1 || !a->structureOutput)
            return kIOReturnBadArgument;
        *static_cast<uint8_t *>(a->structureOutput) = static_cast<uint8_t>(selector == 5);
        a->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    case 2:
        if (!a->asyncReference || a->asyncReferenceCount < kOSAsyncRef64Count)
            return kIOReturnBadArgument;
        return gate->runAction(armAsyncGated, this, a->asyncReference);
    case 3: {
        RingInstallArgs args = {nullptr, nullptr, 0, nullptr};
        const IOReturn allocErr = allocatePendingRings(args.ring, args.state);
        if (allocErr != kIOReturnSuccess)
            return allocErr;
        const IOReturn r = gate->runAction(startMonitorGated, this, &args);
        OSSafeReleaseNULL(args.ring);
        OSSafeReleaseNULL(args.state);
        return r;
    }
    case 4:
        return gate->runAction(stopMonitorGated, this);
    default:
        return kIOReturnUnsupported;
    }
}

namespace swlan::net {

IOWorkLoop *ensure_net_loop()
{
    if (NetLoopState *existing = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE))
        return existing->loop;
    auto *fresh = static_cast<NetLoopState *>(IOMallocZero(sizeof(NetLoopState)));
    if (!fresh)
        return nullptr;
    fresh->owner = OSTypeAlloc(SwitchNetLoopOwner);
    fresh->loop = IOWorkLoop::workLoop();
    fresh->en0IoucLock = IOLockAlloc();
    fresh->en0IoucBuf = static_cast<uint8_t *>(IOMallocZeroData(kEn0IoucStageSize));
    if (!fresh->owner || !fresh->owner->init() || !fresh->loop || !fresh->en0IoucLock || !fresh->en0IoucBuf) {
        destroyNetLoopState(fresh);
        return nullptr;
    }
    a80211_ring_init(&fresh->en0IoucStage, fresh->en0IoucBuf, kEn0IoucStageSize, fresh->en0IoucState);
    fresh->gate = IOCommandGate::commandGate(fresh->owner);
    fresh->signal = SwitchWorkSignal::withHandler(fresh->owner, onNetSignal, fresh);
    fresh->cachedScanTimer = IOTimerEventSource::timerEventSource(fresh->owner, onCachedScanTimer);
    if (!fresh->gate || !fresh->signal || !fresh->cachedScanTimer ||
        fresh->loop->addEventSource(fresh->gate) != kIOReturnSuccess ||
        fresh->loop->addEventSource(fresh->signal) != kIOReturnSuccess ||
        fresh->loop->addEventSource(fresh->cachedScanTimer) != kIOReturnSuccess) {
        destroyNetLoopState(fresh);
        return nullptr;
    }
    NetLoopState *expected = nullptr;
    if (__atomic_compare_exchange_n(&gNetState, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh->loop;
    destroyNetLoopState(fresh);
    return expected ? expected->loop : nullptr;
}

IOWorkLoop *net_loop()
{
    NetLoopState *s = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE);
    return s ? s->loop : nullptr;
}

IOCommandGate *net_gate()
{
    NetLoopState *s = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE);
    return s ? s->gate : nullptr;
}

SwitchIO80211EventHub *awdl_event_hub()
{
    return &gAwdlHub;
}

void register_awdl_net_handler(void (*fn)(void *), void *ctx)
{
    __atomic_store_n(&gAwdlNetCtx, ctx, __ATOMIC_RELAXED);
    __atomic_store_n(&gAwdlNetHandler, fn, __ATOMIC_RELEASE);
}

namespace {

bool triggerNetBit(uint32_t bit)
{
    NetLoopState *s = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE);
    if (!s)
        return false;
    s->signal->trigger(bit);
    return true;
}

}  // namespace

void signal_awdl_net()
{
    (void)triggerNetBit(kNetBitAwdlNet);
}

bool signal_en0_events()
{
    return triggerNetBit(kNetBitEn0Events);
}

bool signal_en0_rx()
{
    return triggerNetBit(kNetBitEn0Rx);
}

void signal_addr_sync()
{
    (void)triggerNetBit(kNetBitAddrSync);
}

void schedule_cached_scan(uint32_t delay_ms)
{
    if (NetLoopState *s = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s->cachedScanDelayMs, delay_ms, __ATOMIC_RELEASE);
        s->signal->trigger(kNetBitCachedScan);
    }
}

void post_en0_iouc_event(uint32_t code, const char *ifname, const void *payload, uint32_t length)
{
    NetLoopState *s = __atomic_load_n(&gNetState, __ATOMIC_ACQUIRE);
    if (!s || !s->en0IoucLock || !s->en0IoucStage.buf || !__atomic_load_n(&gEn0Hub.head, __ATOMIC_ACQUIRE))
        return;
    IOLockLock(s->en0IoucLock);
    const int rc = a80211_ring_post(&s->en0IoucStage, code, ifname, payload, length);
    IOLockUnlock(s->en0IoucLock);
    if (rc == 0)
        s->signal->trigger(kNetBitEn0Iouc);
}

IOReturn en0_new_user_client(IOService *provider, task_t owningTask, void *securityID, UInt32 type,
                             IOUserClient **handler)
{
    if (type != 0)
        return kIOReturnUnsupported;
    if (IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess &&
        !IOTaskHasEntitlement(owningTask, "com.apple.wifi.manager-access") &&
        !IOTaskHasEntitlement(owningTask, "com.apple.wifi_awdl.event_monitor")) {
        return kIOReturnNotPrivileged;
    }
    return SwitchIO80211UserClient::openClient(provider, &gEn0Hub, owningTask, securityID, type, nullptr, handler);
}

}  // namespace swlan::net
