/* Native ARMv8.0 DSC offload splices for vImage Box/Tent ARGB8888 convolution (24B119). */

.text

.p2align 4
.global _switch_vimage_box_argb8888
_switch_vimage_box_argb8888:
    cbz     x0, L_box_orig
    cbz     x1, L_box_orig
    ldr     w8, [sp, #0]
    tbnz    w8, #7, L_box_orig /* kvImageGetTempBufferSize */
    cmp     w5, #3
    b.lo    L_box_orig
    tbz     w5, #0, L_box_orig
    cmp     w6, #3
    b.lo    L_box_orig
    tbz     w6, #0, L_box_orig
    ldr     x9, [x1, #8]
    ldr     x10, [x1, #16]
    cbz     x9, L_box_orig
    cbz     x10, L_box_orig
    umulh   x11, x9, x10
    cbnz    x11, L_box_go
    mul     x9, x9, x10
    mov     w12, w5
    mov     w13, w6
    add     x12, x12, x13
    umulh   x11, x9, x12
    cbnz    x11, L_box_go
    mul     x9, x9, x12
    cmp     x9, #0x80, lsl #12
    b.lo    L_box_orig
L_box_go:
    adrp    x15, amx_sym_vimage_box@PAGE
    add     x15, x15, amx_sym_vimage_box@PAGEOFF
    adr     x14, L_box_orig
    b       L_blur_offload_tail
L_box_orig:
    b       _dsc_vimage_box_orig

.p2align 4
.global _switch_vimage_tent_argb8888
_switch_vimage_tent_argb8888:
    cbz     x0, L_tent_orig
    cbz     x1, L_tent_orig
    ldr     w8, [sp, #0]
    tbnz    w8, #7, L_tent_orig /* kvImageGetTempBufferSize */
    cmp     w5, #3
    b.lo    L_tent_orig
    tbz     w5, #0, L_tent_orig
    cmp     w6, #3
    b.lo    L_tent_orig
    tbz     w6, #0, L_tent_orig
    ldr     x9, [x1, #8]
    ldr     x10, [x1, #16]
    cbz     x9, L_tent_orig
    cbz     x10, L_tent_orig
    umulh   x11, x9, x10
    cbnz    x11, L_tent_go
    mul     x9, x9, x10
    mov     w12, w5
    mov     w13, w6
    add     x12, x12, x13
    umulh   x11, x9, x12
    cbnz    x11, L_tent_go
    mul     x9, x9, x12
    cmp     x9, #0x80, lsl #12
    b.lo    L_tent_orig
L_tent_go:
    adrp    x15, amx_sym_vimage_tent@PAGE
    add     x15, x15, amx_sym_vimage_tent@PAGEOFF
    adr     x14, L_tent_orig
    b       L_blur_offload_tail
L_tent_orig:
    b       _dsc_vimage_tent_orig

.p2align 4
L_blur_offload_tail:
    sub     sp, sp, #0x80
    stp     fp, lr, [sp, #0x70]
    add     fp, sp, #0x70
    stp     x0, x1, [sp, #0x60]
    stp     x2, x3, [sp, #0x50]
    stp     x4, x5, [sp, #0x40]
    stp     x6, x7, [sp, #0x30]
    stp     x14, x15, [sp, #0x20]
    str     xzr, [sp, #0x10]

    adrp    x0, amx_vimage_dylib_path@PAGE
    add     x0, x0, amx_vimage_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_blur_fallback

    ldr     x1, [sp, #0x28]
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_blur_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x60]
    ldp     x2, x3, [sp, #0x50]
    ldp     x4, x5, [sp, #0x40]
    ldp     x6, x7, [sp, #0x30]
    ldr     w8, [fp, #0x10]
    add     x9, sp, #0x10
    str     w8, [sp, #0x00]
    str     x9, [sp, #0x08]
    blr     x16
    cbz     w0, L_blur_fallback

    ldr     x0, [sp, #0x10]
    ldp     fp, lr, [sp, #0x70]
    add     sp, sp, #0x80
    ret

L_blur_fallback:
    ldr     x14, [sp, #0x20]
    ldp     x0, x1, [sp, #0x60]
    ldp     x2, x3, [sp, #0x50]
    ldp     x4, x5, [sp, #0x40]
    ldp     x6, x7, [sp, #0x30]
    ldp     fp, lr, [sp, #0x70]
    add     sp, sp, #0x80
    br      x14

.section __TEXT,__const
.p2align 3
amx_vimage_dylib_path:
    .asciz "/usr/lib/Switch/libSwitchAMX.dylib"
.p2align 3
amx_sym_vimage_box:
    .asciz "switch_amx_vimage_box_argb8888"
.p2align 3
amx_sym_vimage_tent:
    .asciz "switch_amx_vimage_tent_argb8888"
