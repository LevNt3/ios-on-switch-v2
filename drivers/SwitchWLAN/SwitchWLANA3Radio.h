/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_WLAN_A3_RADIO_H
#define SWITCH_WLAN_A3_RADIO_H

#include "SwitchWLANAwdlRadio.h"
#include "firmware/a3/abi.h"

using switch_a3_control_done_fn = void (*)(int error, const void *reply, size_t returned, uint64_t before_ns,
                                           uint64_t after_ns, void *ctx);
using switch_a3_station_prepare_done_fn = void (*)(int error, void *ctx);

void switch_wlan_a3_radio_attach(const switch_a3_caps *caps, const uint8_t mac[6], int d11n, uint16_t firstRing,
                                 unsigned ringCount);
void switch_wlan_a3_radio_lost(void);
void switch_wlan_a3_radio_power(bool on);
void switch_wlan_a3_radio_station_prepare_async(switch_a3_station_prepare_done_fn done, void *ctx);
void switch_wlan_a3_radio_station_resume(void);
void switch_wlan_a3_radio_work(void);
void switch_wlan_a3_radio_expire_tx(void);
bool switch_wlan_a3_radio_caps(swlan_awdl_caps *caps);
bool switch_wlan_a3_radio_present(void);
int switch_wlan_a3_radio_close(void);
int switch_wlan_a3_radio_state(swlan_awdl_state *state);
int switch_wlan_a3_radio_clock(void);
int switch_wlan_a3_radio_refresh(void);
int switch_wlan_a3_radio_rx(swlan_rx_fn fn, void *context);
int switch_wlan_a3_radio_eth_rx(swlan_eth_rx_fn copyFn, swlan_rx_loan_fn loanFn, void *context);
int switch_wlan_a3_radio_fullmac_events(swlan_awdl_fm_evt_fn fn, void *context);
int switch_wlan_a3_radio_filter(const uint8_t address[6], const uint8_t bssid[6], uint16_t ethertype);
int switch_wlan_a3_radio_schedule(const swlan_chan_seq *schedule);
int switch_wlan_a3_radio_tx(const swlan_tx_req *request);
int switch_wlan_a3_radio_tx_eth(swlan_tx_copy_fn copyPayload, void *context, size_t length);
unsigned switch_wlan_a3_radio_tx_eth_batch(swlan_tx_batch_next_fn next, void *context, unsigned max);
int switch_wlan_a3_radio_tx_ready(swlan_tx_ready_fn fn, void *context);
void switch_wlan_a3_radio_tx_wake(void);
bool switch_wlan_a3_radio_tx_allowed(const uint8_t *envelope, size_t length);
bool switch_wlan_a3_radio_frame(const uint8_t *frame, size_t length);
bool switch_wlan_a3_radio_rx_eth_loan(uint8_t *base, uint32_t offset, size_t length, size_t bufferSize, uint32_t id,
                                      swlan_rx_release_fn release, void *releaseContext);
void switch_wlan_a3_radio_dma_ready(void);

void switch_wlan_a3_schedule_work(void);
void switch_wlan_a3_arm_timer(uint64_t deadline_ns);
void switch_wlan_a3_cancel_timer(void);
void switch_wlan_a3_control_async(const void *request, size_t length, size_t reply_capacity,
                                  switch_a3_control_done_fn done, void *ctx);
int switch_wlan_a3_dma_tx(const uint8_t *envelope, size_t length);
int switch_wlan_a3_dma_tx_direct(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx);
unsigned switch_wlan_a3_dma_tx_direct_batch(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx,
                                            unsigned max, int *lastError);
int switch_wlan_a3_transport_idle(void);
void switch_wlan_a3_notify(const swlan_awdl_event *event);

#endif
