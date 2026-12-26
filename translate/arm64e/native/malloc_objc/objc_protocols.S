/* Native ARMv8.0 zero-PAC / lock-free protocol conformance paths for libobjc.A.dylib (24B119). */

.text

// Canonical protocol-list DFS (x2 = protocol_list_t *, x1 = target Protocol *, w7 = depth budget).
// Returns w0 = 1 (match), 0 (no match), or -1 (non-canonical / depth limit -> caller falls back).
// Preserves x1, w7, x9..x15, x19..x28, x29, x30.
.p2align 4
L_proto_list_match:
    ldr     x3, [x2]
    cbz     x3, L_plm_false
    add     x4, x2, #8
    add     x5, x4, x3, lsl #3
    cmp     x3, #2
    b.ls    L_plm_loop
    mov     x6, x4
L_plm_direct:
    ldr     x8, [x6], #8
    cmp     x8, x1
    b.eq    L_plm_true
    cmp     x6, x5
    b.ne    L_plm_direct
L_plm_loop:
    ldr     x6, [x4], #8
    cmp     x6, x1
    b.eq    L_plm_true
    cbz     x6, L_plm_bail
    ldr     w8, [x6, #68]
    tbz     w8, #29, L_plm_bail
    ldr     x2, [x6, #16]
    cbz     x2, L_plm_next
    ldr     x8, [x2]
    cbz     x8, L_plm_next
    cbz     w7, L_plm_bail
    stp     x29, x30, [sp, #-32]!
    stp     x4, x5, [sp, #16]
    mov     x29, sp
    sub     w7, w7, #1
    bl      L_proto_list_match
    add     w7, w7, #1
    ldp     x4, x5, [sp, #16]
    ldp     x29, x30, [sp], #32
    cbnz    w0, L_plm_ret
L_plm_next:
    cmp     x4, x5
    b.ne    L_plm_loop
L_plm_false:
    mov     w0, #0
L_plm_ret:
    ret
L_plm_true:
    mov     w0, #1
    ret
L_plm_bail:
    mov     w0, #-1
    ret

// Immutable DSC relative_list_list_t scan (x2 = untagged rll *, x1 = canonical Protocol *).
// Walks backwards from count-1 so the class's own base list (last entry) is checked before
// framework categories. Returns w0 = 1 (match), 0 (no match), or -1 (bail).
// Preserves x1, x19..x28, x29, x30.
.p2align 4
L_rll_proto_match:
    adrp    x8, _dsc_disable_preopt_categories@PAGE
    ldr     w8, [x8, _dsc_disable_preopt_categories@PAGEOFF]
    cbnz    w8, L_rll_bail
    adrp    x9, _dsc_preopt_header_rw@PAGE
    ldr     x9, [x9, _dsc_preopt_header_rw@PAGEOFF]
    cbz     x9, L_rll_bail
    ldp     w10, w11, [x2]
    cbz     w11, L_rll_false
    cmp     w10, #8
    b.ne    L_rll_bail
    tst     w11, #0xe0000000
    b.ne    L_rll_bail
    add     x9, x9, #8
    add     x10, x2, #8
    add     x11, x10, x11, lsl #3
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
L_rll_loop:
    ldr     x12, [x11, #-8]!
    and     x13, x12, #0xffff
    ldr     x14, [x9, x13, lsl #3]
    tbz     w14, #0, L_rll_next
    add     x2, x11, x12, asr #16
    tst     x2, #3
    b.ne    L_rll_bail_frame
    mov     w7, #16
    bl      L_proto_list_match
    cbnz    w0, L_rll_done
L_rll_next:
    cmp     x11, x10
    b.ne    L_rll_loop
    mov     w0, #0
L_rll_done:
    ldp     x29, x30, [sp], #16
    ret
L_rll_bail_frame:
    mov     w0, #-1
    ldp     x29, x30, [sp], #16
    ret
L_rll_false:
    mov     w0, #0
    ret
L_rll_bail:
    mov     w0, #-1
    ret

// Core class conformance check after caller has verified x0 != 0, x1 != 0,
// _dsc_disable_proto_fixup == 0, and target protocol bit 29 (canonical) is set.
// Returns w0 = 1 (match), 0 (no match), or -1 (bail -> caller falls back).
// Preserves x1, x19..x28, x29, x30.
.p2align 4
L_cctp_checked:
    ldr     x8, [x0]
    sub     x8, x8, #1
    cmp     x8, #15
    b.lo    L_cctp_chk_bail
    ldr     x15, [x0, #32]
    tbz     x15, #63, L_cctp_chk_bail
    and     x8, x15, #0xffffffffffffff8
    and     x8, x8, #0xff0007ffffffffff
    add     x9, x8, #8
    // Pairs with stlr in class_rw_t::extAlloc so rwe->ro and initial rwe->protocols are visible.
    ldar    x9, [x9]
    tbnz    w9, #0, L_cctp_rwe
    ldr     x2, [x9, #40]
    cbz     x2, L_cctp_chk_false
    and     x10, x2, #3
    cbz     x10, L_cctp_ro_single
    cmp     x10, #1
    b.ne    L_cctp_chk_bail
    and     x2, x2, #0xfffffffffffffffc
    b       L_rll_proto_match
L_cctp_ro_single:
    mov     w7, #16
    b       L_proto_list_match

L_cctp_rwe:
    and     x9, x9, #0xfffffffffffffffe
    add     x10, x9, #24
    ldar    x12, [x10]
    cbz     x12, L_cctp_chk_false
    and     x13, x12, #3
    cmp     x13, #2
    b.eq    L_cctp_rwe_rll
    cbnz    x13, L_cctp_rwe_tag1
    // Single protocol_list_t*: lock-free only for non-Swift classes when identical to immutable
    // ro->baseProtocols (dynamic single lists and Swift make_ro_writeable use plain str under lock).
    tst     x15, #3
    b.ne    L_cctp_rwe_lock_noskip
    ldr     x10, [x9]
    cbz     x10, L_cctp_rwe_lock_noskip
    ldr     x11, [x10, #40]
    cmp     x12, x11
    b.ne    L_cctp_rwe_lock_noskip
    mov     x2, x12
    mov     w7, #16
    b       L_proto_list_match
L_cctp_rwe_rll:
    and     x2, x12, #0xfffffffffffffffc
    b       L_rll_proto_match

L_cctp_rwe_tag1:
    cmp     x13, #1
    b.ne    L_cctp_chk_bail
    // For ObjC classes with dynamic protocol arrays, pre-scan the immutable base list lock-free:
    // protocols are never removed, so a hit returns without runtimeLock and a miss skips that
    // pointer inside the locked array scan. Skip Swift classes whose ro may be duplicated lazily.
    tst     x15, #3
    b.ne    L_cctp_rwe_lock_noskip
    ldr     x10, [x9]
    cbz     x10, L_cctp_rwe_lock_noskip
    ldr     x2, [x10, #40]
    cbz     x2, L_cctp_rwe_lock_noskip
    and     x11, x2, #3
    cbz     x11, L_cctp_prescan
    cmp     x11, #1
    b.ne    L_cctp_rwe_lock_noskip
    adrp    x11, _dsc_disable_preopt_categories@PAGE
    ldr     w11, [x11, _dsc_disable_preopt_categories@PAGEOFF]
    cbnz    w11, L_cctp_rwe_lock_noskip
    adrp    x11, _dsc_preopt_header_rw@PAGE
    ldr     x11, [x11, _dsc_preopt_header_rw@PAGEOFF]
    cbz     x11, L_cctp_rwe_lock_noskip
    and     x10, x2, #0xfffffffffffffffc
    ldp     w12, w13, [x10]
    cbz     w13, L_cctp_rwe_lock_noskip
    cmp     w12, #8
    b.ne    L_cctp_rwe_lock_noskip
    tst     w13, #0xe0000000
    b.ne    L_cctp_rwe_lock_noskip
    add     x10, x10, x13, lsl #3
    ldr     x12, [x10]
    and     x13, x12, #0xffff
    add     x11, x11, #8
    ldr     x14, [x11, x13, lsl #3]
    tbz     w14, #0, L_cctp_rwe_lock_noskip
    add     x2, x10, x12, asr #16
    tst     x2, #3
    b.ne    L_cctp_rwe_lock_noskip
L_cctp_prescan:
    stp     x29, x30, [sp, #-32]!
    stp     x8, x2, [sp, #16]
    mov     x29, sp
    mov     w7, #16
    bl      L_proto_list_match
    ldp     x8, x14, [sp, #16]
    ldp     x29, x30, [sp], #32
    cbnz    w0, L_cctp_chk_ret
    b       L_cctp_rwe_lock

L_cctp_rwe_lock_noskip:
    mov     x14, #0
L_cctp_rwe_lock:
    adrp    x10, _dsc_runtimeLock@PAGE
    add     x10, x10, _dsc_runtimeLock@PAGEOFF
    mrs     x11, TPIDRRO_EL0
    ldr     w11, [x11, #0x18]
1:
    ldaxr   w12, [x10]
    cbnz    w12, L_cctp_contended
    stxr    w13, w11, [x10]
    cbnz    w13, 1b
    ldr     x9, [x8, #8]
    tbz     w9, #0, L_cctp_rwe_push_bail
    and     x9, x9, #0xfffffffffffffffe
    ldr     x12, [x9, #24]
    cbz     x12, L_cctp_rwe_empty
    stp     x29, x30, [sp, #-64]!
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    mov     x29, sp
    mov     x19, x1
    mov     x20, x10
    mov     w21, w11
    mov     x22, x14
    and     x13, x12, #3
    cbz     x13, L_cctp_rwe_single
    cmp     x13, #1
    b.eq    L_cctp_rwe_array
    cmp     x13, #2
    b.ne    L_cctp_rwe_bail_frame
    and     x2, x12, #0xfffffffffffffffc
    mov     x1, x19
    bl      L_rll_proto_match
    b       L_cctp_rwe_unlock_frame
L_cctp_rwe_array:
    and     x23, x12, #0xfffffffffffffffc
    ldr     w14, [x23], #8
    cbz     w14, L_cctp_rwe_false_frame
    add     x24, x23, x14, lsl #3
L_cctp_arr_loop:
    ldr     x2, [x23], #8
    cbz     x2, L_cctp_arr_next
    cmp     x2, x22
    b.eq    L_cctp_arr_next
    tst     x2, #3
    b.ne    L_cctp_rwe_bail_frame
    mov     x1, x19
    mov     w7, #16
    bl      L_proto_list_match
    cbnz    w0, L_cctp_rwe_unlock_frame
L_cctp_arr_next:
    cmp     x23, x24
    b.ne    L_cctp_arr_loop
L_cctp_rwe_false_frame:
    mov     w0, #0
    b       L_cctp_rwe_unlock_frame
L_cctp_rwe_single:
    cmp     x12, x22
    b.eq    L_cctp_rwe_false_frame
    mov     x2, x12
    mov     x1, x19
    mov     w7, #16
    bl      L_proto_list_match
    b       L_cctp_rwe_unlock_frame
L_cctp_rwe_push_bail:
    stp     x29, x30, [sp, #-64]!
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    mov     x29, sp
    mov     x19, x1
    mov     x20, x10
    mov     w21, w11
L_cctp_rwe_bail_frame:
    mov     w0, #-1
L_cctp_rwe_unlock_frame:
    mov     w23, w0
2:
    ldxr    w2, [x20]
    stlxr   w13, wzr, [x20]
    cbnz    w13, 2b
    cmp     w2, w21
    b.eq    L_cctp_rwe_done
    mov     x0, x20
    mov     w1, w21
    adrp    x16, _dsc_os_unfair_lock_unlock_slow@PAGE
    add     x16, x16, _dsc_os_unfair_lock_unlock_slow@PAGEOFF
    blr     x16
L_cctp_rwe_done:
    mov     w0, w23
    mov     x1, x19
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #64
    ret
L_cctp_rwe_empty:
3:
    ldxr    w2, [x10]
    stlxr   w13, wzr, [x10]
    cbnz    w13, 3b
    cmp     w2, w11
    b.ne    L_cctp_rwe_empty_slow_unlock
    mov     w0, #0
    ret
L_cctp_rwe_empty_slow_unlock:
    stp     x29, x30, [sp, #-32]!
    str     x1, [sp, #16]
    mov     x29, sp
    mov     x0, x10
    mov     w1, w11
    adrp    x16, _dsc_os_unfair_lock_unlock_slow@PAGE
    add     x16, x16, _dsc_os_unfair_lock_unlock_slow@PAGEOFF
    blr     x16
    ldr     x1, [sp, #16]
    ldp     x29, x30, [sp], #32
    mov     w0, #0
    ret
L_cctp_contended:
    clrex
L_cctp_chk_bail:
    mov     w0, #-1
L_cctp_chk_ret:
    ret
L_cctp_chk_false:
    mov     w0, #0
    ret

.p2align 4
.global _switch_class_conformsToProtocol
_switch_class_conformsToProtocol:
    cbz     x0, L_cctp_false
    cbz     x1, L_cctp_false
    adrp    x8, _dsc_disable_proto_fixup@PAGE
    ldrb    w8, [x8, _dsc_disable_proto_fixup@PAGEOFF]
    cbnz    w8, L_cctp_slow
    ldr     w8, [x1, #68]
    tbz     w8, #29, L_cctp_slow
    stp     x29, x30, [sp, #-32]!
    stp     x0, x1, [sp, #16]
    mov     x29, sp
    bl      L_cctp_checked
    ldp     x8, x1, [sp, #16]
    ldp     x29, x30, [sp], #32
    tbnz    w0, #31, L_cctp_bail_restore
    ret
L_cctp_bail_restore:
    mov     x0, x8
L_cctp_slow:
    b       _dsc_class_conformsToProtocol_slow
L_cctp_false:
    mov     w0, #0
    ret

.p2align 4
.global _switch_nsobject_conformsToProtocol
_switch_nsobject_conformsToProtocol:
    cbz     x2, L_nsctp_false
    cbz     x0, L_nsctp_false
    tbnz    x0, #63, L_nsctp_inst_slow
    ldr     x8, [x0]
    ands    x16, x8, #0x7ffffffffffff8
    b.eq    L_nsctp_inst_slow
    ldrsh   w8, [x16, #0x1e]
    tbz     w8, #31, L_nsctp_inst_slow
    tst     w8, #4
    b.ne    L_nsctp_inst_slow
    adrp    x8, _dsc_disable_proto_fixup@PAGE
    ldrb    w8, [x8, _dsc_disable_proto_fixup@PAGEOFF]
    cbnz    w8, L_nsctp_inst_slow
    ldr     w8, [x2, #68]
    tbz     w8, #29, L_nsctp_inst_slow
    mov     x0, x16
    b       L_nsctp_walk
L_nsctp_inst_slow:
    b       _dsc_nsobject_conformsToProtocol_slow

.p2align 4
.global _switch_nsobject_class_conformsToProtocol
_switch_nsobject_class_conformsToProtocol:
    cbz     x2, L_nsctp_false
    cbz     x0, L_nsctp_false
    adrp    x8, _dsc_disable_proto_fixup@PAGE
    ldrb    w8, [x8, _dsc_disable_proto_fixup@PAGEOFF]
    cbnz    w8, L_nsctp_cls_slow
    ldr     w8, [x2, #68]
    tbz     w8, #29, L_nsctp_cls_slow
L_nsctp_walk:
    stp     x20, x19, [sp, #-32]!
    stp     x29, x30, [sp, #16]
    add     x29, sp, #16
    mov     x19, x0
    mov     x20, x2
L_nsctp_loop:
    mov     x0, x19
    mov     x1, x20
    bl      L_cctp_checked
    tbz     w0, #31, L_nsctp_res
    mov     x0, x19
    mov     x1, x20
    bl      _dsc_class_conformsToProtocol_slow
L_nsctp_res:
    tbnz    w0, #0, L_nsctp_true
    ldr     x19, [x19, #8]
    cbnz    x19, L_nsctp_loop
    mov     w0, #0
    ldp     x29, x30, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_nsctp_true:
    mov     w0, #1
    ldp     x29, x30, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_nsctp_cls_slow:
    b       _dsc_nsobject_class_conformsToProtocol_slow
L_nsctp_false:
    mov     w0, #0
    ret

.p2align 4
.global _switch_protocol_conformsToProtocol
_switch_protocol_conformsToProtocol:
    cbz     x0, L_pctp_false
    cbz     x1, L_pctp_false
    cmp     x0, x1
    b.eq    L_pctp_true
    adrp    x8, _dsc_disable_proto_fixup@PAGE
    ldrb    w8, [x8, _dsc_disable_proto_fixup@PAGEOFF]
    cbnz    w8, L_pctp_slow
    ldr     w8, [x0, #68]
    tbz     w8, #29, L_pctp_slow
    ldr     w8, [x1, #68]
    tbz     w8, #29, L_pctp_slow
    ldr     x2, [x0, #16]
    cbz     x2, L_pctp_false
    stp     x29, x30, [sp, #-32]!
    stp     x0, x1, [sp, #16]
    mov     x29, sp
    mov     w7, #16
    bl      L_proto_list_match
    ldp     x8, x1, [sp, #16]
    ldp     x29, x30, [sp], #32
    tbnz    w0, #31, L_pctp_bail_restore
    ret
L_pctp_bail_restore:
    mov     x0, x8
L_pctp_slow:
    b       _dsc_protocol_conformsToProtocol_slow
L_pctp_false:
    mov     w0, #0
    ret
L_pctp_true:
    mov     w0, #1
    ret
