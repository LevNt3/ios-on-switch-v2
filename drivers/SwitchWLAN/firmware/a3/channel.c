/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "channel.h"
#include "clock.h"
#include "wire.h"
#include "diagnostic.h"
#include "util.h"
#include <stddef.h>

extern void switch_a3_scan_abort(void *scan, uint32_t status);
extern int switch_a3_channel_valid(void *manager, uint32_t chanspec);
extern int switch_a3_channel_restricted(void *manager, uint32_t chanspec);
extern void switch_a3_pm_request(void *bsscfg, uint32_t enabled);
extern int switch_a3_pm_effective(void *bsscfg);
extern void *switch_a3_malloc_zero(uint32_t length);

struct switch_a3_channel_state {
    uint8_t active, associated, pm_ack, pm_attempted, pm_requesting, pm_captured;
    uint8_t ap[6];
    void *scan, *private_context, *pm_packet;
    uintptr_t pm_token;
    uint32_t result;
    struct switch_a3_channel_binding binding;
};

static struct switch_a3_channel_state *switch_a3_channel;

const struct switch_a3_channel_binding *switch_a3_channel_current(void)
{
    return switch_a3_channel ? &switch_a3_channel->binding : NULL;
}

static void *switch_a3_channel_pointer(const void *base, size_t offset)
{
    return *(void *const *)((const uint8_t *)base + offset);
}

void *switch_a3_station_bsscfg(void *wlc)
{
    if (!wlc)
        return NULL;
    void *bsscfg = switch_a3_channel_pointer(wlc, 0x26c);
    return bsscfg && switch_a3_channel_pointer(bsscfg, 0) == wlc && !*((const uint8_t *)bsscfg + 6) ? bsscfg : NULL;
}

int switch_a3_channel_usable(void *wlc, uint16_t chanspec)
{
    void *manager = wlc ? switch_a3_channel_pointer(wlc, 0x15c) : NULL;
    return manager && (chanspec & 0x3800u) == 0x1000u && switch_a3_channel_valid(manager, chanspec) &&
           !switch_a3_channel_restricted(manager, chanspec);
}

uint16_t switch_a3_channel_socials(void *wlc)
{
    static const uint16_t social[3] = {0x1006, 0xd02c, 0xd095};
    uint16_t channels = 0;
    for (unsigned i = 0; i < 3u; ++i)
        if (switch_a3_channel_usable(wlc, social[i]))
            channels |= (uint16_t)(1u << i);
    return channels;
}

uint16_t switch_a3_channel_home(void *wlc)
{
    return wlc && *((const uint8_t *)wlc + 25) ? *(const uint16_t *)((const uint8_t *)wlc + 0x466) : 0;
}

static int switch_a3_channel_address(const struct switch_a3_channel_state *s, const uint8_t *address)
{
#if defined(SWITCH_A3_ROM_LIBC) && SWITCH_A3_ROM_LIBC
    return !switch_a3_memcmp(address, s->ap, 6);
#else
    for (size_t index = 0; index < 6; ++index)
        if (address[index] != s->ap[index])
            return 0;
    return 1;
#endif
}

static void switch_a3_channel_pm_clear(struct switch_a3_channel_state *s)
{
    s->pm_packet = NULL;
    s->pm_token = 0;
    s->pm_ack = s->pm_requesting = 0;
}

static int switch_a3_channel_pm_frame(const struct switch_a3_channel_state *s, const uint8_t *header, uint32_t fc)
{
    const uint32_t kind = fc & 0x03ffu;
    return header && (kind == 0x0148u || kind == 0x01c8u) && switch_a3_rd16(header) == (uint16_t)fc &&
           switch_a3_channel_address(s, header + 4) && switch_a3_channel_address(s, header + 16);
}

int switch_a3_channel_owned(void)
{
    const struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!s || !s->active)
        return 0;
    const struct switch_a3_channel_binding *binding = &s->binding;
    const void *scan = s->scan, *private_context = s->private_context;
    return switch_a3_channel_pointer(binding->wlc, 0x168) == scan &&
           switch_a3_channel_pointer(scan, 0) == private_context &&
           switch_a3_channel_pointer(private_context, 8) == binding->wlc && *((const uint8_t *)scan + 6) &&
           (uintptr_t)switch_a3_channel_pointer(private_context, 0x1fc) == binding->completion &&
           switch_a3_channel_pointer(private_context, 0x200) == binding->completion_context &&
           (uintptr_t)switch_a3_channel_pointer(private_context, 0x22c) == binding->entered &&
           switch_a3_channel_pointer(private_context, 0x230) == binding->entered_context;
}

