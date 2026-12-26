/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "mfp.h"
#include <stddef.h>

extern int32_t switch_a3_bsscfg_cubby_reserve(void *wlc, uint32_t size, void *init_fn, void *deinit_fn, void *dump_fn,
                                              void *ctx);
extern int32_t switch_a3_scb_cubby_reserve(void *wlc, uint32_t size, void *init_fn, void *deinit_fn, void *dump_fn,
                                           void *ctx);
extern int32_t switch_a3_mfp_module_register(void *pub, const void *iovars, const char *name, void *ctx, void *doiovar,
                                             void *watchdog, void *up, void *down, const void *iovars2, void *unused);

extern void switch_a3_rom_mfp_bss_init(void);
extern void switch_a3_rom_mfp_scb_init(void);
extern void switch_a3_rom_mfp_scb_deinit(void);
extern void switch_a3_rom_mfp_doiovar(void);
extern const uint8_t switch_a3_rom_mfp_iovars[];

static struct switch_a3_mfp_info switch_a3_mfp_ctx;
static uint8_t switch_a3_mfp_attached;

void *switch_a3_mfp_handle(void)
{
    return switch_a3_mfp_attached ? &switch_a3_mfp_ctx : 0;
}

SWITCH_A3_INIT_TEXT int32_t switch_a3_mfp_attach(void *wlc)
{
    if (!wlc)
        return -1;
    void *pub = *(void **)wlc;
    if (!pub)
        return -1;

    switch_a3_mfp_attached = 0;
    switch_a3_mfp_ctx.wlc = wlc;
    switch_a3_mfp_ctx.bss_cubby_off =
        switch_a3_bsscfg_cubby_reserve(wlc, 28u, (void *)switch_a3_rom_mfp_bss_init, 0, 0, &switch_a3_mfp_ctx);
    if (switch_a3_mfp_ctx.bss_cubby_off < 0)
        return -1;

    switch_a3_mfp_ctx.scb_cubby_off = switch_a3_scb_cubby_reserve(
        wlc, 12u, (void *)switch_a3_rom_mfp_scb_init, (void *)switch_a3_rom_mfp_scb_deinit, 0, &switch_a3_mfp_ctx);
    if (switch_a3_mfp_ctx.scb_cubby_off < 0)
        return -1;

    const int32_t reg = switch_a3_mfp_module_register(pub, switch_a3_rom_mfp_iovars, "mfp", &switch_a3_mfp_ctx,
                                                      (void *)switch_a3_rom_mfp_doiovar, 0, 0, 0, 0, 0);
    if (reg != 0)
        return reg;

    *(void **)((uint8_t *)wlc + 0x68c) = &switch_a3_mfp_ctx;
    *((uint8_t *)pub + 0x4e) = 1u;
    switch_a3_mfp_attached = 1u;
    return 0;
}
