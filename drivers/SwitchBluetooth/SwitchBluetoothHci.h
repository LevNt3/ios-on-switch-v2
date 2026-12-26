/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Non-blocking client TX queue and interrupt-driven HCI injection sequencer for SwitchBluetooth.cpp.
 *
 * Broadcom CYW4356A3 advertises a single HCI command credit, so driver-originated commands (APCF filter updates and
 * Wi-Fi/BT coexistence LE scan / AFH commands) must run strictly between client commands without interleaving inside
 * an H4 packet and without blocking ctlSend() or coexSync() on controller round-trips. */
#ifndef SWITCH_BLUETOOTH_HCI_H
#define SWITCH_BLUETOOTH_HCI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "SwitchBluetoothLeFilter.h"
#include "SwitchCoex.h"

#ifdef __cplusplus
#define SWITCH_BT_HCI_FN inline
#else
#define SWITCH_BT_HCI_FN static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SWITCH_BT_TX_ITEMS = 128u,
    SWITCH_BT_OP_LE_SET_SCAN_ENABLE = 0x200cu,
    SWITCH_BT_AFH_MAX_HANDLES = 4u,
};

typedef struct {
    uint16_t length;
    uint16_t opcode;
    uint8_t is_cmd;
} switch_bt_tx_item;

typedef struct {
    uint8_t *data;
    uint32_t capacity; /* power of two */
    uint32_t byte_head;
    uint32_t byte_tail;
    switch_bt_tx_item items[SWITCH_BT_TX_ITEMS];
    uint32_t item_head;
    uint32_t item_tail;
} switch_bt_tx_queue;

SWITCH_BT_HCI_FN void switch_bt_tx_queue_init(switch_bt_tx_queue *q, uint8_t *data, uint32_t capacity)
{
    memset(q, 0, sizeof(*q));
    q->data = data;
    q->capacity = capacity;
}

SWITCH_BT_HCI_FN void switch_bt_tx_queue_reset(switch_bt_tx_queue *q)
{
    q->byte_head = q->byte_tail = 0;
    q->item_head = q->item_tail = 0;
}

SWITCH_BT_HCI_FN uint32_t switch_bt_tx_queue_used_bytes(const switch_bt_tx_queue *q)
{
    return q->byte_head - q->byte_tail;
}

SWITCH_BT_HCI_FN bool switch_bt_tx_queue_empty(const switch_bt_tx_queue *q)
{
    return q->item_head == q->item_tail;
}

SWITCH_BT_HCI_FN bool switch_bt_tx_queue_can_push(const switch_bt_tx_queue *q, size_t bytes, uint32_t items)
{
    if (!q->data || !q->capacity)
        return false;
    if (SWITCH_BT_TX_ITEMS - (q->item_head - q->item_tail) < items)
        return false;
    if (q->capacity - (q->byte_head - q->byte_tail) < bytes)
        return false;
    return true;
}

SWITCH_BT_HCI_FN bool switch_bt_tx_queue_push(switch_bt_tx_queue *q, const uint8_t *bytes, size_t length, bool is_cmd,
                                              uint16_t opcode)
{
    if (!q->data || !q->capacity || !length || length > UINT16_MAX)
        return false;
    if (q->item_head - q->item_tail >= SWITCH_BT_TX_ITEMS)
        return false;
    if (q->capacity - (q->byte_head - q->byte_tail) < (uint32_t)length)
        return false;
    const uint32_t mask = q->capacity - 1u;
    const uint32_t at = q->byte_head & mask;
    const uint32_t first = q->capacity - at < (uint32_t)length ? q->capacity - at : (uint32_t)length;
    memcpy(q->data + at, bytes, first);
    if (first < (uint32_t)length)
        memcpy(q->data, bytes + first, (uint32_t)length - first);
    q->byte_head += (uint32_t)length;
    switch_bt_tx_item *item = &q->items[q->item_head++ & (SWITCH_BT_TX_ITEMS - 1u)];
    item->length = (uint16_t)length;
    item->opcode = opcode;
    item->is_cmd = is_cmd ? 1u : 0u;
    return true;
}

SWITCH_BT_HCI_FN const switch_bt_tx_item *switch_bt_tx_queue_peek(const switch_bt_tx_queue *q)
{
    if (q->item_head == q->item_tail)
        return NULL;
    return &q->items[q->item_tail & (SWITCH_BT_TX_ITEMS - 1u)];
}

