// Host stand-ins for drivers/SwitchWLAN/SwitchWLANApple80211.cpp, for switch_wlan_apple80211_{21H461,24B119}_test.
#ifndef SWITCH_TEST_SWITCH_WLAN_APPLE80211_STUBS_H
#define SWITCH_TEST_SWITCH_WLAN_APPLE80211_STUBS_H

#include <atomic>
#include <cerrno>
#include <mutex>
#include <sys/types.h>
#include "drivers/SwitchWLAN/test/switch_wlan_common_stubs.h"

constexpr uint32_t KEV_VENDOR_APPLE = 1;
constexpr int IFM_IEEE80211 = 0x80;
constexpr int IFM_AUTO = 0;
constexpr int IFM_AVALID = 0x1;
constexpr int IFM_ACTIVE = 0x2;

#ifndef SIOCGIFMEDIA64
#define SIOCGIFMEDIA64 0xc02c6938UL
#endif
#ifndef SIOCGIFMEDIA
#define SIOCGIFMEDIA SIOCGIFMEDIA64
#endif

struct __attribute__((packed)) ifmediareq64 {
    char ifm_name[16];
    int ifm_current;
    int ifm_mask;
    int ifm_status;
    int ifm_active;
    int ifm_count;
    user_addr_t ifmu_ulist;
};

struct ifnet {
    char name[8] = "en";
    uint32_t unit = 0;
};

using ifnet_t = ifnet *;
struct mbuf;
using mbuf_t = mbuf *;

inline const char *ifnet_name(ifnet_t ifp)
{
    return ifp->name;
}

inline uint32_t ifnet_unit(ifnet_t ifp)
{
    return ifp->unit;
}

struct kev_d_vectors {
    uint32_t data_length;
    void *data_ptr;
};

struct kev_msg {
    uint32_t vendor_code;
    uint32_t kev_class;
    uint32_t kev_subclass;
    uint32_t event_code;
    kev_d_vectors dv[5];
};

struct PostedEvent {
    uint32_t code;
    std::string ifname;
    std::vector<uint8_t> payload;
};

inline std::vector<PostedEvent> gPostedEvents;

extern "C" int kev_post_msg(struct kev_msg *msg);

struct IOLock {
    std::mutex mu;
};

inline thread_local unsigned gApple80211LocksHeld = 0;
inline std::atomic<unsigned> gApple80211CopyLockViolations{0};

inline IOLock *IOLockAlloc()
{
    return new IOLock;
}

inline void IOLockFree(IOLock *l)
{
    delete l;
}

__attribute__((no_thread_safety_analysis)) inline void IOLockLock(IOLock *l)
{
    l->mu.lock();
    ++gApple80211LocksHeld;
}

__attribute__((no_thread_safety_analysis)) inline void IOLockUnlock(IOLock *l)
{
    --gApple80211LocksHeld;
    l->mu.unlock();
}

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *, ...)
{}

inline uint64_t gNowNs;

inline uint64_t mach_absolute_time()
{
    return gNowNs;
}

inline uint64_t mach_continuous_time()
{
    return gNowNs;
}

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = gNowNs + static_cast<uint64_t>(interval) * scale;
}

inline int copyin(user_addr_t src, void *dst, size_t len)
{
    if (gApple80211LocksHeld != 0)
        gApple80211CopyLockViolations.fetch_add(1u, std::memory_order_relaxed);
    if (!src && len)
        return EFAULT;
    if (len)
        std::memcpy(dst, reinterpret_cast<const void *>(src), len);
    return 0;
}

inline int copyout(const void *src, user_addr_t dst, size_t len)
{
    if (gApple80211LocksHeld != 0)
        gApple80211CopyLockViolations.fetch_add(1u, std::memory_order_relaxed);
    if (!dst && len)
        return EFAULT;
    if (len)
        std::memcpy(reinterpret_cast<void *>(dst), src, len);
    return 0;
}

#endif
