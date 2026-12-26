/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "control.h"
#include "wire.h"
#include "rom.h"
#include "util.h"
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
#include "en0_offload.h"
#include "reclaim.h"
#endif
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
#include "security.h"
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
#include "awdl_fullmac.h"
#endif

struct switch_a3_iovar {
    const char *name;
    uint16_t id, flags, type, min_length;
};

_Static_assert(sizeof(struct switch_a3_iovar) == 12, "A3 iovar record");

extern const uint8_t switch_a3_island_start[], switch_a3_island_end[];

volatile struct switch_a3_caps switch_a3_state = {
    .magic = SWITCH_A3_CAPS_MAGIC,
    .version = SWITCH_A3_CAPS_VERSION,
    .size = sizeof(struct switch_a3_caps),
    .island_begin = (uint32_t)switch_a3_island_start,
    .island_end = (uint32_t)switch_a3_island_end,
};

static const struct switch_a3_iovar switch_a3_iovars[] = {
    {SWITCH_A3_CAPS_IOVAR, 0, 0, 8, sizeof(struct switch_a3_caps)},
    {SWITCH_A3_CONTROL_IOVAR, 1, 0, 8, sizeof(struct switch_a3_control)},
#if (DEVELOPMENT || DEBUG) && !SWITCH_A3_CANDIDATE
    {SWITCH_A3_DEADLINE_IOVAR, 2, 0, 8, sizeof(struct switch_a3_deadline_snapshot)},
#endif
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    {SWITCH_A3_SEC_IOVAR, 3, 0, 8, sizeof(struct switch_a3_sec_status)},
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    {SWITCH_A3_AWDL_IOVAR, 4, 0, 8, sizeof(struct switch_a3_awdl_status)},
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
    {SWITCH_A3_EN0_IOVAR, 5, 0, 8, sizeof(struct switch_a3_en0_stats)},
#endif
    {0},
};

int32_t switch_a3_iovar(void *context, const struct switch_a3_iovar *record, uint32_t action, const char *name,
                        const void *input, uint32_t input_length, void *output, uint32_t output_length,
                        uint32_t scalar_size, void *interface)
{
    (void)record;
    (void)name;
    (void)scalar_size;
    (void)interface;
    if (context != (const void *)&switch_a3_state)
        return -2;
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    if (action == 7u)
        return switch_a3_sec_set(output, output_length);
    if (action == 6u)
        return switch_a3_sec_get(output, output_length);
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    if (action == 9u)
        return switch_a3_awdl_set(output, output_length);
    if (action == 8u)
        return switch_a3_awdl_get(output, output_length);
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
    if (action == 11u)
        return switch_a3_en0_set(output, output_length);
    if (action == 10u)
        return switch_a3_en0_get(output, output_length);
#endif
    if (action & 1u)
        return -23;
    if (!output)
        return -2;
    if (action == 2)
        return switch_a3_control_request(input, input_length, output, output_length);
#if (DEVELOPMENT || DEBUG) && !SWITCH_A3_CANDIDATE
    if (action == 4)
        return switch_a3_control_deadline(output, output_length);
#endif
    if (action)
        return -23;
    if (output_length < sizeof switch_a3_state)
        return -14;
    switch_a3_memcpy(output, (const void *)&switch_a3_state, sizeof switch_a3_state);
    return 0;
}

int32_t switch_a3_up(void *context)
{
    if (context == (const void *)&switch_a3_state)
        switch_a3_control_up();
    return 0;
}

uint32_t switch_a3_down(void *context)
{
    if (context == (const void *)&switch_a3_state) {
        switch_a3_control_down();
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
        switch_a3_sec_down();
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
        switch_a3_awdl_down();
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
        switch_a3_en0_down();
#endif
    }
    return 0;
}

SWITCH_A3_INIT_TEXT void switch_a3_initialize(void *wlc)
{
    if (!wlc || switch_a3_state.status != SWITCH_A3_HEAP_READY)
        return;
    typedef int32_t (*switch_a3_register_fn)(void *, const struct switch_a3_iovar *, const char *, void *, void *,
                                             void *, void *, void *, const struct switch_a3_iovar *, void *);
    const switch_a3_register_fn switch_register = (switch_a3_register_fn)0x27675;
    switch_a3_state.wlc = (uint32_t)wlc;
    switch_a3_state.context = (uint32_t)&switch_a3_state;
    if (!switch_a3_rom_compatible()) {
        switch_a3_state.status = SWITCH_A3_ROM_MISMATCH;
        return;
    }
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
    switch_a3_reclaim_nsc_aloe();
    switch_a3_en0_initialize(wlc);
#endif
#if defined(SWITCH_A3_SECURITY) && SWITCH_A3_SECURITY
    switch_a3_sec_initialize(wlc);
#endif
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_initialize(wlc);
#endif
    switch_a3_control_initialize(wlc);
    switch_a3_state.features = switch_a3_control_features();
    const int32_t result =
        switch_register(*(void **)wlc, switch_a3_iovars, SWITCH_A3_MODULE_NAME, (void *)&switch_a3_state,
                        (void *)switch_a3_iovar, 0, (void *)switch_a3_up, (void *)switch_a3_down, 0, 0);
    switch_a3_state.register_status = result;
    switch_a3_state.status = result ? SWITCH_A3_REGISTER_FAILED : SWITCH_A3_ATTACHED;
    switch_a3_state.initialized = !result && switch_a3_state.features != 0;
}
