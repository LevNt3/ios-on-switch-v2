// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/kpi_socket.h>
#include <sys/kern_event.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_var.h>
#include <net/net_kev.h>
#include <net/kpi_interface.h>
#include <net/route.h>
#include <net/route_private.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <netinet6/in6_var.h>
#include <netinet6/nd6.h>
#include <netinet6/scope6_var.h>
#include <kern/kalloc.h>
#include "SwitchWLANAddrMonitor.h"
#include "SwitchWLANOffload.h"

extern void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));

enum {
    ADDR_SYNC_V4 = 1u << 0,
    ADDR_SYNC_V6 = 1u << 1,
    ADDR_V6_RAW_MAX = 32u,
    ADDR_KEV_BUF_SIZE = 512u,
    ADDR_MAX_MSGS_PER_SYNC = 64u,
    KEEPALIVE_RAW_MAX = 12u,
    KEEPALIVE_DATA_OFFSET = 16u,
};

_Static_assert(offsetof(struct in6_ifaddr, ia_ifa) == 0, "in6_ifaddr must start with ifaddr");
_Static_assert(KEV_MSG_HEADER_SIZE + sizeof(struct kev_in6_data) <= ADDR_KEV_BUF_SIZE,
               "kev_in6_data exceeds recv buffer");
_Static_assert(KEV_MSG_HEADER_SIZE + sizeof(struct kev_nd6_event) <= ADDR_KEV_BUF_SIZE,
               "kev_nd6_event exceeds recv buffer");

static socket_t gSock;
static switch_wlan_addr_wake_fn gWake;
static ifnet_t gIfp;
static switch_wlan_ipv4_fn gCallbackV4;
static switch_wlan_ipv6_fn gCallbackV6;
static uint32_t gLastIps[SWLAN_ARP_HOSTIP_MAX];
static unsigned gLastCount;
static bool gLastValid;
static uint8_t gLastIpv6[SWLAN_ND_HOSTIP_MAX][16];
static unsigned gLastIpv6Count;
static bool gLastIpv6Valid;
static uint32_t gForceSync;
static uint32_t gStarted;

// Runs under the socket lock; defer all drain and ifnet work onto netLoop via lock-free SwitchWorkSignal.
static void addr_kev_upcall(socket_t so, void *cookie, int waitf)
{
    (void)so;
    (void)cookie;
    (void)waitf;
    if (gWake)
        gWake();
}

static bool addr_matches_target(const struct net_event_data *link, ifnet_t ifp)
{
    const char *name = ifnet_name(ifp);
    if (!name)
        return false;
    return link->if_family == ifnet_family(ifp) && link->if_unit == ifnet_unit(ifp) &&
           strncmp(link->if_name, name, sizeof(link->if_name)) == 0;
}

static void addr_snapshot_v4(ifnet_t ifp)
{
    if (!gCallbackV4)
        return;
    ifaddr_t *list = NULL;
    if (ifnet_get_address_list_family(ifp, &list, AF_INET) != 0)
        return;

    uint32_t filtered[SWLAN_ARP_HOSTIP_MAX];
    unsigned count = 0;
    if (list) {
        for (size_t i = 0; list[i] != NULL; ++i) {
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof(sin));
            if (ifaddr_address(list[i], (struct sockaddr *)&sin, sizeof(sin)) != 0)
                continue;
            if (sin.sin_family != AF_INET)
                continue;
            swlan_arp_ipv4_append(sin.sin_addr.s_addr, filtered, &count, SWLAN_ARP_HOSTIP_MAX);
        }
        ifnet_free_address_list(list);
    }

    if (gLastValid && swlan_arp_ipv4_equal(gLastIps, gLastCount, filtered, count))
        return;
    if (count)
        memcpy(gLastIps, filtered, count * sizeof(filtered[0]));
    gLastCount = count;
    gLastValid = true;
    gCallbackV4(gLastIps, count);
}

