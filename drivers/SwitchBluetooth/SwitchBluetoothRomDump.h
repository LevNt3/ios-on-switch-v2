/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Broadcom HCI Read_RAM (0xFC4D) helpers and BCM4356A3 ROM/SRAM/RAM dump plan. */
#ifndef SWITCH_BLUETOOTH_ROM_DUMP_H
#define SWITCH_BLUETOOTH_ROM_DUMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define SWITCH_BT_ROM_DUMP_FN inline
#else
#define SWITCH_BT_ROM_DUMP_FN static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SWITCH_BT_OP_READ_RAM = 0xfc4du,
    /* 4-byte aligned; 3 B Command Complete header + 1 B status + 248 B data = 252 B <= 255 B max HCI event payload. */
    SWITCH_BT_READ_RAM_CHUNK = 248u,
    SWITCH_BT_ROM_DUMP_PROBE_STEP = 0x1000u,
    SWITCH_BT_ROM_DUMP_REGIONS = 3u,
};

typedef struct {
    const char *filename;
    uint32_t base;
    uint32_t guaranteed_len;
    uint32_t probe_end;
    uint32_t probe_step;
} switch_bt_dump_region_spec;

typedef struct {
    uint32_t bytes_written;
    uint32_t guaranteed_written;
    uint32_t tail_written;
    int probe_error;
} switch_bt_dump_result;

typedef int (*switch_bt_read_chunk_fn)(uint32_t addr, uint8_t *out, uint8_t len, void *ctx);
typedef int (*switch_bt_write_bytes_fn)(const uint8_t *data, uint32_t len, void *ctx);

SWITCH_BT_ROM_DUMP_FN void switch_bt_read_ram_params(uint8_t out[5], uint32_t addr, uint8_t len)
{
    out[0] = (uint8_t)(addr & 0xffu);
    out[1] = (uint8_t)((addr >> 8) & 0xffu);
    out[2] = (uint8_t)((addr >> 16) & 0xffu);
    out[3] = (uint8_t)((addr >> 24) & 0xffu);
    out[4] = len;
}

SWITCH_BT_ROM_DUMP_FN uint8_t switch_bt_read_ram_reply_len(const uint8_t *reply, uint8_t replyLen, uint8_t expectedLen)
{
    if (!reply || expectedLen == 0u || reply[0] != 0u)
        return 0u;
    if ((uint32_t)replyLen < 1u + (uint32_t)expectedLen)
        return 0u;
    return expectedLen;
}

/* Guaranteed spans cover every address touched by bazel/pinned/firmware/BCM4356A3.hcd; tails probe in 4 KiB pages. */
SWITCH_BT_ROM_DUMP_FN const switch_bt_dump_region_spec *switch_bt_dump_plan(size_t *count)
{
    static const switch_bt_dump_region_spec kPlan[SWITCH_BT_ROM_DUMP_REGIONS] = {
        {"bt-rom.bin", 0x00000000u, 0x00090000u, 0x000d0000u, SWITCH_BT_ROM_DUMP_PROBE_STEP},
        {"bt-sram.bin", 0x000d0000u, 0x00008000u, 0x000f0000u, SWITCH_BT_ROM_DUMP_PROBE_STEP},
        {"bt-ram.bin", 0x00200000u, 0x0001a000u, 0x00240000u, SWITCH_BT_ROM_DUMP_PROBE_STEP},
    };
    if (count)
        *count = SWITCH_BT_ROM_DUMP_REGIONS;
    return kPlan;
}

SWITCH_BT_ROM_DUMP_FN uint32_t switch_bt_dump_region_max_len(const switch_bt_dump_region_spec *spec)
{
    if (!spec || spec->guaranteed_len > UINT32_MAX - spec->base)
        return 0u;
    const uint32_t guaranteed_end = spec->base + spec->guaranteed_len;
    if (spec->probe_end > guaranteed_end)
        return spec->probe_end - spec->base;
    return spec->guaranteed_len;
}

