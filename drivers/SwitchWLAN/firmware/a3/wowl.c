/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdint.h>

typedef uint32_t (*switch_a3_si_gpioout_fn)(void *sih, uint32_t mask, uint32_t val, uint8_t priority);

#define SWITCH_A3_SIH_PTR_ADDR   0x00181034u
#define SWITCH_A3_ROM_SI_GPIOOUT 0x0000de8du

void switch_a3_wowl_wake(void *wlc, uint8_t gpio, uint8_t pol)
{
    (void)wlc;
    if (gpio >= 16u)
        return;
    void *sih = *(void *const *)SWITCH_A3_SIH_PTR_ADDR;
    if (!sih)
        return;
    const uint32_t mask = 1u << gpio;
    /* wowl_gpiopol sets the idle level; asserting wake drives the opposite polarity. */
    const uint32_t val = pol ? 0u : mask;
    ((switch_a3_si_gpioout_fn)SWITCH_A3_ROM_SI_GPIOOUT)(sih, mask, val, 0u);
}
