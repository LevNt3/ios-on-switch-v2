/* Native ARMv8.0 zero-PAC fast dispatch paths for libsystem_malloc.dylib (24B119). */

.text

.p2align 4
.global _switch_malloc_type_malloc
_switch_malloc_type_malloc:
    mov     x2, x1
    mov     x1, x0
    adrp    x8, _dsc_malloc_logger@PAGE
    ldr     x8, [x8, _dsc_malloc_logger@PAGEOFF]
    cbnz    x8, L_mtm_slow
    adrp    x8, _dsc_malloc_interpose@PAGE
    ldrb    w8, [x8, _dsc_malloc_interpose@PAGEOFF]
    tbnz    w8, #0, L_mtm_slow
    adrp    x8, _dsc_malloc_max_size@PAGE
    ldr     x8, [x8, _dsc_malloc_max_size@PAGEOFF]
    cmp     x1, x8
    b.hi    L_mtm_slow
    adrp    x8, _dsc_malloc_zones@PAGE
    ldr     x8, [x8, _dsc_malloc_zones@PAGEOFF]
    ldr     x0, [x8]
    ldr     w8, [x0, #0x68]
    cmp     w8, #0x10
    b.lo    L_mtm_v12
    ldr     x3, [x0, #0xa0]
    br      x3
L_mtm_v12:
    cmp     w8, #0xc
    b.ls    L_mtm_slow
    ldr     x2, [x0, #0x18]
    br      x2
L_mtm_slow:
    mov     x0, x1
    mov     x1, x2
    mov     w2, #1
    b       _dsc_malloc_type_malloc_slow

.p2align 4
.global _switch_malloc_type_calloc
_switch_malloc_type_calloc:
    mov     x3, x2
    mov     x2, x1
    mov     x1, x0
    adrp    x8, _dsc_malloc_logger@PAGE
    ldr     x8, [x8, _dsc_malloc_logger@PAGEOFF]
    cbnz    x8, L_mtc_slow
    adrp    x8, _dsc_malloc_interpose@PAGE
    ldrb    w8, [x8, _dsc_malloc_interpose@PAGEOFF]
    tbnz    w8, #0, L_mtc_slow
    adrp    x8, _dsc_malloc_zones@PAGE
    ldr     x8, [x8, _dsc_malloc_zones@PAGEOFF]
    ldr     x0, [x8]
    ldr     w8, [x0, #0x68]
    cmp     w8, #0x10
    b.lo    L_mtc_v12
    ldr     x4, [x0, #0xa8]
    br      x4
L_mtc_v12:
    cmp     w8, #0xc
    b.ls    L_mtc_slow
    ldr     x3, [x0, #0x20]
    br      x3
L_mtc_slow:
    mov     x0, x1
    mov     x1, x2
    mov     x2, x3
    b       _dsc_malloc_type_calloc_slow

.p2align 4
.global _switch_free
_switch_free:
    cbz     x0, L_free_ret
    mov     x1, x0
    adrp    x8, _dsc_malloc_interpose@PAGE
    ldrb    w8, [x8, _dsc_malloc_interpose@PAGEOFF]
    tbnz    w8, #0, L_free_slow
    adrp    x8, _dsc_malloc_zones@PAGE
    ldr     x8, [x8, _dsc_malloc_zones@PAGEOFF]
    ldr     x0, [x8]
    adrp    x8, _dsc_malloc_logger@PAGE
    ldr     x8, [x8, _dsc_malloc_logger@PAGEOFF]
    cbnz    x8, L_free_slow
    ldr     w8, [x0, #0x68]
    cmp     w8, #0xc
    b.ls    L_free_slow
    ldr     x2, [x0, #0x90]
    cbz     x2, L_free_slow
    br      x2
L_free_slow:
    mov     x0, x1
    mov     w1, #0
    b       _dsc_free_slow_helper
L_free_ret:
    ret

.p2align 4
.global _switch_malloc_zone_malloc_inner
_switch_malloc_zone_malloc_inner:
    adrp    x8, _dsc_default_zone_ptr@PAGE
    ldr     x8, [x8, _dsc_default_zone_ptr@PAGEOFF]
    adrp    x9, _dsc_default_zone_override@PAGE
    ldr     x9, [x9, _dsc_default_zone_override@PAGEOFF]
    cmp     x0, x8
    ccmp    x9, #0, #0, eq
    b.ne    1f
    adrp    x8, _dsc_malloc_zones@PAGE
    ldr     x8, [x8, _dsc_malloc_zones@PAGEOFF]
    ldr     x0, [x8]
1:
    adrp    x8, _dsc_malloc_interpose@PAGE
    ldrb    w8, [x8, _dsc_malloc_interpose@PAGEOFF]
    tbnz    w8, #0, L_mzm_slow
    adrp    x8, _dsc_malloc_logger@PAGE
    ldr     x8, [x8, _dsc_malloc_logger@PAGEOFF]
    cbnz    x8, L_mzm_slow
    ldr     w8, [x0, #0x68]
    cmp     w8, #0xc
    b.ls    L_mzm_slow
    adrp    x9, _dsc_malloc_max_size@PAGE
    ldr     x9, [x9, _dsc_malloc_max_size@PAGEOFF]
    cmp     x1, x9
    b.hi    L_mzm_enomem
    cmp     w8, #0x10
    b.lo    L_mzm_v12
    ldr     x3, [x0, #0xa0]
    ubfx    x2, x30, #2, #32
    br      x3
L_mzm_v12:
    ldr     x2, [x0, #0x18]
    br      x2
L_mzm_enomem:
    tbnz    w2, #0, L_mzm_enomem_errno
    mov     x0, #0
    ret
L_mzm_enomem_errno:
    stp     x29, x30, [sp, #-0x10]!
    mov     x29, sp
    bl      _dsc_zone_malloc_enomem
    mov     x0, #0
    ldp     x29, x30, [sp], #0x10
    ret
L_mzm_slow:
    b       _dsc_zone_malloc_slow

.p2align 4
.global _switch_malloc_zone_free
_switch_malloc_zone_free:
    adrp    x8, _dsc_malloc_tracing@PAGE
    ldrb    w8, [x8, _dsc_malloc_tracing@PAGEOFF]
    cmp     w8, #1
    b.eq    L_mzf_slow
    adrp    x8, _dsc_malloc_logger@PAGE
    ldr     x8, [x8, _dsc_malloc_logger@PAGEOFF]
    cbnz    x8, L_mzf_slow
    adrp    x8, _dsc_malloc_debug@PAGE
    ldrb    w8, [x8, _dsc_malloc_debug@PAGEOFF]
    cmp     w8, #1
    b.eq    L_mzf_slow
    adrp    x8, _dsc_malloc_free_hook@PAGE
    ldr     w8, [x8, _dsc_malloc_free_hook@PAGEOFF]
    cbnz    w8, L_mzf_slow
    ldr     x2, [x0, #0x30]
    br      x2
L_mzf_slow:
    b       _dsc_malloc_zone_free_slow
