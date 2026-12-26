/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Tracks controller-committed LE scan/advertising state for SwitchBluetooth so SC7 can pause active BLE scans and
 * legacy advertising before sleep and restore them before unpausing client TX on wake. */
#ifndef SWITCH_BLUETOOTH_SLEEP_LE_H
#define SWITCH_BLUETOOTH_SLEEP_LE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
#define SWITCH_BT_SLEEP_LE_FN inline
#else
#define SWITCH_BT_SLEEP_LE_FN static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SWITCH_BT_SLEEP_OP_RESET = 0x0c03u,
    SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE = 0x200au,
    SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE = 0x200cu,
    SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE = 0x2042u,
    SWITCH_BT_SLEEP_LE_PENDING = 8u,
    SWITCH_BT_SLEEP_LE_MAX_PARAMS = 6u,
};

enum {
    SWITCH_BT_SLEEP_LE_NONE = 0u,
    SWITCH_BT_SLEEP_LE_SCAN = 1u,
    SWITCH_BT_SLEEP_LE_EXT_SCAN = 2u,
    SWITCH_BT_SLEEP_LE_ADV = 3u,
};

enum {
    SWITCH_BT_LE_META_CONN_COMPLETE = 0x01u,
    SWITCH_BT_LE_META_ENH_CONN_COMPLETE = 0x0au,
    SWITCH_BT_LE_META_SCAN_TIMEOUT = 0x11u,
    SWITCH_BT_ERR_DIRECTED_ADV_TIMEOUT = 0x3cu,
};

typedef struct {
    uint16_t opcode;
    uint8_t length;
    uint8_t params[SWITCH_BT_SLEEP_LE_MAX_PARAMS];
} switch_bt_sleep_le_cmd;

typedef struct {
    uint16_t opcode;
    uint8_t enable;
    uint8_t filter_dup;
    uint8_t valid;
} switch_bt_sleep_le_pending;

