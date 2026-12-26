/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_IMAGE_H
#define SWITCH_A3_IMAGE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "abi.h"

enum {
    SWITCH_A3_IMAGE_BASE = 0x180000,
    SWITCH_A3_IMAGE_BYTES = 583641,
    SWITCH_A3_PAYLOAD_BASE = 0x20e7dc,
    SWITCH_A3_HEAP_CALL = 0x1e006c,
    SWITCH_A3_ATTACH_RETURN = 0x1e9b8e,
    SWITCH_A3_RX_CALL = 0x1a7d0c,
    SWITCH_A3_TX_POINTER = 0x1de59c,
    SWITCH_A3_TX_STATUS_CALL = 0x196a86,
    SWITCH_A3_PM_STATUS_CALL = 0x1969fc,
    SWITCH_A3_CHANNEL_CALL = 0x1cfb1a,
    SWITCH_A3_PM_PREPARE_BRANCH = 0x1cf6e6,
    SWITCH_A3_PM_SUBMIT_CALL = 0x19542c,
    SWITCH_A3_PM_SET_ENTRY = 0x193662,
    SWITCH_A3_EARLY_ATTACH_CALL = 0x1e8f3a,
    SWITCH_A3_AUTH_TX_CALL = 0x1a6c8c,
    SWITCH_A3_EAPOL_RX_CALL = 0x19bf52,
    SWITCH_A3_RSN_BUILD_PTR = 0x1ea03c,
    SWITCH_A3_RSN_CALC_PTR = 0x1ea040,
    SWITCH_A3_RSN_PARSE_PTR = 0x1ea054,
    SWITCH_A3_CHANIM_CLOSE_CALL1 = 0x1b1a18,
    SWITCH_A3_CHANIM_CLOSE_CALL2 = 0x1b1b2a,
    SWITCH_A3_EN0_PKTFETCH_CALL1 = 0x18fee4,
    SWITCH_A3_EN0_PKTFETCH_CALL2 = 0x19bf8a,
    SWITCH_A3_EN0_RX_CALL = 0x18cd9a,
};

static inline int switch_a3_state_range_valid(uint32_t address, uint32_t ram_begin, uint32_t ram_bytes)
{
    return !(address & 3u) && ram_bytes >= sizeof(struct switch_a3_caps) && ram_bytes <= UINT32_MAX - ram_begin &&
           address >= ram_begin && address - ram_begin <= ram_bytes - sizeof(struct switch_a3_caps);
}

struct switch_a3_candidate_entries {
    uint32_t heap, attach, rx, tx, tx_status, pm_status, channel, pm_prepare, pm_submit, pm_set;
    uint32_t early_attach, auth_tx, eapol_rx, rsn_build, rsn_calc, rsn_parse, chanim_close;
    uint32_t en0_pktfetch, en0_rx;
};

static inline void switch_a3_branch(uint8_t *out, uint32_t site, uint32_t target, int link)
{
    const uint32_t offset = target - site - 4;
    const uint32_t sign = (offset >> 24) & 1;
    const uint32_t j1 = ~((offset >> 23) ^ sign) & 1;
    const uint32_t j2 = ~((offset >> 22) ^ sign) & 1;
    const uint16_t first = (uint16_t)(0xf000 | sign << 10 | ((offset >> 12) & 0x3ff));
    const uint16_t second = (uint16_t)((link ? 0xd000 : 0x9000) | j1 << 13 | j2 << 11 | ((offset >> 1) & 0x7ff));
    out[0] = (uint8_t)first;
    out[1] = (uint8_t)(first >> 8);
    out[2] = (uint8_t)second;
    out[3] = (uint8_t)(second >> 8);
}

