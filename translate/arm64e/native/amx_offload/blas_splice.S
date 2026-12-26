/* Native ARMv8.0 DSC offload splices for libBLAS.dylib (24B119). */

.text

.p2align 4
.global _switch_cblas_sgemm
_switch_cblas_sgemm:
    cmp     w3, #0
    b.le    L_sgemm_orig
    cmp     w4, #0
    b.le    L_sgemm_orig
    cmp     w5, #0
    b.le    L_sgemm_orig
    umull   x8, w3, w4
    mov     w10, w5
    umulh   x9, x8, x10
    cbnz    x9, L_sgemm_go
    mul     x8, x8, x10
    cmp     x8, #0x40, lsl #12
    b.lo    L_sgemm_orig
L_sgemm_go:
    mov     x15, #0
    adr     x14, L_sgemm_orig
    b       L_sgemm_offload_tail
L_sgemm_orig:
    b       _dsc_cblas_sgemm_orig

.p2align 4
.global _switch_cblas_sgemm_newlapack
_switch_cblas_sgemm_newlapack:
    cmp     w3, #0
    b.le    L_sgemm_nl_orig
    cmp     w4, #0
    b.le    L_sgemm_nl_orig
    cmp     w5, #0
    b.le    L_sgemm_nl_orig
    umull   x8, w3, w4
    mov     w10, w5
    umulh   x9, x8, x10
    cbnz    x9, L_sgemm_nl_go
    mul     x8, x8, x10
    cmp     x8, #0x40, lsl #12
    b.lo    L_sgemm_nl_orig
L_sgemm_nl_go:
    mov     x15, #0
    adr     x14, L_sgemm_nl_orig
    b       L_sgemm_offload_tail
L_sgemm_nl_orig:
    b       _dsc_cblas_sgemm_newlapack_orig

.p2align 4
.global _switch_cblas_sgemm_ilp64
_switch_cblas_sgemm_ilp64:
    cmp     x3, #0
    b.le    L_sgemm_ilp64_orig
    cmp     x4, #0
    b.le    L_sgemm_ilp64_orig
    cmp     x5, #0
    b.le    L_sgemm_ilp64_orig
    umulh   x9, x3, x4
    cbnz    x9, L_sgemm_ilp64_go
    mul     x8, x3, x4
    umulh   x9, x8, x5
    cbnz    x9, L_sgemm_ilp64_go
    mul     x8, x8, x5
    cmp     x8, #0x40, lsl #12
    b.lo    L_sgemm_ilp64_orig
L_sgemm_ilp64_go:
    mov     x15, #1
    adr     x14, L_sgemm_ilp64_orig
    b       L_sgemm_offload_tail
L_sgemm_ilp64_orig:
    b       _dsc_cblas_sgemm_ilp64_orig

/* Preserves caller arguments and stack frame on fallback; tail-branches back to x14 if unhandled. */
.p2align 4
L_sgemm_offload_tail:
    sub     sp, sp, #0x90
    stp     fp, lr, [sp, #0x80]
    add     fp, sp, #0x80
    stp     x0, x1, [sp, #0x70]
    stp     x2, x3, [sp, #0x60]
    stp     x4, x5, [sp, #0x50]
    stp     x6, x7, [sp, #0x40]
    stp     d0, d1, [sp, #0x30]
    stp     x14, x15, [sp, #0x20]

    adrp    x0, amx_blas_dylib_path@PAGE
    add     x0, x0, amx_blas_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_tail_fallback

    adrp    x1, amx_sym_cblas_sgemm@PAGE
    add     x1, x1, amx_sym_cblas_sgemm@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_tail_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x70]
    ldp     x2, x3, [sp, #0x60]
    ldp     x4, x5, [sp, #0x50]
    ldp     x6, x7, [sp, #0x40]
    ldp     d0, d1, [sp, #0x30]
    ldr     x15, [sp, #0x28]

    ldr     x8, [fp, #0x10]
    ldr     x10, [fp, #0x20]
    cbnz    x15, L_tail_ilp64
    sxtw    x3, w3
    sxtw    x4, w4
    sxtw    x5, w5
    sxtw    x7, w7
    ldrsw   x9, [fp, #0x18]
    ldrsw   x11, [fp, #0x28]
    b       L_tail_invoke
L_tail_ilp64:
    ldr     x9, [fp, #0x18]
    ldr     x11, [fp, #0x28]
L_tail_invoke:
    stp     x8, x9, [sp, #0x00]
    stp     x10, x11, [sp, #0x10]
    blr     x16
    cbz     w0, L_tail_fallback

    ldp     fp, lr, [sp, #0x80]
    add     sp, sp, #0x90
    ret

L_tail_fallback:
    ldr     x14, [sp, #0x20]
    ldp     x0, x1, [sp, #0x70]
    ldp     x2, x3, [sp, #0x60]
    ldp     x4, x5, [sp, #0x50]
    ldp     x6, x7, [sp, #0x40]
    ldp     d0, d1, [sp, #0x30]
    ldp     fp, lr, [sp, #0x80]
    add     sp, sp, #0x90
    br      x14

.section __TEXT,__const
.p2align 3
amx_blas_dylib_path:
    .asciz "/usr/lib/Switch/libSwitchAMX.dylib"
.p2align 3
amx_sym_cblas_sgemm:
    .asciz "switch_amx_cblas_sgemm"
