/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_WLAN_A3_CLOCK_H
#define SWITCH_WLAN_A3_CLOCK_H

#include "SwitchWLANA3Radio.h"
#include "firmware/a3/wire.h"

struct SwitchWLANA3Job {
    switch_a3_control control;
    uint8_t payload[sizeof(switch_a3_schedule)];
    uint32_t lifetime;
};

using switch_a3_exchange_done_fn = void (*)(int error, const switch_a3_reply &reply, uint64_t before_ns,
                                            uint64_t after_ns, void *ctx);
using switch_a3_calibrate_done_fn = void (*)(int error, const swlan_awdl_clock_sample &sample,
                                             const switch_a3_reply &reply, void *ctx);

void switch_wlan_a3_exchange_async(const SwitchWLANA3Job &job, switch_a3_exchange_done_fn done, void *ctx);
void switch_wlan_a3_exchange_cancel(void);
bool switch_wlan_a3_clock_valid(const swlan_awdl_clock_sample &sample, uint64_t now_ns);
int switch_wlan_a3_firmware_error(int status);
void switch_wlan_a3_calibrate_async(SwitchWLANA3Job job, const swlan_awdl_clock_sample &previous,
                                    bool (*current)(uint32_t, uint32_t, uint32_t), switch_a3_calibrate_done_fn done,
                                    void *ctx);

#endif
