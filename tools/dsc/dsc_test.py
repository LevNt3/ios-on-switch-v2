"""Unit tests for tools/dsc: synthetic dyld_shared_cache mapping, ObjC class decoding, stubs, and xrefs."""

import struct
import tempfile
import unittest
from pathlib import Path

from tools.dsc import cache, dsc
from tools.perf import symbols

BASE_VA = 0x180000000


def _encode_adrp(pc: int, target_page: int, rd: int) -> int:
    delta_pages = (target_page - (pc & ~0xFFF)) >> 12
    immlo = delta_pages & 3
    immhi = (delta_pages >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1F)


def _encode_add_imm(rd: int, rn: int, imm12: int) -> int:
    return 0x91000000 | ((imm12 & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def _encode_bl(pc: int, target: int) -> int:
    imm26 = ((target - pc) >> 2) & 0x03FFFFFF
    return 0x94000000 | imm26


def _write_objc_class(buf: bytearray, data_off: int, imp_va: int) -> int:
    buf[data_off : data_off + 11] = b'SBTestView\0'
    buf[data_off + 0x20 : data_off + 0x27] = b'_scale\0'
    buf[data_off + 0x30 : data_off + 0x32] = b'd\0'
    struct.pack_into('<I', buf, data_off + 0x40, 0x48)

    mlist_off = data_off + 0x80
    entsize = cache.SMALL_METHOD_FLAG | cache.RELATIVE_DIRECT_SEL_FLAG | 0x0C | 0x03
    struct.pack_into('<II', buf, mlist_off, entsize, 1)
    entry_va = BASE_VA + mlist_off + 8
    struct.pack_into('<iii', buf, mlist_off + 8, 0x10, 0x40, imp_va - (entry_va + 8))

    tag = 0x10000000000000
    ilist_off = data_off + 0xC0
    struct.pack_into('<II', buf, ilist_off, 32, 1)
    struct.pack_into(
        '<QQQII', buf, ilist_off + 8, tag | (data_off + 0x40), tag | (data_off + 0x20), tag | (data_off + 0x30), 3, 8
    )

    ro_off = data_off + 0x120
    struct.pack_into(
        '<IIIIQQQQQQQ',
        buf,
        ro_off,
        0,
        0x10,
        0x50,
        0,
        0,
        tag | data_off,
        tag | mlist_off,
        0,
        tag | ilist_off,
        0,
        0,
    )
    cls_off = data_off + 0x1A0
    struct.pack_into('<5Q', buf, cls_off, 0, 0, 0, 0, tag | ro_off)
    clslist_off = data_off + 0x200
    struct.pack_into('<Q', buf, clslist_off, tag | cls_off)
    return clslist_off


def build_synthetic_dsc(path: Path) -> dict[str, int]:
    """Construct a minimal valid arm64e dyld_shared_cache with one framework, one ObjC class, and one ObjC stub."""
    buf = bytearray(0x8000)
    buf[0:16] = b'dyld_v1  arm64e\0'
    map_off, img_off, objc_opts_off, sel_base_off, img_path_off = 0x200, 0x240, 0x300, 0x400, 0x500
    macho_off, text_off, stub_off, branch_stub_off, data_off = 0x1000, 0x2000, 0x3000, 0x3040, 0x4000

    struct.pack_into('<II', buf, 16, map_off, 1)
    struct.pack_into('<II', buf, 0x1C0, img_off, 1)
    struct.pack_into('<Q', buf, 0x1D0, objc_opts_off)
    struct.pack_into('<QQQII', buf, map_off, BASE_VA, len(buf), 0, 7, 5)
    img_path = b'/System/Library/PrivateFrameworks/TestKit.framework/TestKit\0'
    buf[img_path_off : img_path_off + len(img_path)] = img_path
    struct.pack_into('<QQQII', buf, img_off, BASE_VA + macho_off, 0, 0, img_path_off, 0)
    struct.pack_into('<II', buf, objc_opts_off, 4, 7)
    struct.pack_into('<Q', buf, objc_opts_off + 0x30, sel_base_off)
    buf[sel_base_off + 0x10 : sel_base_off + 0x1D] = b'doLayoutNow:\0'
    buf[sel_base_off + 0x40 : sel_base_off + 0x4B] = b'v24@0:8@16\0'

    imp_va = BASE_VA + text_off + 0x20
    clslist_off = _write_objc_class(buf, data_off, imp_va)

    sel_va, stub_va, bstub_va, caller_va = (
        BASE_VA + sel_base_off + 0x10,
        BASE_VA + stub_off,
        BASE_VA + branch_stub_off,
        BASE_VA + text_off,
    )
    struct.pack_into(
        '<II', buf, stub_off, _encode_adrp(stub_va, sel_va & ~0xFFF, 1), _encode_add_imm(1, 1, sel_va & 0xFFF)
    )
    struct.pack_into(
        '<III',
        buf,
        branch_stub_off,
        _encode_adrp(bstub_va, imp_va & ~0xFFF, 16),
        _encode_add_imm(16, 16, imp_va & 0xFFF),
        0xD61F0200,
    )
    struct.pack_into(
        '<III', buf, text_off, _encode_bl(caller_va, stub_va), _encode_bl(caller_va + 4, bstub_va), 0xD65F03C0
    )
    struct.pack_into('<I', buf, text_off + 0x20, 0xD65F03C0)

    seg_sz = 72 + 80
    struct.pack_into('<IIIIIIII', buf, macho_off, cache.MH_MAGIC_64, 0x0100000C, 2, 6, 2, seg_sz * 2, 0, 0)
    off = macho_off + 32
    struct.pack_into(
        '<II16sQQQQIIII',
        buf,
        off,
        cache.LC_SEGMENT_64,
        seg_sz,
        b'__TEXT',
        BASE_VA + text_off,
        0x2000,
        text_off,
        0x2000,
        5,
        5,
        1,
        0,
    )
    struct.pack_into(
        '<16s16sQQIIIIIIII',
        buf,
        off + 72,
        b'__text',
        b'__TEXT',
        BASE_VA + text_off,
        0x100,
        text_off,
        2,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    off += seg_sz
    struct.pack_into(
        '<II16sQQQQIIII',
        buf,
        off,
        cache.LC_SEGMENT_64,
        seg_sz,
        b'__DATA_CONST',
        BASE_VA + data_off,
        0x1000,
        data_off,
        0x1000,
        3,
        3,
        1,
        0,
    )
    struct.pack_into(
        '<16s16sQQIIIIIIII',
        buf,
        off + 72,
        b'__objc_classlist',
        b'__DATA_CONST',
        BASE_VA + clslist_off,
        8,
        clslist_off,
        3,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    path.write_bytes(buf)
    return {'caller_va': caller_va, 'imp_va': imp_va, 'stub_va': stub_va, 'bstub_va': bstub_va}


class DscTest(unittest.TestCase):
    def test_synthetic_dsc_class_stubs_dis_and_xrefs(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / 'dyld_shared_cache_arm64e'
            addrs = build_synthetic_dsc(p)
            c = cache.DscCache(p)
            try:
                found = c.find_class('SBTestView', 'TestKit')
                self.assertIsNotNone(found)
                assert found is not None
                path, info = found
                self.assertIn('TestKit', path)
                self.assertEqual(info.instance_size, 0x50)
                self.assertEqual(len(info.ivars), 1)
                self.assertEqual((info.ivars[0].name, info.ivars[0].offset), ('_scale', 0x48))
                self.assertEqual(len(info.methods), 1)
                self.assertEqual((info.methods[0].name, info.methods[0].imp), ('doLayoutNow:', addrs['imp_va']))

                self.assertEqual(c.decode_objc_stub(addrs['stub_va']), 'doLayoutNow:')
                self.assertEqual(c.decode_branch_stub(addrs['bstub_va']), addrs['imp_va'])

                syms = symbols.Symbols(
                    dsc=symbols.build_table(
                        [
                            symbols.Symbol(addrs['caller_va'], '-[SBTestView caller]', 'TestKit'),
                            symbols.Symbol(addrs['imp_va'], '-[SBTestView doLayoutNow:]', 'TestKit'),
                        ],
                        [symbols.ImageRange(BASE_VA, BASE_VA + 0x8000, 'TestKit')],
                    )
                )
                xrefs = dsc.scan_xrefs(c, syms, 'TestKit', query=dsc.XrefQuery(selector='doLayoutNow:'))
                self.assertEqual(len(xrefs), 1)
                self.assertEqual(xrefs[0][0], addrs['caller_va'])

                lines = dsc.disassemble(c, syms, addrs['caller_va'], count=3)
                joined = '\n'.join(lines)
                self.assertIn("objc_msgSend('doLayoutNow:')", joined)
                self.assertIn('stub -> TestKit -[SBTestView doLayoutNow:]', joined)
            finally:
                c.close()


if __name__ == '__main__':
    unittest.main()
