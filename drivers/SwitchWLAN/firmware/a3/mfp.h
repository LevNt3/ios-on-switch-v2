/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_MFP_H
#define SWITCH_A3_MFP_H

#include <stdint.h>

struct switch_a3_mfp_info {
    void *wlc;
    int32_t bss_cubby_off;
    int32_t scb_cubby_off;
};

int32_t switch_a3_mfp_attach(void *wlc);
void *switch_a3_mfp_handle(void);

#endif
