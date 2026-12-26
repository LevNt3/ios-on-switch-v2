// SPDX-License-Identifier: BSD-2-Clause-Patent
// A rail's RX ring as its APB DMA channel fills it (SwitchJoyConRail.cpp, header "RX by APB DMA"): one word per byte,
// round and round (TegraAPBDMA.h tegra_apbdma_start_rx_words_ring). What a take finds there: the words since the last
// take, and whether the channel went round the ring past words nobody took. Plain C, so
// test/switch_joycon_rx_ring_test.cpp drives it on the host.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct switch_joycon_rx_take {
    uint32_t from;   // the first new word
    uint32_t count;  // new words, from `from` on, wrapping at the ring's end
    bool overrun;    // the channel lapped words not taken yet: data lost
};

// words: the ring's length in words. taken: the word the last take stopped at. moved: what tegra_apbdma_moved shows
// in bytes (the channel's place in its current pass; 0 at a wrap, whose end of count may not be counted yet). laps:
// ends of count since the ring started. total: words taken since then. A channel that moved exactly one ring since
// the last take shows no new words, and its extra lap is the overrun.
static inline struct switch_joycon_rx_take switch_joycon_rx_ring_take(uint32_t words, uint32_t taken, uint32_t moved,
                                                                      uint32_t laps, uint64_t total)
{
    struct switch_joycon_rx_take take;
    const uint32_t at = (moved / 4) % words;
    take.from = taken;
    take.count = (at + words - taken) % words;
    take.overrun = laps > (total + take.count) / words;
    return take;
}

struct switch_joycon_rx_snapshot {
    struct switch_joycon_rx_take take;
    uint32_t moved;
    uint32_t laps;
    bool valid;
};

typedef uint32_t (*switch_joycon_rx_read_u32)(const void *ctx);
typedef uint32_t (*switch_joycon_rx_read_moved)(const void *ctx, bool *end_pending);

// Sequences (generation, interrupts, moved/end_pending) across CPU0 (APBDMA IRQ) and the caller's CPU so a wrap
// landing between reading interrupts and reading WORD_TRANSFER/STATUS cannot pair a pre-wrap position with a post-wrap
// lap count and report a phantom +1 ring overrun.
static inline struct switch_joycon_rx_snapshot
switch_joycon_rx_ring_snapshot(uint32_t words, uint32_t taken, uint64_t total, uint32_t laps_at_start,
                               uint32_t expected_gen, const void *ctx, switch_joycon_rx_read_u32 read_gen,
                               switch_joycon_rx_read_u32 read_interrupts, switch_joycon_rx_read_moved read_moved)
{
    struct switch_joycon_rx_snapshot out = {{taken, 0, false}, 0, 0, false};
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const uint32_t gen0 = read_gen(ctx);
        if (gen0 != expected_gen)
            return out;
        const uint32_t irq0 = read_interrupts(ctx);
        bool eoc0 = false;
        const uint32_t moved = read_moved(ctx, &eoc0);
        const uint32_t irq1 = read_interrupts(ctx);
        const uint32_t gen1 = read_gen(ctx);
        if (gen1 != expected_gen)
            return out;
        if (irq0 != irq1)
            continue;
        uint32_t laps = irq0 - laps_at_start;
        if (eoc0) {
            bool eoc1 = false;
            const uint32_t moved2 = read_moved(ctx, &eoc1);
            const uint32_t irq2 = read_interrupts(ctx);
            const uint32_t gen2 = read_gen(ctx);
            if (gen2 != expected_gen)
                return out;
            if (irq2 != irq0 || moved2 < moved)
                continue;
            ++laps;
        }
        out.take = switch_joycon_rx_ring_take(words, taken, moved, laps, total);
        out.moved = moved;
        out.laps = laps;
        out.valid = true;
        return out;
    }
    return out;
}

#ifdef __cplusplus
}
#endif
