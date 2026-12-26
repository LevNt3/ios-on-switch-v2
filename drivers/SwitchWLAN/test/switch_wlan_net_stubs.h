// Host stand-ins for what drivers/SwitchWLAN/SwitchWLANNet.cpp takes from the kernel and from IONetworkingFamily, for
// switch_wlan_net_test.cpp. BUILD.bazel points the kernel's headers and the generated Original*.h here (host_shims).
// mbufs are host allocations with a byte counter on every copy out of or into them, so the test can tell how many
// times each frame was copied. The family's interface is the test's model of IOEthernetInterface's queues.
#ifndef SWITCH_TEST_SWITCH_WLAN_NET_STUBS_H
#define SWITCH_TEST_SWITCH_WLAN_NET_STUBS_H
#define SWITCH_WLAN_NET_HOST_TEST 1
#include <deque>
#include <functional>
#include "drivers/SwitchWLAN/test/switch_wlan_common_stubs.h"

inline std::vector<std::string> gLog;

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    swlan_test_append_log(gLog, format, ap);
    va_end(ap);
}

// The tests are single-threaded: the lock only checks that the driver pairs its calls.
struct IOLock {
    int held = 0;
};

inline int gLocksHeld;

inline IOLock *IOLockAlloc()
{
    return new IOLock;
}

inline void IOLockFree(IOLock *l)
{
    delete l;
}

inline void IOLockLock(IOLock *l)
{
    ++l->held;
    ++gLocksHeld;
}

inline void IOLockUnlock(IOLock *l)
{
    --l->held;
    --gLocksHeld;
}

inline uint64_t mach_absolute_time()
{
    return 0;
}

// ---- mbufs: a packet is a chain of buffers of kMbufRoom bytes, linked to the next packet by nextpkt ------------------
struct mbuf {
    unsigned char room[2048];
    unsigned char *ext = nullptr;
    size_t extSize = 0;
    void (*extFree)(caddr_t, u_int, caddr_t) = nullptr;
    caddr_t extArg = nullptr;
    size_t lead = 0, len = 0;
    mbuf *next = nullptr, *nextpkt = nullptr;
    size_t pktlen = 0;
};

using mbuf_t = mbuf *;

enum {
    MBUF_DONTWAIT = 1,
    MBUF_TYPE_DATA = 1
};

inline size_t gMbufRoom = 2048;  // a buffer's size (the test makes it small to force chains)
inline size_t gMbufCopied;       // bytes copied out of mbufs (transmit)
inline size_t gMbufLive;         // buffers allocated and not yet freed
inline bool gMbufExhausted;      // the next allocation fails

inline errno_t mbuf_allocpacket(int, size_t length, unsigned *, mbuf_t *out)
{
    if (gMbufExhausted)
        return 12;
    const size_t count = length > gMbufRoom ? (length + gMbufRoom - 1) / gMbufRoom : 1;
    mbuf_t head = nullptr, *at = &head;
    for (size_t i = 0; i < count; ++i, at = &(*at)->next) {
        *at = new mbuf;
        ++gMbufLive;
    }
    *out = head;
    return 0;
}

inline errno_t mbuf_gethdr(int, int, mbuf_t *out)
{
    if (gMbufExhausted)
        return 12;
    *out = new mbuf;
    ++gMbufLive;
    return 0;
}

inline errno_t mbuf_attachcluster(int, int, mbuf_t *mbuf, caddr_t extbuf, void (*extfree)(caddr_t, u_int, caddr_t),
                                  size_t extsize, caddr_t extarg)
{
    if (!mbuf || !*mbuf || !extbuf || !extfree || !extsize)
        return 22;
    (*mbuf)->ext = reinterpret_cast<unsigned char *>(extbuf);
    (*mbuf)->extSize = extsize;
    (*mbuf)->extFree = extfree;
    (*mbuf)->extArg = extarg;
    (*mbuf)->lead = 0;
    (*mbuf)->len = 0;
    return 0;
}