SWITCH_BT_HCI_FN void switch_bt_tx_queue_copy_head(const switch_bt_tx_queue *q, uint8_t *dst)
{
    const switch_bt_tx_item *item = switch_bt_tx_queue_peek(q);
    if (!item)
        return;
    const uint32_t mask = q->capacity - 1u;
    const uint32_t at = q->byte_tail & mask;
    const uint32_t len = item->length;
    const uint32_t first = q->capacity - at < len ? q->capacity - at : len;
    memcpy(dst, q->data + at, first);
    if (first < len)
        memcpy(dst + first, q->data, len - first);
}

SWITCH_BT_HCI_FN void switch_bt_tx_queue_pop(switch_bt_tx_queue *q)
{
    if (q->item_head == q->item_tail)
        return;
    const switch_bt_tx_item *item = &q->items[q->item_tail++ & (SWITCH_BT_TX_ITEMS - 1u)];
    q->byte_tail += item->length;
}

enum {
    SWITCH_BT_INJ_NONE = 0,
    SWITCH_BT_INJ_APCF = 1,
    SWITCH_BT_INJ_APCF_DISABLE = 2,
    SWITCH_BT_INJ_COEX_SCAN_OFF = 3,
    SWITCH_BT_INJ_COEX_SCAN_PARAMS = 4,
    SWITCH_BT_INJ_COEX_SCAN_ON = 5,
    SWITCH_BT_INJ_AFH_WITHDRAW = 6,
    SWITCH_BT_INJ_AFH_READ = 7,
    SWITCH_BT_INJ_AFH_SET = 8,
};

enum {
    SWITCH_BT_AFH_IDLE = 0,
    SWITCH_BT_AFH_WITHDRAW = 1,
    SWITCH_BT_AFH_READ = 2,
    SWITCH_BT_AFH_SET = 3,
};

typedef struct {
    uint16_t handle;
    uint8_t status;
    uint8_t ret_len;
    uint8_t ret[13];
} switch_bt_afh_read_res;

typedef struct {
    bool send_answer;
    uint16_t answer_opcode;
    uint8_t answer_status;
    uint8_t answer_sub;

    bool apcf_failed;
    switch_le_failure apcf_failure;

    bool apcf_probe;
    switch_le_command apcf_probe_cmd;
    uint8_t apcf_probe_status;
    uint8_t apcf_probe_ret[8];
    uint8_t apcf_probe_ret_len;

    bool coex_scan_applied;
    uint8_t coex_scan_params[7];
    uint8_t coex_scan_len;
    bool coex_scan_state_changed;
    bool coex_scan_enabled;
    uint8_t coex_scan_filter_dup;

    bool afh_withdrawn;
    uint16_t afh_want_mhz;
    unsigned afh_usable;
    uint8_t afh_status;

    bool afh_reads_done;
    uint16_t afh_mhz;
    unsigned afh_first;
    unsigned afh_last;
    bool afh_on_wifi;
    unsigned afh_handle_count;
    switch_bt_afh_read_res afh_reads[SWITCH_BT_AFH_MAX_HANDLES];

    bool afh_set_done;
} switch_bt_hci_done;

typedef struct {
    bool active;
    uint8_t kind;
    uint16_t opcode;
    uint32_t seq;
    switch_le_command active_cmd;

    bool apcf_pending;
    bool apcf_disabling;
    uint16_t apcf_reply_opcode;
    uint8_t apcf_reply_sub;
    uint8_t apcf_fail_status;
    switch_le_command apcf_fail_cmd;
    unsigned apcf_count;
    unsigned apcf_next;
    switch_le_command apcf_cmds[SWITCH_LE_MAX_COMMANDS];

    bool scan_pending;
    bool scan_reenable;
    uint8_t scan_step; /* 0 = off, 1 = params, 2 = on */
    uint8_t scan_filter_dup;
    uint8_t scan_len;
    uint8_t scan_params[7];

    uint8_t afh_phase;
    uint16_t afh_mhz;
    uint8_t afh_map[10];
    unsigned afh_first;
    unsigned afh_last;
    unsigned afh_usable;
    uint16_t afh_handles[SWITCH_BT_AFH_MAX_HANDLES];
    unsigned afh_handle_count;
    unsigned afh_handle_next;
    switch_bt_afh_read_res afh_reads[SWITCH_BT_AFH_MAX_HANDLES];
    bool afh_on_wifi;
} switch_bt_hci_seq;

SWITCH_BT_HCI_FN void switch_bt_hci_seq_reset(switch_bt_hci_seq *s)
{
    memset(s, 0, sizeof(*s));
}

SWITCH_BT_HCI_FN bool switch_bt_hci_seq_has_work(const switch_bt_hci_seq *s)
{
    return s->apcf_pending || s->scan_pending || s->afh_phase != SWITCH_BT_AFH_IDLE;
}

