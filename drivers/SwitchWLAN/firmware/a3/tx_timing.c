/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "tx_timing.h"
#include "util.h"

int switch_a3_tx_timing(uint8_t *frame, uint32_t bytes, uint64_t now, uint64_t expiry, uint32_t *lifetime)
{
    /* D11 stores TSF[23:8]; constrain deadlines to its half-wrap interval. */
    expiry &= ~(uint64_t)255u;
    if (expiry <= now)
        return -2;
    if (expiry - now > 0x7fffffu)
        return -1;
    *lifetime = (uint32_t)expiry;
    static const uint8_t prefix[6] = {0x7f, 0, 0x17, 0xf2, 8, 0x10};
    static const uint8_t bssid[6] = {0, 0x25, 0, 0xff, 0x94, 0x73};
    if (bytes < 32 || (frame[0] & 0xfcu) != 0xd0u || (frame[30] != 0 && frame[30] != 3))
        return 0;
    if (switch_a3_memcmp(frame + 24, prefix, 6) || switch_a3_memcmp(frame + 16, bssid, 6))
        return 0;
    if (bytes < 40 || frame[31])
        return -1;
    uint32_t sync = 0, counter = 0;
    for (uint32_t at = 40; at < bytes;) {
        if (bytes - at < 3)
            return -1;
        const uint32_t length = switch_a3_rd16(frame + at + 1);
        if (length > bytes - at - 3)
            return -1;
        if (frame[at] == 4) {
            if (sync || length < 33)
                return -1;
            counter = switch_a3_rd16(frame + at + 4);
            if (!counter || counter > 64)
                return -1;
            sync = at + 3;
        }
        at += length + 3;
    }
    uint32_t old_target;
    switch_a3_memcpy(&old_target, frame + 36, sizeof old_target);
    const uint32_t elapsed = (uint32_t)now - old_target;
    if (!sync || elapsed >= counter * 1024u)
        return -1;
    uint64_t boundary = (now + counter * 1024u - elapsed) & ~(uint64_t)255u;
    if (boundary <= now)
        return -2;
    if (boundary < expiry)
        *lifetime = (uint32_t)boundary;
    /* Legacy peers use the countdown directly at RX. Keep its fractional TU in PHY minus target. */
    counter -= elapsed >> 10;
    frame[sync + 1] = (uint8_t)counter;
    frame[sync + 15] = counter > 48 ? (uint8_t)(counter - 48) : 0;
    frame[sync + 16] = 0;
    frame[sync + 29] = (uint8_t)((frame[sync + 29] & 0xfcu) | ((64 - counter) >> 4));
    const uint32_t timestamps[2] = {(uint32_t)now, (uint32_t)now - (elapsed & 1023u)};
    switch_a3_memcpy(frame + 32, timestamps, sizeof timestamps);
    return 1;
}
