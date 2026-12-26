// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <net/kpi_interface.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int switch_wlan_awdl_neighbor_update(ifnet_t ifp, const uint8_t address[6], int present, int8_t rssi,
                                     uint32_t *route_flags);
#ifdef __cplusplus
}
#endif