inline mbuf_t mbuf_next(mbuf_t m)
{
    return m->next;
}

inline size_t mbuf_maxlen(mbuf_t m)
{
    return m->ext ? m->extSize : gMbufRoom;
}

inline size_t mbuf_leadingspace(mbuf_t m)
{
    return m->lead;
}

inline void *mbuf_datastart(mbuf_t m)
{
    return m->ext ? m->ext : m->room;
}

inline void *mbuf_data(mbuf_t m)
{
    return (m->ext ? m->ext : m->room) + m->lead;
}

inline errno_t mbuf_setdata(mbuf_t m, void *data, size_t len)
{
    unsigned char *base = m->ext ? m->ext : m->room;
    m->lead = static_cast<size_t>(static_cast<unsigned char *>(data) - base);
    m->len = len;
    return 0;
}

inline errno_t mbuf_setlen(mbuf_t m, size_t len)
{
    m->len = len;
    return 0;
}

inline void mbuf_pkthdr_setlen(mbuf_t m, size_t len)
{
    m->pktlen = len;
}

inline size_t mbuf_pkthdr_len(mbuf_t m)
{
    return m->pktlen;
}

inline mbuf_t mbuf_nextpkt(mbuf_t m)
{
    return m->nextpkt;
}

inline void mbuf_setnextpkt(mbuf_t m, mbuf_t next)
{
    m->nextpkt = next;
}

inline void mbuf_freem(mbuf_t m)
{
    while (m) {
        mbuf_t n = m->next;
        if (m->extFree)
            m->extFree(reinterpret_cast<caddr_t>(m->ext), static_cast<u_int>(m->extSize), m->extArg);
        delete m;
        --gMbufLive;
        m = n;
    }
}

inline int mbuf_freem_list(mbuf_t m)
{
    int n = 0;
    while (m) {
        mbuf_t next = m->nextpkt;
        mbuf_freem(m);
        m = next;
        ++n;
    }
    return n;
}

inline errno_t mbuf_copydata(mbuf_t m, size_t offset, size_t length, void *out)
{
    auto *dst = static_cast<unsigned char *>(out);
    for (; m && length; m = m->next) {
        if (offset >= m->len) {
            offset -= m->len;
            continue;
        }
        const size_t take = m->len - offset < length ? m->len - offset : length;
        memcpy(dst, m->room + m->lead + offset, take);
        gMbufCopied += take;
        dst += take;
        length -= take;
        offset = 0;
    }
    return length ? 22 : 0;
}

// ---- the ifnet ------------------------------------------------------------------------------------------------------
struct sockaddr {
    uint8_t sa_len;
    uint8_t sa_family;
    char sa_data[14];
};

struct ifreq {
    char ifr_name[16];

    union {
        struct sockaddr ifru_addr;
        int ifru_intval;
        uint32_t ifru_tcp_kao_max;
    } ifr_ifru;
};

#define ifr_addr        ifr_ifru.ifru_addr
#define ifr_intval      ifr_ifru.ifru_intval
#define ifr_tcp_kao_max ifr_ifru.ifru_tcp_kao_max

struct ifnet {
    unsigned starts = 0, purges = 0, lladdrSets = 0;
    uint32_t errorsOut = 0;
    uint8_t lladdr[6] = {};
    int linkQuality = -1;
    uint16_t enqueueMultiQlen = 0, enqueueMultiTimeoutUs = 0;
};

using ifnet_t = ifnet *;

extern "C" inline void ifnet_enqueue_multi_setup(ifnet_t ifp, uint16_t delay_qlen, uint16_t delay_timeout)
{
    if (!ifp)
        return;
    ifp->enqueueMultiQlen = delay_qlen;
    ifp->enqueueMultiTimeoutUs = delay_timeout;
}

inline errno_t ifnet_start(ifnet_t ifp)
{
    ++ifp->starts;
    return 0;
}

inline errno_t ifnet_purge(ifnet_t ifp)
{
    ++ifp->purges;
    return 0;
}