static void addr_snapshot_v6(ifnet_t ifp)
{
    if (!gCallbackV6)
        return;
    ifaddr_t *list = NULL;
    if (ifnet_get_address_list_family(ifp, &list, AF_INET6) != 0)
        return;

    uint8_t raw[ADDR_V6_RAW_MAX][16];
    bool deprecated[ADDR_V6_RAW_MAX];
    size_t raw_count = 0;
    if (list) {
        for (size_t i = 0; list[i] != NULL && raw_count < ADDR_V6_RAW_MAX; ++i) {
            ifaddr_t ifa = list[i];
            struct sockaddr_in6 sin6;
            memset(&sin6, 0, sizeof(sin6));
            if (ifaddr_address(ifa, (struct sockaddr *)&sin6, sizeof(sin6)) != 0)
                continue;
            if (sin6.sin6_family != AF_INET6)
                continue;
            IFA_LOCK_SPIN(ifa);
            const struct in6_ifaddr *ia6 = (const struct in6_ifaddr *)(const void *)ifa;
            const uint32_t flags = (uint32_t)ia6->ia6_flags;
            IFA_UNLOCK(ifa);
            // Exclude tentative/optimistic addresses so XNU receives DAD probes before chip NDOE answers for them.
            if (flags & (IN6_IFF_TENTATIVE | IN6_IFF_OPTIMISTIC | IN6_IFF_DUPLICATED | IN6_IFF_DETACHED |
                         IN6_IFF_ANYCAST | IN6_IFF_CLAT46))
                continue;
            in6_clearscope(&sin6.sin6_addr);
            if (!swlan_nd_ipv6_usable(sin6.sin6_addr.s6_addr))
                continue;
            memcpy(raw[raw_count], sin6.sin6_addr.s6_addr, 16);
            deprecated[raw_count] = (flags & IN6_IFF_DEPRECATED) != 0u;
            ++raw_count;
        }
        ifnet_free_address_list(list);
    }

    uint8_t filtered[SWLAN_ND_HOSTIP_MAX][16];
    const unsigned count =
        swlan_nd_ipv6_prioritize((const uint8_t (*)[16])raw, deprecated, raw_count, filtered, SWLAN_ND_HOSTIP_MAX);
    if (gLastIpv6Valid &&
        swlan_nd_ipv6_equal((const uint8_t (*)[16])gLastIpv6, gLastIpv6Count, (const uint8_t (*)[16])filtered, count))
        return;
    if (count)
        memcpy(gLastIpv6, filtered, count * sizeof(filtered[0]));
    gLastIpv6Count = count;
    gLastIpv6Valid = true;
    gCallbackV6((const uint8_t (*)[16])gLastIpv6, count);
}

