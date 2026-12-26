/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "mfp.h"
#include <stdint.h>

uint32_t switch_control_test_results[4];
uint32_t switch_control_test_done;

static uint8_t fake_pub[0x60];
static uint8_t fake_wlc[0x700];

static struct {
    uint32_t bss_size, scb_size;
    void *bss_init, *scb_init, *scb_deinit, *doiovar, *ctx;
    const void *iovars;
    int32_t bss_rc, scb_rc, reg_rc;
} mfp_log;

void switch_a3_rom_mfp_bss_init(void)
{}

void switch_a3_rom_mfp_scb_init(void)
{}

void switch_a3_rom_mfp_scb_deinit(void)
{}

void switch_a3_rom_mfp_doiovar(void)
{}

const uint8_t switch_a3_rom_mfp_iovars[16] = {1};

int32_t switch_a3_bsscfg_cubby_reserve(void *wlc, uint32_t size, void *init_fn, void *deinit_fn, void *dump_fn,
                                       void *ctx)
{
    (void)wlc;
    (void)deinit_fn;
    (void)dump_fn;
    mfp_log.bss_size = size;
    mfp_log.bss_init = init_fn;
    mfp_log.ctx = ctx;
    return mfp_log.bss_rc;
}

int32_t switch_a3_scb_cubby_reserve(void *wlc, uint32_t size, void *init_fn, void *deinit_fn, void *dump_fn, void *ctx)
{
    (void)wlc;
    (void)dump_fn;
    (void)ctx;
    mfp_log.scb_size = size;
    mfp_log.scb_init = init_fn;
    mfp_log.scb_deinit = deinit_fn;
    return mfp_log.scb_rc;
}

int32_t switch_a3_mfp_module_register(void *pub, const void *iovars, const char *name, void *ctx, void *doiovar,
                                      void *watchdog, void *up, void *down, const void *iovars2, void *unused)
{
    (void)pub;
    (void)name;
    (void)ctx;
    (void)watchdog;
    (void)up;
    (void)down;
    (void)iovars2;
    (void)unused;
    mfp_log.iovars = iovars;
    mfp_log.doiovar = doiovar;
    return mfp_log.reg_rc;
}

void switch_control_test_run(void)
{
    *(void **)fake_wlc = fake_pub;
    *(void **)(fake_wlc + 0x68c) = 0;
    fake_pub[0x4e] = 0;

    mfp_log.bss_rc = -1;
    mfp_log.scb_rc = 0x20;
    mfp_log.reg_rc = 0;
    if (switch_a3_mfp_attach(fake_wlc) == 0 || fake_pub[0x4e] != 0 || switch_a3_mfp_handle() != 0)
        switch_control_test_results[0] = __LINE__;

    mfp_log.bss_rc = 0x100;
    mfp_log.scb_rc = 0x40;
    mfp_log.reg_rc = -5;
    if (switch_a3_mfp_attach(fake_wlc) != -5 || fake_pub[0x4e] != 0 || switch_a3_mfp_handle() != 0)
        switch_control_test_results[1] = __LINE__;

    mfp_log.reg_rc = 0;
    if (switch_a3_mfp_attach(fake_wlc) != 0)
        switch_control_test_results[2] = __LINE__;

    struct switch_a3_mfp_info *info = *(struct switch_a3_mfp_info **)(fake_wlc + 0x68c);
    if (!info || info != switch_a3_mfp_handle() || fake_pub[0x4e] != 1u || info->wlc != fake_wlc ||
        info->bss_cubby_off != 0x100 || info->scb_cubby_off != 0x40 || mfp_log.bss_size != 28u ||
        mfp_log.scb_size != 12u || mfp_log.bss_init != (void *)switch_a3_rom_mfp_bss_init ||
        mfp_log.scb_init != (void *)switch_a3_rom_mfp_scb_init ||
        mfp_log.scb_deinit != (void *)switch_a3_rom_mfp_scb_deinit ||
        mfp_log.doiovar != (void *)switch_a3_rom_mfp_doiovar || mfp_log.iovars != switch_a3_rom_mfp_iovars)
        switch_control_test_results[3] = __LINE__;

    switch_control_test_done = 0x53574133u;
}
