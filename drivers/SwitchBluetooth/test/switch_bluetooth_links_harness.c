// Host harness for drivers/SwitchBluetooth/SwitchBluetoothLinks.h (switch_bluetooth_links_test.cpp): the header's
// static inline functions, compiled as C (the header is plain C; -Wconversion -Wsign-conversion as before), exported
// (switch_bluetooth_links_harness.h) on one table of the header's own struct.
#include <stdio.h>

#include "../SwitchBluetoothLinks.h"
#include "switch_bluetooth_links_harness.h"

static struct switch_bt_links table;

void bt_links_reset(void)
{
    const struct switch_bt_links empty = {0};
    table = empty;
}

int bt_link_open(uint16_t handle, uint8_t kind, const uint8_t *addr, uint8_t role)
{
    return switch_bt_link_open(&table, handle, kind, addr, role) != NULL;
}

// The closed link's rx, tx, done, peak into out[4]; 0 if the handle was not open.
int bt_link_close(uint16_t handle, uint32_t *out)
{
    struct switch_bt_link last;
    if (!switch_bt_link_close(&table, handle, &last))
        return 0;
    out[0] = last.rx;
    out[1] = last.tx;
    out[2] = last.done;
    out[3] = last.peak;
    return 1;
}

void bt_link_rx(const uint8_t *header)
{
    switch_bt_link_rx(&table, switch_bt_acl_handle(header));
}

void bt_link_tx(const uint8_t *header)
{
    switch_bt_link_tx(&table, switch_bt_acl_handle(header));
}

int bt_links_completed(const uint8_t *params, uint32_t length)
{
    return switch_bt_links_completed(&table, params, length);
}

// One link's counters (rx, tx, done, peak) into out[4], and the stray counts into out[4..5]; 0 if not open.
int bt_link_counts(uint16_t handle, uint32_t *out)
{
    out[4] = table.strayTx;
    out[5] = table.strayDone;
    const struct switch_bt_link *link = switch_bt_link_find(&table, handle);
    if (!link)
        return 0;
    out[0] = link->rx;
    out[1] = link->tx;
    out[2] = link->done;
    out[3] = link->peak;
    return 1;
}

int bt_event_wanted(uint8_t code, uint8_t sub)
{
    return switch_bt_event_wanted(code, sub);
}

void bt_describe_event(char *out, size_t size, uint8_t code, const uint8_t *params, uint32_t length)
{
    switch_bt_describe_event(out, size, code, params, length);
}

void bt_describe_command(char *out, size_t size, uint16_t opcode, const uint8_t *params, uint32_t length)
{
    switch_bt_describe_command(out, size, opcode, params, length);
}

int bt_command_traced(uint16_t opcode)
{
    return switch_bt_link_command_name(opcode) != NULL;
}

static struct switch_bt_requests requests;

void bt_requests_reset(void)
{
    const struct switch_bt_requests empty = {0};
    requests = empty;
}

void bt_request_note(const uint8_t *addr, uint32_t cod)
{
    switch_bt_request_note(&requests, addr, cod);
}

// Accept Connection Request parameters in place (7 bytes: address, role); the class when the role was changed.
int bt_accept_as_central(uint8_t *params, uint32_t length, uint32_t *cod)
{
    return switch_bt_accept_as_central(&requests, params, length, cod);
}

int bt_take_accepted_gamepad(const uint8_t *addr)
{
    return switch_bt_take_accepted_gamepad(&requests, addr);
}

int bt_cod_is_gamepad(uint32_t cod)
{
    return switch_bt_cod_is_gamepad(cod);
}

static struct switch_bt_rail_keys rail_keys;

void bt_rail_keys_reset(void)
{
    const struct switch_bt_rail_keys empty = {0};
    rail_keys = empty;
}

void bt_rail_key_set_display(const uint8_t *display_addr, const uint8_t *key)
{
    uint8_t hci_addr[6];
    switch_bt_addr_from_display(hci_addr, display_addr);
    switch_bt_rail_key_set(&rail_keys, hci_addr, key);
}

void bt_rail_key_clear(const uint8_t *hci_addr)
{
    switch_bt_rail_key_clear(&rail_keys, hci_addr);
}

int bt_rail_key_patch(uint8_t *params, uint32_t length)
{
    return switch_bt_rail_key_patch(&rail_keys, params, length);
}