static unsigned addr_event_sync_mask(const uint8_t *buf, size_t recvd, ifnet_t ifp)
{
    if (recvd < KEV_MSG_HEADER_SIZE)
        return 0u;
    struct kern_event_msg hdr;
    memcpy(&hdr, buf, KEV_MSG_HEADER_SIZE);
    if (hdr.vendor_code != KEV_VENDOR_APPLE || hdr.kev_class != KEV_NETWORK_CLASS)
        return 0u;

    switch (hdr.kev_subclass) {
    case KEV_INET_SUBCLASS: {
        if (hdr.event_code != KEV_INET_NEW_ADDR && hdr.event_code != KEV_INET_CHANGED_ADDR &&
            hdr.event_code != KEV_INET_ADDR_DELETED)
            return 0u;
        if (recvd < KEV_MSG_HEADER_SIZE + sizeof(struct kev_in_data))
            return 0u;
        struct kev_in_data in_data;
        memcpy(&in_data, buf + KEV_MSG_HEADER_SIZE, sizeof(in_data));
        return addr_matches_target(&in_data.link_data, ifp) ? ADDR_SYNC_V4 : 0u;
    }
    case KEV_INET6_SUBCLASS: {
        if (hdr.event_code != KEV_INET6_NEW_USER_ADDR && hdr.event_code != KEV_INET6_CHANGED_ADDR &&
            hdr.event_code != KEV_INET6_ADDR_DELETED && hdr.event_code != KEV_INET6_NEW_LL_ADDR &&
            hdr.event_code != KEV_INET6_NEW_RTADV_ADDR)
            return 0u;
        if (recvd < KEV_MSG_HEADER_SIZE + sizeof(struct kev_in6_data))
            return 0u;
        struct kev_in6_data in6_data;
        memcpy(&in6_data, buf + KEV_MSG_HEADER_SIZE, sizeof(in6_data));
        return addr_matches_target(&in6_data.link_data, ifp) ? ADDR_SYNC_V6 : 0u;
    }
    case KEV_ND6_SUBCLASS: {
        if (hdr.event_code != KEV_ND6_DAD_SUCCESS && hdr.event_code != KEV_ND6_DAD_FAILURE &&
            hdr.event_code != KEV_ND6_ADDR_DETACHED && hdr.event_code != KEV_ND6_ADDR_DEPRECATED &&
            hdr.event_code != KEV_ND6_ADDR_EXPIRED)
            return 0u;
        if (recvd < KEV_MSG_HEADER_SIZE + sizeof(struct kev_nd6_event))
            return 0u;
        struct kev_nd6_event nd6_data;
        memcpy(&nd6_data, buf + KEV_MSG_HEADER_SIZE, sizeof(nd6_data));
        return addr_matches_target(&nd6_data.link_data, ifp) ? ADDR_SYNC_V6 : 0u;
    }
    default:
        return 0u;
    }
}

void switch_wlan_addr_monitor_sync(void)
{
    socket_t so = __atomic_load_n(&gSock, __ATOMIC_ACQUIRE);
    ifnet_t ifp = gIfp;
    if (!so || !ifp)
        return;

    const bool forced = __atomic_exchange_n(&gForceSync, 0u, __ATOMIC_ACQ_REL) != 0u;
    bool need_v4 = forced;
    bool need_v6 = forced;
    bool more = false;
    unsigned transient_errors = 0;
    unsigned msgs = 0;

    for (;;) {
        if (msgs >= ADDR_MAX_MSGS_PER_SYNC) {
            more = true;
            break;
        }
        uint8_t buf[ADDR_KEV_BUF_SIZE];
        struct iovec iov;
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        size_t recvd = 0;
        const errno_t err = sock_receive(so, &msg, MSG_DONTWAIT, &recvd);
        if (err == EWOULDBLOCK)
            break;
        if (err == ENOBUFS) {
            need_v4 = true;
            need_v6 = true;
            if (++transient_errors >= 4u)
                break;
            continue;
        }
        if (err != 0) {
            if (err != EINTR || ++transient_errors >= 4u)
                break;
            continue;
        }
        transient_errors = 0;
        if (recvd == 0)
            break;
        ++msgs;
        const unsigned sync = addr_event_sync_mask(buf, recvd, ifp);
        if (sync & ADDR_SYNC_V4)
            need_v4 = true;
        if (sync & ADDR_SYNC_V6)
            need_v6 = true;
    }

    if (need_v4)
        addr_snapshot_v4(ifp);
    if (need_v6)
        addr_snapshot_v6(ifp);
    if (more && gWake)
        gWake();
}

