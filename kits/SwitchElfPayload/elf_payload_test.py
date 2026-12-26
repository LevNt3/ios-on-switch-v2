import struct
import unittest

from kits.SwitchElfPayload.elf_payload import elf32_symbols, format_c_byte_array


class ElfPayloadTest(unittest.TestCase):
    def test_format_c_byte_array(self) -> None:
        lines = format_c_byte_array(bytes(range(18)))
        self.assertEqual(len(lines), 2)
        self.assertTrue(lines[0].startswith('    0x00, 0x01,'))
        self.assertEqual(lines[1], '    0x10, 0x11,')

    def test_elf32_symbols_extracts_symtab(self) -> None:
        strtab = b'\x00entry\x00state\x00'
        symtab = (
            struct.pack('<IIIBBH', 0, 0, 0, 0, 0, 0)
            + struct.pack('<IIIBBH', 1, 0x20E7DC, 4, 0, 0, 1)
            + struct.pack('<IIIBBH', 7, 0x20E800, 64, 0, 0, 1)
        )
        ehdr_size = 52
        str_off = ehdr_size
        sym_off = str_off + len(strtab)
        sh_off = sym_off + len(symtab)
        ehdr = bytearray(ehdr_size)
        ehdr[:6] = b'\x7fELF\x01\x01'
        struct.pack_into('<I', ehdr, 32, sh_off)
        struct.pack_into('<HH', ehdr, 46, 40, 3)
        sh_null = struct.pack('<10I', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
        sh_str = struct.pack('<10I', 0, 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0)
        sh_sym = struct.pack('<10I', 0, 2, 0, 0, sym_off, len(symtab), 1, 0, 4, 16)
        elf = bytes(ehdr) + strtab + symtab + sh_null + sh_str + sh_sym
        self.assertEqual(elf32_symbols(elf), {'entry': 0x20E7DC, 'state': 0x20E800})


if __name__ == '__main__':
    unittest.main()
