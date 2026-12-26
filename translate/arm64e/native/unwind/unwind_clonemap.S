/* Cortex-A57 ARMv8.0 clone-map lookup splice for /usr/lib/system/libunwind.dylib (24B119). */

.section __TEXT,__const
.p2align 4
_switch_unwind_clonemap_desc:
    /* Tag scanned by a64plan2 to locate and patch the PC-relative anchor at +8 (0 = disabled). */
    .quad 0x504D434141363458
    .quad 0

.text

/*
 * Lookup query_pc in x12 against the sorted a64opt_clonemap table.
 * Preserves x0-x3, x11, x13, x19-x30, sp. Clobbers x4-x10, x14-x17, NZCV.
 * Branches to fail_label if disabled or not a clone; otherwise sets x12 to the remapped query PC.
 */
.macro CLONEMAP_REMAP fail_label, uniq
    adrp    x9, _switch_unwind_clonemap_desc@PAGE
    add     x9, x9, _switch_unwind_clonemap_desc@PAGEOFF
    ldr     x10, [x9, #8]
    cbz     x10, \fail_label
    add     x9, x9, #8
    add     x9, x9, x10
    ldr     w10, [x9, #4]
    cbz     w10, \fail_label
    ldp     x14, x15, [x9, #8]
    sub     x15, x9, x15
    add     x14, x14, x15
    subs    x4, x12, x14
    b.lo    \fail_label
    lsr     x4, x4, #2
    add     x8, x9, #24
    ldr     w16, [x8]
    cmp     x4, x16
    b.lo    \fail_label
    sub     w17, w10, #1
    add     x16, x8, x17, lsl #4
    ldp     w16, w17, [x16]
    add     x16, x16, x17
    cmp     x4, x16
    b.hs    \fail_label
    mov     w5, #0
    mov     w6, w10
L_cm_loop_\uniq:
    cmp     w5, w6
    b.hs    \fail_label
    sub     w7, w6, w5
    add     w7, w5, w7, lsr #1
    add     x9, x8, x7, lsl #4
    ldp     w16, w17, [x9]
    cmp     x4, x16
    b.lo    L_cm_lo_\uniq
    add     x10, x16, x17
    cmp     x4, x10
    b.lo    L_cm_hit_\uniq
    add     w5, w7, #1
    b       L_cm_loop_\uniq
L_cm_lo_\uniq:
    mov     w6, w7
    b       L_cm_loop_\uniq
L_cm_hit_\uniq:
    ldp     w6, w7, [x9, #8]
    cbz     w7, \fail_label
    sub     x4, x4, x16
    sub     w7, w7, #1
    cmp     x4, x7
    csel    x4, x4, x7, lo
    add     x4, x6, x4
    add     x12, x14, x4, lsl #2
.endm

/*
 * UnwindCursor<LocalAddressSpace, Registers_arm64>::setInfoBasedOnIPRegister(bool isReturnAddress).
 * Cursor layout (24B119): +0x110 = Registers_arm64::__pc, +0x271 = _isSignalFrame.
 */
.p2align 4
.global _switch_unwind_set_info_by_ip
_switch_unwind_set_info_by_ip:
    ldr     x11, [x0, #0x110]
    cbz     x11, L_si_orig
    tst     w1, #0xff
    cset    x13, ne
    ldrb    w14, [x0, #0x271]
    cmp     w14, #1
    cset    x15, eq
    sub     x13, x13, x15
    sub     x12, x11, x13
    CLONEMAP_REMAP L_si_orig, si
    add     x12, x12, x13
    stp     x19, x20, [sp, #-32]!
    stp     x29, x30, [sp, #16]
    add     x29, sp, #16
    mov     x19, x0
    mov     x20, x11
    str     x12, [x19, #0x110]
    bl      _dsc_unwind_set_info_by_ip_body
    str     x20, [x19, #0x110]
    ldp     x29, x30, [sp, #16]
    ldp     x19, x20, [sp], #32
    ret
L_si_orig:
    b       _dsc_unwind_set_info_by_ip_body

/*
 * UnwindCursor<LocalAddressSpace, Registers_arm64>::getFunctionName(char *buf, size_t len, unw_word_t *off).
 * Remaps cloned PCs before dladdr() so symbolication resolves the original DSC function.
 */
.p2align 4
.global _switch_unwind_get_func_name
_switch_unwind_get_func_name:
    ldr     x11, [x0, #0x110]
    cbz     x11, L_gn_orig
    mov     x12, x11
    CLONEMAP_REMAP L_gn_orig, gn
    stp     x19, x20, [sp, #-32]!
    stp     x29, x30, [sp, #16]
    add     x29, sp, #16
    mov     x19, x0
    mov     x20, x11
    str     x12, [x19, #0x110]
    bl      _dsc_unwind_get_func_name_body
    str     x20, [x19, #0x110]
    ldp     x29, x30, [sp, #16]
    ldp     x19, x20, [sp], #32
    ret
L_gn_orig:
    b       _dsc_unwind_get_func_name_body