int switch_wlan_addr_monitor_start(ifnet_t ifp, switch_wlan_ipv4_fn ipv4_cb, switch_wlan_ipv6_fn ipv6_cb,
                                   switch_wlan_addr_wake_fn wake_cb)
{
    if (!ifp || (!ipv4_cb && !ipv6_cb) || !wake_cb)
        return EINVAL;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u)
        return 0;

    gIfp = ifp;
    gCallbackV4 = ipv4_cb;
    gCallbackV6 = ipv6_cb;
    gWake = wake_cb;

    socket_t so = NULL;
    errno_t err = sock_socket(PF_SYSTEM, SOCK_RAW, SYSPROTO_EVENT, addr_kev_upcall, NULL, &so);
    if (err != 0 || !so) {
        IOLog("SwitchWLAN: addr monitor sock_socket failed (%d)\n", err);
        gWake = NULL;
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return err ? err : EIO;
    }

    struct kev_request req;
    memset(&req, 0, sizeof(req));
    req.vendor_code = KEV_VENDOR_APPLE;
    req.kev_class = KEV_NETWORK_CLASS;
    req.kev_subclass = KEV_ANY_SUBCLASS;
    err = sock_ioctl(so, SIOCSKEVFILT, &req);
    if (err != 0) {
        IOLog("SwitchWLAN: addr monitor SIOCSKEVFILT failed (%d)\n", err);
        sock_close(so);
        gWake = NULL;
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return err;
    }

    __atomic_store_n(&gSock, so, __ATOMIC_RELEASE);
    __atomic_store_n(&gForceSync, 1u, __ATOMIC_RELEASE);
    gWake();
    return 0;
}

static bool keepalive_extract_lladdr(const struct rtentry *llrt, ifnet_t ifp, uint8_t dst_mac[6])
{
    if (!(llrt->rt_flags & RTF_UP) || !(llrt->rt_flags & RTF_LLINFO) || llrt->rt_ifp != ifp)
        return false;
    const struct sockaddr *gw = llrt->rt_gateway;
    if (!gw || gw->sa_family != AF_LINK)
        return false;
    const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)(const void *)gw;
    if (sdl->sdl_alen != 6u || sdl->sdl_len < offsetof(struct sockaddr_dl, sdl_data) + (size_t)sdl->sdl_nlen + 6u)
        return false;
    const uint8_t *mac = (const uint8_t *)CONST_LLADDR(sdl);
    if (((unsigned)mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u)
        return false;
    memcpy(dst_mac, mac, 6u);
    return true;
}

static bool keepalive_resolve_route_mac(ifnet_t ifp, struct sockaddr *dst, uint8_t dst_mac[6])
{
    struct rtentry *rt = rtalloc1_scoped(dst, 0, RTF_CLONING | RTF_PRCLONING, ifp->if_index);
    if (!rt)
        return false;

    bool resolved = false;
    bool need_gw_lookup = false;
    struct sockaddr_storage gw_copy;
    memset(&gw_copy, 0, sizeof(gw_copy));

    RT_LOCK(rt);
    if ((rt->rt_flags & RTF_UP) && rt->rt_ifp == ifp) {
        if (rt->rt_flags & RTF_GATEWAY) {
            struct rtentry *gwrt = rt->rt_gwroute;
            if (gwrt && gwrt != rt) {
                RT_LOCK_SPIN(gwrt);
                resolved = keepalive_extract_lladdr(gwrt, ifp, dst_mac);
                RT_UNLOCK(gwrt);
            }
            if (!resolved && rt->rt_gateway &&
                (rt->rt_gateway->sa_family == AF_INET || rt->rt_gateway->sa_family == AF_INET6) &&
                rt->rt_gateway->sa_len >=
                    (rt->rt_gateway->sa_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6)) &&
                rt->rt_gateway->sa_len <= sizeof(gw_copy)) {
                memcpy(&gw_copy, rt->rt_gateway, rt->rt_gateway->sa_len);
                need_gw_lookup = true;
            }
        } else {
            resolved = keepalive_extract_lladdr(rt, ifp, dst_mac);
        }
    }
    RT_UNLOCK(rt);
    rtfree(rt);

    if (resolved || !need_gw_lookup)
        return resolved;

    struct rtentry *llrt = rtalloc1_scoped((struct sockaddr *)&gw_copy, 0, RTF_CLONING | RTF_PRCLONING, ifp->if_index);
    if (!llrt)
        return false;
    RT_LOCK_SPIN(llrt);
    resolved = keepalive_extract_lladdr(llrt, ifp, dst_mac);
    RT_UNLOCK(llrt);
    rtfree(llrt);
    return resolved;
}

