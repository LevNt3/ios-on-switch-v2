/* Native ARMv8.0 DSC offload splices for libBNNS.dylib MatMul and FullyConnected (24B119). */

.text

.p2align 4
.global _switch_bnns_matmul
_switch_bnns_matmul:
    cbz     x2, L_mm_orig
    cbz     x3, L_mm_orig
    cbz     x4, L_mm_orig
    ldr     w8, [x2, #0x90]
    ldr     w9, [x3, #0x90]
    ldr     w10, [x4, #0x90]
    mov     w11, #0x10
    movk    w11, #0x1, lsl #16 /* BNNSDataTypeFloat16 = 0x10010 */
    mov     w12, #0x20
    movk    w12, #0x1, lsl #16 /* BNNSDataTypeFloat32 = 0x10020 */

    /* Always intercept FP16 matmuls to avoid libBNNS ARMv8.2 FP16 trap storms on Cortex-A57. */
    cmp     w8, w11
    b.ne    L_mm_check_f32
    cmp     w9, w11
    b.ne    L_mm_orig
    cmp     w10, w11
    b.eq    L_mm_offload
    cmp     w10, w12
    b.eq    L_mm_offload
    b       L_mm_orig

L_mm_check_f32:
    cmp     w8, w12
    b.ne    L_mm_orig
    cmp     w9, w12
    b.ne    L_mm_orig
    cmp     w10, w12
    b.ne    L_mm_orig

    ldr     x13, [x2, #0x08]
    ldr     x14, [x2, #0x10]
    cmp     x13, x14
    csel    x13, x13, x14, hi
    ldr     x14, [x2, #0x18]
    cmp     x13, x14
    csel    x13, x13, x14, hi
    cbz     x13, L_mm_orig
    ldr     x14, [x4, #0x08]
    ldr     x15, [x4, #0x10]
    cbz     x14, L_mm_orig
    cbz     x15, L_mm_orig
    umulh   x8, x14, x15
    cbnz    x8, L_mm_offload
    mul     x14, x14, x15
    ldr     x15, [x4, #0x18]
    cbz     x15, L_mm_mul_k
    umulh   x8, x14, x15
    cbnz    x8, L_mm_offload
    mul     x14, x14, x15
L_mm_mul_k:
    umulh   x8, x14, x13
    cbnz    x8, L_mm_offload
    mul     x14, x14, x13
    cmp     x14, #0x40, lsl #12
    b.lo    L_mm_orig

L_mm_offload:
    sub     sp, sp, #0x60
    stp     fp, lr, [sp, #0x50]
    add     fp, sp, #0x50
    stp     x0, x1, [sp, #0x40]
    stp     x2, x3, [sp, #0x30]
    stp     x4, x5, [sp, #0x20]
    str     x6, [sp, #0x10]
    str     d0, [sp, #0x18]
    str     wzr, [sp, #0x00]

    adrp    x0, amx_bnns_dylib_path@PAGE
    add     x0, x0, amx_bnns_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_mm_fallback

    adrp    x1, amx_sym_bnns_matmul@PAGE
    add     x1, x1, amx_sym_bnns_matmul@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_mm_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldr     x6, [sp, #0x10]
    ldr     d0, [sp, #0x18]
    add     x7, sp, #0x00
    blr     x16
    cbz     w0, L_mm_fallback

    ldr     w0, [sp, #0x00]
    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
    ret

L_mm_fallback:
    ldp     x0, x1, [sp, #0x40]
    ldp     x2, x3, [sp, #0x30]
    ldp     x4, x5, [sp, #0x20]
    ldr     x6, [sp, #0x10]
    ldr     d0, [sp, #0x18]
    ldp     fp, lr, [sp, #0x50]
    add     sp, sp, #0x60
L_mm_orig:
    b       _dsc_bnns_matmul_orig

.p2align 4
.global _switch_bnns_fc
_switch_bnns_fc:
    cbz     x0, L_fc_orig
    ldr     x8, [x0, #0x88]
    cbz     x8, L_fc_orig
    ldr     x8, [x0, #0x138]
    cbz     x8, L_fc_orig
    ldr     x8, [x0, #0x1e8]
    cbz     x8, L_fc_orig

    ldr     w8, [x0, #0x90]
    mov     w11, #0x10
    movk    w11, #0x1, lsl #16 /* BNNSDataTypeFloat16 */
    cmp     w8, w11
    b.eq    L_fc_offload

    mov     w12, #0x20
    movk    w12, #0x1, lsl #16 /* BNNSDataTypeFloat32 */
    cmp     w8, w12
    b.ne    L_fc_orig

    ldr     x9, [x0, #0x08]
    cbz     x9, L_fc_orig
    ldr     x10, [x0, #0x10]
    mov     x13, #1
    cmp     x10, #0
    csel    x10, x13, x10, eq
    ldr     x11, [x0, #0xc0]
    cbz     x11, L_fc_orig
    umulh   x12, x9, x10
    cbnz    x12, L_fc_offload
    mul     x9, x9, x10
    umulh   x12, x9, x11
    cbnz    x12, L_fc_offload
    mul     x9, x9, x11
    cmp     x9, #0x40, lsl #12
    b.lo    L_fc_orig

L_fc_offload:
    sub     sp, sp, #0x30
    stp     fp, lr, [sp, #0x20]
    add     fp, sp, #0x20
    stp     x0, x1, [sp, #0x10]
    str     wzr, [sp, #0x00]

    adrp    x0, amx_bnns_dylib_path@PAGE
    add     x0, x0, amx_bnns_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_fc_fallback

    adrp    x1, amx_sym_bnns_fc@PAGE
    add     x1, x1, amx_sym_bnns_fc@PAGEOFF
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_fc_fallback
    mov     x16, x0

    ldp     x0, x1, [sp, #0x10]
    add     x2, sp, #0x00
    blr     x16
    cbz     w0, L_fc_fallback

    ldr     w0, [sp, #0x00]
    ldp     fp, lr, [sp, #0x20]
    add     sp, sp, #0x30
    ret

L_fc_fallback:
    ldp     x0, x1, [sp, #0x10]
    ldp     fp, lr, [sp, #0x20]
    add     sp, sp, #0x30
L_fc_orig:
    b       _dsc_bnns_fc_orig

/*
 * Internal GEMM choke points for BNNSGraph / MIL.framework / BNNSFilter* / __bnns_hgemm:
 * - 0x248c99140 (row-major threaded dispatcher, alpha=1, beta=0)
 * - 0x248b71c40 (col-major tier-0 GEMM kernel, arbitrary alpha/beta)
 * Both share the exact caller_sp stack layout (SwitchBnnsInternalGemmStackArgs).
 */
.p2align 4
.global _switch_bnns_graph_gemm
_switch_bnns_graph_gemm:
    mov     x15, #0
    adr     x14, L_gg_orig
    b       L_igemm_check
L_gg_orig:
    b       _dsc_bnns_graph_gemm_orig

.p2align 4
.global _switch_bnns_tier0_gemm
_switch_bnns_tier0_gemm:
    mov     x15, #1
    adr     x14, L_t0_orig
    b       L_igemm_check
L_t0_orig:
    b       _dsc_bnns_tier0_gemm_orig

.p2align 4
L_igemm_check:
    ldr     x8, [sp, #0x70]      /* workspace_size_out */
    cbnz    x8, L_igemm_bypass
    cbz     x3, L_igemm_bypass   /* M == 0 */
    cbz     x4, L_igemm_bypass   /* N == 0 */
    cbz     x5, L_igemm_bypass   /* K == 0 */
    cbz     x6, L_igemm_bypass   /* A_layout == NULL */
    ldr     x9, [sp, #0x18]      /* B_layout */
    cbz     x9, L_igemm_bypass
    ldrb    w8, [sp, #0x10]      /* A_is_packed */
    cbnz    w8, L_igemm_bypass
    ldrb    w8, [sp, #0x30]      /* B_is_packed */
    cbnz    w8, L_igemm_bypass
    ldrb    w8, [x6, #0x14]      /* A_layout->is_linear */
    cmp     w8, #1
    b.ne    L_igemm_bypass
    ldrb    w8, [x9, #0x14]      /* B_layout->is_linear */
    cmp     w8, #1
    b.ne    L_igemm_bypass

    ldr     w8, [x6, #0x00]      /* A_dtype */
    ldr     w10, [x9, #0x00]     /* B_dtype */
    ldr     w11, [sp, #0x34]     /* C_dtype */
    mov     w12, #0x10
    movk    w12, #0x1, lsl #16   /* BNNSDataTypeFloat16 = 0x10010 */
    mov     w13, #0x20
    movk    w13, #0x1, lsl #16   /* BNNSDataTypeFloat32 = 0x10020 */

    cmp     w8, w12
    b.ne    L_igemm_check_f32
    cmp     w10, w12
    b.ne    L_igemm_bypass
    cmp     w11, w12
    b.eq    L_igemm_offload
    cmp     w11, w13
    b.eq    L_igemm_offload
    b       L_igemm_bypass

L_igemm_check_f32:
    cmp     w8, w13
    b.ne    L_igemm_bypass
    cmp     w10, w13
    b.ne    L_igemm_bypass
    cmp     w11, w13
    b.ne    L_igemm_bypass
    umulh   x8, x3, x4
    cbnz    x8, L_igemm_offload
    mul     x9, x3, x4
    umulh   x8, x9, x5
    cbnz    x8, L_igemm_offload
    mul     x9, x9, x5
    cmp     x9, #0x40, lsl #12   /* SWITCH_AMX_GEMM_GPU_THRESHOLD = 262144 */
    b.hs    L_igemm_offload
L_igemm_bypass:
    br      x14

.p2align 4
L_igemm_offload:
    sub     sp, sp, #0x80
    stp     fp, lr, [sp, #0x70]
    add     fp, sp, #0x70
    stp     x0, x1, [sp, #0x60]
    stp     x2, x3, [sp, #0x50]
    stp     x4, x5, [sp, #0x40]
    stp     x6, x14, [sp, #0x30]
    stp     d0, d1, [sp, #0x20]
    str     x15, [sp, #0x10]
    str     wzr, [sp, #0x00]

    adrp    x0, amx_bnns_dylib_path@PAGE
    add     x0, x0, amx_bnns_dylib_path@PAGEOFF
    mov     w1, #0x85 /* RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE */
    adrp    x16, _dsc_dlopen@PAGE
    add     x16, x16, _dsc_dlopen@PAGEOFF
    blr     x16
    cbz     x0, L_igemm_fallback

    ldr     x15, [sp, #0x10]
    adrp    x1, amx_sym_bnns_internal_rm@PAGE
    add     x1, x1, amx_sym_bnns_internal_rm@PAGEOFF
    adrp    x2, amx_sym_bnns_internal_cm@PAGE
    add     x2, x2, amx_sym_bnns_internal_cm@PAGEOFF
    cmp     x15, #0
    csel    x1, x2, x1, ne
    adrp    x16, _dsc_dlsym@PAGE
    add     x16, x16, _dsc_dlsym@PAGEOFF
    blr     x16
    cbz     x0, L_igemm_fallback
    mov     x16, x0

    ldr     w0, [sp, #0x68]
    ldp     x1, x2, [sp, #0x50]
    ldp     x3, x4, [sp, #0x40]
    ldr     x5, [sp, #0x30]
    add     x6, sp, #0x80
    add     x7, sp, #0x00
    ldp     d0, d1, [sp, #0x20]
    blr     x16
    cbz     w0, L_igemm_fallback

    ldr     w0, [sp, #0x00]
    ldp     fp, lr, [sp, #0x70]
    add     sp, sp, #0x80
    ret

L_igemm_fallback:
    ldp     x0, x1, [sp, #0x60]
    ldp     x2, x3, [sp, #0x50]
    ldp     x4, x5, [sp, #0x40]
    ldp     x6, x14, [sp, #0x30]
    ldp     d0, d1, [sp, #0x20]
    ldp     fp, lr, [sp, #0x70]
    add     sp, sp, #0x80
    br      x14

.section __TEXT,__const
.p2align 3
amx_bnns_dylib_path:
    .asciz "/usr/lib/Switch/libSwitchAMX.dylib"
.p2align 3
amx_sym_bnns_matmul:
    .asciz "switch_amx_bnns_matmul"
.p2align 3
amx_sym_bnns_fc:
    .asciz "switch_amx_bnns_fc"
.p2align 3
amx_sym_bnns_internal_rm:
    .asciz "switch_amx_bnns_internal_gemm_rm"
.p2align 3
amx_sym_bnns_internal_cm:
    .asciz "switch_amx_bnns_internal_gemm_cm"