typedef struct {
    bool scan_enabled;
    uint8_t scan_filter_dup;
    bool scan_paused;

    bool ext_scan_enabled;
    uint8_t ext_scan_filter_dup;
    bool ext_scan_paused;

    bool adv_enabled;
    bool adv_paused;

    uint8_t active_kind;
    uint8_t pause_cursor;
    uint8_t restore_cursor;

    switch_bt_sleep_le_pending pending[SWITCH_BT_SLEEP_LE_PENDING];
    uint8_t pending_count;
} switch_bt_sleep_le;

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_reset(switch_bt_sleep_le *s)
{
    memset(s, 0, sizeof(*s));
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_clear_paused(switch_bt_sleep_le *s)
{
    s->scan_paused = false;
    s->ext_scan_paused = false;
    s->adv_paused = false;
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    s->pause_cursor = 0;
    s->restore_cursor = 0;
}

SWITCH_BT_SLEEP_LE_FN bool switch_bt_sleep_le_has_paused(const switch_bt_sleep_le *s)
{
    return s->scan_paused || s->ext_scan_paused || s->adv_paused;
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_push_pending(switch_bt_sleep_le *s, switch_bt_sleep_le_pending entry)
{
    if (s->pending_count >= SWITCH_BT_SLEEP_LE_PENDING) {
        memmove(&s->pending[0], &s->pending[1], (SWITCH_BT_SLEEP_LE_PENDING - 1u) * sizeof(s->pending[0]));
        s->pending_count = SWITCH_BT_SLEEP_LE_PENDING - 1u;
    }
    s->pending[s->pending_count++] = entry;
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_on_client_tx(switch_bt_sleep_le *s, uint16_t opcode,
                                                           const uint8_t *params, uint8_t length)
{
    switch_bt_sleep_le_pending e = {opcode, 0, 0, 1};
    if (opcode == SWITCH_BT_SLEEP_OP_RESET) {
        switch_bt_sleep_le_push_pending(s, e);
        return;
    }
    if (opcode == SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE) {
        if (!params || length < 2u)
            e.valid = 0;
        else {
            e.enable = params[0] != 0u ? 1u : 0u;
            e.filter_dup = params[1];
        }
        switch_bt_sleep_le_push_pending(s, e);
        return;
    }
    if (opcode == SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE) {
        if (!params || length < 6u) {
            e.valid = 0;
        } else {
            const uint16_t duration = (uint16_t)(params[2] | ((uint16_t)params[3] << 8));
            const uint16_t period = (uint16_t)(params[4] | ((uint16_t)params[5] << 8));
            e.enable = (params[0] != 0u && duration == 0u && period == 0u) ? 1u : 0u;
            e.filter_dup = params[1];
        }
        switch_bt_sleep_le_push_pending(s, e);
        return;
    }
    if (opcode == SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE) {
        if (!params || length < 1u)
            e.valid = 0;
        else
            e.enable = params[0] != 0u ? 1u : 0u;
        switch_bt_sleep_le_push_pending(s, e);
    }
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_on_client_split_tx(switch_bt_sleep_le *s, uint16_t opcode)
{
    if (opcode == SWITCH_BT_SLEEP_OP_RESET) {
        const switch_bt_sleep_le_pending e = {opcode, 0, 0, 1};
        switch_bt_sleep_le_push_pending(s, e);
        return;
    }
    if (opcode == SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE || opcode == SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE ||
        opcode == SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE) {
        const switch_bt_sleep_le_pending e = {opcode, 0, 0, 0};
        switch_bt_sleep_le_push_pending(s, e);
    }
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_on_client_complete(switch_bt_sleep_le *s, uint16_t opcode, bool is_status,
                                                                 uint8_t status)
{
    uint8_t idx = s->pending_count;
    for (uint8_t i = 0; i < s->pending_count; ++i) {
        if (s->pending[i].opcode == opcode) {
            idx = i;
            break;
        }
    }
    if (idx == s->pending_count)
        return;
    if (is_status && status == 0u)
        return;
    const switch_bt_sleep_le_pending e = s->pending[idx];
    if (idx + 1u < s->pending_count)
        memmove(&s->pending[idx], &s->pending[idx + 1u], (size_t)(s->pending_count - idx - 1u) * sizeof(s->pending[0]));
    --s->pending_count;
    if (is_status || status != 0u)
        return;
    if (e.opcode == SWITCH_BT_SLEEP_OP_RESET) {
        s->scan_enabled = false;
        s->scan_filter_dup = 0;
        s->scan_paused = false;
        s->ext_scan_enabled = false;
        s->ext_scan_filter_dup = 0;
        s->ext_scan_paused = false;
        s->adv_enabled = false;
        s->adv_paused = false;
        s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
        return;
    }
    if (e.opcode == SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE) {
        if (!e.valid) {
            s->scan_enabled = false;
            return;
        }
        s->scan_enabled = e.enable != 0u;
        s->scan_filter_dup = e.filter_dup;
        s->scan_paused = false;
        return;
    }
    if (e.opcode == SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE) {
        if (!e.valid) {
            s->ext_scan_enabled = false;
            return;
        }
        s->ext_scan_enabled = e.enable != 0u;
        s->ext_scan_filter_dup = e.filter_dup;
        s->ext_scan_paused = false;
        return;
    }
    if (e.opcode == SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE) {
        s->adv_enabled = e.valid && e.enable != 0u;
        s->adv_paused = false;
    }
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_on_coex_scan(switch_bt_sleep_le *s, bool enabled, uint8_t filter_dup)
{
    s->scan_enabled = enabled;
    if (enabled)
        s->scan_filter_dup = filter_dup;
    s->scan_paused = false;
}

/* `params` starts after the LE Meta Subevent_Code byte (at payload byte 1 of event 0x3E). */
SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_on_le_meta(switch_bt_sleep_le *s, uint8_t subevent, const uint8_t *params,
                                                         uint8_t length)
{
    if (subevent == SWITCH_BT_LE_META_SCAN_TIMEOUT) {
        s->ext_scan_enabled = false;
        return;
    }
    if ((subevent == SWITCH_BT_LE_META_CONN_COMPLETE || subevent == SWITCH_BT_LE_META_ENH_CONN_COMPLETE) && params &&
        length >= 4u) {
        const uint8_t status = params[0];
        const uint8_t role = params[3];
        if ((status == 0u && role == 1u) || status == SWITCH_BT_ERR_DIRECTED_ADV_TIMEOUT)
            s->adv_enabled = false;
    }
}

/* Preserves existing *_paused flags so a dark-wake re-sleep before wake restore keeps them paused. */
SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_begin_pause(switch_bt_sleep_le *s)
{
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    s->pause_cursor = 0;
}

SWITCH_BT_SLEEP_LE_FN bool switch_bt_sleep_le_next_pause(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out)
{
    memset(out, 0, sizeof(*out));
    while (s->pause_cursor < 3u) {
        const uint8_t step = s->pause_cursor++;
        if (step == 0u && s->scan_enabled && !s->scan_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_SCAN;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE;
            out->length = 2u;
            out->params[0] = 0u;
            out->params[1] = 0u;
            return true;
        }
        if (step == 1u && s->ext_scan_enabled && !s->ext_scan_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_EXT_SCAN;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE;
            out->length = 6u;
            return true;
        }
        if (step == 2u && s->adv_enabled && !s->adv_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_ADV;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE;
            out->length = 1u;
            out->params[0] = 0u;
            return true;
        }
    }
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    return false;
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_pause_done(switch_bt_sleep_le *s, bool ok)
{
    const uint8_t kind = s->active_kind;
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    if (!ok)
        return;
    if (kind == SWITCH_BT_SLEEP_LE_SCAN) {
        s->scan_enabled = false;
        s->scan_paused = true;
    } else if (kind == SWITCH_BT_SLEEP_LE_EXT_SCAN) {
        s->ext_scan_enabled = false;
        s->ext_scan_paused = true;
    } else if (kind == SWITCH_BT_SLEEP_LE_ADV) {
        s->adv_enabled = false;
        s->adv_paused = true;
    }
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_begin_restore(switch_bt_sleep_le *s)
{
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    s->restore_cursor = 0;
}

SWITCH_BT_SLEEP_LE_FN bool switch_bt_sleep_le_next_restore(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out)
{
    memset(out, 0, sizeof(*out));
    while (s->restore_cursor < 3u) {
        const uint8_t step = s->restore_cursor++;
        if (step == 0u && s->scan_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_SCAN;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE;
            out->length = 2u;
            out->params[0] = 1u;
            out->params[1] = s->scan_filter_dup;
            return true;
        }
        if (step == 1u && s->ext_scan_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_EXT_SCAN;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE;
            out->length = 6u;
            out->params[0] = 1u;
            out->params[1] = s->ext_scan_filter_dup;
            return true;
        }
        if (step == 2u && s->adv_paused) {
            s->active_kind = SWITCH_BT_SLEEP_LE_ADV;
            out->opcode = SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE;
            out->length = 1u;
            out->params[0] = 1u;
            return true;
        }
    }
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    return false;
}

SWITCH_BT_SLEEP_LE_FN void switch_bt_sleep_le_restore_done(switch_bt_sleep_le *s, bool ok, bool clear_on_error)
{
    const uint8_t kind = s->active_kind;
    s->active_kind = SWITCH_BT_SLEEP_LE_NONE;
    if (kind == SWITCH_BT_SLEEP_LE_SCAN) {
        if (ok) {
            s->scan_paused = false;
            s->scan_enabled = true;
        } else if (clear_on_error) {
            s->scan_paused = false;
        }
    } else if (kind == SWITCH_BT_SLEEP_LE_EXT_SCAN) {
        if (ok) {
            s->ext_scan_paused = false;
            s->ext_scan_enabled = true;
        } else if (clear_on_error) {
            s->ext_scan_paused = false;
        }
    } else if (kind == SWITCH_BT_SLEEP_LE_ADV) {
        if (ok) {
            s->adv_paused = false;
            s->adv_enabled = true;
        } else if (clear_on_error) {
            s->adv_paused = false;
        }
    }
}

SWITCH_BT_SLEEP_LE_FN const char *switch_bt_sleep_le_paused_note(const switch_bt_sleep_le *s)
{
    const bool scan = s->scan_paused || s->ext_scan_paused;
    if (scan && s->adv_paused)
        return ", LE scan/adv paused";
    if (scan)
        return ", LE scan paused";
    if (s->adv_paused)
        return ", LE adv paused";
    return "";
}

#ifdef __cplusplus
}
#endif

#undef SWITCH_BT_SLEEP_LE_FN
#endif