static bool keepalive_resolve_ipv4_mac(ifnet_t ifp, const uint8_t dst_ip[4], uint8_t dst_mac[6])
{
    if ((dst_ip[0] & 0xF0u) == 0xE0u) {
        dst_mac[0] = 0x01u;
        dst_mac[1] = 0x00u;
        dst_mac[2] = 0x5Eu;
        dst_mac[3] = (uint8_t)(dst_ip[1] & 0x7Fu);
        dst_mac[4] = dst_ip[2];
        dst_mac[5] = dst_ip[3];
        return true;
    }
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    memcpy(&sin.sin_addr.s_addr, dst_ip, 4u);
    return keepalive_resolve_route_mac(ifp, (struct sockaddr *)&sin, dst_mac);
}

static bool keepalive_resolve_ipv6_mac(ifnet_t ifp, const uint8_t dst_ip[16], uint8_t dst_mac[6])
{
    if (dst_ip[0] == 0xFFu) {
        dst_mac[0] = 0x33u;
        dst_mac[1] = 0x33u;
        dst_mac[2] = dst_ip[12];
        dst_mac[3] = dst_ip[13];
        dst_mac[4] = dst_ip[14];
        dst_mac[5] = dst_ip[15];
        return true;
    }
    struct sockaddr_in6 sin6;
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_len = sizeof(sin6);
    sin6.sin6_family = AF_INET6;
    memcpy(sin6.sin6_addr.s6_addr, dst_ip, 16u);
    if (in6_setscope(&sin6.sin6_addr, ifp, NULL) != 0)
        return false;
    return keepalive_resolve_route_mac(ifp, (struct sockaddr *)&sin6, dst_mac);
}

