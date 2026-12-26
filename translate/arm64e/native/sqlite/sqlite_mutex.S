/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libsqlite3.dylib mutexes and
 * sqlite3_initialize (24B119 / SQLite 3.54.0).
 *
 * Apple's sqlite3_mutex holds:
 *   +0x00 int type (-1 logs contention before blocking)
 *   +0x08 apple_lock *lock
 * where apple_lock is:
 *   +0x00 uint32_t unfair_lock (owner TID; bit 0 cleared when waiters exist)
 *   +0x04 uint32_t recursion_count (only when is_recursive == 1)
 *   +0x08 int is_recursive (1 = os_unfair_recursive_lock, 0 = os_unfair_lock)
 */

.text

.p2align 4
.global _switch_sqlite3_initialize
_switch_sqlite3_initialize:
    adrp    x8, _dsc_sqlite3_is_init@PAGE
    ldr     w8, [x8, _dsc_sqlite3_is_init@PAGEOFF]
    cbz     w8, L_si_slow
    mov     w0, #0
    ret
L_si_slow:
    b       _dsc_sqlite3_initialize_slow

.p2align 4
.global _switch_sqlite3_mutex_enter
_switch_sqlite3_mutex_enter:
    ldr     w8, [x0]
    ldr     x1, [x0, #8]
    ldr     w9, [x1, #8]
    mrs     x12, TPIDRRO_EL0
    ldr     w3, [x12, #0x18]
    cmp     w9, #1
    b.ne    L_sme_nonrec
1:
    ldaxr   w10, [x1]
    cbnz    w10, L_sme_rec_held
    stxr    w11, w3, [x1]
    cbnz    w11, 1b
    ret
L_sme_rec_held:
    clrex
    orr     w10, w10, #1
    cmp     w10, w3
    b.ne    L_sme_rec_contended
    ldr     w10, [x1, #4]
    add     w10, w10, #1
    str     w10, [x1, #4]
    ret
L_sme_rec_contended:
    cmn     w8, #1
    b.eq    L_sme_log_slow
    mov     x0, x1
    mov     w1, #0
    b       _dsc_sqlite3_stub_ourl_lock
L_sme_nonrec:
2:
    ldaxr   w10, [x1]
    cbnz    w10, L_sme_nonrec_contended
    stxr    w11, w3, [x1]
    cbnz    w11, 2b
    ret
L_sme_nonrec_contended:
    clrex
    cmn     w8, #1
    b.eq    L_sme_log_slow
    mov     x0, x1
    mov     w1, #0x10000
    b       _dsc_sqlite3_stub_oul_lock_opts
L_sme_log_slow:
    b       _dsc_sqlite3_mutex_enter_slow

.p2align 4
.global _switch_sqlite3_mutex_try
_switch_sqlite3_mutex_try:
    ldr     x1, [x0, #8]
    ldr     w9, [x1, #8]
    mrs     x12, TPIDRRO_EL0
    ldr     w3, [x12, #0x18]
    cmp     w9, #1
    b.ne    L_smt_nonrec
1:
    ldaxr   w10, [x1]
    cbnz    w10, L_smt_rec_held
    stxr    w11, w3, [x1]
    cbnz    w11, 1b
    mov     w0, #0
    ret
L_smt_rec_held:
    clrex
    orr     w10, w10, #1
    cmp     w10, w3
    b.ne    L_smt_busy
    ldr     w10, [x1, #4]
    add     w10, w10, #1
    str     w10, [x1, #4]
    mov     w0, #0
    ret
L_smt_nonrec:
2:
    ldaxr   w10, [x1]
    cbnz    w10, L_smt_nonrec_busy
    stxr    w11, w3, [x1]
    cbnz    w11, 2b
    mov     w0, #0
    ret
L_smt_nonrec_busy:
    clrex
L_smt_busy:
    mov     w0, #5
    ret

.p2align 4
.global _switch_sqlite3_mutex_leave
_switch_sqlite3_mutex_leave:
    ldr     x0, [x0, #8]
    ldr     w8, [x0, #8]
    mrs     x12, TPIDRRO_EL0
    ldr     w1, [x12, #0x18]
    cmp     w8, #1
    b.ne    L_sml_nonrec
    ldr     w9, [x0, #4]
    cbnz    w9, L_sml_rec_dec
1:
    ldxr    w2, [x0]
    cmp     w2, w1
    b.ne    L_sml_ourl_slow
    stlxr   w10, wzr, [x0]
    cbnz    w10, 1b
    ret
L_sml_rec_dec:
    ldr     w2, [x0]
    orr     w2, w2, #1
    cmp     w2, w1
    b.ne    L_sml_ourl_slow_nc
    sub     w9, w9, #1
    str     w9, [x0, #4]
    ret
L_sml_ourl_slow:
    clrex
L_sml_ourl_slow_nc:
    b       _dsc_sqlite3_stub_ourl_unlock
L_sml_nonrec:
2:
    ldxr    w2, [x0]
    cmp     w2, w1
    b.ne    L_sml_oul_slow
    stlxr   w10, wzr, [x0]
    cbnz    w10, 2b
    ret
L_sml_oul_slow:
    clrex
    b       _dsc_sqlite3_stub_oul_unlock