int switch_a3_channel_claim(const struct switch_a3_channel_binding *binding)
{
    if (!binding || !binding->wlc || !binding->bsscfg || !(binding->completion & 1u) || !(binding->entered & 1u) ||
        !binding->completion_context || !binding->entered_context || !binding->session || !binding->clock_epoch ||
        !binding->generation || !binding->home_chanspec || !binding->target_chanspec)
        return -2;
    struct switch_a3_channel_state *s = switch_a3_channel;
    if (s && s->active)
        return -16;
    void *scan = switch_a3_channel_pointer(binding->wlc, 0x168);
    if (!scan || !switch_a3_channel_pointer(scan, 0))
        return -25;
    void *private_context = switch_a3_channel_pointer(scan, 0);
    if (switch_a3_channel_pointer(private_context, 8) != binding->wlc ||
        switch_a3_channel_pointer(binding->bsscfg, 0) != binding->wlc || *((uint8_t *)binding->bsscfg + 6))
        return -2;
    if (*((uint8_t *)scan + 6))
        return -16;
    uint64_t now;
    if (switch_a3_clock_read(binding->wlc, &now) || binding->expiry_tsf <= now)
        return -29;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return -27;
        switch_a3_channel = s;
    }
    s->binding = *binding;
    s->scan = scan;
    s->private_context = private_context;
    s->associated = *((uint8_t *)binding->bsscfg + 8) != 0;
#if defined(SWITCH_A3_ROM_LIBC) && SWITCH_A3_ROM_LIBC
    switch_a3_memcpy(s->ap, (uint8_t *)binding->bsscfg + 216, 6);
#else
    for (size_t index = 0; index < 6; ++index)
        s->ap[index] = *((uint8_t *)binding->bsscfg + 216 + index);
#endif
    switch_a3_channel_pm_clear(s);
    s->pm_attempted = s->pm_captured = 0;
    s->result = SWITCH_A3_CHANNEL_OK;
    s->active = 1;
    return 0;
}

int switch_a3_channel_pm_prepare(void *bsscfg)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!switch_a3_channel_owned())
        return 0;
    const struct switch_a3_channel_binding *binding = &s->binding;
    if (bsscfg != binding->bsscfg || !s->associated || binding->home_chanspec == binding->target_chanspec ||
        !switch_a3_channel_address(s, (const uint8_t *)bsscfg + 216))
        return 0;
    if (!s->pm_attempted) {
        const uint8_t *pm = switch_a3_channel_pointer(bsscfg, 0x120);
        /* Reuse an already-ACKed PM 2 sleep state (pm[11] = PM_INDICATED, pm[108] = 0 unacked retries). */
        if (pm && pm[8] && !pm[10] && pm[11] && !pm[108] && switch_a3_pm_effective(bsscfg)) {
            s->pm_attempted = s->pm_captured = s->pm_ack = 1;
            SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_acks));
            SWITCH_A3_DIAG_PM(ACKED, 0x82u);
            return 1;
        }
        const uintptr_t token = (uintptr_t)binding->completion_context;
        s->pm_attempted = s->pm_requesting = 1;
        s->pm_token = token;
        SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_requests));
        SWITCH_A3_DIAG_PM(PENDING, SWITCH_A3_PM_STATUS_UNAVAILABLE);
        switch_a3_pm_request(bsscfg, 1);
        if (s->pm_token == token) {
            s->pm_requesting = 0;
            if (!s->pm_captured) {
                SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_failed));
                SWITCH_A3_DIAG_PM(NO_PACKET, SWITCH_A3_PM_STATUS_UNAVAILABLE);
                switch_a3_channel_pm_clear(s);
            }
        }
    }
    return 1;
}

uintptr_t switch_a3_channel_pm_capture(void *wlc, void *packet, void *scb)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!s || !s->pm_requesting || s->pm_captured || !packet || !scb || !switch_a3_channel_owned() ||
        wlc != s->binding.wlc || switch_a3_channel_pointer(scb, 16) != s->binding.bsscfg ||
        (*(const uint32_t *)((const uint8_t *)packet + 24) & 0x400u) ||
        *(const uint16_t *)((const uint8_t *)packet + 12) < 24)
        return 0;
    const uint8_t *header = switch_a3_channel_pointer(packet, 8);
    if (!header || !switch_a3_channel_pm_frame(s, header, switch_a3_rd16(header)))
        return 0;
    s->pm_captured = 1;
    s->pm_packet = packet;
    SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_packets));
    return s->pm_token;
}

void switch_a3_channel_pm_submitted(uintptr_t token, int accepted)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (s && token && token == s->pm_token && !accepted) {
        SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_failed));
        SWITCH_A3_DIAG_PM(SUBMIT_REFUSED, SWITCH_A3_PM_STATUS_UNAVAILABLE);
        switch_a3_channel_pm_clear(s);
    }
}

void switch_a3_channel_pm_set(void *bsscfg, uint32_t enabled)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (s && !enabled && bsscfg == s->binding.bsscfg) {
        if (s->pm_token || s->pm_ack)
            SWITCH_A3_DIAG_PM(INVALIDATED, SWITCH_A3_PM_STATUS_UNAVAILABLE);
        switch_a3_channel_pm_clear(s);
    }
}