unsigned switch_wlan_collect_keepalives(ifnet_t ifp, const uint8_t src_mac[6], struct swlan_keepalive_frame *out,
                                        unsigned max_out, struct swlan_tcp_keepalive *tcp_out, unsigned tcp_max,
                                        unsigned *tcp_count)
{
    if (tcp_count)
        *tcp_count = 0u;
    const bool want_mka = out != NULL && max_out > 0u;
    const bool want_tcp = tcp_out != NULL && tcp_max > 0u;
    if (!ifp || (!want_mka && !want_tcp) || (want_mka && !src_mac))
        return 0u;

    const size_t raw_bytes = KEEPALIVE_RAW_MAX * sizeof(struct ifnet_keepalive_offload_frame);
    struct ifnet_keepalive_offload_frame *raw =
        (struct ifnet_keepalive_offload_frame *)kalloc_data_tag(raw_bytes, Z_WAITOK | Z_ZERO, VM_KERN_MEMORY_BSD);
    if (!raw)
        return 0u;

    u_int32_t used = 0;
    const errno_t err = ifnet_get_keepalive_offload_frames(ifp, raw, KEEPALIVE_RAW_MAX, KEEPALIVE_DATA_OFFSET, &used);
    if (err != 0 || used == 0u) {
        kfree_data(raw, raw_bytes);
        return 0u;
    }
    if (used > KEEPALIVE_RAW_MAX)
        used = KEEPALIVE_RAW_MAX;

    const unsigned mka_cap = want_mka ? max_out : 0u;
    const unsigned tcp_cap = want_tcp ? tcp_max : 0u;
    unsigned count = 0u;
    unsigned tcount = 0u;
    for (u_int32_t i = 0u; i < used && (count < mka_cap || tcount < tcp_cap); ++i) {
        const struct ifnet_keepalive_offload_frame *f = &raw[i];
        if (f->interval == 0u || f->length <= KEEPALIVE_DATA_OFFSET ||
            f->length > IFNET_KEEPALIVE_OFFLOAD_FRAME_DATA_SIZE)
            continue;

        const uint8_t *ip = f->data + KEEPALIVE_DATA_OFFSET;
        const size_t ip_len = (size_t)f->length - KEEPALIVE_DATA_OFFSET;
        if (f->type == IFNET_KEEPALIVE_OFFLOAD_FRAME_TCP) {
            if (f->ether_type == IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV4 && tcount < tcp_cap) {
                if (ip_len < 40u || (ip[0] >> 4) != 4u || ip[9] != 6u)
                    continue;
                uint8_t dst_mac[6];
                if (!keepalive_resolve_ipv4_mac(ifp, ip + 16, dst_mac))
                    continue;
                if (swlan_tcpka_parse_ipv4_probe(ip, ip_len, dst_mac, f->interval, f->keep_retry, f->keep_cnt,
                                                 &tcp_out[tcount])) {
                    ++tcount;
                    continue;
                }
            }
            if (f->ether_type != IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV6)
                continue;
            // Broadcom tcpka_conn_add is IPv4-only; offload IPv6 TCP keepalives through mkeep_alive below.
        }
        if (count >= mka_cap)
            continue;
        if (14u + ip_len > SWLAN_KEEPALIVE_MAX_ETH_LEN)
            continue;

        uint8_t dst_mac[6];
        uint16_t ethertype = 0u;
        if (f->ether_type == IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV4) {
            if (ip_len < 20u || (ip[0] >> 4) != 4u)
                continue;
            if (!keepalive_resolve_ipv4_mac(ifp, ip + 16, dst_mac))
                continue;
            ethertype = 0x0800u;
        } else if (f->ether_type == IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV6) {
            if (ip_len < 40u || (ip[0] >> 4) != 6u)
                continue;
            if (!keepalive_resolve_ipv6_mac(ifp, ip + 24, dst_mac))
                continue;
            ethertype = 0x86DDu;
        } else {
            continue;
        }

        const size_t eth_len = swlan_keepalive_frame_build_eth(out[count].eth, sizeof(out[count].eth), dst_mac, src_mac,
                                                               ethertype, ip, ip_len);
        if (!eth_len)
            continue;
        out[count].interval_sec = f->interval;
        out[count].length = (uint16_t)eth_len;
        ++count;
    }

    kfree_data(raw, raw_bytes);
    if (tcp_count)
        *tcp_count = tcount;
    return count;
}

int switch_wlan_notify_tcp_keepalive_timeout(ifnet_t ifp, const struct swlan_tcp_keepalive *ka)
{
    if (!ifp || !ka || ka->src_port == 0u || ka->dst_port == 0u)
        return EINVAL;
    if (((unsigned)ka->src_ip[0] | ka->src_ip[1] | ka->src_ip[2] | ka->src_ip[3]) == 0u ||
        ((unsigned)ka->dst_ip[0] | ka->dst_ip[1] | ka->dst_ip[2] | ka->dst_ip[3]) == 0u)
        return EINVAL;

    struct ifnet_keepalive_offload_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.type = IFNET_KEEPALIVE_OFFLOAD_FRAME_TCP;
    frame.ether_type = IFNET_KEEPALIVE_OFFLOAD_FRAME_ETHERTYPE_IPV4;
    // XNU inp_matches_kao_frame compares local/remote_addr in network byte order and ports in host byte order.
    memcpy(frame.local_addr, ka->src_ip, 4u);
    memcpy(frame.remote_addr, ka->dst_ip, 4u);
    frame.local_port = ka->src_port;
    frame.remote_port = ka->dst_port;
    return (int)ifnet_notify_tcp_keepalive_offload_timeout(ifp, &frame);
}
