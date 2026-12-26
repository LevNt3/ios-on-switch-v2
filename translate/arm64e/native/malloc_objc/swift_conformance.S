/* Native ARMv8.0 LL/SC + zero-PAC protocol conformance cache fast paths (24B119). */

.text

/* ConcurrentReadableHashMap<ConformanceCacheEntry>::find (0x181c8744c).
 * x0 = ConformanceCacheKey*, x1 = tagged indices, x2 = numElements, x3 = elements.
 * Returns {x0 = entry or NULL, w1 = 0 on hit or free slot index on miss}.
 */
.p2align 4
.global _switch_conformance_cache_find
_switch_conformance_cache_find:
    adrp    x8, _dsc_swift_hash_seed_init@PAGE
    add     x8, x8, _dsc_swift_hash_seed_init@PAGEOFF
    ldarb   w9, [x8]
    tbz     w9, #0, L_find_slow
    adrp    x8, _dsc_swift_hash_seed@PAGE
    ldr     x8, [x8, _dsc_swift_hash_seed@PAGEOFF]
    ldp     x4, x5, [x0]
    eor     x8, x8, x4
    add     x10, x5, #0x10
    ror     x11, x10, #16
    eor     x8, x8, x11
    mov     x12, #0x2d69
    movk    x12, #0xeb38, lsl #16
    movk    x12, #0xea08, lsl #32
    movk    x12, #0x9ddf, lsl #48
    mul     x8, x8, x12
    eor     x11, x11, x8, lsr #47
    eor     x8, x11, x8
    mul     x8, x8, x12
    eor     x8, x8, x8, lsr #47
    movk    x12, #0x1ddf, lsl #48
    mul     x8, x8, x12
    eor     x8, x8, x5
    and     w6, w1, #3
    cbz     w6, L_find_mode0_init
    and     x7, x1, #-4
    ldrb    w9, [x7]
    b       L_find_mask
L_find_mode0_init:
    mov     x7, #0
    mov     w9, #4
L_find_mask:
    mov     x10, #-1
    lsl     x9, x10, x9
    mvn     x9, x9
L_find_probe:
    and     x8, x8, x9
    cmp     x8, #1
    csinc   x10, x8, xzr, hi
    cmp     w6, #2
    b.eq    L_find_ld16
    cmp     w6, #1
    b.eq    L_find_ld8
    cbz     w6, L_find_ld4
    add     x11, x7, x10, lsl #2
    ldar    w11, [x11]
    b       L_find_check
L_find_ld16:
    add     x11, x7, x10, lsl #1
    ldarh   w11, [x11]
    b       L_find_check
L_find_ld8:
    add     x11, x7, x10
    ldarb   w11, [x11]
    b       L_find_check
L_find_ld4:
    lsl     x11, x10, #2
    lsr     x11, x1, x11
    and     w11, w11, #0xf
L_find_check:
    cbz     w11, L_find_miss
    sub     w11, w11, #1
    cmp     x2, x11
    b.ls    L_find_next
    add     x11, x11, x11, lsl #1
    add     x11, x3, x11, lsl #3
    ldr     x12, [x11]
    tbnz    w12, #0, L_find_type_ind
    and     x12, x12, #-4
    b       L_find_type_cmp
L_find_type_ind:
    and     x12, x12, #-2
    orr     x12, x12, #2
