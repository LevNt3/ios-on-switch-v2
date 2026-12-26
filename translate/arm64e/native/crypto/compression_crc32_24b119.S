// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24B119 libcompression.dylib hardware IEEE 802.3 CRC-32 (ARMv8.0 + CRC32) for Cortex-A57.
// Replaces the 8 KiB LUT _crc32 and 4-bit nibble LUT _xz_simple_crc32 with crc32x/w/h/b.

.text
.p2align 4

// uint32_t _crc32(uint32_t crc, const uint8_t *buf, uint32_t len) @ 0x2c77c4e54
.globl _switch_compression_crc32
_switch_compression_crc32:
    cbz     x1, .Lret_zero
    mov     w2, w2
    mvn     w0, w0
    cbz     x2, .Ldone
    b       .Lcrc32_body

// uint32_t _xz_simple_crc32(const uint8_t *buf, size_t len) @ 0x2c777f0c4
.globl _switch_compression_xz_crc32
.p2align 4
_switch_compression_xz_crc32:
    cbz     x1, .Lret_zero
    mov     x2, x1
    mov     x1, x0
    mov     w0, #-1

.Lcrc32_body:
    cmp     x2, #8
    b.lo    .Ltail
    tbz     x1, #0, 1f
    ldrb    w3, [x1], #1
    crc32b  w0, w0, w3
    sub     x2, x2, #1
1:
    tbz     x1, #1, 2f
    ldrh    w3, [x1], #2
    crc32h  w0, w0, w3
    sub     x2, x2, #2
2:
    tbz     x1, #2, 3f
    ldr     w3, [x1], #4
    crc32w  w0, w0, w3
    sub     x2, x2, #4
3:
    cmp     x2, #32
    b.lo    .Lwords8
.Lloop32:
    ldp     x3, x4, [x1]
    ldp     x5, x6, [x1, #16]
    add     x1, x1, #32
    sub     x2, x2, #32
    crc32x  w0, w0, x3
    crc32x  w0, w0, x4
    crc32x  w0, w0, x5
    crc32x  w0, w0, x6
    cmp     x2, #32
    b.hs    .Lloop32

.Lwords8:
    cmp     x2, #8
    b.lo    .Ltail
.Lloop8:
    ldr     x3, [x1], #8
    sub     x2, x2, #8
    crc32x  w0, w0, x3
    cmp     x2, #8
    b.hs    .Lloop8

.Ltail:
    tbz     x2, #2, 4f
    ldr     w3, [x1], #4
    crc32w  w0, w0, w3
4:
    tbz     x2, #1, 5f
    ldrh    w3, [x1], #2
    crc32h  w0, w0, w3
5:
    tbz     x2, #0, .Ldone
    ldrb    w3, [x1]
    crc32b  w0, w0, w3
.Ldone:
    mvn     w0, w0
    ret

.Lret_zero:
    mov     x0, #0
    ret