static inline int switch_a3_patch_bounded_image(const uint8_t *image, size_t image_length, uint8_t *out,
                                                size_t out_length, const uint8_t *payload, size_t payload_length,
                                                uint32_t heap_entry, uint32_t attach_entry, uint32_t rx_entry,
                                                size_t maximum)
{
    static const uint8_t heap_original[4] = {0xff, 0xf7, 0x96, 0xfd};
    static const uint8_t attach_original[4] = {0x20, 0x46, 0x11, 0xb0};
    static const uint8_t rx_original[4] = {0xf5, 0xf7, 0x74, 0xf9};
    const size_t payload_offset = SWITCH_A3_PAYLOAD_BASE - SWITCH_A3_IMAGE_BASE;
    if (!image || !out || !payload || image_length != SWITCH_A3_IMAGE_BYTES || !payload_length ||
        payload_length > maximum || payload_length & 3 || out_length < payload_offset + payload_length ||
        heap_entry < SWITCH_A3_PAYLOAD_BASE || heap_entry >= SWITCH_A3_PAYLOAD_BASE + payload_length ||
        attach_entry < SWITCH_A3_PAYLOAD_BASE || attach_entry >= SWITCH_A3_PAYLOAD_BASE + payload_length ||
        rx_entry < SWITCH_A3_PAYLOAD_BASE || rx_entry >= SWITCH_A3_PAYLOAD_BASE + payload_length ||
        (heap_entry | attach_entry | rx_entry) & 1)
        return 0;
    if (memcmp(image + SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE, heap_original, sizeof heap_original) ||
        memcmp(image + SWITCH_A3_ATTACH_RETURN - SWITCH_A3_IMAGE_BASE, attach_original, sizeof attach_original) ||
        memcmp(image + SWITCH_A3_RX_CALL - SWITCH_A3_IMAGE_BASE, rx_original, sizeof rx_original))
        return 0;
    memcpy(out, image, image_length);
    memset(out + image_length, 0, payload_offset - image_length);
    memcpy(out + payload_offset, payload, payload_length);
    switch_a3_branch(out + SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE, SWITCH_A3_HEAP_CALL, heap_entry, 1);
    switch_a3_branch(out + SWITCH_A3_ATTACH_RETURN - SWITCH_A3_IMAGE_BASE, SWITCH_A3_ATTACH_RETURN, attach_entry, 0);
    switch_a3_branch(out + SWITCH_A3_RX_CALL - SWITCH_A3_IMAGE_BASE, SWITCH_A3_RX_CALL, rx_entry, 1);
    return 1;
}

static inline int switch_a3_patch_image(const uint8_t *image, size_t image_length, uint8_t *out, size_t out_length,
                                        const uint8_t *payload, size_t payload_length, uint32_t heap_entry,
                                        uint32_t attach_entry, uint32_t rx_entry)
{
    return switch_a3_patch_bounded_image(image, image_length, out, out_length, payload, payload_length, heap_entry,
                                         attach_entry, rx_entry, SWITCH_A3_BOOTSTRAP_MAX_BYTES);
}