L_find_type_cmp:
    cmp     x12, x4
    b.ne    L_find_next
    ldr     x13, [x11, #8]
    tbz     w13, #0, L_find_proto_cmp
    ands    x13, x13, #-2
    b.eq    L_find_proto_cmp
    ldr     x13, [x13]
L_find_proto_cmp:
    cmp     x13, x5
    b.ne    L_find_next
    mov     x0, x11
    mov     x1, #0
    ret
L_find_next:
    add     x8, x10, #1
    b       L_find_probe
L_find_miss:
    mov     x0, #0
    mov     w1, w10
    ret
L_find_slow:
    b       _dsc_conformance_cache_find_slow

.p2align 4
.global _switch_conforms_super
_switch_conforms_super:
    cbz     x0, L_slow_super
    mov     w17, #0
    b       L_conforms_probe

.p2align 4
.global _switch_conforms_to_protocol
_switch_conforms_to_protocol:
    adrp    x9, _dsc_swift_conforms_hook@PAGE
    ldr     x9, [x9, _dsc_swift_conforms_hook@PAGEOFF]
    cmp     x9, #1
    b.ne    L_slow_proto
    cbz     x0, L_slow_proto
    cbz     x1, L_slow_proto
    mov     w17, #1
    b       L_conforms_probe

.p2align 4
.global _switch_conforms_to_protocol2
_switch_conforms_to_protocol2:
    adrp    x9, _dsc_swift_conforms2_hook@PAGE
    ldr     x9, [x9, _dsc_swift_conforms2_hook@PAGEOFF]
    cmp     x9, #1
    b.ne    L_slow_proto2
    cbz     x0, L_slow_proto2
    cbz     x1, L_slow_proto2
    mov     w17, #2
    b       L_conforms_probe

.p2align 4
.global _switch_conforms_to_protocol_common
_switch_conforms_to_protocol_common:
    adrp    x9, _dsc_swift_conforms_common_hook@PAGE
    ldr     x9, [x9, _dsc_swift_conforms_common_hook@PAGEOFF]
    cmp     x9, #1
    b.ne    L_slow_common
    cbz     x0, L_slow_common
    cbz     x1, L_slow_common
    mov     w17, #3

L_conforms_probe:
    adrp    x9, _dsc_swift_conformance_init@PAGE
    ldr     x9, [x9, _dsc_swift_conformance_init@PAGEOFF]
    cmn     x9, #1
    b.ne    L_slow_dispatch
    adrp    x9, _dsc_swift_sections_to_scan@PAGE
    ldr     x9, [x9, _dsc_swift_sections_to_scan@PAGEOFF]
    cbnz    x9, L_slow_dispatch
    adrp    x9, _dsc_swift_hash_seed_init@PAGE
    add     x9, x9, _dsc_swift_hash_seed_init@PAGEOFF
    ldarb   w10, [x9]
    tbz     w10, #0, L_slow_dispatch
    adrp    x9, _dsc_swift_conformance_cache@PAGE
    add     x9, x9, _dsc_swift_conformance_cache@PAGEOFF
1:
    ldaxr   w10, [x9]
    add     w10, w10, #1
    stxr    w11, w10, [x9]
    cbnz    w11, 1b
    add     x10, x9, #8
    add     x11, x9, #16
    add     x12, x9, #4
2:
    ldar    x3, [x10]
    ldar    x4, [x11]
    ldar    w5, [x12]
    ldar    x6, [x10]
    cmp     x3, x6
    b.ne    2b
    cbz     x4, L_miss_unlock
    cbz     w5, L_miss_unlock
    cbz     x3, L_miss_unlock
    add     x3, x3, #8
    and     x6, x0, #-3
    adrp    x12, _dsc_swift_hash_seed@PAGE
    ldr     x12, [x12, _dsc_swift_hash_seed@PAGEOFF]
    add     x13, x1, #0x10
    ror     x13, x13, #16
    eor     x14, x13, x6
    eor     x12, x14, x12
    mov     x15, #0x2d69
    movk    x15, #0xeb38, lsl #16
    movk    x15, #0xea08, lsl #32
    movk    x15, #0x9ddf, lsl #48
    mul     x12, x12, x15
    eor     x14, x13, x12, lsr #47
    eor     x12, x14, x12
    mul     x12, x12, x15
    eor     x12, x12, x12, lsr #47
    movk    x15, #0x1ddf, lsl #48
    mul     x12, x12, x15
    eor     x12, x12, x1
    and     w11, w4, #3
    cbz     w11, L_probe_mode0_init
    and     x7, x4, #-4
    ldrb    w10, [x7]
    b       L_probe_mask
L_probe_mode0_init:
    mov     x7, #0
    mov     w10, #4
L_probe_mask:
    mov     x13, #-1
    lsl     x10, x13, x10
    mvn     x10, x10
L_probe_loop:
    and     x12, x12, x10
    cmp     x12, #1
    csinc   x13, x12, xzr, hi
    cmp     w11, #2
    b.eq    L_probe_ld16
    cmp     w11, #1
    b.eq    L_probe_ld8
    cbz     w11, L_probe_ld4
    add     x14, x7, x13, lsl #2
    ldar    w14, [x14]
    b       L_probe_check
L_probe_ld16:
    add     x14, x7, x13, lsl #1
    ldarh   w14, [x14]
    b       L_probe_check
L_probe_ld8:
    add     x14, x7, x13
    ldarb   w14, [x14]
    b       L_probe_check
L_probe_ld4:
    lsl     x14, x13, #2
    lsr     x14, x4, x14
    and     w14, w14, #0xf
L_probe_check:
    cbz     w14, L_miss_unlock
    sub     w14, w14, #1
    cmp     w5, w14
    b.ls    L_probe_next
    add     x14, x14, x14, lsl #1
    add     x14, x3, x14, lsl #3
    ldr     x15, [x14]
    tbnz    w15, #0, L_probe_next
    and     x15, x15, #-4
    cmp     x15, x6
    b.ne    L_probe_next
    ldr     x15, [x14, #8]
    mov     x16, x15
    tbz     w16, #0, L_probe_proto_cmp
    ands    x16, x16, #-2
    b.eq    L_probe_proto_cmp
    ldr     x16, [x16]
L_probe_proto_cmp:
    cmp     x16, x1
    b.ne    L_probe_next
    /* All reads from entry/box must complete before releasing ReaderCount. */
    cbz     w17, L_hit_super
    ldr     x0, [x14, #16]
3:
    ldxr    w10, [x9]
    sub     w10, w10, #1
    stlxr   w11, w10, [x9]
    cbnz    w11, 3b
    ret

L_hit_super:
    ldr     x10, [x14, #16]
    mov     x11, #0
    mov     x12, #0
    tbz     w15, #0, L_hit_super_unlock
    ands    x13, x15, #-2
    b.ne    L_hit_super_box
    mov     x10, #0
    b       L_hit_super_unlock
L_hit_super_box:
    ldp     x11, x12, [x13, #8]
L_hit_super_unlock:
4:
    ldxr    w14, [x9]
    sub     w14, w14, #1
    stlxr   w15, w14, [x9]
    cbnz    w15, 4b
    stp     x10, x11, [x8]
    str     x12, [x8, #16]
    strb    wzr, [x8, #24]
    ret

L_probe_next:
    add     x12, x13, #1
    b       L_probe_loop

L_miss_unlock:
5:
    ldxr    w10, [x9]
    sub     w10, w10, #1
    stlxr   w11, w10, [x9]
    cbnz    w11, 5b
L_slow_dispatch:
    cbz     w17, L_slow_super
    cmp     w17, #1
    b.eq    L_slow_proto
    cmp     w17, #2
    b.eq    L_slow_proto2
L_slow_common:
    b       _dsc_conforms_common_slow
L_slow_proto2:
    b       _dsc_conforms2_slow
L_slow_proto:
    b       _dsc_conforms_slow
L_slow_super:
    b       _dsc_conforms_super_slow
