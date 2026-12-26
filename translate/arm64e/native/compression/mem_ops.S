#include "memset_pattern.h"

.text
.p2align 4

.private_extern _memcpy
_memcpy:
    b ___memcpy_aarch64_simd

.private_extern _memmove
_memmove:
    b ___memcpy_aarch64_simd

.private_extern _memset
_memset:
    b ___memset_aarch64

.private_extern _memcmp
_memcmp:
    b ___memcmp_aarch64

.private_extern _strlen
_strlen:
    b ___strlen_aarch64

.private_extern _bzero
_bzero:
    mov x2, x1
    mov w1, #0
    b ___memset_aarch64

.private_extern ___bzero
___bzero:
    mov x2, x1
    mov w1, #0
    b ___memset_aarch64

SWITCH_MEMSET_PATTERN_4_8_16 .private_extern, _memset_pattern4, _memset_pattern8, _memset_pattern16