static inline int switch_a3_patch_candidate_image(const uint8_t *image, size_t image_length, uint8_t *out,
                                                  size_t out_length, const uint8_t *payload, size_t payload_length,
                                                  const struct switch_a3_candidate_entries *entries)
{
    static const uint32_t sites[] = {
        SWITCH_A3_TX_POINTER,         SWITCH_A3_RSN_BUILD_PTR,      SWITCH_A3_RSN_CALC_PTR,
        SWITCH_A3_RSN_PARSE_PTR,      SWITCH_A3_TX_STATUS_CALL,     SWITCH_A3_PM_STATUS_CALL,
        SWITCH_A3_CHANNEL_CALL,       SWITCH_A3_PM_PREPARE_BRANCH,  SWITCH_A3_PM_SUBMIT_CALL,
        SWITCH_A3_PM_SET_ENTRY,       SWITCH_A3_EARLY_ATTACH_CALL,  SWITCH_A3_AUTH_TX_CALL,
        SWITCH_A3_EAPOL_RX_CALL,      SWITCH_A3_CHANIM_CLOSE_CALL1, SWITCH_A3_CHANIM_CLOSE_CALL2,
        SWITCH_A3_EN0_PKTFETCH_CALL1, SWITCH_A3_EN0_PKTFETCH_CALL2, SWITCH_A3_EN0_RX_CALL,
    };
    static const uint8_t original[][4] = {
        {0xa5, 0xc7, 0x18, 0x00}, {0x41, 0xe3, 0x19, 0x00}, {0x93, 0xe3, 0x19, 0x00}, {0x89, 0xeb, 0x02, 0x00},
        {0xc6, 0xf6, 0x21, 0xfe}, {0xff, 0xf7, 0x98, 0xfa}, {0xc3, 0xf7, 0x2b, 0xfe}, {0x1b, 0x7a, 0x53, 0xb9},
        {0xff, 0xf7, 0x2e, 0xff}, {0xd0, 0xf8, 0x20, 0x31}, {0xfe, 0xf7, 0x75, 0xfd}, {0x82, 0xf6, 0x70, 0xff},
        {0xef, 0xf7, 0xab, 0xfc}, {0xff, 0xf7, 0xb0, 0xfd}, {0xff, 0xf7, 0x27, 0xfd}, {0xfe, 0xf7, 0x36, 0xfd},
        {0xf2, 0xf7, 0xe3, 0xfc}, {0x3f, 0xf0, 0x76, 0xfc},
    };

    static const struct {
        uint32_t site;
        uint8_t orig[4];
    } zero_patches[] = {
        {0x1e8f44, {0x0c, 0xbf, 0x8c, 0x20}}, {0x18ebc0, {0xfd, 0xf7, 0xfa, 0xf9}},
        {0x193610, {0xf8, 0xf7, 0xd2, 0xfc}}, {0x195f40, {0xf6, 0xf7, 0x3a, 0xf8}},
        {0x196ea8, {0xf5, 0xf7, 0x86, 0xf8}}, {0x196f0e, {0xf5, 0xf7, 0x53, 0xf8}},
        {0x197470, {0xf4, 0xf7, 0xa2, 0xfd}}, {0x199baa, {0xf2, 0xf7, 0x05, 0xfa}},
        {0x199bc0, {0xf2, 0xf7, 0x96, 0xfb}}, {0x199bd0, {0xf2, 0xf7, 0xd7, 0xf9}},
        {0x1a7b4c, {0xe4, 0xf7, 0xbc, 0xfb}}, {0x1a917c, {0xe2, 0xf7, 0x1c, 0xff}},
        {0x1e8e7c, {0x09, 0xf0, 0x5a, 0xfd}}, {0x18ea6e, {0x46, 0xf0, 0xa9, 0xf8}},
        {0x19f07c, {0x35, 0xf0, 0x2c, 0xfe}}, {0x19f12a, {0x35, 0xf0, 0xd5, 0xfd}},
        {0x1a958e, {0x2b, 0xf0, 0x0d, 0xfb}}, {0x1a969c, {0x2b, 0xf0, 0x7e, 0xfa}},
        {0x193cc2, {0x0e, 0xf0, 0x21, 0xfd}}, {0x194426, {0x0e, 0xf0, 0x6f, 0xf9}},
        {0x199720, {0x08, 0xf0, 0xf2, 0xff}}, {0x19a048, {0x08, 0xf0, 0x5e, 0xfb}},
        {0x19a574, {0x08, 0xf0, 0xc8, 0xf8}}, {0x19ade4, {0x08, 0xf0, 0x10, 0xf8}},
        {0x1a6472, {0xfc, 0xf7, 0x49, 0xf9}}, {0x1a6dca, {0xfb, 0xf7, 0x9d, 0xfc}},
        {0x1a71ba, {0xfb, 0xf7, 0xa5, 0xfa}}, {0x1a96ec, {0xf8, 0xf7, 0x1d, 0xff}},
        {0x1a9784, {0xf8, 0xf7, 0xe7, 0xff}}, {0x1a9910, {0xf8, 0xf7, 0xb2, 0xfe}},
        {0x1e8e24, {0x00, 0xf0, 0xbe, 0xff}}, {0x199d4a, {0x03, 0xf0, 0x82, 0xfe}},
        {0x19b0ae, {0x02, 0xf0, 0x66, 0xfd}}, {0x1e8efc, {0x09, 0xf0, 0x38, 0xfb}},
    };

    static const uint8_t zero_insn[4] = {0x00, 0x20, 0x00, 0xbf};

    /* TCAM 0x181948 (ROM PC 0x2dfc0) branches to ROM 0x00189c returning BCME_UNSUPPORTED. */
    static const struct {
        uint32_t site;
        uint8_t orig[4];
        uint8_t patch[4];
    } fixed_patches[] = {
        {0x1e8e86, {0x00, 0xf0, 0xc0, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
        {0x1d0512, {0x04, 0xf0, 0xd7, 0xbb}, {0x00, 0x20, 0x70, 0x47}},
        {0x1ead7c, {0xa0, 0x68, 0x2a, 0x46}, {0x00, 0xf0, 0x88, 0xb8}},
        {0x1819f8, {0x6a, 0xf1, 0x23, 0xbe}, {0x00, 0x20, 0x70, 0x47}},
        {0x181a00, {0x6a, 0xf1, 0x8c, 0xbc}, {0x00, 0x20, 0x70, 0x47}},
        {0x181d38, {0x69, 0xf1, 0x78, 0xb8}, {0x00, 0x20, 0x70, 0x47}},
        {0x1e8e2e, {0x00, 0xf0, 0xe6, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
        {0x181938, {0x6f, 0xf1, 0x80, 0xbd}, {0x00, 0x20, 0x70, 0x47}},
        {0x181940, {0x6f, 0xf1, 0x57, 0xbd}, {0x00, 0x20, 0x70, 0x47}},
        {0x181948, {0x6f, 0xf1, 0x6a, 0xbd}, {0xd3, 0xf7, 0x6c, 0xbc}},
        {0x1e8f06, {0x00, 0xf0, 0x90, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
    };

    if (!image || image_length != SWITCH_A3_IMAGE_BYTES || !entries || payload_length > SWITCH_A3_CANDIDATE_MAX_BYTES)
        return 0;
    const uint32_t targets[] = {
        entries->tx,           entries->rsn_build,    entries->rsn_calc,   entries->rsn_parse,    entries->tx_status,
        entries->pm_status,    entries->channel,      entries->pm_prepare, entries->pm_submit,    entries->pm_set,
        entries->early_attach, entries->auth_tx,      entries->eapol_rx,   entries->chanim_close, entries->chanim_close,
        entries->en0_pktfetch, entries->en0_pktfetch, entries->en0_rx,
    };
    for (size_t index = 0; index < sizeof sites / sizeof *sites; ++index)
        if (targets[index] < SWITCH_A3_PAYLOAD_BASE || targets[index] >= SWITCH_A3_PAYLOAD_BASE + payload_length ||
            (targets[index] & 1u) || memcmp(image + sites[index] - SWITCH_A3_IMAGE_BASE, original[index], 4))
            return 0;
    for (size_t index = 0; index < sizeof zero_patches / sizeof *zero_patches; ++index)
        if (memcmp(image + zero_patches[index].site - SWITCH_A3_IMAGE_BASE, zero_patches[index].orig, 4))
            return 0;
    for (size_t index = 0; index < sizeof fixed_patches / sizeof *fixed_patches; ++index)
        if (memcmp(image + fixed_patches[index].site - SWITCH_A3_IMAGE_BASE, fixed_patches[index].orig, 4))
            return 0;
    if (!switch_a3_patch_bounded_image(image, image_length, out, out_length, payload, payload_length, entries->heap,
                                       entries->attach, entries->rx, SWITCH_A3_CANDIDATE_MAX_BYTES))
        return 0;
    for (size_t index = 0; index < 4; ++index) {
        const uint32_t ptr_val = targets[index] | 1u;
        uint8_t *pointer = out + sites[index] - SWITCH_A3_IMAGE_BASE;
        for (uint32_t b = 0; b < 4; ++b)
            pointer[b] = (uint8_t)(ptr_val >> (b * 8));
    }
    for (size_t index = 4; index < sizeof sites / sizeof *sites; ++index)
        switch_a3_branch(out + sites[index] - SWITCH_A3_IMAGE_BASE, sites[index], targets[index],
                         sites[index] != SWITCH_A3_PM_PREPARE_BRANCH && sites[index] != SWITCH_A3_PM_SET_ENTRY);
    for (size_t index = 0; index < sizeof zero_patches / sizeof *zero_patches; ++index)
        memcpy(out + zero_patches[index].site - SWITCH_A3_IMAGE_BASE, zero_insn, sizeof zero_insn);
    for (size_t index = 0; index < sizeof fixed_patches / sizeof *fixed_patches; ++index)
        memcpy(out + fixed_patches[index].site - SWITCH_A3_IMAGE_BASE, fixed_patches[index].patch, 4);
    return 1;
}

#endif