SWITCH_BT_HCI_FN bool switch_bt_hci_seq_start_apcf(switch_bt_hci_seq *s, switch_le_filter *f, uint16_t reply_opcode,
                                                   uint8_t reply_sub, switch_bt_hci_done *immediate)
{
    memset(immediate, 0, sizeof(*immediate));
    if (s->apcf_pending)
        return false;
    const unsigned n = switch_le_filter_program(f, s->apcf_cmds, SWITCH_LE_MAX_COMMANDS);
    if (switch_le_program_same(s->apcf_cmds, n, f->programmed, f->programmedCount)) {
        immediate->send_answer = true;
        immediate->answer_opcode = reply_opcode;
        immediate->answer_status = 0;
        immediate->answer_sub = reply_sub;
        return true;
    }
    f->programmedCount = 0;
    s->apcf_pending = true;
    s->apcf_disabling = false;
    s->apcf_reply_opcode = reply_opcode;
    s->apcf_reply_sub = reply_sub;
    s->apcf_fail_status = 0;
    s->apcf_count = n;
    s->apcf_next = 0;
    return true;
}

SWITCH_BT_HCI_FN void switch_bt_hci_seq_start_coex_scan(switch_bt_hci_seq *s, bool scanning, uint8_t filter_dup,
                                                        const uint8_t *params, uint8_t len)
{
    if (s->scan_pending || len < 5 || len > sizeof(s->scan_params))
        return;
    s->scan_pending = true;
    s->scan_reenable = false;
    s->scan_step = scanning ? 0u : 1u;
    s->scan_filter_dup = filter_dup;
    s->scan_len = len;
    memcpy(s->scan_params, params, len);
}

SWITCH_BT_HCI_FN void switch_bt_hci_seq_start_afh_withdraw(switch_bt_hci_seq *s, uint16_t want_mhz,
                                                           const uint8_t map[10], unsigned usable)
{
    if (s->afh_phase != SWITCH_BT_AFH_IDLE)
        return;
    s->afh_phase = SWITCH_BT_AFH_WITHDRAW;
    s->afh_mhz = want_mhz;
    memcpy(s->afh_map, map, sizeof(s->afh_map));
    s->afh_usable = usable;
}

SWITCH_BT_HCI_FN void switch_bt_hci_seq_start_afh_read(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10],
                                                       unsigned first, unsigned last, unsigned usable,
                                                       const uint16_t *handles, unsigned count)
{
    if (s->afh_phase != SWITCH_BT_AFH_IDLE || !count)
        return;
    if (count > SWITCH_BT_AFH_MAX_HANDLES)
        count = SWITCH_BT_AFH_MAX_HANDLES;
    s->afh_phase = SWITCH_BT_AFH_READ;
    s->afh_mhz = mhz;
    memcpy(s->afh_map, map, sizeof(s->afh_map));
    s->afh_first = first;
    s->afh_last = last;
    s->afh_usable = usable;
    memcpy(s->afh_handles, handles, count * sizeof(handles[0]));
    s->afh_handle_count = count;
    s->afh_handle_next = 0;
    s->afh_on_wifi = false;
    memset(s->afh_reads, 0, sizeof(s->afh_reads));
}

SWITCH_BT_HCI_FN void switch_bt_hci_seq_start_afh_set(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10],
                                                      unsigned first, unsigned last, unsigned usable)
{
    if (s->afh_phase != SWITCH_BT_AFH_IDLE)
        return;
    s->afh_phase = SWITCH_BT_AFH_SET;
    s->afh_mhz = mhz;
    memcpy(s->afh_map, map, sizeof(s->afh_map));
    s->afh_first = first;
    s->afh_last = last;
    s->afh_usable = usable;
}

