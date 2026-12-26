// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_ICACHE_LOOP_H
#define SWITCH_ICACHE_LOOP_H

#if defined(SWITCH_IPSW_KIND_21H461) || \
    (!defined(SWITCH_IPSW_KIND_24B119) && defined(XNU_10063_141_1) && XNU_10063_141_1)
#include <switch/icache_loop_21H461.h>
#elif defined(SWITCH_IPSW_KIND_24B119) || (defined(XNU_12377_121_6) && XNU_12377_121_6)
#include <switch/icache_loop_24B119.h>
#else
#error "icache_loop.h: unsupported IPSW build"
#endif

#endif
