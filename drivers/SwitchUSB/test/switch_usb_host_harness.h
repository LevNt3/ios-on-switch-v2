// switch_usb_host_harness.c's exported wrappers of drivers/SwitchUSB/SwitchPDPolicy.h and XusbPorts.h (and its fake
// xHCI capability space), for switch_usb_host_test.cpp.
#ifndef SWITCH_SWITCH_USB_HOST_HARNESS_H
#define SWITCH_SWITCH_USB_HOST_HARNESS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- SwitchPDPolicy.h ---
int pd_decide(int phase, uint16_t alert, uint16_t status1, uint16_t status2, int allow, int *next, int *cancel,
              char *why, size_t why_size);
int pd_window_end(int phase, int saw_detach, uint16_t status1, uint16_t status2, int *next, char *why, size_t why_size);
int pd_switches_on(int phase, int allow);
int pd_vbus_rail_on(int phase);
int pd_vconn_on(int phase, uint16_t status1, uint16_t status2);
int pd_boost_on(int phase);
int pd_vbus_ours(uint16_t status1);
const char *pd_phase_name(int phase);
int pd_usb_host(int sourcing, uint16_t status1);
int pd_usb_device_vbus(int sourcing, uint16_t status1);
int pd_reset_at_start(uint16_t status1, uint16_t dp_status);
int pd_reset_on_fault(uint16_t alert, uint16_t status1);
int pd_hard_reset(uint16_t alert, uint16_t status1);
int pd_alert_wake(int stuck);
int pd_resume_reads_alert(int alert_low, int explicit_contract, int stuck, int reset_pending);

// --- XusbPorts.h ---
void fake_reset(void);
void fake_write(uint32_t offset, uint32_t value);
// first << 16 | count, and the number of reads the walk took in *reads.
uint32_t find_ports(uint32_t window, unsigned major, unsigned *reads);
int usb2_hlc(uint32_t window);
uint32_t portsc_offset(uint32_t cap_length, unsigned port);
uint32_t portsc_power(uint32_t portsc, int on);
uint32_t portsc_keep(void);
uint32_t vbus_id_drop_vbus(uint32_t v);
uint32_t vbus_id_host(uint32_t v);
uint32_t vbus_id_device(uint32_t v);
uint32_t chrg_ctl0_host(uint32_t v);
uint32_t chrg_ctl1_host(uint32_t v);
uint32_t oc_map_host(uint32_t v);
const char *id_name(uint32_t v);
const char *portsc_link_name(uint32_t portsc);
const char *portsc_speed_name(uint32_t portsc);
// xusb_hold over one held state
void hold_reset(void);
uint32_t hold_usbcmd(uint32_t value);
uint32_t hold_usbsts(uint32_t value);
void hold_usbsts_write(uint32_t value);
void hold_lost(void);
int hold_keeps(uint64_t value, uint64_t current);
uint32_t hold_erstba0(void);
int shadow_slot(uint64_t address, uint64_t cap_base, uint32_t runtime_offset, uint32_t hw_interrupters,
                uint32_t apple_interrupters, uint32_t bytes, uint32_t *set_out, uint32_t *word_out);

#ifdef __cplusplus
}
#endif

#endif  // SWITCH_SWITCH_USB_HOST_HARNESS_H
