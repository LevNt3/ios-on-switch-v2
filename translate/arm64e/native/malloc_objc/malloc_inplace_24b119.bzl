"""24B119 libsystem_malloc.dylib in-place ARMv8.0 LL/SC replacements for inlined os_unfair_lock_lock sites."""

_MALLOC_DYLIB = "/usr/lib/system/libsystem_malloc.dylib"

# Each entry: (va, rt_tsd_reg, rl_lock_reg, stock_beq_word)
# Replaces:
#   mov w8, #0; mrs xRt, TPIDRRO_EL0; ldr w9, [xRt, #0x18]; casa w8, w9, [xRl]; cmp w8, #0; b.eq ok
# With:
#   mrs xRt, TPIDRRO_EL0; ldr w9, [xRt, #0x18]; ldaxr w8, [xRl]; cbnz w8, +0xc; stxr w8, w9, [xRl]; cbz w8, ok
_LOCK_SITES = [
    (0x18055BE44, 28, 20, 0x54000080),  # _tiny_malloc_should_clear
    (0x18055D994, 27, 19, 0x54000080),  # _free_tiny
    (0x180561180, 9, 0, 0x54FFFF00),  # __xzm_do_lock_action
    (0x180563440, 27, 20, 0x54000080),  # _free_small
    (0x180565674, 28, 19, 0x54000080),  # _small_malloc_should_clear
    (0x180568614, 21, 0, 0x54000080),  # _rack_region_insert
    (0x180574810, 23, 0, 0x54000080),  # _rack_region_remove
    (0x180574948, 23, 0, 0x54000080),  # _rack_region_maybe_dispose
    (0x18057B4A0, 21, 23, 0x54000080),  # _nanov2_pressure_relief
]

def _hex32(v):
    return ("00000000" + ("%x" % (v & 0xFFFFFFFF)))[-8:]

def malloc_24b119_inplace():
    """Return P-spec rows replacing inlined CASA lock acquires in libsystem_malloc with native LL/SC."""
    rows = []
    for va, rt, rl, beq_w in _LOCK_SITES:
        mrs_w = 0xD53BD060 | rt
        ldr_w = 0xB9401809 | (rt << 5)
        casa_w = 0x88E87C09 | (rl << 5)
        stock = [0x52800008, mrs_w, ldr_w, casa_w, 0x7100011F, beq_w]
        imm19 = (beq_w >> 5) & 0x7FFFF
        patch = [
            mrs_w,
            ldr_w,
            0x885FFC08 | (rl << 5),  # ldaxr w8, [xRl]
            0x35000068,  # cbnz w8, +0xc (to slow path)
            0x88087C09 | (rl << 5),  # stxr w8, w9, [xRl]
            0x34000008 | (imm19 << 5),  # cbz w8, ok
        ]
        rows.append("%s - %x 0 %s %s" % (
            _MALLOC_DYLIB,
            va,
            ",".join([_hex32(w) for w in stock]),
            ",".join([_hex32(w) for w in patch]),
        ))
    return rows