SWITCH_BT_HCI_FN bool switch_bt_hci_seq_next(switch_bt_hci_seq *s, switch_le_command *out)
{
    if (s->active)
        return false;
    memset(out, 0, sizeof(*out));
    if (s->apcf_pending) {
        if (s->apcf_disabling) {
            switch_le_enable_command(out, false);
            s->kind = SWITCH_BT_INJ_APCF_DISABLE;
        } else if (s->apcf_next < s->apcf_count) {
            *out = s->apcf_cmds[s->apcf_next];
            s->kind = SWITCH_BT_INJ_APCF;
        } else {
            return false;
        }
    } else if (s->scan_pending) {
        if (s->scan_step == 0u) {
            out->opcode = SWITCH_BT_OP_LE_SET_SCAN_ENABLE;
            out->length = 2u;
            out->params[0] = 0u;
            out->params[1] = s->scan_filter_dup;
            s->kind = SWITCH_BT_INJ_COEX_SCAN_OFF;
        } else if (s->scan_step == 1u) {
            out->opcode = SWITCH_COEX_OP_LE_SCAN_PARAMS;
            out->length = s->scan_len;
            memcpy(out->params, s->scan_params, s->scan_len);
            s->kind = SWITCH_BT_INJ_COEX_SCAN_PARAMS;
        } else {
            out->opcode = SWITCH_BT_OP_LE_SET_SCAN_ENABLE;
            out->length = 2u;
            out->params[0] = 1u;
            out->params[1] = s->scan_filter_dup;
            s->kind = SWITCH_BT_INJ_COEX_SCAN_ON;
        }
    } else if (s->afh_phase == SWITCH_BT_AFH_WITHDRAW) {
        out->opcode = SWITCH_COEX_OP_SET_AFH_CLASSIFICATION;
        out->length = sizeof(s->afh_map);
        memcpy(out->params, s->afh_map, sizeof(s->afh_map));
        s->kind = SWITCH_BT_INJ_AFH_WITHDRAW;
    } else if (s->afh_phase == SWITCH_BT_AFH_READ && s->afh_handle_next < s->afh_handle_count) {
        const uint16_t h = s->afh_handles[s->afh_handle_next];
        out->opcode = SWITCH_COEX_OP_READ_AFH_MAP;
        out->length = 2u;
        out->params[0] = (uint8_t)h;
        out->params[1] = (uint8_t)(h >> 8);
        s->kind = SWITCH_BT_INJ_AFH_READ;
    } else if (s->afh_phase == SWITCH_BT_AFH_SET) {
        out->opcode = SWITCH_COEX_OP_SET_AFH_CLASSIFICATION;
        out->length = sizeof(s->afh_map);
        memcpy(out->params, s->afh_map, sizeof(s->afh_map));
        s->kind = SWITCH_BT_INJ_AFH_SET;
    } else {
        return false;
    }
    s->active = true;
    s->opcode = out->opcode;
    s->active_cmd = *out;
    ++s->seq;
    return true;
}

