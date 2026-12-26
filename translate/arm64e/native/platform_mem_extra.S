/* Cortex-A57 wrappers and pattern-fill routines for libsystem_platform.dylib. */
#include "memset_pattern.h"

.text
.p2align 4
.global _switch_platform_bzero
_switch_platform_bzero:
    mov     x2, x1
    mov     w1, #0
    b       ___memset_aarch64

SWITCH_MEMSET_PATTERN_4_8_16 .global, _switch_memset_pattern4, _switch_memset_pattern8, _switch_memset_pattern16
