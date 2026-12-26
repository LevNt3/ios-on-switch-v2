"""24B119 in-place zero-PAC Cortex-A57 patches for all 35 libobjcMsgSend*.dylib copies."""

_SEL_BASE = 0x1F536CA50
_NOP = 0xD503201F

_COPIES = [
    (
        "/usr/lib/objc/libobjcMsgSend%s.dylib" % ("" if i == 0 else str(i)),
        base + (i - lo) * 0x8000000,
    )
    for lo, hi, base in ((0, 12, 0x188000000), (12, 25, 0x208000000), (25, 35, 0x288000000))
    for i in range(lo, hi)
]

_PROBE_HEAD = [0x0A0B018C, 0x8B0C114D, 0xA8FF25B1, 0xEB01013F]
_PROBE_LOOP = [0x8B0B114D, 0x8B0C114C, 0xA8FF25B1, 0xEB01013F]
_PROBE_WRAP = [0xF100013F, 0xFA4C11A0, 0x54FFFF68]
_SEL_HASH_BODY = [
    0x91294129,
    0xCB09002C,
    0xD377FD71,
    0x1AD12589,
    0xD37CFD71,
    0xD28FFFEB,
    0x9AD1256B,
    0x8A0B0129,
    0xF8697951,
    0xEB51999F,
]

_SUPER2_PRO_STOCK = [0x91002231, 0xF9400230, 0xF2F6B571, 0xDAC11A30, 0xAA1003EF]
_SUPER2_PRO_PATCH = [0xF9400630, _NOP, _NOP, 0xAA1003EF, 0xCA411C2C]
_ISA_RETRY_STOCK = [0xF940014E, 0xAA0E03F0, 0xF2F1F3AA, 0xDAC11D50, 0x17FFFFC6]
_ISA_RETRY_PATCH = [0xF9400150, 0x17FFFFC8, _NOP, _NOP, _NOP]

def _isa_pro(and_w):
    return (
        [and_w, 0xAA0003EA, 0xF2ED5C2A, 0xDAC11950, 0xAA1003EF],
        [_NOP, _NOP, and_w, 0xAA1003EF, 0xCA411C2C],
    )

def _msgsend_probe(stock_cbz, patch_cbz, patch_b):
    return (
        [0xCA411C2C] + _PROBE_HEAD + [0x54000081, 0xCA01014A, 0xCA10014A, 0xD71F0E2A, stock_cbz, 0xEB0A01BF, 0x54FFFF02] + _PROBE_LOOP + [0x54FFFEC0] + _PROBE_WRAP,
        _PROBE_HEAD + [0x54000041, 0xD61F0220, patch_cbz, 0xEB0A01BF, 0x54FFFF42] + _PROBE_LOOP + [0x54FFFF00] + _PROBE_WRAP + [patch_b, _NOP, _NOP],
    )

def _msglookup_probe(stock_cbz, patch_cbz, patch_b):
    return (
        [0xCA411C2C] + _PROBE_HEAD + [0x54000161, 0xCA01014A, 0xCA10014A, 0xDAC11551, 0xCA11062A, 0xB6F0004A, 0xD4388E20, 0xDAC123F1, 0xEB0F021F, 0x9A900610, 0xD65F03C0, stock_cbz, 0xEB0A01BF, 0x54FFFE22] + _PROBE_LOOP + [0x54FFFDE0] + _PROBE_WRAP,
        _PROBE_HEAD + [0x54000081, 0xEB0F021F, 0x9A900610, 0xD65F03C0, patch_cbz, 0xEB0A01BF, 0x54FFFF02] + _PROBE_LOOP + [0x54FFFEC0] + _PROBE_WRAP + [patch_b] + [_NOP] * 7,
    )

def _sel_hash(stock_tail, patch_tail):
    return (
        [0xDAC11E0A, 0x90369B69] + _SEL_HASH_BODY + stock_tail,
        [_NOP] + _SEL_HASH_BODY + patch_tail,
    )