SWITCH_BT_HCI_FN void switch_bt_hci_seq_complete(switch_bt_hci_seq *s, switch_le_filter *f, uint8_t status,
                                                 const uint8_t *ret, uint8_t ret_len, switch_bt_hci_done *done)
{
    memset(done, 0, sizeof(*done));
    if (!s->active)
        return;
    const uint8_t kind = s->kind;
    const switch_le_command active_cmd = s->active_cmd;
    s->active = false;
    s->kind = SWITCH_BT_INJ_NONE;
    s->opcode = 0;

    if (kind == SWITCH_BT_INJ_APCF) {
        done->apcf_probe = true;
        done->apcf_probe_cmd = active_cmd;
        done->apcf_probe_status = status;
        done->apcf_probe_ret_len =
            ret_len < sizeof(done->apcf_probe_ret) ? ret_len : (uint8_t)sizeof(done->apcf_probe_ret);
        if (done->apcf_probe_ret_len && ret)
            memcpy(done->apcf_probe_ret, ret, done->apcf_probe_ret_len);
        if (!s->apcf_pending)
            return;
        if (!status) {
            if (++s->apcf_next == s->apcf_count) {
                memcpy(f->programmed, s->apcf_cmds, s->apcf_count * sizeof(s->apcf_cmds[0]));
                f->programmedCount = s->apcf_count;
                s->apcf_pending = false;
                done->send_answer = true;
                done->answer_opcode = s->apcf_reply_opcode;
                done->answer_status = 0;
                done->answer_sub = s->apcf_reply_sub;
            }
            return;
        }
        s->apcf_fail_cmd = active_cmd;
        s->apcf_fail_status = status;
        f->apcf = false;
        if (status < SWITCH_LE_SEND_NOT_SENT) {
            s->apcf_disabling = true;
            return;
        }
        s->apcf_pending = false;
        done->apcf_failed = true;
        done->apcf_failure.command = s->apcf_fail_cmd;
        done->apcf_failure.status = s->apcf_fail_status;
        done->send_answer = true;
        done->answer_opcode = s->apcf_reply_opcode;
        done->answer_status = SWITCH_LE_HARDWARE_FAILURE;
        done->answer_sub = s->apcf_reply_sub;
        return;
    }

    if (kind == SWITCH_BT_INJ_APCF_DISABLE) {
        done->apcf_probe = true;
        done->apcf_probe_cmd = active_cmd;
        done->apcf_probe_status = status;
        done->apcf_probe_ret_len =
            ret_len < sizeof(done->apcf_probe_ret) ? ret_len : (uint8_t)sizeof(done->apcf_probe_ret);
        if (done->apcf_probe_ret_len && ret)
            memcpy(done->apcf_probe_ret, ret, done->apcf_probe_ret_len);
        if (!s->apcf_pending)
            return;
        s->apcf_pending = false;
        s->apcf_disabling = false;
        done->apcf_failed = true;
        done->apcf_failure.command = s->apcf_fail_cmd;
        done->apcf_failure.status = s->apcf_fail_status;
        done->send_answer = true;
        done->answer_opcode = s->apcf_reply_opcode;
        done->answer_status =
            s->apcf_fail_status >= SWITCH_LE_SEND_NOT_SENT ? SWITCH_LE_HARDWARE_FAILURE : s->apcf_fail_status;
        done->answer_sub = s->apcf_reply_sub;
        return;
    }

    if (kind == SWITCH_BT_INJ_COEX_SCAN_OFF) {
        if (!s->scan_pending)
            return;
        if (status) {
            s->scan_pending = false;
            return;
        }
        done->coex_scan_state_changed = true;
        done->coex_scan_enabled = false;
        done->coex_scan_filter_dup = 0;
        s->scan_reenable = true;
        s->scan_step = 1u;
        return;
    }

    if (kind == SWITCH_BT_INJ_COEX_SCAN_PARAMS) {
        if (!s->scan_pending)
            return;
        if (!status) {
            done->coex_scan_applied = true;
            done->coex_scan_len = s->scan_len;
            memcpy(done->coex_scan_params, s->scan_params, s->scan_len);
        }
        if (s->scan_reenable) {
            s->scan_step = 2u;
        } else {
            s->scan_pending = false;
        }
        return;
    }

    if (kind == SWITCH_BT_INJ_COEX_SCAN_ON) {
        if (!status) {
            done->coex_scan_state_changed = true;
            done->coex_scan_enabled = true;
            done->coex_scan_filter_dup = s->scan_filter_dup;
        }
        s->scan_pending = false;
        s->scan_reenable = false;
        return;
    }

    if (kind == SWITCH_BT_INJ_AFH_WITHDRAW) {
        if (s->afh_phase != SWITCH_BT_AFH_WITHDRAW)
            return;
        s->afh_phase = SWITCH_BT_AFH_IDLE;
        done->afh_withdrawn = true;
        done->afh_want_mhz = s->afh_mhz;
        done->afh_usable = s->afh_usable;
        done->afh_status = status;
        return;
    }

    if (kind == SWITCH_BT_INJ_AFH_READ) {
        if (s->afh_phase != SWITCH_BT_AFH_READ)
            return;
        const unsigned idx = s->afh_handle_next++;
        switch_bt_afh_read_res *r = &s->afh_reads[idx];
        r->handle = s->afh_handles[idx];
        r->status = status;
        r->ret_len = ret_len < sizeof(r->ret) ? ret_len : (uint8_t)sizeof(r->ret);
        if (r->ret_len && ret)
            memcpy(r->ret, ret, r->ret_len);
        if (!status && r->ret_len >= 13u) {
            unsigned inside = 0;
            (void)switch_coex_afh_used(r->ret + 3, s->afh_first, s->afh_last, &inside);
            if (inside > 0u)
                s->afh_on_wifi = true;
        }
        if (s->afh_handle_next == s->afh_handle_count) {
            s->afh_phase = SWITCH_BT_AFH_IDLE;
            done->afh_reads_done = true;
            done->afh_mhz = s->afh_mhz;
            done->afh_first = s->afh_first;
            done->afh_last = s->afh_last;
            done->afh_usable = s->afh_usable;
            done->afh_on_wifi = s->afh_on_wifi;
            done->afh_handle_count = s->afh_handle_count;
            memcpy(done->afh_reads, s->afh_reads, s->afh_handle_count * sizeof(s->afh_reads[0]));
        }
        return;
    }

    if (kind == SWITCH_BT_INJ_AFH_SET) {
        if (s->afh_phase != SWITCH_BT_AFH_SET)
            return;
        s->afh_phase = SWITCH_BT_AFH_IDLE;
        done->afh_set_done = true;
        done->afh_mhz = s->afh_mhz;
        done->afh_first = s->afh_first;
        done->afh_last = s->afh_last;
        done->afh_usable = s->afh_usable;
        done->afh_status = status;
    }
}

#ifdef __cplusplus
}
#endif

#undef SWITCH_BT_HCI_FN
#endif
