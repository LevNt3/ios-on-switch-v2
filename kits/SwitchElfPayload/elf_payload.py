import struct


def elf32_symbols(elf: bytes) -> dict[str, int]:
    if elf[:6] != b'\x7fELF\x01\x01':
        raise ValueError('expected a little-endian ELF32 payload')
    offset = struct.unpack_from('<I', elf, 32)[0]
    stride, count = struct.unpack_from('<HH', elf, 46)
    if stride != 40:
        raise ValueError('unexpected ELF section layout')
    sections = [struct.unpack_from('<10I', elf, offset + index * stride) for index in range(count)]
    symbols: dict[str, int] = {}
    for section in sections:
        if section[1] != 2:
            continue
        strings = sections[section[6]]
        names = elf[strings[4] : strings[4] + strings[5]]
        if section[9] != 16:
            raise ValueError('unexpected ELF symbol layout')
        for index in range(section[4], section[4] + section[5], 16):
            name, value, _, _, _, defined = struct.unpack_from('<IIIBBH', elf, index)
            if defined and name < len(names):
                end = names.find(b'\0', name)
                if end < 0:
                    raise ValueError('unterminated ELF symbol')
                symbols[names[name:end].decode()] = value
    return symbols


def format_c_byte_array(data: bytes, *, indent: str = '    ') -> list[str]:
    return [
        indent + ', '.join(f'0x{value:02x}' for value in data[offset : offset + 16]) + ','
        for offset in range(0, len(data), 16)
    ]