_MSGSEND_HASH = _sel_hash(
    [0x54000081, 0x937E9631, 0xCB110211, 0xD61F0220, 0xF85F0149, 0x8B090210, 0x17FFFFD4],
    [0x54000081, 0x937E9631, 0xCB110211, 0xD61F0220, 0xF85F0149, 0x8B090210, 0x17FFFFD4, _NOP],
)
_MSGLOOKUP_HASH = _sel_hash(
    [0x540000C1, 0x937E9631, 0xCB110211, 0xB2400610, 0xDAC123F1, 0xD65F03C0, 0xF85F0149, 0x8B090210, 0x17FFFFCB],
    [0x540000A1, 0x937E9631, 0xCB110211, 0xB2400610, 0xD65F03C0, 0xF85F0149, 0x8B090210, 0x17FFFFCC, _NOP, _NOP],
)
_CACHE_GETIMP_PROBE = (
    [0x54000161, 0xAA1103E0, 0xB4000100, 0xCA01014A, 0xCA10014A, 0xDAC11540, 0xCA00040A, 0xB6F0004A, 0xD4388E20, 0xDAC123E0, 0xD65F03C0, 0xB40003C9, 0xEB0A01BF, 0x54FFFE22] + _PROBE_LOOP + [0x54FFFDE0] + _PROBE_WRAP,
    [0x54000061, 0xAA1103E0, 0xD65F03C0, 0xB40004C9, 0xEB0A01BF, 0x54FFFF22] + _PROBE_LOOP + [0x54FFFEE0] + _PROBE_WRAP + [0x1400001B] + [_NOP] * 7,
)
_CACHE_GETIMP_HASH = _sel_hash(
    [0x540000E1, 0x937E9631, 0xCB110200, 0xDAC123E0, 0xD65F03C0],
    [0x54000101, 0x937E9631, 0xCB110200, 0xD65F03C0, _NOP, _NOP],
)

# Every patch stays strictly inside _objc_restartableRanges bounds and preserves exact recovery offsets
# (+0x880, +0x9bc, +0xb38, +0xc34, +0xe64).
_PATCHES = [
    ("_objc_msgSend", 0x800, 0xC, False, _isa_pro(0x927DCDD0)),
    ("_objc_msgSend", 0x800, 0x30, False, _msgsend_probe(0xB4002269, 0xB40022C9, 0x1400010B)),
    ("_objc_msgSend", 0x800, 0x88, True, _MSGSEND_HASH),
    ("_objc_msgSend", 0x800, 0xF4, False, (_ISA_RETRY_STOCK, _ISA_RETRY_PATCH)),
    ("_objc_msgLookup", 0x920, 0xC, False, _isa_pro(0x927DCDB0)),
    ("_objc_msgLookup", 0x920, 0x30, False, _msglookup_probe(0xB4001D89, 0xB4001E89, 0x140000E9)),
    ("_objc_msgLookup", 0x920, 0xA4, True, _MSGLOOKUP_HASH),
    (
        "_objc_msgLookup",
        0x920,
        0x118,
        False,
        (
            _ISA_RETRY_STOCK[:4] + [0x17FFFFBD, 0x100000B1, 0xDAC123F1, 0xD65F03C0],
            [0xF9400150, 0x17FFFFBF, _NOP, _NOP, _NOP, 0x100000B1, 0xD65F03C0, _NOP],
        ),
    ),
    ("_objc_msgSendSuper", 0xAA0, 0x4, False, ([0x1400000C], [0x1400000B])),
    ("_objc_msgSendSuper2", 0xAC0, 0x4, False, (_SUPER2_PRO_STOCK, _SUPER2_PRO_PATCH)),
    ("_objc_msgSendSuper2", 0xAC0, 0x28, False, _msgsend_probe(0xB4000CA9, 0xB4000D09, 0x1400005D)),
    ("_objc_msgSendSuper2", 0xAC0, 0x80, True, _MSGSEND_HASH),
    ("_objc_msgLookupSuper2", 0xBA0, 0x4, False, (_SUPER2_PRO_STOCK, _SUPER2_PRO_PATCH)),
    ("_objc_msgLookupSuper2", 0xBA0, 0x28, False, _msglookup_probe(0xB40009C9, 0xB4000AC9, 0x1400004B)),
    ("_objc_msgLookupSuper2", 0xBA0, 0x9C, True, _MSGLOOKUP_HASH),
    ("_cache_getImp", 0xDE0, 0x2C, False, _CACHE_GETIMP_PROBE),
    ("_cache_getImp", 0xDE0, 0x8C, True, _CACHE_GETIMP_HASH),
]

def _hex32(v):
    return ("00000000" + ("%x" % (v & 0xFFFFFFFF)))[-8:]

def _adrp_x9(pc, target):
    delta = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    imm = delta & 0x1FFFFF
    return 0x90000009 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5)

def objc_msgsend_24b119_inplace():
    """Return P-spec rows replacing PAC/auth overhead across all 35 libobjcMsgSend*.dylib copies."""
    rows = []
    for dylib, base in _COPIES:
        for sym, sym_off, rel_off, has_adrp, (stock0, patch0) in _PATCHES:
            stock = list(stock0)
            patch = list(patch0)
            if has_adrp:
                va = base + sym_off + rel_off
                stock[1] = _adrp_x9(va + 4, _SEL_BASE)
                patch[0] = _adrp_x9(va, _SEL_BASE)
            rows.append("%s %s 0 %x %s %s" % (
                dylib,
                sym,
                rel_off,
                ",".join([_hex32(w) for w in stock]),
                ",".join([_hex32(w) for w in patch]),
            ))
    return rows