inline errno_t ifnet_set_lladdr(ifnet_t ifp, const void *lladdr, size_t len)
{
    if (!ifp || !lladdr || len != 6)
        return 22;
    memcpy(ifp->lladdr, lladdr, 6);
    ++ifp->lladdrSets;
    return 0;
}

inline errno_t ifnet_stat_increment_out(ifnet_t ifp, uint32_t, uint32_t, uint32_t errors)
{
    ifp->errorsOut += errors;
    return 0;
}

inline errno_t ifnet_set_link_quality(ifnet_t ifp, int quality)
{
    if (!ifp)
        return 22;
    ifp->linkQuality = quality;
    return 0;
}

// ---- IONetworkingFamily, as SwitchWLANNet.cpp uses it ---------------------------------------------------------------
class IOEthernetController {
public:
    struct Report {
        UInt32 status;
        UInt64 speed;
    };

    std::vector<Report> reports;
    std::function<void()> onSetLinkStatus;

    bool setLinkStatus(UInt32 status, const IONetworkMedium * = nullptr, UInt64 speed = 0, OSData * = nullptr)
    {
        reports.push_back({status, speed});
        if (onSetLinkStatus)
            onSetLinkStatus();
        return true;
    }
};

// The interface's two queues: the stack's output queue (frames the test hands it) and the input queue
// (enqueueInputPacket), flushed to `delivered` as the stack's input.
class IOEthernetInterface {
public:
    ifnet ifp;
    bool attached = true;
    bool outputHalted = true;  // IONetworkInterface::init leaves the start thread halted
    std::deque<mbuf_t> output;
    std::vector<mbuf_t> input, delivered;
    std::vector<UInt32> flushSizes;
    unsigned flushes = 0, dequeues = 0;
    uint64_t rateOutMax = 0, rateInMax = 0, rateOutEff = 0, rateInEff = 0;

    void reportDataTransferRates(uint64_t outputRateMax, uint64_t inputRateMax, uint64_t outputRateEffective = 0,
                                 uint64_t inputRateEffective = 0)
    {
        rateOutMax = outputRateMax;
        rateInMax = inputRateMax;
        rateOutEff = outputRateEffective;
        rateInEff = inputRateEffective;
    }

    IOReturn enqueueInputPacket(mbuf_t m, void * = nullptr, IOOptionBits = 0)
    {
        if (!attached) {
            mbuf_freem(m);
            return kIOReturnNotAttached;
        }
        input.push_back(m);
        return kIOReturnSuccess;
    }

    UInt32 flushInputQueue()
    {
        const auto n = static_cast<UInt32>(input.size());
        if (n) {
            ++flushes;
            flushSizes.push_back(n);
        }
        delivered.insert(delivered.end(), input.begin(), input.end());
        input.clear();
        return n;
    }

    IOReturn dequeueOutputPackets(uint32_t max, mbuf_t *head, mbuf_t *tail = nullptr, uint32_t *count = nullptr,
                                  uint64_t *bytes = nullptr)
    {
        ++dequeues;
        if (output.empty())
            return kIOReturnNoFrames;
        mbuf_t first = nullptr, last = nullptr;
        uint32_t n = 0;
        while (n < max && !output.empty()) {
            mbuf_t m = output.front();
            output.pop_front();
            if (last)
                last->nextpkt = m;
            else
                first = m;
            last = m;
            ++n;
        }
        *head = first;
        if (tail)
            *tail = last;
        if (count)
            *count = n;
        if (bytes)
            *bytes = 0;
        return kIOReturnSuccess;
    }

    IOReturn startOutputThread(IOOptionBits = 0)
    {
        if (!attached)
            return kIOReturnNotAttached;
        outputHalted = false;
        ifnet_start(&ifp);
        return kIOReturnSuccess;
    }

    ifnet_t getIfnet() const
    {
        return attached ? const_cast<ifnet *>(&ifp) : nullptr;
    }
};

#endif
