"""24B119 libobjc.A.dylib in-place native ARMv8.0 LL/SC replacements for all 52 objc_retain_xN / objc_release_xN."""

_OBJC_DYLIB = "/usr/lib/libobjc.A.dylib"
_REGS = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28]

def _hex32(v):
    return ("00000000" + ("%x" % (v & 0xFFFFFFFF)))[-8:]

def objc_24b119_inplace():
    """Return P-spec rows replacing LSE CAS/CASL in every _objc_retain_xN and _objc_release_xN with native LL/SC."""
    rows = []
    for r in _REGS:
        tmp = 2 if r == 1 else 1

        # _objc_retain_xR:
        #   +0x08: ldr x16, [xR]          -> ldxr x16, [xR]
        #   +0x30: mov xTmp, x16          -> stxr wTmp, x17, [xR]
        #   +0x34: cas x16, x17, [xR]     -> cbnz wTmp, -0x2c (to +0x08 ldxr)
        #   +0x38: cmp xTmp, x16          -> ret
        #   +0x3c: b.ne -0x30             -> nop
        #   +0x40: ret                    -> nop
        sym_ret = "_objc_retain_x%d" % r
        ldr_w = 0xF9400010 | (r << 5)
        ldxr_w = 0xC85F7C10 | (r << 5)
        rows.append("%s %s 0 8 %s %s" % (_OBJC_DYLIB, sym_ret, _hex32(ldr_w), _hex32(ldxr_w)))

        stock_ret = [
            0xAA1003E0 | tmp,
            0xC8B07C11 | (r << 5),
            0xEB10001F | (tmp << 5),
            0x54FFFE81,
            0xD65F03C0,
        ]
        patch_ret = [
            0xC8007C11 | (tmp << 16) | (r << 5),  # stxr wTmp, x17, [xR]
            0x35FFFEA0 | tmp,  # cbnz wTmp, -0x2c (pc=+0x34 -> +0x08)
            0xD65F03C0,  # ret
            0xD503201F,  # nop
            0xD503201F,  # nop
        ]
        rows.append("%s %s 0 30 %s %s" % (
            _OBJC_DYLIB,
            sym_ret,
            ",".join([_hex32(w) for w in stock_ret]),
            ",".join([_hex32(w) for w in patch_ret]),
        ))

        # _objc_release_xR:
        #   +0x08: ldr x16, [xR]          -> ldxr x16, [xR]
        #   +0x34: mov xTmp, x16          -> stlxr wTmp, x17, [xR]
        #   +0x38: casl x16, x17, [xR]    -> cbnz wTmp, -0x30 (to +0x08 ldxr)
        #   +0x3c: cmp xTmp, x16          -> lsr x17, x17, #55
        #   +0x40: b.ne -0x34             -> cbz x17, +0x10 (to +0x50 dmb ishld)
        #   +0x44: lsr x17, x17, #55      -> ret
        #   +0x48: cbz x17, +0x8          -> nop
        #   +0x4c: ret                    -> nop
        sym_rel = "_objc_release_x%d" % r
        rows.append("%s %s 0 8 %s %s" % (_OBJC_DYLIB, sym_rel, _hex32(ldr_w), _hex32(ldxr_w)))

        stock_rel = [
            0xAA1003E0 | tmp,
            0xC8B0FC11 | (r << 5),
            0xEB10001F | (tmp << 5),
            0x54FFFE61,
            0xD377FE31,
            0xB4000051,
            0xD65F03C0,
        ]
        patch_rel = [
            0xC800FC11 | (tmp << 16) | (r << 5),  # stlxr wTmp, x17, [xR]
            0x35FFFE80 | tmp,  # cbnz wTmp, -0x30 (pc=+0x38 -> +0x08)
            0xD377FE31,  # lsr x17, x17, #55
            0xB4000091,  # cbz x17, +0x10 (pc=+0x40 -> +0x50)
            0xD65F03C0,  # ret
            0xD503201F,  # nop
            0xD503201F,  # nop
        ]
        rows.append("%s %s 0 34 %s %s" % (
            _OBJC_DYLIB,
            sym_rel,
            ",".join([_hex32(w) for w in stock_rel]),
            ",".join([_hex32(w) for w in patch_rel]),
        ))
    return rows
