/* Native ARMv8.0 DSC offload splice for libvDSP.dylib _vDSP_mmul (24B119). */

.text

.p2align 4
.global _switch_vdsp_mmul
_switch_vdsp_mmul:
    cmp     x1, #1
    b.ne    L_vdsp_orig
    cmp     x3, #1
    b.ne    L_vdsp_orig
    cmp     x5, #1
    b.ne    L_vdsp_orig
    cmp     x4, x0
    b.eq    L_vdsp_orig
    cmp     x4, x2
    b.eq    L_vdsp_orig
    ldr     x8, [sp, #0]
    cbz     x6, L_vdsp_orig
    cbz     x7, L_vdsp_orig
    cbz     x8, L_vdsp_orig
    umulh   x9, x6, x7
    cbnz    x9, L_vdsp_offload
    mul     x10, x6, x7
    umulh   x9, x10, x8
    cbnz    x9, L_vdsp_offload
    mul     x10, x10, x8
    cmp     x10, #0x40, lsl #12
    b.lo    L_vdsp_orig

L_vdsp_offload:
    sub     sp, sp, #0x60
    stp     fp, lr, [sp, #0x50]
    add     fp, sp, #0x50
    stp     x0, x1, [sp, #0x40]
    stp     x2, x3, [sp, #0x30]
    stp     x4, x5, [sp, #0x20]
    stp     x6, x7, [sp, #0x10]

    adrp    x0, amx_vdsp_dylib_path@PAGE
    add     x0, x0, amx_vdsp_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_vdsp_fallback

    adrp    x1, amx_sym_vdsp_mmul@PAGE
    add     x1, x1, amx_sym_vdsp_mmul@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_vdsp_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldp     x6, x7, [sp, #0x10]
    ldr     x8, [fp, #0x10]
    str     x8, [sp, #0x00]
    blr     x16
    cbz     w0, L_vdsp_fallback

    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
    ret

L_vdsp_fallback:
    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldp     x6, x7, [sp, #0x10]
    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
L_vdsp_orig:
    b       _dsc_vdsp_mmul_orig

.section __TEXT,__const
.p2align 3
amx_vdsp_dylib_path:
    .asciz "/usr/lib/Switch/libSwitchAMX.dylib"
.p2align 3
amx_sym_vdsp_mmul:
    .asciz "switch_amx_vdsp_mmul"