SWITCH_BT_ROM_DUMP_FN int switch_bt_dump_chunks(uint32_t addr, uint32_t len, switch_bt_read_chunk_fn read_chunk,
                                                switch_bt_write_bytes_fn write_bytes, void *ctx, uint32_t *written_out,
                                                bool *was_read_error)
{
    uint8_t buf[SWITCH_BT_READ_RAM_CHUNK];
    uint32_t done = 0u;
    if (written_out)
        *written_out = 0u;
    if (was_read_error)
        *was_read_error = false;
    if (!read_chunk || !write_bytes)
        return -1;
    while (done < len) {
        const uint32_t remain = len - done;
        const uint8_t chunk = remain > SWITCH_BT_READ_RAM_CHUNK ? (uint8_t)SWITCH_BT_READ_RAM_CHUNK : (uint8_t)remain;
        const int rerr = read_chunk(addr + done, buf, chunk, ctx);
        if (rerr != 0) {
            if (written_out)
                *written_out = done;
            if (was_read_error)
                *was_read_error = true;
            return rerr;
        }
        const int werr = write_bytes(buf, chunk, ctx);
        if (werr != 0) {
            if (written_out)
                *written_out = done;
            return werr;
        }
        done += chunk;
    }
    if (written_out)
        *written_out = done;
    return 0;
}

SWITCH_BT_ROM_DUMP_FN int switch_bt_dump_span(uint32_t addr, uint32_t len, switch_bt_read_chunk_fn read_chunk,
                                              switch_bt_write_bytes_fn write_bytes, void *ctx, uint32_t *written_out)
{
    bool read_err = false;
    return switch_bt_dump_chunks(addr, len, read_chunk, write_bytes, ctx, written_out, &read_err);
}

/* Chunks are clamped to each probe page so a 248-byte read never straddles an unmapped 4 KiB page boundary. */
SWITCH_BT_ROM_DUMP_FN int switch_bt_dump_tail(const switch_bt_dump_region_spec *spec,
                                              switch_bt_read_chunk_fn read_chunk, switch_bt_write_bytes_fn write_bytes,
                                              void *ctx, uint32_t *written_out, int *probe_error_out)
{
    if (written_out)
        *written_out = 0u;
    if (probe_error_out)
        *probe_error_out = 0;
    if (!spec || spec->guaranteed_len > UINT32_MAX - spec->base)
        return -1;
    const uint32_t start = spec->base + spec->guaranteed_len;
    if (spec->probe_end <= start)
        return 0;
    if (!read_chunk || !write_bytes)
        return -1;
    const uint32_t step = spec->probe_step != 0u ? spec->probe_step : SWITCH_BT_ROM_DUMP_PROBE_STEP;
    uint32_t total = 0u;
    uint32_t page_addr = start;
    while (page_addr < spec->probe_end) {
        const uint32_t remain = spec->probe_end - page_addr;
        const uint32_t page_len = remain < step ? remain : step;
        uint32_t page_done = 0u;
        bool read_err = false;
        const int err = switch_bt_dump_chunks(page_addr, page_len, read_chunk, write_bytes, ctx, &page_done, &read_err);
        total += page_done;
        if (err != 0) {
            if (written_out)
                *written_out = total;
            if (read_err) {
                if (probe_error_out)
                    *probe_error_out = err;
                return 0;
            }
            return err;
        }
        page_addr += page_len;
    }
    if (written_out)
        *written_out = total;
    return 0;
}

SWITCH_BT_ROM_DUMP_FN int switch_bt_dump_region(const switch_bt_dump_region_spec *spec,
                                                switch_bt_read_chunk_fn read_chunk,
                                                switch_bt_write_bytes_fn write_bytes, void *ctx,
                                                switch_bt_dump_result *result_out)
{
    switch_bt_dump_result res = {0u, 0u, 0u, 0};
    if (!spec || spec->guaranteed_len > UINT32_MAX - spec->base) {
        if (result_out)
            *result_out = res;
        return -1;
    }
    int err =
        switch_bt_dump_span(spec->base, spec->guaranteed_len, read_chunk, write_bytes, ctx, &res.guaranteed_written);
    res.bytes_written = res.guaranteed_written;
    if (err != 0) {
        if (result_out)
            *result_out = res;
        return err;
    }
    err = switch_bt_dump_tail(spec, read_chunk, write_bytes, ctx, &res.tail_written, &res.probe_error);
    res.bytes_written = res.guaranteed_written + res.tail_written;
    if (result_out)
        *result_out = res;
    return err;
}

#ifdef __cplusplus
}
#endif

#endif
