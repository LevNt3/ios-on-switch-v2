// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bring-up steps that raise no interrupt and for which Linux gives only "wait until done, up to N": short geometric
// sleeps from `first_ms` up to `bound_ms`, never spinning. Thread context, never on a transfer path.
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>
#if DEVELOPMENT || DEBUG
#include <os/log.h>
#endif

namespace xusb {

template <typename Ready>
bool settle([[maybe_unused]] const char *step, uint32_t first_ms, uint32_t bound_ms, Ready ready)
{
    uint32_t elapsed = 0;
    uint32_t delay = first_ms ? first_ms : 1u;
    bool done = false;
    for (;;) {
        const uint32_t remaining = bound_ms > elapsed ? bound_ms - elapsed : 0u;
        const uint32_t sleep_ms = remaining < delay ? remaining : delay;
        if (sleep_ms) {
            IOSleep(sleep_ms);
            elapsed += sleep_ms;
        }
        if (ready()) {
            done = true;
            break;
        }
        if (elapsed >= bound_ms)
            break;
        const uint32_t left = bound_ms - elapsed;
        delay = delay <= left / 2u ? delay * 2u : left;
    }
#if DEVELOPMENT || DEBUG
    if (!done || elapsed > first_ms) {
        os_log(OS_LOG_DEFAULT, "SwitchUSB: %s not done after %u ms, %s after %u ms", step, first_ms,
               done ? "done" : "still not done", elapsed);
    }
#endif
    return done;
}

}  // namespace xusb
