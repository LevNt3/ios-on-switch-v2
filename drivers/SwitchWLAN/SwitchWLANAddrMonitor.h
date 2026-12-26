// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WLAN_ADDR_MONITOR_H
#define SWITCH_WLAN_ADDR_MONITOR_H

#include <net/kpi_interface.h>
#include <stdint.h>
#include "SwitchWLANStation.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*switch_wlan_ipv4_fn)(const uint32_t *ips_be, unsigned count);
typedef void (*switch_wlan_ipv6_fn)(const uint8_t (*ips)[16], unsigned count);
typedef void (*switch_wlan_addr_wake_fn)(void);

int switch_wlan_addr_monitor_start(ifnet_t ifp, switch_wlan_ipv4_fn ipv4_cb, switch_wlan_ipv6_fn ipv6_cb,
                                   switch_wlan_addr_wake_fn wake_cb);
void switch_wlan_addr_monitor_sync(void);
unsigned switch_wlan_collect_keepalives(ifnet_t ifp, const uint8_t src_mac[6], struct swlan_keepalive_frame *out,
                                        unsigned max_out, struct swlan_tcp_keepalive *tcp_out, unsigned tcp_max,
                                        unsigned *tcp_count);
int switch_wlan_notify_tcp_keepalive_timeout(ifnet_t ifp, const struct swlan_tcp_keepalive *ka);

#ifdef __cplusplus
}
#endif

#endif
