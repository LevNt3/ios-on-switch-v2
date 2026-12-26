/* Native ARMv8.0 leaf LL/SC fast paths for libsystem_blocks.dylib (24B119). */

.text

/* Block_layout: offset 8 = int32_t flags (bit 24 = BLOCK_NEEDS_FREE, bit 28 = BLOCK_IS_GLOBAL, bits 1..15 = refcount). */
.p2align 4
.global _switch_block_copy
_switch_block_copy:
    cbz     x0, L_bc_ret
    ldr     w8, [x0, #8]
    tbnz    w8, #24, L_bc_heap
    tbnz    w8, #28, L_bc_ret
    b       _dsc_block_copy_slow
L_bc_heap:
    add     x11, x0, #8
    mov     w8, #0xfffe
1:
    ldaxr   w9, [x11]
    bics    wzr, w8, w9
    b.eq    L_bc_clrex_ret
    add     w10, w9, #2
    stlxr   w12, w10, [x11]
    cbnz    w12, 1b
L_bc_ret:
    ret
L_bc_clrex_ret:
    clrex
    ret

.p2align 4
.global _switch_block_release
_switch_block_release:
    cbz     x0, L_br_ret
    ldr     w8, [x0, #8]
    tbnz    w8, #28, L_br_ret
    tbz     w8, #24, L_br_ret
    add     x11, x0, #8
    mov     w8, #0xfffe
1:
    ldaxr   w9, [x11]
    and     w10, w9, #0xfffe
    cbz     w10, L_br_clrex_ret
    cmp     w10, w8
    b.eq    L_br_clrex_ret
    and     w10, w9, #0xffff
    cmp     w10, #2
    b.eq    L_br_slow
    sub     w10, w9, #2
    stlxr   w12, w10, [x11]
    cbnz    w12, 1b
L_br_ret:
    ret
L_br_clrex_ret:
    clrex
    ret
L_br_slow:
    clrex
    b       _dsc_block_release_slow