void switch_a3_channel_pm_status(void *wlc, void *bsscfg, void *packet, uint32_t original_fc, uint32_t compact_status,
                                 const uint8_t *header)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!switch_a3_channel_owned() || wlc != s->binding.wlc || bsscfg != s->binding.bsscfg)
        return;
    if (s->pm_ack && !(compact_status & 0xdcu) && header && (original_fc & 0x030fu) == 0x0108u &&
        switch_a3_channel_address(s, header + 4)) {
        s->pm_ack = 0;
        SWITCH_A3_DIAG_PM(INVALIDATED, compact_status);
    }
    if (!packet || packet != s->pm_packet || !s->pm_token)
        return;
    SWITCH_A3_DIAG_PM(PENDING, compact_status);
    if (compact_status & 0x40u)
        return;
    s->pm_packet = NULL;
    s->pm_token = 0;
    s->pm_requesting = 0;
    const uint8_t *pm = switch_a3_channel_pointer(bsscfg, 0x120);
    if ((compact_status & 0xfeu) != 0x82u || !pm[8] || !s->associated ||
        !switch_a3_channel_pm_frame(s, header, original_fc) ||
        !switch_a3_channel_address(s, (const uint8_t *)bsscfg + 216)) {
        SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_failed));
        SWITCH_A3_DIAG_PM(STATUS_REJECTED, compact_status);
        switch_a3_channel_pm_clear(s);
        return;
    }
    s->pm_ack = 1;
    SWITCH_A3_DIAG(SWITCH_A3_DIAG_FIELD(pm_acks));
    SWITCH_A3_DIAG_PM(ACKED, compact_status);
}

int switch_a3_channel_may_leave(void *wlc, uint32_t chanspec)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!s || !s->active || wlc != s->binding.wlc)
        return 1;
    if (!switch_a3_channel_owned()) {
        if (s->pm_token || s->pm_ack)
            SWITCH_A3_DIAG_PM(OWNERSHIP_LOST, SWITCH_A3_PM_STATUS_UNAVAILABLE);
        switch_a3_channel_pm_clear(s);
        s->result = SWITCH_A3_CHANNEL_OWNERSHIP_LOST;
        s->active = 0;
        return 1;
    }
    if (s->result != SWITCH_A3_CHANNEL_OK) {
        SWITCH_A3_DIAG_COUNT(GATE_DENY);
        return 0;
    }
    const struct switch_a3_channel_binding *binding = &s->binding;
    uint64_t now;
    if (switch_a3_clock_read(wlc, &now))
        s->result = SWITCH_A3_CHANNEL_CLOCK_FAILED;
    else if (now >= binding->expiry_tsf)
        s->result = SWITCH_A3_CHANNEL_EXPIRED;
    else if (chanspec != binding->target_chanspec ||
             *(const uint16_t *)((const uint8_t *)wlc + 0x466) != binding->home_chanspec ||
             ((*((uint8_t *)binding->bsscfg + 8) != 0) != s->associated) ||
             !switch_a3_channel_address(s, (uint8_t *)binding->bsscfg + 216))
        s->result = SWITCH_A3_CHANNEL_STATION_CHANGED;
    else if (chanspec != binding->home_chanspec && !switch_a3_channel_usable(wlc, (uint16_t)chanspec))
        s->result = SWITCH_A3_CHANNEL_RESTRICTED;
    else if (s->associated && chanspec != binding->home_chanspec) {
        const uint8_t *pm = switch_a3_channel_pointer(binding->bsscfg, 0x120);
        if (!s->pm_ack || !pm[8] || pm[10] || !switch_a3_pm_effective(binding->bsscfg))
            s->result = SWITCH_A3_CHANNEL_NO_PM_ACK;
    }
    SWITCH_A3_DIAG(
        SWITCH_A3_DIAG_INDEX(s->result == SWITCH_A3_CHANNEL_OK ? SWITCH_A3_DIAG_GATE_ALLOW : SWITCH_A3_DIAG_GATE_DENY));
    return s->result == SWITCH_A3_CHANNEL_OK;
}

int switch_a3_channel_abort(void)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!s)
        return 0;
    const int pm_active = s->pm_token || s->pm_ack;
    switch_a3_channel_pm_clear(s);
    if (!s->active)
        return s->result == SWITCH_A3_CHANNEL_OWNERSHIP_LOST ? -1 : 0;
    if (!switch_a3_channel_owned()) {
        if (pm_active)
            SWITCH_A3_DIAG_PM(OWNERSHIP_LOST, SWITCH_A3_PM_STATUS_UNAVAILABLE);
        s->result = SWITCH_A3_CHANNEL_OWNERSHIP_LOST;
        s->active = 0;
        return -1;
    }
    if (pm_active)
        SWITCH_A3_DIAG_PM(CANCELLED, SWITCH_A3_PM_STATUS_UNAVAILABLE);
    s->result = SWITCH_A3_CHANNEL_CANCELLED;
    switch_a3_scan_abort(s->scan, 4);
    return 0;
}

uint32_t switch_a3_channel_complete(void)
{
    struct switch_a3_channel_state *const s = switch_a3_channel;
    if (!s)
        return SWITCH_A3_CHANNEL_OK;
    if (s->pm_packet)
        SWITCH_A3_DIAG_PM(CANCELLED, SWITCH_A3_PM_STATUS_UNAVAILABLE);
    switch_a3_channel_pm_clear(s);
    s->active = 0;
    return s->result;
}
