// SPDX-License-Identifier: BSD-2-Clause-Patent
// kernel/switch/idle/idle.c as a recorder kernel builds it (SWITCH_RECORDER), for the host: switch_idle_kernel_stubs.h
// and a KDBG the test reads.
#ifndef SWITCH_IDLE_RECORDER_STUBS_H
#define SWITCH_IDLE_RECORDER_STUBS_H

#include "kits/SwitchIdle/test/switch_idle_kernel_stubs.h"

#ifdef __cplusplus
extern "C" {
#endif

void idle_test_kdbg(uint32_t code, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
#define KDBG(code, a, b, c, d) idle_test_kdbg((code), (a), (b), (c), (d))

#ifdef __cplusplus
}
#endif

#endif
