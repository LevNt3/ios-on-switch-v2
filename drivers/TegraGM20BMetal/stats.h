// SPDX-License-Identifier: MIT
#pragma once

#ifndef SWITCH_METAL_PROBES
#define SWITCH_METAL_PROBES 0
#endif
#if defined(SWITCH_DEBUG) && !SWITCH_DEBUG
#undef SWITCH_METAL_PROBES
#define SWITCH_METAL_PROBES 0
#endif

#ifndef SWITCH_METAL_DIAGNOSTICS
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
#define SWITCH_METAL_DIAGNOSTICS 1
#else
#define SWITCH_METAL_DIAGNOSTICS 0
#endif
#endif
#if defined(SWITCH_DEBUG) && !SWITCH_DEBUG
#undef SWITCH_METAL_DIAGNOSTICS
#define SWITCH_METAL_DIAGNOSTICS 0
#endif

#if SWITCH_METAL_DIAGNOSTICS
#define SWITCH_METAL_DIAGNOSTIC(...) \
    do {                             \
        __VA_ARGS__;                 \
    } while (false)
#else
#define SWITCH_METAL_DIAGNOSTIC(...) \
    do {                             \
    } while (false)
#endif

#if SWITCH_METAL_DIAGNOSTICS && defined(SWITCH_STATS_GPU) && SWITCH_STATS_GPU
#define SWITCH_METAL_STATS 1
#define SWITCH_METAL_STAT(...) \
    do {                       \
        __VA_ARGS__;           \
    } while (false)
#else
#define SWITCH_METAL_STATS 0
#define SWITCH_METAL_STAT(...) \
    do {                       \
    } while (false)
#endif

#if SWITCH_METAL_DIAGNOSTICS && defined(SWITCH_PROF_GPU) && SWITCH_PROF_GPU
#define SWITCH_METAL_PROF 1
#define SWITCH_METAL_PROFD(...) \
    do {                        \
        __VA_ARGS__;            \
    } while (false)
#else
#define SWITCH_METAL_PROF 0
#define SWITCH_METAL_PROFD(...) \
    do {                        \
    } while (false)
#endif

#if SWITCH_METAL_PROBES
#define SWITCH_METAL_PROBE(...) \
    do {                        \
        __VA_ARGS__;            \
    } while (false)
#else
#define SWITCH_METAL_PROBE(...) \
    do {                        \
    } while (false)
#endif
